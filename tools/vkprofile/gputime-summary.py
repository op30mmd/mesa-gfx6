#!/usr/bin/env python3
# Copyright © 2026
# SPDX-License-Identifier: MIT
"""
Summarize the GPU timestamp trace printed by RADV_GPU_TIME=1.

Reads a Proton/Wine log (or any file containing "radv: gputime:" lines) and
aggregates render pass durations by signature (resolution + color attachment
count), so a multi-megabyte log becomes a small table.

Usage:
  gputime-summary.py launch.log [--top N] [--min-ms X] [--raw]
"""

import argparse
import collections
import re
import statistics
import sys

# Older captures lack the depth and format fields; accept all formats.
RP_RE = re.compile(
    r"radv: gputime:\s+RP (\d+) (\d+)x(\d+) (\d+)c(?: (\d+)d)?(?: ([0-9a-f]+)/([0-9a-f]+))?: (\d+\.\d+) ms"
)

# Common VkFormat values; anything else is printed as a number.
VK_FORMATS = {
    2: "R4G4B4A4", 4: "R5G6B5", 8: "A1R5G5B5", 9: "R8", 16: "R8G8", 37: "R8G8B8A8",
    43: "R8G8B8A8_SRGB", 44: "B8G8R8A8", 50: "B8G8R8A8_SRGB", 64: "A2B10G10R10",
    70: "R16", 76: "R16F", 77: "R16G16", 83: "R16G16F", 91: "R16G16B16A16",
    97: "R16G16B16A16F", 98: "R32U", 100: "R32F", 103: "R32G32F", 109: "R32G32B32A32F",
    124: "D16", 126: "D32F", 129: "D24S8", 130: "D32FS8",
}


def fmt_name(value):
    if value == 0:
        return "-"
    return VK_FORMATS.get(value, hex(value))
IB_RE = re.compile(r"radv: gputime:\s+(\S+) IB (\d+\.\d+) ms")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("--top", type=int, default=20, help="number of pass signatures to print")
    ap.add_argument("--min-ms", type=float, default=0.0, help="ignore passes shorter than this")
    ap.add_argument("--raw", action="store_true", help="print every render pass line in order")
    args = ap.parse_args()

    per_sig = collections.defaultdict(list)
    ib_totals = []
    num_rp = 0
    num_ib = 0

    with open(args.log, "r", errors="replace") as f:
        for line in f:
            if "gputime" not in line:
                continue

            m = RP_RE.search(line)
            if m:
                _idx, w, h, colors, depth, cfmt, dfmt, ms = m.groups()
                w, h, colors, depth = int(w), int(h), int(colors), int(depth or 0)
                cfmt, dfmt, ms = int(cfmt, 16) if cfmt else 0, int(dfmt, 16) if dfmt else 0, float(ms)
                num_rp += 1
                if ms < args.min_ms:
                    continue
                per_sig[(w, h, colors, depth, cfmt, dfmt)].append(ms)
                if args.raw:
                    print(f"RP {w}x{h} {colors}c {depth}d {fmt_name(cfmt)}/{fmt_name(dfmt)}: {ms:.3f} ms")
                continue

            m = IB_RE.search(line)
            if m:
                num_ib += 1
                ib_totals.append(float(m.group(2)))

    print(f"render passes: {num_rp}, command buffers with an IB total: {num_ib}")
    if ib_totals:
        print(f"IB time: total {sum(ib_totals):.1f} ms, mean {statistics.mean(ib_totals):.3f} ms, "
              f"max {max(ib_totals):.3f} ms")
    print()

    rows = []
    for sig, values in per_sig.items():
        rows.append((sum(values), len(values), statistics.mean(values), max(values), sig))
    rows.sort(reverse=True)

    print(f"{'total ms':>10} {'count':>7} {'mean ms':>9} {'max ms':>9}  pass")
    for total, count, mean, mx, (w, h, colors, depth, cfmt, dfmt) in rows[: args.top]:
        print(f"{total:10.1f} {count:7d} {mean:9.3f} {mx:9.3f}  {w}x{h} {colors}c {depth}d "
              f"{fmt_name(cfmt)}/{fmt_name(dfmt)}")


if __name__ == "__main__":
    main()
