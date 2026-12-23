#!/usr/bin/env python3
# Copyright © 2026
# SPDX-License-Identifier: MIT
"""
Symbolize a vkprofile capture.

Reads the binary file written by libvkprofile.so, resolves sampled PCs against
the ELF symbol tables of the modules that were loaded in the profiled process,
and prints a flat profile (self time per function), a module breakdown and an
optional per-thread breakdown.

Usage:
  vkprofile-symbolize.py capture.bin [--top N] [--module SUBSTR] [--threads]
                                     [--folded] [--exclude SUBSTR]
"""

import argparse
import bisect
import collections
import os
import struct
import sys

MAGIC = b"VKP1"
FOOTER_TAG = 0x4D564B50  # "PKVM"


class FormatError(Exception):
    pass


def read_capture(path):
    data = open(path, "rb").read()
    if len(data) < 24 or data[:4] != MAGIC:
        raise FormatError("not a vkprofile capture")

    version, record_size, interval_us, flags, _reserved = struct.unpack_from("<IIIII", data, 4)
    if version != 1 or record_size != 16:
        raise FormatError("unsupported capture version")

    pos = 24
    samples = []
    modules = {}
    comms = {}

    while pos + record_size <= len(data):
        tag = struct.unpack_from("<I", data, pos)[0]
        if tag == FOOTER_TAG:
            pos += 4
            (num_modules,) = struct.unpack_from("<I", data, pos)
            pos += 4
            for _ in range(num_modules):
                lo, hi, base, plen = struct.unpack_from("<QQQI", data, pos)
                pos += 28
                name = data[pos : pos + plen].decode("utf-8", "replace")
                pos += plen
                modules[name] = (lo, hi, base)
            (num_comms,) = struct.unpack_from("<I", data, pos)
            pos += 4
            for _ in range(num_comms):
                tid, nlen = struct.unpack_from("<II", data, pos)
                pos += 8
                comms[tid] = data[pos : pos + nlen].decode("utf-8", "replace")
                pos += nlen
            if struct.unpack_from("<I", data, pos)[0] != 0:
                raise FormatError("bad footer terminator")
            break

        tid, depth = struct.unpack_from("<IB", data, pos)
        (pc,) = struct.unpack_from("<Q", data, pos + 8)
        samples.append((tid, depth, pc))
        pos += record_size

    return {
        "interval_us": interval_us,
        "flags": flags,
        "samples": samples,
        "modules": modules,
        "comms": comms,
    }


def cstr(data, off):
    end = data.find(b"\0", off)
    if end < 0:
        end = len(data)
    return data[off:end].decode("utf-8", "replace")


class ELFSymbols:
    """Minimal ELF symbol table reader (ELF32 and ELF64, little-endian)."""

    def __init__(self, path):
        self.path = path
        self.data = open(path, "rb").read()
        d = self.data
        if d[:4] != b"\x7fELF":
            raise ValueError("not an ELF file")
        self.is64 = d[4] == 2
        if d[5] != 1:
            raise ValueError("only little-endian ELF is supported")

        if self.is64:
            e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
            e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", d, 0x3A)
        else:
            e_shoff = struct.unpack_from("<I", d, 0x20)[0]
            e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", d, 0x2E)

        sections = []
        for i in range(e_shnum):
            off = e_shoff + i * e_shentsize
            if self.is64:
                name, typ, _flags, _addr, offset, size, link, _info, _align, _entsize = struct.unpack_from(
                    "<IIQQQQIIQQ", d, off
                )
            else:
                name, typ, _flags, _addr, offset, size, link, _info, _align, _entsize = struct.unpack_from(
                    "<IIIIIIIIII", d, off
                )
            sections.append({"name": name, "type": typ, "offset": offset, "size": size, "link": link})

        syms = []
        for sec in sections:
            # SHT_SYMTAB = 2, SHT_DYNSYM = 11
            if sec["type"] not in (2, 11):
                continue
            strtab = sections[sec["link"]]
            if self.is64:
                count = sec["size"] // 24
                fmt, fsize = "<IBBHQQ", 24
            else:
                count = sec["size"] // 16
                fmt, fsize = "<IIIBBH", 16
            for j in range(count):
                fields = struct.unpack_from(fmt, d, sec["offset"] + j * fsize)
                if self.is64:
                    st_name, st_info, _other, _shndx, st_value, st_size = fields
                else:
                    st_name, st_value, st_size, st_info, _other, _shndx = fields
                if (st_info & 0xF) not in (2, 10) or not st_value:  # STT_FUNC, STT_GNU_IFUNC
                    continue
                name = cstr(d, strtab["offset"] + st_name)
                if name:
                    syms.append((st_value, st_size, name))

        # Prefer a unique entry per address; .symtab and .dynsym overlap.
        by_addr = {}
        for addr, size, name in syms:
            if addr not in by_addr or size > by_addr[addr][1]:
                by_addr[addr] = (addr, size, name)
        self.syms = sorted(by_addr.values())
        self.addrs = [s[0] for s in self.syms]

    def lookup(self, addr):
        i = bisect.bisect_right(self.addrs, addr) - 1
        if i < 0:
            return None
        start, size, name = self.syms[i]
        if size and addr >= start + size:
            return None
        return name


def find_module(modules, pc):
    for name, (lo, hi, _base) in modules.items():
        if lo <= pc < hi:
            return name
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("--top", type=int, default=30, help="number of functions to print")
    ap.add_argument("--module", default=None, help="only report functions from modules matching this substring")
    ap.add_argument("--exclude", action="append", default=[], help="ignore modules matching this substring")
    ap.add_argument("--threads", action="store_true", help="print a per-thread breakdown")
    ap.add_argument("--folded", action="store_true", help="print folded stacks (requires VKPROFILE_STACKS=1)")
    ap.add_argument(
        "--symbols",
        action="append",
        default=[],
        metavar="[SUBSTR=]FILE",
        help="use FILE to resolve symbols for modules whose path contains SUBSTR "
        "(defaults to the module's own path); useful when the installed driver is stripped",
    )
    args = ap.parse_args()

    cap = read_capture(args.capture)
    modules = cap["modules"]
    samples = cap["samples"]
    comms = cap["comms"]

    # Optional replacement symbol files, matched by substring against the module path.
    symbol_overrides = []
    for spec in args.symbols:
        if "=" in spec:
            sub, path = spec.split("=", 1)
        else:
            path = spec
            sub = os.path.basename(path)
        symbol_overrides.append((sub, path))

    elf_cache = {}

    def get_elf(name):
        if name in elf_cache:
            return elf_cache[name]
        real = name.replace(" (deleted)", "")
        for sub, path in symbol_overrides:
            if sub in name:
                real = path
                break
        try:
            elf = ELFSymbols(real) if os.path.exists(real) else None
        except (ValueError, OSError) as exc:
            print(f"warning: cannot read symbols from {real}: {exc}", file=sys.stderr)
            elf = None
        elf_cache[name] = elf
        return elf

    def module_matches(name):
        if any(x in name for x in args.exclude):
            return False
        if args.module and args.module not in name:
            return False
        return True

    per_func = collections.Counter()
    per_func_module = {}
    per_module = collections.Counter()
    per_thread = collections.Counter()
    per_thread_func = collections.defaultdict(collections.Counter)
    unresolved = collections.Counter()
    folded = collections.Counter()
    stacks = {}

    for tid, depth, pc in samples:
        per_thread[tid] += 1

        name = find_module(modules, pc)
        if name is None:
            per_module["<unknown>"] += 1
            continue
        per_module[name] += 1
        if not module_matches(name):
            continue

        elf = get_elf(name)
        func = elf.lookup(pc - modules[name][2]) if elf else None
        if func is None:
            unresolved[name] += 1
            func = "??"
        key = (name, func)
        per_func[key] += 1
        per_func_module[key] = name
        per_thread_func[tid][func] += 1

    if args.folded:
        # Rebuild stacks properly: group records by tid, keeping order.
        stacks = {}
        for tid, depth, pc in samples:
            name = find_module(modules, pc)
            if name is None:
                continue
            elf = get_elf(name)
            func = (elf.lookup(pc - modules[name][2]) if elf else None) or "??"
            st = stacks.setdefault(tid, [])
            if depth == 0:
                if len(st) > 1:
                    folded[";".join(reversed(st))] += 1
                st.clear()
                st.append(func)
            elif depth == len(st):
                st.append(func)
            else:
                st.clear()
        for st in stacks.values():
            if len(st) > 1:
                folded[";".join(reversed(st))] += 1

    total = sum(per_module.values())
    print(f"capture: {args.capture}")
    print(f"sampling interval: {cap['interval_us']} us, samples: {len(samples)}")
    print()

    print("modules:")
    for name, count in per_module.most_common():
        print(f"  {100.0 * count / max(total, 1):6.2f}%  {count:8d}  {name}")
    print()

    print(f"top functions ({args.top}):")
    for (name, func), count in per_func.most_common(args.top):
        print(f"  {100.0 * count / max(total, 1):6.2f}%  {count:8d}  {func}  [{os.path.basename(name)}]")
    if unresolved:
        print()
        print("unresolved PCs (stripped module or missing symbol):")
        for name, count in unresolved.most_common(10):
            print(f"  {count:8d}  {name}")
    print()

    if args.threads:
        print("threads:")
        for tid, count in per_thread.most_common():
            comm = comms.get(tid, "?")
            print(f"  {100.0 * count / max(total, 1):6.2f}%  {count:8d}  tid {tid} ({comm})")
            for func, fcount in per_thread_func[tid].most_common(5):
                print(f"              {fcount:8d}  {func}")
        print()

    if args.folded:
        for stack, count in folded.most_common():
            print(f"{stack} {count}")


if __name__ == "__main__":
    try:
        main()
    except (FormatError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        sys.exit(1)
