#!/usr/bin/env python3
"""The title name the PS5 home screen shows for the port, decided at build time (docs/CLEAN_REPO.md, D-104).

    title_name.py [DUMP_DIR]      prints the name

The repository holds only a neutral default (titles/mkw/param.json); the game's name comes from the user's side:
  1. MKW_TITLE_NAME (config/local.env, gitignored), when set;
  2. else the dump's control data, when the dump has it: a control.nacp (or any *.nacp) in DUMP_DIR, at most three
     levels down; the first non-empty title of its 16 language entries (0x300 bytes each: name 0x200, publisher 0x100),
     American English first. Whether a Switch 2 NACP keeps this layout is UNVERIFIED; anything that does not parse is
     ignored;
  3. else the default in titles/mkw/param.json.
"""

import json
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PARAM = ROOT / "titles/mkw/param.json"
ENTRY, ENTRIES, NAME = 0x300, 16, 0x200


def from_nacp(p: Path) -> str | None:
    try:
        b = p.read_bytes()[:ENTRY * ENTRIES]
    except OSError:
        return None
    if len(b) < ENTRY * ENTRIES:
        return None
    for i in range(ENTRIES):
        raw = b[i * ENTRY: i * ENTRY + NAME].split(b"\0", 1)[0]
        try:
            name = raw.decode("utf-8").strip()
        except UnicodeDecodeError:
            continue
        if name and name.isprintable() and len(name) <= 128:
            return name
    return None


def find_nacp(top: Path, depth: int = 3):
    if not top.is_dir():
        return
    stack = [(top, 0)]
    while stack:
        d, n = stack.pop()
        try:
            entries = sorted(os.scandir(d), key=lambda e: e.name)
        except OSError:
            continue
        for e in entries:
            if e.is_file() and e.name.lower().endswith(".nacp"):
                yield Path(e.path)
            elif e.is_dir() and n < depth and e.name.lower() != "romfs" and not e.name.startswith("."):
                stack.append((Path(e.path), n + 1))


def main() -> int:
    name = os.environ.get("MKW_TITLE_NAME", "").strip()
    if not name and len(sys.argv) > 1 and sys.argv[1]:
        name = next((n for n in map(from_nacp, find_nacp(Path(sys.argv[1]))) if n), "")
    if not name:
        name = json.loads(PARAM.read_text())["localizedParameters"]["en-US"]["titleName"]
    print(name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
