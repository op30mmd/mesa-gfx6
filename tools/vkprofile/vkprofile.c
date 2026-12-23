/*
 * vkprofile - low-overhead sampling profiler for Vulkan drivers
 *
 * Copyright © 2026
 * SPDX-License-Identifier: MIT
 *
 * LD_PRELOAD this library into a process that uses a Vulkan driver. A
 * sampler thread periodically sends a real-time signal to every thread. The
 * signal handler records the interrupted PC (and optionally a frame-pointer
 * stack) into a per-thread lock-free ring buffer. The sampler drains the
 * rings into a binary file that vkprofile-symbolize.py turns into a report.
 *
 * Environment:
 *   VKPROFILE_OUT          output file (default: vkprofile.bin)
 *   VKPROFILE_INTERVAL_US  sampling interval in microseconds (default: 1000)
 *   VKPROFILE_STACKS       capture frame-pointer stacks (default: 0)
 *   VKPROFILE_SIGNAL       real-time signal number to use (default: SIGRTMAX-1)
 *   VKPROFILE_DISABLE      set to 1 to disable
 *
 * The handler is async-signal-safe: it only touches TLS, atomics, and
 * preallocated memory. Stacks are only useful if the driver was built with
 * frame pointers (-fno-omit-frame-pointer).
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))

#define MAX_RINGS 512
#define RING_SLOTS 4096
#define MAX_DEPTH 16
#define MAX_COMMS 1024

struct sample {
   uint32_t tid;
   uint8_t depth;
   uint8_t pad[3];
   uint64_t pc;
};

struct ring {
   _Atomic uint32_t head;
   _Atomic uint32_t tail;
   struct sample slots[RING_SLOTS];
};

struct comm_entry {
   uint32_t tid;
   char name[17];
};

static struct ring *rings;
static atomic_uint ring_next;
static atomic_ulong samples_dropped;

static __thread struct ring *tls_ring;
static __thread uint32_t tls_tid;

static atomic_bool stopping;
static bool profiling_enabled;
static int sample_signal;
static long interval_us = 1000;
static bool capture_stacks;

static FILE *out_file;
static pthread_mutex_t drain_mtx = PTHREAD_MUTEX_INITIALIZER;
static pid_t initial_pid;

static struct comm_entry comms[MAX_COMMS];
static unsigned num_comms;

static char capture_path[4096];
static unsigned long samples_written;

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "ring atomics must be lock-free");

#if defined(__x86_64__)
static uintptr_t
interrupted_pc(ucontext_t *uc)
{
   return (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
}

static uintptr_t
interrupted_sp(ucontext_t *uc)
{
   return (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
}

static uintptr_t
interrupted_fp(ucontext_t *uc)
{
   return (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
}
#elif defined(__aarch64__)
static uintptr_t
interrupted_pc(ucontext_t *uc)
{
   return (uintptr_t)uc->uc_mcontext.pc;
}

static uintptr_t
interrupted_sp(ucontext_t *uc)
{
   return (uintptr_t)uc->uc_mcontext.sp;
}

static uintptr_t
interrupted_fp(ucontext_t *uc)
{
   return (uintptr_t)uc->uc_mcontext.regs[29];
}
#else
#error "vkprofile: unsupported architecture"
#endif

static struct ring *
claim_ring(void)
{
   unsigned idx = atomic_fetch_add_explicit(&ring_next, 1, memory_order_relaxed);

   if (idx >= MAX_RINGS)
      return NULL;

   return &rings[idx];
}

static inline void
push_sample(struct ring *r, uint32_t tid, unsigned depth, uintptr_t pc)
{
   uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
   uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);

   if (head - tail >= RING_SLOTS) {
      atomic_fetch_add_explicit(&samples_dropped, 1, memory_order_relaxed);
      return;
   }

   struct sample *s = &r->slots[head % RING_SLOTS];
   s->tid = tid;
   s->depth = depth;
   s->pc = pc;

   atomic_store_explicit(&r->head, head + 1, memory_order_release);
}

/* Wine uses real-time signals internally (and installs its own handlers at
 * startup), so pick a signal that is currently unused and stop sampling if the
 * disposition changes under us.
 */
static int
pick_sample_signal(void)
{
   const char *env = getenv("VKPROFILE_SIGNAL");
   if (env)
      return atoi(env);

   sigset_t mask;
   pthread_sigmask(SIG_SETMASK, NULL, &mask);

   for (int sig = SIGRTMAX - 1; sig >= SIGRTMIN; sig--) {
      struct sigaction old;
      if (sigaction(sig, NULL, &old) != 0)
         continue;
      if (old.sa_handler != SIG_DFL || (old.sa_flags & SA_SIGINFO))
         continue;
      if (sigismember(&mask, sig))
         continue;
      return sig;
   }

   return SIGRTMAX - 1;
}

#define TID_CACHE_SIZE 1024

struct tid_cache_entry {
   pid_t tid;
   uint64_t expires_ns;
   bool blocked;
   char comm[17];
};

static struct tid_cache_entry tid_cache[TID_CACHE_SIZE];

static uint64_t
now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

#define MAX_FILTER_TOKENS 16

static char filter_tokens[MAX_FILTER_TOKENS][32];
static unsigned num_filter_tokens;

/* A thread that blocks our signal would just accumulate pending signals, and
 * Wine blocks many real-time signals on purpose. Check /proc once per second
 * and skip such threads (and threads excluded by VKPROFILE_THREADS).
 */
static struct tid_cache_entry *
get_tid_cache(pid_t tid)
{
   const uint64_t now = now_ns();
   struct tid_cache_entry *entry = NULL, *oldest = &tid_cache[0];

   for (unsigned i = 0; i < TID_CACHE_SIZE; i++) {
      if (tid_cache[i].tid == tid) {
         entry = &tid_cache[i];
         break;
      }
      if (!tid_cache[i].tid && !entry)
         entry = &tid_cache[i];
      if (tid_cache[i].expires_ns < oldest->expires_ns)
         oldest = &tid_cache[i];
   }
   if (!entry)
      entry = oldest;

   if (entry->tid == tid && entry->expires_ns > now)
      return entry;

   char path[64], line[256];
   unsigned long long sigblk = 0;
   char comm[17] = "?";
   snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
   FILE *f = fopen(path, "r");
   if (f) {
      while (fgets(line, sizeof(line), f)) {
         if (sscanf(line, "SigBlk: %llx", &sigblk) == 1)
            continue;
         sscanf(line, "Name: %16s", comm);
      }
      fclose(f);
   }

   entry->tid = tid;
   entry->blocked = sigblk & (1ull << (sample_signal - 1));
   entry->expires_ns = now + 1000000000ull;
   snprintf(entry->comm, sizeof(entry->comm), "%s", comm);
   return entry;
}

static bool
thread_should_sample(pid_t tid)
{
   const struct tid_cache_entry *entry = get_tid_cache(tid);

   if (entry->blocked)
      return false;

   if (!num_filter_tokens)
      return true;

   for (unsigned i = 0; i < num_filter_tokens; i++) {
      if (strstr(entry->comm, filter_tokens[i]))
         return true;
   }
   return false;
}

static void
sample_handler(int sig, siginfo_t *si, void *uc_)
{
   (void)sig;
   (void)si;
   ucontext_t *uc = uc_;

   struct ring *r = tls_ring;
   if (!r) {
      r = claim_ring();
      if (!r)
         return;
      tls_ring = r;
      tls_tid = (uint32_t)syscall(SYS_gettid);
   }

   push_sample(r, tls_tid, 0, interrupted_pc(uc));

   if (capture_stacks) {
      const uintptr_t sp = interrupted_sp(uc);
      uintptr_t fp = interrupted_fp(uc);
      /* The stack grows down, so a frame pointer must be above SP and within
       * a reasonable distance of it. This is only a sanity check; a stack
       * built without frame pointers simply produces no usable chain.
       */
      const uintptr_t stack_limit = sp + 8 * 1024 * 1024;

      for (unsigned depth = 1; depth < MAX_DEPTH; depth++) {
         if (!fp || (fp & (sizeof(uintptr_t) - 1)) || fp < sp || fp >= stack_limit)
            break;

         const uintptr_t prev = ((const uintptr_t *)fp)[0];
         const uintptr_t ret = ((const uintptr_t *)fp)[1];

         if (!ret || prev <= fp)
            break;

         push_sample(r, tls_tid, depth, ret);
         fp = prev;
      }
   }
}

static void
drain_rings_locked(void)
{
   const unsigned count = atomic_load_explicit(&ring_next, memory_order_relaxed);

   for (unsigned i = 0; i < count && i < MAX_RINGS; i++) {
      struct ring *r = &rings[i];
      uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
      const uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);

      while (tail != head) {
         struct sample *s = &r->slots[tail % RING_SLOTS];
         fwrite(s, sizeof(*s), 1, out_file);
         samples_written++;

         bool known = false;
         for (unsigned c = 0; c < num_comms; c++) {
            if (comms[c].tid == s->tid) {
               known = true;
               break;
            }
         }
         if (!known) {
            if (num_comms < MAX_COMMS) {
               char path[64], buf[32] = {0};
               snprintf(path, sizeof(path), "/proc/self/task/%u/comm", s->tid);
               FILE *f = fopen(path, "r");
               if (f) {
                  if (fgets(buf, sizeof(buf), f))
                     buf[strcspn(buf, "\n")] = 0;
                  fclose(f);
               }
               comms[num_comms].tid = s->tid;
               snprintf(comms[num_comms].name, sizeof(comms[num_comms].name), "%s", buf[0] ? buf : "?");
               num_comms++;
            }
         }

         tail++;
      }

      atomic_store_explicit(&r->tail, tail, memory_order_release);
   }
}

#define MAX_MODULES 512

struct module_entry {
   uint64_t lo, hi, base;
   char path[4096];
};

static struct module_entry module_table[MAX_MODULES];
static unsigned num_modules;

/* Accumulate the module list over the whole run: the Vulkan loader unloads the
 * ICD at vkDestroyInstance, so a snapshot taken at exit would miss it.
 *
 * /proc/self/maps is used rather than dl_iterate_phdr() because Wine maps PE
 * images (DXVK, the game) without registering them with the ELF loader, and we
 * still want to attribute samples to them.
 */
static void
snapshot_modules_locked(void)
{
   FILE *f = fopen("/proc/self/maps", "r");
   if (!f)
      return;

   char line[4352];
   while (fgets(line, sizeof(line), f)) {
      unsigned long start, end, offset;
      char perms[5] = {0};
      int path_pos = 0;

      if (sscanf(line, "%lx-%lx %4s %lx %*s %*s %n", &start, &end, perms, &offset, &path_pos) < 4)
         continue;

      /* Only executable mappings can contain sampled PCs. */
      if (perms[2] != 'x' || !path_pos || !line[path_pos])
         continue;

      char *path = line + path_pos;
      path[strcspn(path, "\n")] = 0;

      const uint64_t lo = start, hi = end, base = start - offset;
      unsigned i;

      for (i = 0; i < num_modules; i++) {
         if (!strcmp(module_table[i].path, path)) {
            module_table[i].lo = MIN2(module_table[i].lo, lo);
            module_table[i].hi = MAX2(module_table[i].hi, hi);
            break;
         }
      }

      if (i == num_modules && num_modules < MAX_MODULES) {
         struct module_entry *m = &module_table[num_modules++];
         m->lo = lo;
         m->hi = hi;
         m->base = base;
         snprintf(m->path, sizeof(m->path), "%s", path);
      }
   }

   fclose(f);
}

static void
write_footer_locked(void)
{
   static const uint32_t footer_tag = 0x4d564b50; /* "PKVM" */
   static const uint32_t end_tag = 0;

   fwrite(&footer_tag, sizeof(footer_tag), 1, out_file);

   fwrite(&num_modules, sizeof(num_modules), 1, out_file);
   for (unsigned i = 0; i < num_modules; i++) {
      const uint32_t len = strlen(module_table[i].path);
      fwrite(&module_table[i].lo, sizeof(module_table[i].lo), 1, out_file);
      fwrite(&module_table[i].hi, sizeof(module_table[i].hi), 1, out_file);
      fwrite(&module_table[i].base, sizeof(module_table[i].base), 1, out_file);
      fwrite(&len, sizeof(len), 1, out_file);
      fwrite(module_table[i].path, 1, len, out_file);
   }

   uint32_t num = num_comms;
   fwrite(&num, sizeof(num), 1, out_file);
   for (unsigned i = 0; i < num_comms; i++) {
      const uint32_t len = strlen(comms[i].name);
      fwrite(&comms[i].tid, sizeof(comms[i].tid), 1, out_file);
      fwrite(&len, sizeof(len), 1, out_file);
      fwrite(comms[i].name, 1, len, out_file);
   }

   fwrite(&end_tag, sizeof(end_tag), 1, out_file);
}

__attribute__((destructor)) static void
fini(void)
{
   if (!profiling_enabled || getpid() != initial_pid)
      return;

   atomic_store_explicit(&stopping, true, memory_order_release);

   pthread_mutex_lock(&drain_mtx);

   if (out_file) {
      snapshot_modules_locked();
      drain_rings_locked();
      write_footer_locked();
      fflush(out_file);
      fclose(out_file);
      out_file = NULL;

      fprintf(stderr, "vkprofile: wrote %lu samples to %s\n", samples_written, capture_path);
      if (atomic_load(&samples_dropped))
         fprintf(stderr, "vkprofile: %lu samples dropped (ring full)\n", atomic_load(&samples_dropped));
   }

   pthread_mutex_unlock(&drain_mtx);
}

/* Don't sample launcher processes (python, proton, wineboot, services, ...):
 * they don't contain the driver we care about and signals there are pure risk.
 */
static bool
vulkan_is_mapped(void)
{
   FILE *f = fopen("/proc/self/maps", "r");
   bool found = false;
   char line[4352];

   if (!f)
      return true;

   while (fgets(line, sizeof(line), f)) {
      if (strstr(line, "libvulkan")) {
         found = true;
         break;
      }
   }
   fclose(f);
   return found;
}

static void *
sampler_main(void *arg)
{
   (void)arg;
   const struct timespec ts = {
      .tv_sec = interval_us / 1000000,
      .tv_nsec = (interval_us % 1000000) * 1000,
   };
   const bool wait_vulkan = !getenv("VKPROFILE_WAIT_VULKAN") || atoi(getenv("VKPROFILE_WAIT_VULKAN")) != 0;
   bool vulkan_seen = !wait_vulkan;

   unsigned ticks = 0;

   pthread_mutex_lock(&drain_mtx);
   if (out_file)
      snapshot_modules_locked();
   pthread_mutex_unlock(&drain_mtx);

   while (!atomic_load_explicit(&stopping, memory_order_acquire)) {
      nanosleep(&ts, NULL);

      if (atomic_load_explicit(&stopping, memory_order_acquire))
         break;

      if (!vulkan_seen) {
         if (!vulkan_is_mapped())
            continue;
         vulkan_seen = true;
         fprintf(stderr, "vkprofile: libvulkan mapped, sampling pid %d\n", (int)getpid());
      }

      /* Wine may install its own handler over ours; never deliver the
       * signal to it.
       */
      struct sigaction cur;
      if (sigaction(sample_signal, NULL, &cur) != 0 || !(cur.sa_flags & SA_SIGINFO) ||
          cur.sa_sigaction != sample_handler) {
         fprintf(stderr, "vkprofile: signal %d was taken over, stopping sampling\n", sample_signal);
         atomic_store(&stopping, true);
         break;
      }

      DIR *dir = opendir("/proc/self/task");
      if (dir) {
         const pid_t pid = getpid();
         const pid_t self = (pid_t)syscall(SYS_gettid);
         struct dirent *de;

         while ((de = readdir(dir))) {
            char *end;
            long tid = strtol(de->d_name, &end, 10);
            if (*end || tid <= 0 || tid == self)
               continue;
            if (!thread_should_sample((pid_t)tid))
               continue;
            tgkill(pid, (pid_t)tid, sample_signal);
         }
         closedir(dir);
      }

      pthread_mutex_lock(&drain_mtx);
      if (out_file) {
         /* The loader lock makes this too expensive to do every tick. */
         if (++ticks % 256 == 0)
            snapshot_modules_locked();
         drain_rings_locked();
      }
      pthread_mutex_unlock(&drain_mtx);
   }

   return NULL;
}

static void
atfork_child(void)
{
   /* Only the forking thread survives: stop sampling and never let the
    * destructor touch the parent's capture.
    */
   profiling_enabled = false;
}

__attribute__((constructor)) static void
init(void)
{
   initial_pid = getpid();

   if (getenv("VKPROFILE_DISABLE"))
      return;

   const char *out = getenv("VKPROFILE_OUT");
   if (!out)
      out = "vkprofile.%p.bin";

   /* Expand %p to the pid: Proton runs several processes and LD_PRELOAD is
    * inherited across exec, so they would otherwise truncate each other's
    * capture.
    */
   char out_path[4096];
   const char *pid_pos = strstr(out, "%p");
   if (pid_pos) {
      const int prefix = pid_pos - out;
      snprintf(out_path, sizeof(out_path), "%.*s%d%s", prefix, out, (int)getpid(), pid_pos + 2);
      out = out_path;
   }
   snprintf(capture_path, sizeof(capture_path), "%s", out);

   if (getenv("VKPROFILE_INTERVAL_US"))
      interval_us = strtol(getenv("VKPROFILE_INTERVAL_US"), NULL, 0);
   if (interval_us <= 0)
      interval_us = 1000;

   if (getenv("VKPROFILE_STACKS"))
      capture_stacks = atoi(getenv("VKPROFILE_STACKS")) != 0;

   sample_signal = pick_sample_signal();

   const char *threads = getenv("VKPROFILE_THREADS");
   if (threads) {
      char *copy = strdup(threads);
      char *save = NULL;
      for (char *tok = strtok_r(copy, ",", &save); tok && num_filter_tokens < MAX_FILTER_TOKENS;
           tok = strtok_r(NULL, ",", &save)) {
         snprintf(filter_tokens[num_filter_tokens++], sizeof(filter_tokens[0]), "%s", tok);
      }
      free(copy);
   }

   rings = mmap(NULL, sizeof(struct ring) * MAX_RINGS, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   if (rings == MAP_FAILED) {
      rings = NULL;
      return;
   }

   atomic_init(&ring_next, 0);
   atomic_init(&samples_dropped, 0);
   atomic_init(&stopping, false);

   out_file = fopen(out, "wb");
   if (!out_file)
      return;

   static const char magic[4] = {'V', 'K', 'P', '1'};
   const uint32_t version = 1;
   const uint32_t record_size = sizeof(struct sample);
   const uint32_t interval = (uint32_t)interval_us;
   const uint32_t flags = capture_stacks ? 1 : 0;
   const uint32_t reserved = 0;
   fwrite(magic, sizeof(magic), 1, out_file);
   fwrite(&version, sizeof(version), 1, out_file);
   fwrite(&record_size, sizeof(record_size), 1, out_file);
   fwrite(&interval, sizeof(interval), 1, out_file);
   fwrite(&flags, sizeof(flags), 1, out_file);
   fwrite(&reserved, sizeof(reserved), 1, out_file);

   struct sigaction sa = {
      .sa_sigaction = sample_handler,
      .sa_flags = SA_SIGINFO | SA_RESTART,
   };
   sigemptyset(&sa.sa_mask);
   if (sigaction(sample_signal, &sa, NULL) != 0)
      return;

   pthread_t thread;
   if (pthread_create(&thread, NULL, sampler_main, NULL) != 0)
      return;
   pthread_detach(thread);

   pthread_atfork(NULL, NULL, atfork_child);

   profiling_enabled = true;
   fprintf(stderr, "vkprofile: sampling every %ld us into %s\n", interval_us, capture_path);
}
