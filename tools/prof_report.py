#!/usr/bin/env python3
"""Summarise a VKSKELETON_PROFILE=1 histogram (<renderer log>.prof).

    tools/prof_report.py /tmp/vkplay.log.<pid>.prof [build/vkskeleton.so]

Renderer offsets are mapped to functions with `nm` (static functions are in
.symtab: the build is not stripped).  hw.so has no function symbols, so its
samples are grouped into 1 KiB address ranges instead.
"""
import bisect
import collections
import subprocess
import sys


def load_symbols(lib):
    out = subprocess.run(["nm", "-n", "--defined-only", lib],
                         capture_output=True, text=True, check=True).stdout
    addrs, names = [], []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in "tTwW":
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    lib = sys.argv[2] if len(sys.argv) > 2 else "build/vkskeleton.so"
    addrs, names = load_symbols(lib)
    funcs = collections.Counter()
    engine = collections.Counter()
    for line in open(sys.argv[1]):
        if line.startswith("#"):
            continue
        module, off, count = line.split()
        off, count = int(off, 16), int(count)
        if module == "self":
            i = bisect.bisect_right(addrs, off) - 1
            funcs[names[i] if i >= 0 else "?"] += count
        else:
            engine[off & ~0x3ff] += count

    for title, counter, fmt in (("renderer (vkskeleton)", funcs, "{}"),
                                ("engine (hw.so, 1 KiB ranges)", engine,
                                 "hw.so+0x{:x}")):
        total = sum(counter.values())
        print(f"{title}: {total} samples")
        for key, n in counter.most_common(25):
            print(f"  {100.0 * n / total if total else 0:5.1f}%  {n:7}  "
                  + fmt.format(key))
        print()


if __name__ == "__main__":
    main()
