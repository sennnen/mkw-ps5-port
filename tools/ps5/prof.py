#!/usr/bin/env python3
"""Read the PS5 sampling profiler's report (MKW_PS5_PROF, mkwr/runtime/platform/ps5.c) from a run log and resolve it
against the title's unstripped ELF. Ours (D-055).

    tools/ps5/prof.py                       # the last report in the newest logs/mkwr-runN.txt
    tools/ps5/prof.py logs/klog.txt --all   # every report in the file, summed
    tools/ps5/prof.py --block -2 --top 80   # the report before the last, 80 rows a table

Offsets are relative to the title's base, the ELF being linked at 0, so they go to llvm-symbolizer as they are (one
call for all of them). Tables: the threads; title code by area, by function, by generated-code chunk file (main_0123.c) and by
16-byte bucket; system-library time by the title function that called in. Weights are microseconds of thread CPU (or
samples, with MKW_PS5_PROF_WALL=1). Only the buckets the console logged are resolved: the coverage line says how much
of the total that is.
"""
import argparse
import collections
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def load_env():
    env = {}
    path = os.path.join(ROOT, "config", "local.env")
    if os.path.exists(path):
        for line in open(path):
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                env[k] = v.strip('"')
    return env


def newest_log():
    runs = glob.glob(os.path.join(ROOT, "logs", "mkwr-run*.txt"))
    num = lambda p: int(re.search(r"run(\d+)\.txt$", p).group(1)) if re.search(r"run(\d+)\.txt$", p) else -1
    runs.sort(key=num)
    if runs:
        return runs[-1]
    return os.path.join(ROOT, "logs", "klog.txt")


RE_HEAD = re.compile(r"prof: report (\d+)s unit (\w+) total (\d+) .*? buckets (\d+) lost (\d+)")
RE_THREAD = re.compile(r"prof: thread (\S+) x(\d+) (.*)$")
RE_TOP = re.compile(r"prof: (\d+) [\d.]+% (\S+) (title\+0x[0-9a-f]+|(?:sys|asleep)@0x[0-9a-f]+(?: from title\+0x[0-9a-f]+)?|other@0x[0-9a-f]+)\s*$")
RE_MORE = re.compile(r"(\d+)([tcbso])([0-9a-f]*)")


def parse(path):
    """Report blocks: dicts with head, threads, rows (n, thread, kind, off, aux)."""
    blocks, cur = [], None
    for raw in open(path, errors="replace"):
        i = raw.find("prof")
        if i < 0:
            continue
        line = raw[i:].rstrip()
        m = RE_HEAD.match(line)
        if m:
            cur = {"period": int(m.group(1)), "unit": m.group(2), "total": int(m.group(3)),
                   "lost": int(m.group(5)), "head": line, "threads": [], "rows": [], "done": False}
            blocks.append(cur)
            continue
        if cur is None or cur["done"]:
            continue
        if line.startswith("prof: end"):
            cur["done"] = True
            continue
        m = RE_THREAD.match(line)
        if m:
            cur["threads"].append(line[len("prof: thread "):])
            continue
        m = RE_TOP.match(line)
        if m:
            n, thr, what = int(m.group(1)), m.group(2), m.group(3)
            if what.startswith("title+"):
                cur["rows"].append((n, thr, "title", int(what[6:], 16), None))
            elif what.startswith(("sys@", "asleep@")):   # asleep: CPU time of a thread found blocked there
                kind, _, rest = what.partition("@")
                aux, _, frm = rest.partition(" from title+")
                cur["rows"].append((n, thr, kind, int(frm, 16) if frm else None, int(aux, 16)))
            else:
                cur["rows"].append((n, thr, "other", None, int(what[6:], 16)))
            continue
        if line.startswith("prof+"):
            for m in RE_MORE.finditer(line[5:]):
                n, k, hx = int(m.group(1)), m.group(2), m.group(3)
                kind = {"t": "title", "c": "sys", "b": "asleep", "s": "sys", "o": "other"}[k]
                if k in "tcb" and not hx:
                    continue   # cut short
                off = int(hx, 16) if k in "tcb" else None
                cur["rows"].append((n, None, kind, off, None))
    return blocks


def symbolize(offsets, elf, llvm_bin):
    """{offset: (function, file)} from one llvm-symbolizer call."""
    tool = os.path.join(llvm_bin, "llvm-symbolizer") if llvm_bin else None
    if not tool or not os.path.exists(tool):
        tool = shutil.which("llvm-symbolizer")
    if not tool:
        sys.exit("prof.py: no llvm-symbolizer (set PS5_LLVM_BIN in config/local.env)")
    offs = sorted(offsets)
    out = subprocess.run([tool, "--obj=" + elf, "--functions=linkage", "--no-inlines"],
                         input="".join("0x%x\n" % o for o in offs), capture_output=True, text=True).stdout
    groups = [g.split("\n") for g in out.strip("\n").split("\n\n")]
    res = {}
    for o, g in zip(offs, groups):
        fn = g[0] if g and g[0] else "??"
        src = g[1].rsplit(":", 2)[0] if len(g) > 1 else "??"
        res[o] = (fn, os.path.basename(src) if src not in ("??", "") else "??", area(src))
    return res


def area(src):
    """A coarse part of the title from a source path: the game's generated code, the runtime's parts, Mesa."""
    p = src.replace("\\", "/")
    m = re.match(r"(?:.*/)?(main|rtld|sdk|subsdk\d*|nnrt|nnSdk)_\d+\.c$", p)
    if m or "/generated/" in p:
        if m and "/generated/" not in p:
            return "game code (%s_NNNN.c)" % m.group(1)
        return "game code (generated/%s)" % p.split("/generated/", 1)[1].split("/")[0]
    if "/runtime/" in p:
        parts = p.split("/runtime/", 1)[1].split("/")[:-1]
        return "runtime/" + "/".join(parts[:2]) if parts else "runtime"
    for k in ("radv", "aco", "nir", "amd/", "compiler", "util", "vulkan", "mesa"):
        if k in p.lower():
            return "mesa (%s)" % k.rstrip("/")
    return os.path.dirname(p) or "??"


def table(title, items, total, top, cols):
    print("\n== %s" % title)
    print("%12s %6s  %s" % ("weight", "%", "  ".join(cols)))
    for key, w in items[:top]:
        key = key if isinstance(key, tuple) else (key,)
        print("%12d %5.1f%%  %s" % (w, w * 100.0 / total if total else 0, "  ".join(str(k) for k in key)))


def main():
    env = load_env()
    work = env.get("MKW_WORK_DIR", os.environ.get("MKW_WORK_DIR", ""))
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log", nargs="?", help="run log (default: the newest logs/mkwr-runN.txt, else logs/klog.txt)")
    ap.add_argument("--elf", default=os.path.join(work, "mkwr", "ps5-title", "llvm-pie.elf"))
    ap.add_argument("--block", type=int, default=-1, help="which report, Python-style index (default: the last)")
    ap.add_argument("--all", action="store_true", help="sum every report in the log")
    ap.add_argument("--top", type=int, default=40, help="rows a table")
    ap.add_argument("--thread", help="only the top rows of this thread name (packed rows carry no thread)")
    a = ap.parse_args()
    path = a.log or newest_log()
    blocks = parse(path)
    if not blocks:
        sys.exit("prof.py: no 'prof: report' in %s" % path)
    if a.all:
        sel = blocks
    else:
        done = [b for b in blocks if b["done"]] or blocks   # a report cut short only when no other is whole
        if not -len(done) <= a.block < len(done):
            sys.exit("prof.py: %d whole report(s) in %s" % (len(done), path))
        sel = [done[a.block]]
    total = sum(b["total"] for b in sel)
    unit = sel[0]["unit"]
    rows = [r for b in sel for r in b["rows"]]
    if a.thread:
        rows = [r for r in rows if r[1] == a.thread]
    print("%s: %d report(s) of %d, %ds each, unit %s, total %d, lost %d" %
          (path, len(sel), len(blocks), sel[0]["period"], unit, total, sum(b["lost"] for b in sel)))
    for b in sel[-1:]:
        print(b["head"][len("prof: "):])
        print("\n== threads (%s)" % ("last report" if len(sel) > 1 else "this report"))
        for t in b["threads"]:
            print("  " + t)
    logged = sum(r[0] for r in rows)
    print("\nlogged buckets cover %d of %d (%.1f%%)" % (logged, total, logged * 100.0 / total if total else 0))

    offs = {r[3] for r in rows if r[3] is not None}
    sym = symbolize(offs, a.elf, env.get("PS5_LLVM_BIN", "/opt/homebrew/opt/llvm/bin")) if offs else {}

    by_fn, by_file, by_area, by_bucket, by_caller, by_thread_fn, by_asleep = (collections.Counter() for _ in range(7))
    sys_nocaller = other = 0
    for n, thr, kind, off, aux in rows:
        if kind == "title":
            fn, src, ar = sym.get(off, ("??", "??", "??"))
            by_fn[(fn, src)] += n
            by_file[src] += n
            by_area[ar] += n
            by_bucket[("title+0x%x" % off, fn)] += n
            if thr:
                by_thread_fn[(thr, fn)] += n
        elif kind == "sys" and off is not None:
            fn, src, ar = sym.get(off, ("??", "??", "??"))
            by_caller[(fn, src)] += n
        elif kind == "asleep" and off is not None:
            fn, src, ar = sym.get(off, ("??", "??", "??"))
            by_asleep[(fn, src)] += n
        elif kind == "sys":
            sys_nocaller += n
        else:
            other += n
    table("title code by area", by_area.most_common(), total, a.top, ["area"])
    table("title code by function", by_fn.most_common(), total, a.top, ["function", "file"])
    table("title code by source file (generated chunks: main_NNNN.c)", by_file.most_common(), total, a.top, ["file"])
    table("system libraries by the title function that called in", by_caller.most_common(), total, a.top,
          ["caller", "file"])
    table("CPU time of threads found asleep in a system call, by where they sleep (spent before they blocked)",
          by_asleep.most_common(), total, a.top, ["caller", "file"])
    print("  system libraries with no title caller found: %d (%.1f%%); other: %d (%.1f%%)" %
          (sys_nocaller, sys_nocaller * 100.0 / total if total else 0, other, other * 100.0 / total if total else 0))
    table("title code by thread and function (top lines only)", by_thread_fn.most_common(), total, a.top,
          ["thread", "function"])
    table("hottest 16-byte buckets", by_bucket.most_common(), total, min(a.top, 20), ["bucket", "function"])


if __name__ == "__main__":
    main()
