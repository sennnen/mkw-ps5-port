#!/usr/bin/env python3
"""One run's race figures from its log (logs/mkwr-<name>.txt), for tools/ps5/ab.sh and by hand.

The race is timed from the game's ReadyRace scene (seqwatch's "seq: enter ReadyRace frame N"): the intro is the
first 600 frames after it, the laps everything later. Slow frames come from the perf trace (MKW_TRACE=perf
MKW_PERF_SLOW_MS=25: "perf: slow frame N: X ms"); the screen's view from the display clock ("display: ... on screen
1 vblank A%, 2 B%"). Without the perf trace only the display and the minute lines are summarised.

    tools/ps5/race_stats.py logs/mkwr-NAME.txt [...]
"""
import re
import sys

RE_READY = re.compile(r"seq: enter ReadyRace frame (\d+)")
RE_SLOW = re.compile(r"perf: slow frame (\d+): ([\d.]+) ms")
RE_DISPLAY = re.compile(r"display: .*?on screen 1 vblank ([\d.]+)%, 2 ([\d.]+)%")
RE_MINUTE = re.compile(r"frametime: 60 s.*?mean ([\d.]+) fps, 1% low ([\d.]+) fps")
RE_SPEED = re.compile(r"game: speed ([\d.]+)x over [\d.]+ s \((\d+) frames")


def stats(path):
    text = open(path, errors="replace").read()
    out = {"name": path.rsplit("mkwr-", 1)[-1].removesuffix(".txt")}
    out["errors"] = text.count("err launch") + text.count("FATAL")
    m = RE_READY.search(text)
    ready = int(m.group(1)) if m else None
    out["race"] = ready is not None
    # frames presented after the race start: the speed lines count them every 5 s
    last_frame = None
    for f in re.finditer(r"perf: slow frame (\d+)", text):
        last_frame = int(f.group(1))
    slow = [(int(a), float(b)) for a, b in RE_SLOW.findall(text)]
    if ready is not None and slow:
        intro = [ms for f, ms in slow if ready + 150 <= f < ready + 600]
        laps = [ms for f, ms in slow if f >= ready + 600]
        lap_frames = max(1, (max(f for f, _ in slow) - ready - 600)) if laps else 1
        out["intro_over25"] = len(intro)
        out["intro_max"] = max(intro, default=0.0)
        out["laps_over25_per_min"] = len(laps) * 3600.0 / lap_frames if laps else 0.0
        out["laps_over50"] = sum(1 for ms in laps if ms >= 50)
    disp = [(float(a), float(b)) for a, b in RE_DISPLAY.findall(text)]
    if disp:
        out["display_1vblank"] = [a for a, _ in disp]
        # a minute with frames shown before it and none in it: the game stopped presenting (csa1, D-132)
        out["stalled"] = any(a == 0 and b == 0 for a, b in disp[1:]) and disp[0][0] > 0
    mins = [(float(a), float(b)) for a, b in RE_MINUTE.findall(text)]
    if mins:
        out["minutes"] = mins
    return out


def line(s):
    parts = [f"{s['name']}: errors {s['errors']}", "race" if s["race"] else "NO RACE"]
    if s.get("stalled"):
        parts.append("STALLED (no frames shown for a minute)")
    if "intro_over25" in s:
        parts.append(f"intro {s['intro_over25']} over 25 ms (max {s['intro_max']:.0f})")
        parts.append(f"laps {s['laps_over25_per_min']:.1f}/min over 25 ms, {s['laps_over50']} over 50")
    if "display_1vblank" in s:
        parts.append("display one vblank " + "/".join(f"{x:.1f}" for x in s["display_1vblank"]) + "%")
    if "minutes" in s:
        parts.append("minutes " + "; ".join(f"{a:.1f} fps (1% {b:.1f})" for a, b in s["minutes"]))
    return ", ".join(parts)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__.strip())
        sys.exit(2)
    for p in sys.argv[1:]:
        print(line(stats(p)))
