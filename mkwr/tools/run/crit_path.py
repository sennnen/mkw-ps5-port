"""Critical path of each frame from a MKW_CRIT recording (runtime/core/kernel/kernel_diag.c, with MKW_TRACE=sched).

Why: whether waiting for a virtual core or any other wait lies on the frame's
chain: the per-thread shares of MKW_TRACE=sched do not say which waits delay the present.
From totk-pc-recomp tools/crit_path.py @ eccf4dd (MIT, Copyright (c) 2026 Valiantsin Dzerakh); only this header and two
lint fixes (Path, pairwise) changed.

Walks back from every present on the presenting thread to the previous one. While the thread runs, waits for a
virtual core, sits in a host call or sleeps, the time goes to that thread and state. When it waits on a guest object,
the wake that ended the wait names the waker: the time from that signal to the end of the wait is wake latency, and
the walk goes on on the waker at the moment it signalled. A wait no guest thread ended (a timeout, a host signal)
counts whole. The sums per frame add up to the frame interval.

Usage: uv run tools/run/crit_path.py <crit.bin> [--top N] [--sites ELF [--base HEX]]   (MKW_CRIT=w8-20 MKW_CRIT_OUT=...)

--sites (ours, D-083): the host-call time on the path by call site (the state's object is the return address of the
core hand-off, kernel_cores.c), named with llvm-symbolizer against the build's ELF; --base: what to subtract first
(0x400000 on the PS5, where plat_exe_base reads 0).
"""

import argparse
import os
import subprocess
import bisect
import struct
from collections import Counter, defaultdict
from itertools import pairwise
from pathlib import Path

import numpy as np

STATES = ["off", "run", "core", "host", "sleep", "sync", "cv", "lock", "addr"]
S_RUN, S_CORE, S_HOST, S_SLEEP = 1, 2, 3, 4
CRIT_STATE, CRIT_WAKE, CRIT_FRAME = 0, 1, 2
EV = np.dtype(
    [("ts", "<u8"), ("obj", "<u8"), ("a", "<u4"), ("b", "<u4"), ("kind", "<u2"), ("st", "<u2"), ("pad", "<u4")]
)


def load(path):
    data = Path(path).read_bytes()
    assert data[:4] == b"CRIT", path
    nt, ne = struct.unpack_from("<II", data, 4)
    threads = {}
    for i in range(nt):
        h, prio, flags, tid = struct.unpack_from("<IiII", data, 12 + 16 * i)
        threads[h] = (prio, flags, tid)
    ev = np.frombuffer(data, EV, ne, 12 + 16 * nt)
    return threads, ev


def label(h, threads):
    prio, flags, _ = threads.get(h, (0, 0, 0))
    role = "main" if flags & 1 else "present" if flags & 2 else ""
    return f"{h:#x} p{prio}{' ' + role if role else ''}" if h else "host"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("crit")
    ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--sites", help="ELF to name host-call sites with")
    ap.add_argument("--base", default="0", help="subtracted from a site before symbolizing (hex)")
    a = ap.parse_args()
    threads, ev = load(a.crit)
    seg = defaultdict(lambda: ([], [], [], []))  # per thread: starts, states, wakers at the start, objects
    wakes = defaultdict(lambda: ([], []))  # per thread: signal times, wakers
    frames = []
    for e in ev:
        k = int(e["kind"])
        if k == CRIT_STATE:
            s = seg[int(e["a"])]
            s[0].append(int(e["ts"]))
            s[1].append(int(e["st"]))
            s[2].append(int(e["b"]))
            s[3].append(int(e["obj"]))
        elif k == CRIT_WAKE:
            w = wakes[int(e["a"])]
            w[0].append(int(e["ts"]))
            w[1].append(int(e["b"]))
        else:
            frames.append((int(e["ts"]), int(e["a"]), int(e["obj"])))
    tot = Counter()
    sites = Counter()   # host time on the path by (thread, site)
    lens = []
    for (t0, p0, _), (t1, p1, _) in pairwise(frames):
        x, t, steps = p1, t1, 0
        acc = Counter()
        while t > t0 and steps < 100000:
            steps += 1
            starts, states, _, objs = seg[x]
            i = bisect.bisect_left(starts, t) - 1
            if i < 0:
                acc[(x, "unknown")] += t - t0
                break
            st, lo = states[i], max(starts[i], t0)
            if st in (S_RUN, S_CORE, S_HOST, S_SLEEP) or st >= len(STATES):
                acc[(x, STATES[st] if st < len(STATES) else f"s{st}")] += t - lo
                if st == S_HOST:
                    sites[(x, objs[i])] += t - lo
                t = lo
                continue
            if st == 0:
                acc[(x, "off")] += t - lo
                t = lo
                continue
            # a wait from starts[i] to the next state change: the last signal for x inside it ended it
            end = starts[i + 1] if i + 1 < len(starts) else t
            ws, wk = wakes[x]
            j = bisect.bisect_right(ws, end) - 1
            if j >= 0 and ws[j] >= starts[i] and wk[j]:
                w = ws[j]
                if w <= t0:
                    acc[(x, "wake latency")] += t - t0
                    break
                acc[(x, "wake latency")] += max(0, t - w)
                x, t = wk[j], min(t, w)
            else:
                acc[(x, "wait " + STATES[st] + " (no guest waker)")] += t - lo
                t = lo
        tot.update(acc)
        lens.append(t1 - t0)
    n = len(lens)
    if not n:
        raise SystemExit("fewer than two presents recorded")
    frame_ms = sum(lens) / n / 1e6
    print(f"{n} frames, mean interval {frame_ms:.2f} ms; critical path per frame (ms, share):")
    for (h, kind), ns in tot.most_common(a.top):
        print(f"  {ns / n / 1e6:7.3f}  {100 * ns / sum(lens):5.1f}%  {label(h, threads):24} {kind}")
    by_kind = Counter()
    for (h, kind), ns in tot.items():
        by_kind[kind] += ns
    print("by kind: " + ", ".join(f"{k} {v / n / 1e6:.2f}" for k, v in by_kind.most_common()))
    by_thread = Counter()
    for (h, kind), ns in tot.items():
        by_thread[h] += ns
    print("by thread: " + ", ".join(f"{label(h, threads)} {v / n / 1e6:.2f}" for h, v in by_thread.most_common(10)))
    if a.sites:
        base = int(a.base, 16)
        top = sites.most_common(a.top)
        addrs = [f"{max(0, o - base):#x}" for (_, o), _ in top]
        tool = os.path.join(os.environ.get("PS5_LLVM_BIN", "/opt/homebrew/opt/llvm/bin"), "llvm-symbolizer")
        out = subprocess.run([tool, "--obj=" + a.sites, "--functions=linkage", "--no-inlines"] + addrs,
                             capture_output=True, text=True).stdout.split("\n\n")
        print("host time on the path by call site (ms a frame):")
        for ((h, o), ns), sym in zip(top, out):
            fn = sym.strip().splitlines()[0] if sym.strip() else "?"
            print(f"  {ns / n / 1e6:7.3f}  {label(h, threads):24} {o:#x} {fn}")


if __name__ == "__main__":
    main()
