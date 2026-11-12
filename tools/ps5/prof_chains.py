#!/usr/bin/env python3
"""Read the stall mode's call chains (MKW_PS5_PROF_STALL_MS, mkwr/runtime/platform/ps5.c, D-100) from a run log and
resolve them against the build's unstripped ELF. Ours.

    tools/ps5/prof_chains.py logs/mkwr-st3.txt --elf $MKW_WORK_DIR/elf-st/llvm-pie.elf [--skip 1] [--top 40]

A chain line is "prof: chain <samples> <thread> <where> < t<off> < t<off> ...": where the thread was (t: title offset,
s: a system library address) and the first return addresses into the title found on its stack (stale words can
appear). --skip N leaves out the first N reports (the boot). The lock lines (MKW_LOCK_PROF=1) are resolved too:
their exe+ offsets are the runtime's plat_exe_base, 0x400000 below the ELF's addresses (PERF_60.md (f)).
"""
import argparse
import collections
import os
import re
import subprocess


def symbolize(offs, elf, tool):
    offs = sorted(set(offs))
    if not offs:
        return {}
    out = subprocess.run([tool, "--obj=" + elf, "--functions=linkage", "--no-inlines"],
                         input="\n".join(hex(o) for o in offs), capture_output=True, text=True).stdout
    blocks = [b for b in out.strip().split("\n\n")]
    res = {}
    for o, b in zip(offs, blocks):
        ls = b.strip().split("\n")
        fn = ls[0] if ls else "?"
        src = os.path.basename(ls[1].split(":")[0]) + ":" + ls[1].split(":")[1] if len(ls) > 1 and ":" in ls[1] else ""
        res[o] = "%s (%s)" % (fn, src) if src else fn
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--elf", required=True)
    ap.add_argument("--skip", type=int, default=1)
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--llvm", default=os.environ.get("PS5_LLVM_BIN", "/opt/homebrew/opt/llvm/bin"))
    a = ap.parse_args()
    tool = os.path.join(a.llvm, "llvm-symbolizer")
    rep = -1
    chains = collections.Counter()
    locks = []
    for l in open(a.log, errors="replace"):
        if "prof: report" in l:
            rep += 1
        if rep < a.skip:
            continue
        m = re.search(r"prof: chain (\d+) (\S+) (\S+)((?: < t[0-9a-f]+)*)", l)
        if m:
            ras = tuple(int(x, 16) for x in re.findall(r"t([0-9a-f]+)", m.group(4)))
            chains[(m.group(2), m.group(3), ras)] += int(m.group(1))
        elif "prof: lock" in l:
            locks.append(l.strip())
    offs = []
    for (t, w, ras) in chains:
        if w.startswith("t"):
            offs.append(int(w[1:], 16))
        offs += list(ras)
    lock_offs = [int(x, 16) - 0x400000 for ln in locks for x in re.findall(r"exe\+0x([0-9a-f]+)", ln)]
    sym = symbolize(offs + [o for o in lock_offs if o > 0], a.elf, tool)
    total = sum(chains.values())
    by_thread = collections.Counter()
    for (t, w, ras), n in chains.items():
        by_thread[t] += n
    print("samples %d; by thread: %s" % (total, ", ".join("%s %d" % kv for kv in by_thread.most_common())))
    for (t, w, ras), n in chains.most_common(a.top):
        where = sym.get(int(w[1:], 16), w) if w.startswith("t") else "lib " + w
        print("\n%6d %5.1f%%  %s  at %s" % (n, 100.0 * n / max(total, 1), t, where))
        for r in ras:
            print("               < %s" % sym.get(r, hex(r)))
    for ln in locks:
        print("\n" + ln)
        for x in re.findall(r"exe\+0x([0-9a-f]+)", ln):
            o = int(x, 16) - 0x400000
            print("   exe+0x%s = %s" % (x, sym.get(o, "?")))


if __name__ == "__main__":
    main()
