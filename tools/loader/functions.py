#!/usr/bin/env python3
"""Function ranges of a module from its DWARF unwind data (.eh_frame via .eh_frame_hdr), plus
coverage of the text segment.

  functions.py <module> --out ranges.txt     (OUTSIDE the repository; one "start end" per line, hex)

FDE/CIE layout and pointer encodings follow the LSB "Exception Frames" specification
(.eh_frame, DW_EH_PE_* encodings). Only the encodings this toolchain emits are handled
(pcrel|sdata4 for FDE pointers); anything else is reported, not guessed.
"""
import argparse, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nso  # noqa: E402

DW_EH_PE_omit = 0xff


def uleb(b, i):
    r = s = 0
    while True:
        x = b[i]; i += 1
        r |= (x & 0x7f) << s; s += 7
        if x < 0x80:
            return r, i


def read_cie(img, at):
    length, = struct.unpack_from("<I", img, at)
    cid, = struct.unpack_from("<I", img, at + 4)
    assert cid == 0, f"not a CIE at {at:#x}"
    i = at + 8
    ver = img[i]; i += 1
    end = img.index(b"\0", i)
    aug = img[i:end].decode(); i = end + 1
    _, i = uleb(img, i)       # code alignment
    _, i = uleb(img, i)       # data alignment (sleb, value unused)
    i += 1 if ver == 1 else 0  # return address register (u8 in v1)
    if ver != 1:
        _, i = uleb(img, i)
    enc = 0
    if aug.startswith("z"):
        _, i = uleb(img, i)
        for c in aug[1:]:
            if c == "R":
                enc = img[i]; i += 1
            elif c == "P":
                penc = img[i]; i += 1
                # value format in the low nibble: absptr/udata8/sdata8 = 8, udata4/sdata4 = 4, ...2 = 2
                i += {0x0: 8, 0x4: 8, 0xc: 8, 0x3: 4, 0xb: 4, 0x2: 2, 0xa: 2}[penc & 0xf]
            elif c == "L":
                i += 1
    return aug, enc


def fde_ranges(img, hdr):
    ver, pe, ce, te = img[hdr:hdr + 4]
    assert (ver, ce, te) == (1, 0x03, 0x3b), f"unexpected eh_frame_hdr encoding {ver} {pe:#x} {ce:#x} {te:#x}"
    count, = struct.unpack_from("<I", img, hdr + 8)
    cies, out, bad = {}, [], 0
    for k in range(count):
        loc, fde = struct.unpack_from("<ii", img, hdr + 12 + 8 * k)
        fde += hdr
        length, cie_ptr = struct.unpack_from("<II", img, fde)
        cie = fde + 4 - cie_ptr
        if cie not in cies:
            cies[cie] = read_cie(img, cie)
        aug, enc = cies[cie]
        if enc != 0x1b:
            bad += 1
            continue
        begin = fde + 8 + struct.unpack_from("<i", img, fde + 8)[0]
        rng, = struct.unpack_from("<I", img, fde + 12)
        if begin != hdr + loc:
            bad += 1
            continue
        out.append((begin, begin + rng))
    return out, bad, len(cies)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("module")
    ap.add_argument("--out")
    a = ap.parse_args()
    n = nso.parse(a.module)
    img = nso.memory_image(n, nso.load_segments(n))
    mod0, = struct.unpack_from("<I", img, 4)
    hdr = mod0 + struct.unpack_from("<i", img, mod0 + 16)[0]
    ranges, bad, ncies = fde_ranges(img, hdr)
    # PLT0 (the lazy-binding entry, no FDE): "stp x16, x30, [sp, #-16]!; adrp x16, ...; ldr x17,
    # [x16, #..]; add x16, x16, #..; br x17". Lazily bound modules jump here on an import's first call.
    for o in range(0, n.segments[0].size - 20, 4):
        w = struct.unpack_from("<5I", img, o)
        if w[0] == 0xa9bf7bf0 and w[1] & 0x9f00001f == 0x90000010 and w[4] == 0xd61f0220:
            if not any(s <= o < e for s, e in ranges):
                ranges.append((o, o + 0x20))
                print(f"PLT0 at {o:x}")
    ranges.sort()
    text_end = n.segments[0].size
    covered = sum(e - s for s, e in ranges)
    overlaps = sum(1 for (s1, e1), (s2, e2) in zip(ranges, ranges[1:]) if s2 < e1)
    gaps = []
    pos = 0
    for s, e in ranges:
        if s > pos:
            gaps.append((pos, s))
        pos = max(pos, e)
    if pos < text_end:
        gaps.append((pos, text_end))
    gap_bytes = sum(e - s for s, e in gaps)
    print(f"{os.path.basename(a.module)}: {len(ranges)} functions from {ncies} CIEs ({bad} skipped), "
          f"{covered / 1e6:.2f} MB of {text_end / 1e6:.2f} MB text covered ({100 * covered / text_end:.1f}%), "
          f"{overlaps} overlaps, {len(gaps)} gaps totalling {gap_bytes / 1e6:.3f} MB, "
          f"largest gap {max((e - s for s, e in gaps), default=0)} bytes")
    if a.out:
        out = os.path.abspath(a.out)
        if out.startswith(nso.ROOT + os.sep):
            sys.exit("refusing to write game-derived data inside the repository")
        with open(out, "w") as f:
            for s, e in ranges:
                f.write(f"{s:x} {e:x}\n")
        with open(out + ".gaps", "w") as f:
            for s, e in gaps:
                f.write(f"{s:x} {e:x}\n")


if __name__ == "__main__":
    main()
