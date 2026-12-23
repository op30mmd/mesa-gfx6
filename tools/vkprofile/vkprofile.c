/*
 * vkprofile - low-overhead sampling profiler for Vulkan drivers
 *
 * Copyright © 2026
 * SPDX-License-Identifier: MIT
 *
 * LD_PRELOAD this library into a process that uses a Vulkan driver. Once
 * libvulkan is mapped, a perf event (CPU clock) is opened for every thread of
 * the process and a reader thread drains the ring buffers into a binary file
 * that vkprofile-symbolize.py turns into a report.
 *
 * No signal handler is installed in the target process. That matters under
 * Wine/WoW64, where 32-bit PE code runs in 32-bit compatibility mode and a
 * 64-bit signal handler delivered there would run through the 32-bit ABI.
 *
 * Environment:
 *   VKPROFILE_OUT          output file (default: vkprofile.%p.bin)
 *   VKPROFILE_INTERVAL_US  sampling interval in microseconds (default: 1000)
 *   VKPROFILE_STACKS       capture call chains (default: 0)
 *   VKPROFILE_WAIT_VULKAN  only start once libvulkan is mapped (default: 1)
 *   VKPROFILE_DISABLE      set to 1 to disable
 *
 * perf_event_open permissions apply: with kernel.perf_event_paranoid >= 2,
 * run as root or grant CAP_PERFMON, or lower the sysctl.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))

#define MAX_MODULES 512
#define MAX_COMMS 1024
#define MAX_EVENTS 128
#define MAX_DEPTH 16
#define PERF_DATA_PAGES 16 /* 64 KiB ring per thread */

struct capture_record {
   uint32_t tid;
   uint8_t depth;
   uint8_t pad[3];
   uint64_t pc;
};

struct module_entry {
   uint64_t lo, hi, base;
   char path[4096];
};

struct comm_entry {
   uint32_t tid;
   char name[17];
};

struct thread_event {
   int fd;
   struct perf_event_mmap_page *meta;
   size_t mmap_size;
   uint32_t tid;
};

static struct thread_event thread_events[MAX_EVENTS];
static unsigned num_thread_events;

static struct module_entry module_table[MAX_MODULES];
static unsigned num_modules;

static struct comm_entry comms[MAX_COMMS];
static unsigned num_comms;

static FILE *out_file;
static char capture_path[4096];
static unsigned long samples_written;
static unsigned long samples_lost;

static pthread_mutex_t drain_mtx = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool stopping;
static uint32_t reader_tid;
static bool profiling_enabled;
static atomic_bool sampling_started;
static long interval_us = 1000;
static bool capture_stacks;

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

/* Accumulate the module list over the whole run: the Vulkan loader unloads the
 * ICD at vkDestroyInstance, so a snapshot taken at exit would miss it.
 *
 * /proc/self/maps is used rather than dl_iterate_phdr() because Wine maps PE
 * images (DXVK, the game) without registering them with the ELF loader.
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
add_comm(uint32_t tid)
{
   for (unsigned c = 0; c < num_comms; c++) {
      if (comms[c].tid == tid)
         return;
   }
   if (num_comms >= MAX_COMMS)
      return;

   char path[64], buf[32] = {0};
   snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);
   FILE *f = fopen(path, "r");
   if (f) {
      if (fgets(buf, sizeof(buf), f))
         buf[strcspn(buf, "\n")] = 0;
      fclose(f);
   }
   comms[num_comms].tid = tid;
   snprintf(comms[num_comms].name, sizeof(comms[num_comms].name), "%s", buf[0] ? buf : "?");
   num_comms++;
}

static void
write_record(uint32_t tid, unsigned depth, uint64_t pc)
{
   struct capture_record rec = {.tid = tid, .depth = depth, .pc = pc};
   fwrite(&rec, sizeof(rec), 1, out_file);
}

/* Copy "bytes" from the ring at absolute position "pos" into dst, handling the
 * wrap at the end of the ring.
 */
static void
ring_read(const struct perf_event_mmap_page *meta, const char *data, uint64_t pos, void *dst, uint64_t bytes)
{
   const uint64_t mask = meta->data_size - 1;
   const uint64_t o = pos & mask;

   if (o + bytes <= meta->data_size) {
      memcpy(dst, data + o, bytes);
   } else {
      const uint64_t first = meta->data_size - o;
      memcpy(dst, data + o, first);
      memcpy((char *)dst + first, data, bytes - first);
   }
}

/* Consume all records currently in one perf ring. */
static void
drain_event_locked(struct thread_event *ev)
{
   struct perf_event_mmap_page *meta = ev->meta;
   uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
   uint64_t tail = meta->data_tail;
   const char *data = (const char *)meta + meta->data_offset;

   while (tail < head) {
      struct perf_event_header hdr;

      ring_read(meta, data, tail, &hdr, sizeof(hdr));

      if (hdr.size < sizeof(hdr) || tail + hdr.size > head)
         break;

      if (hdr.type == PERF_RECORD_SAMPLE) {
         /* Fields are emitted in PERF_SAMPLE_* bit order:
          *   PERF_SAMPLE_IP:  ip
          *   PERF_SAMPLE_TID: pid, tid
          *   PERF_SAMPLE_CALLCHAIN (optional): nr, ips[]
          */
         uint64_t pos = tail + sizeof(hdr);
         uint32_t pid_tid[2];
         uint64_t ip;

         ring_read(meta, data, pos, &ip, sizeof(ip));
         pos += sizeof(ip);
         ring_read(meta, data, pos, pid_tid, sizeof(pid_tid));
         pos += sizeof(pid_tid);

         const uint32_t tid = pid_tid[1];
         add_comm(tid);
         write_record(tid, 0, ip);

         if (capture_stacks) {
            uint64_t nr;
            ring_read(meta, data, pos, &nr, sizeof(nr));
            pos += sizeof(nr);
            nr = MIN2(nr, 128);
            for (uint64_t i = 0; i < nr; i++) {
               uint64_t frame;
               ring_read(meta, data, pos, &frame, sizeof(frame));
               pos += sizeof(frame);
               /* The first entry is the sampled IP itself. */
               if (i == 0 && frame == ip)
                  continue;
               if (i < MAX_DEPTH)
                  write_record(tid, (unsigned)i, frame);
            }
         }

         samples_written++;
      } else if (hdr.type == PERF_RECORD_LOST) {
         /* struct perf_event_lost: header, u64 id, u64 lost */
         uint64_t lost = 1;
         ring_read(meta, data, tail + sizeof(hdr) + sizeof(uint64_t), &lost, sizeof(lost));
         samples_lost += lost;
      }

      tail += hdr.size;
   }

   __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
}

static void
drain_all_locked(void)
{
   for (unsigned i = 0; i < num_thread_events; i++)
      drain_event_locked(&thread_events[i]);
}

static int
perf_event_open(struct perf_event_attr *attr, pid_t pid, int cpu, int group_fd, unsigned long flags)
{
   return (int)syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}

static void close_thread_event(struct thread_event *ev);

static bool
open_thread_event(uint32_t tid)
{
   if (num_thread_events >= MAX_EVENTS)
      return false;

   struct perf_event_attr attr = {
      .type = PERF_TYPE_SOFTWARE,
      .size = sizeof(attr),
      .config = PERF_COUNT_SW_CPU_CLOCK,
      .sample_period = (uint64_t)interval_us * 1000,
      .sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_IP | (capture_stacks ? PERF_SAMPLE_CALLCHAIN : 0),
      .disabled = 1,
      .inherit = 0,
      .exclude_kernel = 1,
      .exclude_hv = 1,
      .wakeup_events = 1,
      .sample_id_all = 0,
      .sample_max_stack = capture_stacks ? MAX_DEPTH : 0,
   };

   int fd = perf_event_open(&attr, (pid_t)tid, -1, -1, 0);
   if (fd < 0) {
      if (errno == EPERM || errno == EACCES) {
         static bool complained;
         if (!complained) {
            fprintf(stderr, "vkprofile: perf_event_open failed: %s (check kernel.perf_event_paranoid)\n",
                    strerror(errno));
            complained = true;
         }
      }
      return false;
   }

   const size_t mmap_size = (1 + PERF_DATA_PAGES) * (size_t)sysconf(_SC_PAGESIZE);
   void *map = mmap(NULL, mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (map == MAP_FAILED) {
      static bool complained;
      if (!complained) {
         fprintf(stderr, "vkprofile: perf mmap failed: %s\n", strerror(errno));
         complained = true;
      }
      close(fd);
      return false;
   }

   struct thread_event *ev = &thread_events[num_thread_events++];
   ev->fd = fd;
   ev->meta = map;
   ev->mmap_size = mmap_size;
   ev->tid = tid;

   ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
   return true;
}

static void
close_thread_event(struct thread_event *ev)
{
   if (ev->fd < 0)
      return;

   ioctl(ev->fd, PERF_EVENT_IOC_DISABLE, 0);
   drain_event_locked(ev);
   munmap(ev->meta, ev->mmap_size);
   close(ev->fd);
   ev->fd = -1;
   ev->meta = NULL;
}

/* Open an event for every thread that doesn't have one and close events for
 * threads that are gone. Called from the reader thread only.
 */
static void
scan_threads(void)
{
   uint32_t tids[MAX_EVENTS * 2];
   unsigned num_tids = 0;
   DIR *dir = opendir("/proc/self/task");

   if (!dir)
      return;

   struct dirent *de;
   while ((de = readdir(dir)) && num_tids < sizeof(tids) / sizeof(tids[0])) {
      char *end;
      const long tid = strtol(de->d_name, &end, 10);
      if (*end || tid <= 0)
         continue;
      tids[num_tids++] = (uint32_t)tid;
   }
   closedir(dir);

   for (unsigned t = 0; t < num_tids; t++) {
      /* Don't profile the profiler. */
      if (tids[t] == reader_tid)
         continue;

      bool found = false;
      for (unsigned i = 0; i < num_thread_events; i++) {
         if (thread_events[i].fd >= 0 && thread_events[i].tid == tids[t]) {
            found = true;
            break;
         }
      }
      if (!found)
         open_thread_event(tids[t]);
   }

   /* Close events for exited threads and compact the array. */
   unsigned dst = 0;
   for (unsigned i = 0; i < num_thread_events; i++) {
      bool alive = false;
      for (unsigned t = 0; t < num_tids; t++) {
         if (tids[t] == thread_events[i].tid) {
            alive = true;
            break;
         }
      }
      if (!alive)
         close_thread_event(&thread_events[i]);
      if (thread_events[i].fd >= 0)
         thread_events[dst++] = thread_events[i];
   }
   num_thread_events = dst;
}

static void
perf_teardown(void)
{
   for (unsigned i = 0; i < num_thread_events; i++)
      close_thread_event(&thread_events[i]);
   num_thread_events = 0;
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

static void
atfork_child(void)
{
   /* Only the forking thread survives: never let the destructor touch the
    * parent's capture.
    */
   profiling_enabled = false;
}

__attribute__((destructor)) static void
fini(void)
{
   if (!profiling_enabled)
      return;

   atomic_store_explicit(&stopping, true, memory_order_release);

   pthread_mutex_lock(&drain_mtx);

   if (out_file) {
      snapshot_modules_locked();
      drain_all_locked();
      perf_teardown();
      write_footer_locked();
      fflush(out_file);
      fclose(out_file);
      out_file = NULL;

      if (!atomic_load(&sampling_started)) {
         /* This process never mapped libvulkan (launcher, service, ...): don't
          * leave an empty capture behind or spam the log. */
         unlink(capture_path);
      } else {
         fprintf(stderr, "vkprofile: wrote %lu samples to %s\n", samples_written, capture_path);
         if (samples_lost)
            fprintf(stderr, "vkprofile: %lu samples lost (ring full)\n", samples_lost);
      }
   }

   pthread_mutex_unlock(&drain_mtx);
}

static void *
reader_main(void *arg)
{
   (void)arg;
   reader_tid = (uint32_t)syscall(SYS_gettid);
   const bool wait_vulkan = !getenv("VKPROFILE_WAIT_VULKAN") || atoi(getenv("VKPROFILE_WAIT_VULKAN")) != 0;
   bool started = false;
   unsigned ticks = 0;
   const struct timespec ts = {.tv_sec = 0, .tv_nsec = 10 * 1000 * 1000};

   while (!atomic_load_explicit(&stopping, memory_order_acquire)) {
      nanosleep(&ts, NULL);

      if (atomic_load_explicit(&stopping, memory_order_acquire))
         break;

      if (!started) {
         if (wait_vulkan && !vulkan_is_mapped())
            continue;
         fprintf(stderr, "vkprofile: libvulkan mapped, sampling pid %d\n", (int)getpid());
         started = true;
         atomic_store(&sampling_started, true);
      }

      pthread_mutex_lock(&drain_mtx);
      if (out_file) {
         scan_threads();
         if (++ticks % 64 == 0)
            snapshot_modules_locked();
         drain_all_locked();
      }
      pthread_mutex_unlock(&drain_mtx);
   }

   return NULL;
}

__attribute__((constructor)) static void
init(void)
{
   if (getenv("VKPROFILE_DISABLE"))
      return;

   const char *out = getenv("VKPROFILE_OUT");
   if (!out)
      out = "vkprofile.%p.bin";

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

   atomic_init(&stopping, false);

   for (unsigned i = 0; i < MAX_EVENTS; i++)
      thread_events[i].fd = -1;

   out_file = fopen(out, "wb");
   if (!out_file)
      return;

   static const char magic[4] = {'V', 'K', 'P', '1'};
   const uint32_t version = 1;
   const uint32_t record_size = sizeof(struct capture_record);
   const uint32_t interval = (uint32_t)interval_us;
   const uint32_t flags = capture_stacks ? 1 : 0;
   const uint32_t reserved = 0;
   fwrite(magic, sizeof(magic), 1, out_file);
   fwrite(&version, sizeof(version), 1, out_file);
   fwrite(&record_size, sizeof(record_size), 1, out_file);
   fwrite(&interval, sizeof(interval), 1, out_file);
   fwrite(&flags, sizeof(flags), 1, out_file);
   fwrite(&reserved, sizeof(reserved), 1, out_file);

   pthread_t thread;
   if (pthread_create(&thread, NULL, reader_main, NULL) != 0)
      return;
   pthread_detach(thread);

   pthread_atfork(NULL, NULL, atfork_child);

   profiling_enabled = true;
   fprintf(stderr, "vkprofile: sampling every %ld us into %s\n", interval_us, capture_path);
}
