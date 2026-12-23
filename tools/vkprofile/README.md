# vkprofile

A small sampling profiler for Vulkan drivers, written from scratch. It answers
"where does libvulkan_radeon.so spend its CPU time in this game?" without
requiring a debugger or a GPU counter.

It consists of two pieces:

- `libvkprofile.so` - an `LD_PRELOAD` library. Once `libvulkan` is mapped in
  the process it opens a software perf event (CPU clock, inherited by every
  thread) and a reader thread drains the perf ring buffer into a binary
  capture file. **No signal handler is installed in the process**, which makes
  it safe under Wine/WoW64: 32-bit PE code runs in 32-bit compatibility mode
  and an in-process 64-bit signal handler delivered there would run through
  the 32-bit ABI and crash the game.
- `vkprofile-symbolize.py` - an offline symbolizer. It reads the capture,
  resolves sampled PCs against the ELF symbol tables of the modules that were
  loaded in the process, and prints a module breakdown, a flat profile, and
  optionally a per-thread breakdown or folded stacks.

## Requirements

`perf_event_open` needs permission. Check `cat /proc/sys/kernel/perf_event_paranoid`:

- `<= 2`: works as your user (user-space sampling only, which is all we need).
- `>= 3`: run the game as root, grant `CAP_PERFMON`, or temporarily lower it:
  `sudo sysctl kernel.perf_event_paranoid=2`.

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
2. Add this to the game's environment variables (Heroic) or launch options
   (Steam), adjusting paths:

   ```sh
   LD_PRELOAD=/path/to/libvkprofile.so
   VKPROFILE_OUT=/tmp/gta4.%p.bin
   VKPROFILE_INTERVAL_US=1000
   ```

3. Play the scenario you care about (night, high shadows, ...), then exit.
4. Symbolize:

   ```sh
   tools/vkprofile/vkprofile-symbolize.py /tmp/gta4.<pid>.bin --top 40 --threads
   ```

   The report lists every module that was sampled (the game, DXVK,
   libvulkan.so loader, libvulkan_radeon.so, ...). The flat profile attributes
   samples to functions. `--threads` shows which thread (named by the process'
   thread names) spends time where.

If the installed driver is stripped, resolve against a matching build tree:

```sh
tools/vkprofile/vkprofile-symbolize.py capture.bin \
    --symbols libvulkan_radeon.so=/path/to/build/src/amd/vulkan/libvulkan_radeon.so
```

## Options

| Variable | Default | Meaning |
|---|---|---|
| `VKPROFILE_OUT` | `vkprofile.%p.bin` | capture path; `%p` expands to the pid |
| `VKPROFILE_INTERVAL_US` | `1000` | sampling interval in microseconds |
| `VKPROFILE_STACKS` | `0` | capture call chains (kernel-unwound, frame pointers needed for deep user stacks) |
| `VKPROFILE_WAIT_VULKAN` | `1` | only start sampling once libvulkan is mapped in the process |
| `VKPROFILE_DISABLE` | unset | set to disable the profiler |

Symbolizer options: `--top N`, `--module SUBSTR`, `--exclude SUBSTR`,
`--threads`, `--folded`, `--symbols [SUBSTR=]FILE`.

## GPU-side timing

CPU sampling can't see GPU-bound time. RADV has an env-gated timestamp trace
for that: with `RADV_GPU_TIME=1` the driver writes GPU timestamps around every
render pass and every command buffer IB into a small GTT buffer, and prints
the durations to stderr when the command buffer is reset or destroyed:

```
radv: gputime: 0x... IB 12.345 ms
radv: gputime:   RP 0 2048x2048 0c 1d 81/81: 6.345 ms
radv: gputime:   RP 1 1600x900 1c 1d 2c/81: 8.012 ms
```

The fields after the resolution are the number of color and depth/stencil
attachments and the first color/depth VkFormat values (hex), so depth-only
shadow passes can be told apart from the main pass. The summary script decodes
the common format values.

The log gets large quickly, so summarize it:

```sh
tools/vkprofile/gputime-summary.py launch.log
```

It aggregates pass durations by signature (resolution, color/depth attachment
counts) and prints total/mean/max time per signature - a few lines instead of
27 MB.

This needs a RADV build containing the change. It works without SQTT or
performance counters, which GFX6 doesn't have.

## Caveats

- In a Proton launch the preload is inherited by launcher and service
  processes. By default sampling only starts once libvulkan is mapped, so
  those processes are never touched. `VKPROFILE_WAIT_VULKAN=0` disables that.
- On a WoW64 setup the game process is 64-bit and the Vulkan driver is 64-bit,
  so the 64-bit build of the profiler is the right one even though the game
  itself is 32-bit.
- A forked child stops profiling; only the original process writes a capture.
- The capture is written by the process itself. A 1 kHz session with many
  threads produces a few MB per minute; raise the interval if that matters.
