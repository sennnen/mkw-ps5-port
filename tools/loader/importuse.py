#!/usr/bin/env python3
"""Which imported functions a module actually uses: direct calls (BL/B) through its PLT stubs, and
imports whose address is loaded from the GOT (GLOB_DAT/ABS64: function pointers, vtables).

  importuse.py <exefs dir> <module> [--json out.json]   (json OUTSIDE the repository)

PLT stubs are found by their AArch64 shape (adrp x16; ldr x17, [x16, #off]; add x16, x16, #off;
br x17) and matched to JUMP_SLOT relocations by the GOT slot they load. Indirect calls through
other registers are not resolved here (that needs data flow), so "unused" means "no direct call
and no GOT reference", which is a strong hint, not proof.
"""
import argparse, collections, json, os, struct, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import modinfo, nso  # noqa: E402


def sext(v, bits):
    return v - (1 << bits) if v >> (bits - 1) & 1 else v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exefs")
    ap.add_argument("module")
    ap.add_argument("--json")
    ap.add_argument("--stubs", help="write 'address symbol' per PLT stub (OUTSIDE the repository)")
    a = ap.parse_args()
    m = modinfo.Module(os.path.join(a.exefs, a.module))
    text = m.img[:m.nso.segments[0].size]
    n = len(text) // 4
    words = struct.unpack_from(f"<{n}I", text)
    # GOT slot -> imported symbol name, from JUMP_SLOT / GLOB_DAT / ABS64 relocations.
    slot_sym, ref_kind = {}, collections.Counter()
    gotrefs = collections.Counter()
    for off, kind, symi, add, tag in m.relocs:
        if kind in ("JUMP_SLOT", "GLOB_DAT", "ABS64") and symi:
            s = m.syms[symi]
            if kind == "JUMP_SLOT":
                slot_sym[off] = s["name"]  # imports, and a shared library's calls to its own exports
            elif s["shndx"] == 0:
                gotrefs[s["name"]] += 1
    # PLT stubs.
    stub_sym = {}
    for i in range(n - 3):
        w0, w1, w2, w3 = words[i:i + 4]
        if (w0 & 0x9f00001f) == 0x90000010 and (w1 & 0xffc003ff) == 0xf9400211 and w3 == 0xd61f0220:
            imm = sext(((w0 >> 3) & 0x1ffffc) | ((w0 >> 29) & 3), 21)
            page = ((i * 4) & ~0xfff) + (imm << 12)
            slot = page + ((w1 >> 10) & 0xfff) * 8
            if slot in slot_sym:
                stub_sym[i * 4] = slot_sym[slot]
    # Direct calls and tail branches to stubs.
    calls, tails = collections.Counter(), collections.Counter()
    for i, w in enumerate(words):
        op = w & 0xfc000000
        if op in (0x94000000, 0x14000000):
            t = i * 4 + sext(w & 0x3ffffff, 26) * 4
            s = stub_sym.get(t)
            if s:
                (calls if op == 0x94000000 else tails)[s] += 1
    imports = [s["name"] for s in m.imports()]
    used = {s for s in imports if calls[s] or tails[s] or gotrefs[s]}
    dem = dict(zip(imports, modinfo.demangle(imports)))
    print(f"{a.module}: {len(stub_sym)} PLT stubs found for {len(slot_sym)} JUMP_SLOT imports; "
          f"{len(used)} of {len(imports)} imports used ({sum(calls.values())} direct calls, "
          f"{sum(tails.values())} tail branches, {len(gotrefs)} referenced through the GOT)")
    ns = collections.defaultdict(lambda: [0, 0])
    for s in imports:
        d = dem[s]
        key = "::".join(d.split("(")[0].split("::")[:2]) if "::" in d else d.split("(")[0][:12]
        ns[key][0] += 1
        ns[key][1] += s in used
    print("  by namespace (used/imported):", ", ".join(f"{k} {u}/{t}" for k, (t, u) in sorted(ns.items(), key=lambda x: -x[1][0])[:45]))
    for watch in ("glslc", "mono", "ecli", "nvn"):
        hits = [(dem[s], calls[s], tails[s], gotrefs[s]) for s in imports if watch in s.lower()]
        print(f"  {watch}: " + "; ".join(f"{d} calls={c} tail={t} got={g}" for d, c, t, g in hits))
    if a.stubs:
        out = os.path.abspath(a.stubs)
        if out.startswith(nso.ROOT + os.sep):
            sys.exit("refusing to write game-derived data inside the repository")
        with open(out, "w") as f:
            for addr, sym in sorted(stub_sym.items()):
                f.write(f"{addr:x} {sym}\n")
    if a.json:
        out = os.path.abspath(a.json)
        if out.startswith(nso.ROOT + os.sep):
            sys.exit("refusing to write game-derived data inside the repository")
        json.dump({s: dict(demangled=dem[s], calls=calls[s], tails=tails[s], got=gotrefs[s]) for s in imports},
                  open(out, "w"), indent=0)


if __name__ == "__main__":
    main()
