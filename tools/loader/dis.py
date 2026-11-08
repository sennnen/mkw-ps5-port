#!/usr/bin/env python3
"""Disassemble part of a module with symbol names on branch targets (exports, and imports through
their PLT stubs), for reading SDK code while implementing the services it calls.

  dis.py <exefs dir> <module> <symbol | 0xoffset> [--count N] [--demangle]

Prints to stdout only (the output is game-derived: keep it out of the repository). Uses llvm-mc
for decoding.
"""
import argparse, os, re, struct, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import modinfo  # noqa: E402

LLVM = "/opt/homebrew/opt/llvm/bin"


def plt_targets(m):
    """Map PLT stub offset -> imported (or own exported) symbol name, from adrp/ldr/add/br stubs."""
    slots = {off: m.syms[sym]["name"] for off, kind, sym, _, _ in m.read_relocs() if kind == "JUMP_SLOT"}
    out = {}
    if not slots:
        return out
    img = m.img
    u32 = lambda o: struct.unpack_from("<I", img, o)[0]
    lo = min(slots) - 0x200000
    for o in range(0, len(img) - 16, 4):
        a = u32(o)
        if a & 0x9f00001f != 0x90000010:  # adrp x16
            continue
        b = u32(o + 4)
        if b & 0xffc003ff != 0xf9400211:  # ldr x17, [x16, #imm]
            continue
        if u32(o + 12) != 0xd61f0220:  # br x17
            continue
        imm = ((a >> 29) & 3) | ((a >> 5) & 0x7ffff) << 2
        if imm & (1 << 20):
            imm -= 1 << 21
        slot = (o & ~0xfff) + (imm << 12) + ((b >> 10) & 0xfff) * 8
        if slot in slots:
            out[o] = slots[slot]
    del lo
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exefs")
    ap.add_argument("module")
    ap.add_argument("where")
    ap.add_argument("--count", type=int, default=120)
    ap.add_argument("--demangle", action="store_true")
    a = ap.parse_args()
    m = modinfo.Module(os.path.join(a.exefs, a.module))
    names = {}
    for s in m.syms:
        if s["shndx"] and s["name"] and s["type"] == "FUNC":
            names.setdefault(s["value"], s["name"])
    names.update({k: "PLT:" + v for k, v in plt_targets(m).items()})
    if a.where.startswith("0x"):
        start = int(a.where, 16)
    else:
        hits = [s for s in m.syms if s["name"] == a.where and s["shndx"]]
        if not hits:
            hits = [s for s in m.syms if a.where in s["name"] and s["shndx"] and s["type"] == "FUNC"]
            if len(hits) != 1:
                sys.exit(f"{len(hits)} symbols match {a.where}: " + " ".join(h["name"] for h in hits[:10]))
        start = hits[0]["value"]
    words = struct.unpack_from(f"<{a.count}I", m.img, start)
    text = " ".join(f"0x{w & 0xff:02x} 0x{w >> 8 & 0xff:02x} 0x{w >> 16 & 0xff:02x} 0x{w >> 24:02x}" for w in words)
    r = subprocess.run([f"{LLVM}/llvm-mc", "--disassemble", "-triple=aarch64", "-mattr=+v8.5a,+crypto,+fp16"],
                       input=text, capture_output=True, text=True)
    lines = [l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".")]
    sym_lines = []
    for i, l in enumerate(lines):
        pc = start + 4 * i
        if pc in names:
            sym_lines.append(f"{names[pc]}:")
        mm = re.match(r"(b|bl|b\.\w+|cbn?z|tbn?z)\s.*#(-?0x[0-9a-f]+|-?\d+)$", l)
        note = ""
        if mm:
            t = pc + int(mm.group(2), 0)
            note = f"   -> 0x{t:x}" + (f" {names[t]}" if t in names else "")
        sym_lines.append(f"  {pc:8x}:  {l}{note}")
    out = "\n".join(sym_lines)
    if a.demangle:
        out = subprocess.run([f"{LLVM}/llvm-cxxfilt"], input=out, capture_output=True, text=True).stdout
    print(out)


if __name__ == "__main__":
    main()
