#!/usr/bin/env python3
"""Reads textures out of the game's own UI archives (romfs Layout/*.blarc.zs, *.bntx.zs) for tools/ps5/make-art.sh,
which turns them into the PS5 title's home-screen art. Nothing of the game is kept here: the archive comes from the
user's dump and the PNG goes where the caller says ($MKW_WORK_DIR, outside the repository).

Formats understood (the Switch 2 "Ounce" BNTX seen in 1.0.0 romfs: BRTI headers laid out as on the Switch, GOBs with
offset bits 5 and 6 swapped, as mkwr/runtime/gfx/nvn/tex/tex_deswizzle.c says):
  - SARC (blarc) holding timg/*.bntx, or a bare BNTX, either zstd-compressed (.zs) or not
  - level 0 of 2D textures in ASTC (any block size) or RGBA8
ASTC is decoded by macOS ImageIO (sips reads .astc files); it tags the result bottom-left, which is ignored (the rows
are written top-down, so the pixels are already upright). No Python packages beyond the standard library.

Usage:
  python3 -I tools/ps5/make_art.py list ARCHIVE...                 name, format, size of each texture
  python3 -I tools/ps5/make_art.py extract ARCHIVE TEXTURE OUT.png  one texture as an RGBA PNG (upright)
"""

import os
import shutil
import struct
import subprocess
import sys
import tempfile

ASTC_BLOCKS = {0x2D: (4, 4), 0x2E: (5, 4), 0x2F: (5, 5), 0x30: (6, 5), 0x31: (6, 6), 0x32: (8, 5), 0x33: (8, 6),
               0x34: (8, 8), 0x35: (10, 5), 0x36: (10, 6), 0x37: (10, 8), 0x38: (10, 10), 0x39: (12, 10),
               0x3A: (12, 12)}
RGBA8 = 0x0B


def load(path: str) -> bytes:
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] == b"\x28\xb5\x2f\xfd":   # zstd frame
        try:
            from compression import zstd   # Python 3.14+
            return zstd.decompress(data)
        except ImportError:
            return subprocess.run(["zstd", "-dc"], input=data, stdout=subprocess.PIPE, check=True).stdout
    return data


def bntx_files(data: bytes, name: str) -> list[tuple[str, bytes]]:
    """(name, bytes) of every BNTX in a SARC, or the file itself when it is one."""
    if data[:4] == b"BNTX":
        return [(name, data)]
    if data[:4] != b"SARC":
        raise ValueError(f"{name}: neither SARC nor BNTX")
    data_off = struct.unpack_from("<I", data, 0x0C)[0]
    if data[0x14:0x18] != b"SFAT":
        raise ValueError(f"{name}: SARC without SFAT")
    count = struct.unpack_from("<H", data, 0x1A)[0]
    names = 0x20 + 16 * count + 8   # after the SFNT header
    out = []
    for i in range(count):
        _, attr, start, end = struct.unpack_from("<IIII", data, 0x20 + 16 * i)
        n = names + (attr & 0xFFFFFF) * 4
        fname = data[n:data.index(b"\0", n)].decode()
        if data[data_off + start:data_off + start + 4] == b"BNTX":
            out.append((fname, data[data_off + start:data_off + end]))
    return out


def textures(bntx: bytes) -> list[dict]:
    count, info = struct.unpack_from("<IQ", bntx, 0x24)
    out = []
    for k in range(count):
        i = struct.unpack_from("<Q", bntx, info + 8 * k)[0]
        if bntx[i:i + 4] != b"BRTI":
            raise ValueError("BRTI expected")
        mips = struct.unpack_from("<H", bntx, i + 0x16)[0]
        fmt, _, w, h, depth, layers, th = struct.unpack_from("<IIIIIII", bntx, i + 0x1C)
        size = struct.unpack_from("<I", bntx, i + 0x50)[0]
        name_off, _, mip_tab = struct.unpack_from("<QQQ", bntx, i + 0x60)
        nlen = struct.unpack_from("<H", bntx, name_off)[0]
        out.append({"name": bntx[name_off + 2:name_off + 2 + nlen].decode(), "fmt": fmt, "w": w, "h": h,
                    "depth": depth, "layers": layers, "th": th, "mips": mips, "size": size,
                    "data": struct.unpack_from("<Q", bntx, mip_tab)[0]})
    return out


def element(fmt: int) -> tuple[int, int, int]:
    """(block width, block height, bytes per block) of a format, or ValueError."""
    kind = fmt >> 8
    if kind in ASTC_BLOCKS:
        return (*ASTC_BLOCKS[kind], 16)
    if kind == RGBA8:
        return (1, 1, 4)
    raise ValueError(f"format 0x{fmt:04x} not supported")


def deswizzle(src: bytes, row_bytes: int, rows: int, th: int, bpb: int) -> bytes:
    """Level 0 of a block-linear 2D surface to tight rows. Inside a 64 x 8 GOB (Switch 2): x[3:0] -> 0-3, y[0] -> 4,
    y[1] -> 5, x[4] -> 6, y[2] -> 7, x[5] -> 8; GOBs stacked 2^th high in a block, blocks left to right."""
    bh = 1 << th
    gobs_x = (row_bytes + 63) // 64
    out = bytearray(row_bytes * rows)
    step = 16 if bpb >= 16 or row_bytes % 16 == 0 else 4
    for y in range(rows):
        base = (y // (8 * bh)) * gobs_x * 512 * bh + ((y // 8) % bh) * 512 \
            + (y & 1) * 16 + (y >> 1 & 1) * 32 + (y >> 2 & 1) * 128
        for x in range(0, row_bytes, step):
            off = base + (x // 64) * 512 * bh + (x >> 4 & 1) * 64 + (x >> 5 & 1) * 256 + (x & 15)
            out[y * row_bytes + x:y * row_bytes + x + step] = src[off:off + step]
    return bytes(out)


def find(path: str, tex: str) -> tuple[bytes, dict]:
    for _, bntx in bntx_files(load(path), os.path.basename(path)):
        for t in textures(bntx):
            if t["name"] == tex:
                return bntx, t
    raise KeyError(f"{tex} not in {path}")


def extract(path: str, tex: str, out_png: str) -> None:
    bntx, t = find(path, tex)
    bw, bh, bpb = element(t["fmt"])
    cols, rows = (t["w"] + bw - 1) // bw, (t["h"] + bh - 1) // bh
    lin = deswizzle(bntx[t["data"]:t["data"] + t["size"]], cols * bpb, rows, t["th"], bpb)
    with tempfile.TemporaryDirectory() as tmp:
        if bpb == 16:   # ASTC
            raw = os.path.join(tmp, "t.astc")
            with open(raw, "wb") as f:
                f.write(struct.pack("<I", 0x5CA1AB13) + bytes([bw, bh, 1]) + t["w"].to_bytes(3, "little")
                        + t["h"].to_bytes(3, "little") + (1).to_bytes(3, "little") + lin)
            dec = os.path.join(tmp, "t.png")
            subprocess.run(["sips", "-s", "format", "png", raw, "--out", dec], check=True, stdout=subprocess.DEVNULL)
            # ImageIO says bottom-left; the rows are top-down already, so drop the tag rather than apply it
            subprocess.run(["magick", dec, "-strip", "-orient", "TopLeft", "PNG32:" + out_png], check=True)
        else:   # RGBA8
            raw = os.path.join(tmp, "t.rgba")
            with open(raw, "wb") as f:
                f.write(lin)
            subprocess.run(["magick", "-size", f"{t['w']}x{t['h']}", "-depth", "8", "rgba:" + raw,
                            "PNG32:" + out_png], check=True)


def main(argv: list[str]) -> int:
    if len(argv) >= 2 and argv[0] == "list":
        for path in argv[1:]:
            for fname, bntx in bntx_files(load(path), os.path.basename(path)):
                for t in textures(bntx):
                    print(f"{os.path.basename(path)}\t{fname}\t{t['name']}\t0x{t['fmt']:04x}\t{t['w']}x{t['h']}")
        return 0
    if len(argv) == 4 and argv[0] == "extract":
        if not shutil.which("sips"):
            print("sips (macOS ImageIO) is needed to decode ASTC", file=sys.stderr)
        extract(argv[1], argv[2], argv[3])
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
