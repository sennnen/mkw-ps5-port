#!/usr/bin/env python3
"""NSO module loader: header, LZ4-compressed segments, hash check, memory image.

The layout read here is the Switch 1 NSO0 format (0x100-byte header, three segments text/ro/data,
LZ4 block compression, SHA-256 of each decompressed segment). For Switch 2 modules this was
checked against the bytes on 2026-11-07: every field lines up and every segment hash verifies
(docs/BINARY_MAP.md), so the format is unchanged at this level.

  nso.py <module> [--out image.bin]     print the header, verify hashes, optionally write the
                                        loaded memory image (text, ro, data at their offsets, bss
                                        zeroed) to a path OUTSIDE the repository.

The LZ4 block decoder is written from the LZ4 block format description (lz4_Block_format.md in
the LZ4 project): token, literals, 2-byte offset, match length with 255-continuation, minimum
match 4.
"""
import argparse, hashlib, os, struct, sys
from dataclasses import dataclass

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


def lz4_block_decompress(src: bytes, out_size: int) -> bytes:
    dst = bytearray()
    i, n = 0, len(src)
    while i < n:
        token = src[i]; i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]; i += 1
                lit += b
                if b != 255:
                    break
        dst += src[i:i + lit]; i += lit
        if i >= n:
            break  # the last sequence has literals only
        off = src[i] | (src[i + 1] << 8); i += 2
        if off == 0:
            raise ValueError("LZ4: zero offset")
        ml = token & 15
        if ml == 15:
            while True:
                b = src[i]; i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(dst) - off
        if start < 0:
            raise ValueError("LZ4: offset before start of output")
        if off >= ml:
            dst += dst[start:start + ml]
        else:  # overlapping copy: the match repeats the last `off` bytes
            pat = dst[start:]
            dst += (pat * (ml // off + 1))[:ml]
    if len(dst) != out_size:
        raise ValueError(f"LZ4: decompressed {len(dst)} bytes, expected {out_size}")
    return bytes(dst)


@dataclass
class Segment:
    name: str
    file_off: int
    mem_off: int
    size: int
    comp_size: int
    compressed: bool
    hash_checked: bool
    sha256: bytes


@dataclass
class Nso:
    path: str
    flags: int
    module_name: str
    module_id: bytes
    segments: list
    bss_size: int
    api_info: tuple   # (offset, size) relative to ro
    dynstr: tuple
    dynsym: tuple

    @property
    def image_size(self):
        d = self.segments[2]
        return (d.mem_off + d.size + self.bss_size + 0xfff) & ~0xfff


def parse(path) -> Nso:
    data = open(path, "rb").read(0x200)
    if data[:4] != b"NSO0":
        raise ValueError(f"{path}: magic {data[:4]!r}, not NSO0")
    flags, = struct.unpack_from("<I", data, 0xc)
    comp = struct.unpack_from("<III", data, 0x60)
    segs = []
    for i, (name, off) in enumerate((("text", 0x10), ("ro", 0x20), ("data", 0x30))):
        fo, mo, sz = struct.unpack_from("<III", data, off)
        segs.append(Segment(name, fo, mo, sz, comp[i], bool(flags >> i & 1), bool(flags >> (i + 3) & 1),
                            data[0xa0 + 0x20 * i:0xc0 + 0x20 * i]))
    name_off, = struct.unpack_from("<I", data, 0x1c)
    name_size, = struct.unpack_from("<I", data, 0x2c)
    name = data[name_off:name_off + name_size].split(b"\0")[0].decode(errors="replace") if name_off < len(data) else ""
    bss, = struct.unpack_from("<I", data, 0x3c)
    rel = struct.unpack_from("<6I", data, 0x88)
    return Nso(path, flags, name, data[0x40:0x60], segs, bss, rel[0:2], rel[2:4], rel[4:6])


def load_segments(nso: Nso, verify=True):
    """Decompressed segment bytes, hash-checked when the header asks for it."""
    out = {}
    with open(nso.path, "rb") as f:
        for s in nso.segments:
            f.seek(s.file_off)
            raw = f.read(s.comp_size if s.compressed else s.size)
            body = lz4_block_decompress(raw, s.size) if s.compressed else raw
            if verify and s.hash_checked and hashlib.sha256(body).digest() != s.sha256:
                raise ValueError(f"{nso.path}: {s.name} hash mismatch")
            out[s.name] = body
    return out


def memory_image(nso: Nso, segs) -> bytes:
    img = bytearray(nso.image_size)
    for s in nso.segments:
        img[s.mem_off:s.mem_off + s.size] = segs[s.name]
    return bytes(img)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("module")
    ap.add_argument("--out")
    a = ap.parse_args()
    nso = parse(a.module)
    print(f"{os.path.basename(a.module)}: name {nso.module_name!r}, flags {nso.flags:#x}, module id {nso.module_id.hex()}")
    for s in nso.segments:
        print(f"  {s.name:5s} mem {s.mem_off:#010x} size {s.size:#010x} file {s.file_off:#x} comp {s.comp_size:#x}"
              f"{' lz4' if s.compressed else ''}{' hashed' if s.hash_checked else ''}")
    print(f"  bss {nso.bss_size:#x}, image {nso.image_size:#x}; api_info ro+{nso.api_info[0]:#x}/{nso.api_info[1]:#x}, "
          f"dynstr ro+{nso.dynstr[0]:#x}/{nso.dynstr[1]:#x}, dynsym ro+{nso.dynsym[0]:#x}/{nso.dynsym[1]:#x}")
    segs = load_segments(nso)
    print("  all segment hashes verified")
    if a.out:
        out = os.path.abspath(a.out)
        if out.startswith(ROOT + os.sep):
            sys.exit("refusing to write a game-derived image inside the repository")
        open(out, "wb").write(memory_image(nso, segs))
        print(f"  wrote {out}")


if __name__ == "__main__":
    main()
