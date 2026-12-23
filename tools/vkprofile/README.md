# vkprofile

A small sampling profiler for Vulkan drivers, written from scratch. It answers
"where does libvulkan_radeon.so spend its CPU time in this game?" without
requiring perf events, a debugger, or a GPU counter.

It consists of two pieces:

- `libvkprofile.so` - an `LD_PRELOAD` library. A sampler thread sends a
  real-time signal to every thread at a fixed interval; the signal handler
  records the interrupted PC (and optionally a frame-pointer stack) into a
  per-thread lock-free ring buffer. The sampler drains the rings into a binary
  capture file. The handler is async-signal-safe (TLS, atomics and preallocated
  memory only).
- `vkprofile-symbolize.py` - an offline symbolizer. It reads the capture,
  resolves PCs against the ELF symbol tables of the modules that were loaded in
  the process, and prints a module breakdown, a flat profile, and optionally a
  per-thread breakdown or folded stacks.

## Build

```sh
make -C tools/vkprofile
```

For a 32-bit process (older Proton without WoW64), build with
`make CFLAGS="-O2 -g -m32"` instead.

## Use with GTA IV / Proton

1. Use a RADV build with symbols. A `debugoptimized` build keeps the full
   `.symtab` in `libvulkan_radeon.so`; a release build may be stripped, in
   which case only exported entrypoints can be resolved.
2. Add this to the game's Steam launch options (adjust paths):

   ```sh
   LD_PRELOAD=/path/to/libvkprofile.so \
   VKPROFILE_OUT=/tmp/gta4.bin \
   VKPROFILE_INTERVAL_US=1000 \
   %command% -norestrictions -nomemrestrict
   ```

   The `-norestrictions -nomemrestrict` GTA IV options are optional but make
   the game allocate more, which is what you want when looking at driver
   memory-management time.
3. Play the scenario you care about (night, high shadows, ...), then exit.
4. Symbolize:

   ```sh
   tools/vkprofile/vkprofile-symbolize.py /tmp/gta4.bin --top 40 --threads
   ```

   The report lists every module that was sampled (the game, DXVK,
   libvulkan.so loader, libvulkan_radeon.so, ...). The flat profile attributes
   samples to functions in `libvulkan_radeon.so`. `--threads` shows which
   thread (named by the process' thread names) spends time where.

## Options

| Variable | Default | Meaning |
|---|---|---|
| `VKPROFILE_OUT` | `vkprofile.%p.bin` | capture path; `%p` expands to the pid |
| `VKPROFILE_INTERVAL_US` | `1000` | sampling interval in microseconds |
| `VKPROFILE_STACKS` | `0` | capture frame-pointer stacks (see below) |
| `VKPROFILE_THREADS` | unset | comma-separated substrings; only matching thread names are sampled |
| `VKPROFILE_WAIT_VULKAN` | `1` | only start sampling once libvulkan is mapped in the process |
| `VKPROFILE_SIGNAL` | first unused RT signal | real-time signal used by the sampler |
| `VKPROFILE_DISABLE` | unset | set to disable the profiler |

Symbolizer options: `--top N`, `--module SUBSTR`, `--exclude SUBSTR`,
`--threads`, `--folded`.

## Getting stacks

PC-only sampling already locates hot functions. If you also want call paths,
build RADV with frame pointers and enable `VKPROFILE_STACKS=1`:

```sh
meson configure build -Dc_args=-fno-omit-frame-pointer
ninja -C build
```

Without frame pointers the chain is usually just the leaf frame, which is
harmless. `--folded` then prints `leaf;caller;...` lines that can be fed to a
flame graph tool.

## Caveats

- The sampler only sees threads where the chosen real-time signal is not
  blocked. If a library blocks all real-time signals, those threads are
  invisible. Use `VKPROFILE_THREADS` to restrict sampling to the threads you
  care about, for example to keep Wine infrastructure threads untouched.
- The sampler picks a signal that is unused at startup and stops sampling if
  another library (Wine does this) installs its own handler over it.
- By default sampling only starts once libvulkan is mapped, so launcher and
  service processes in a Proton chain are never touched. Set
  `VKPROFILE_WAIT_VULKAN=0` to profile any process.
- A forked child stops profiling; only the original process writes a capture.
- Sampling the whole process counts time in DXVK and the game as well. Use
  `--module libvulkan_radeon` to focus on the driver; the module breakdown
  shows how the total splits.
- On a WoW64 setup the game process is 64-bit and the Vulkan driver is 64-bit,
  so the 64-bit build of the profiler is the right one even though the game
  itself is 32-bit.
- The capture file is written by the process itself. For a 10 minute session
  at 1 kHz with 10 threads expect roughly 100 MB; raise the interval or use
  `--module` filtering in the report if that is a problem.
