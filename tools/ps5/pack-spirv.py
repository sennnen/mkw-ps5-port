#!/usr/bin/env python3
"""Pack mkw-recomp's prepared shaders into one file the title reads (spirv.pak, D-106).

The translator leaves ~58 000 files in $MKW_WORK_DIR/mkwr/spirv; the title needs three kinds of them, one entry each per
program key: <key>.spv, <key>.res.json and <key>.cs.spv (the compute form of a task or mesh program). A package with
one file instead of ~23 000 is quicker to build, install and open, and gfx_spirv_pack.c reads it with one open file.

Format (little-endian):
  header, 32 bytes   "MKWSPAK1", u32 version (1), u32 entry count, u64 index offset, u32 entry size (56), u32 0
  data               each entry's bytes, one zstd frame (content size and checksum in the frame) or stored
  index              entries sorted by (key, kind): key[32], u8 kind (0 .spv, 1 .res.json, 2 .cs.spv), u8 codec
                     (0 stored, 1 zstd), u16 0, u32 size, u32 stored size, u32 0, u64 offset

  pack-spirv.py SRC_DIR OUT.pak [--level N]   (skips the work when OUT.pak.src says it was made from the same files)
  pack-spirv.py --check OUT.pak SRC_DIR        every entry unpacked and compared with its file
Stdlib only; zstd needs Python 3.14+ (compression.zstd), else entries are stored.
"""
import os
import re
import struct
import sys

try:
    from compression import zstd
except ImportError:   # Python < 3.14: stored entries (the reader takes both)
    zstd = None

MAGIC = b"MKWSPAK1"
HEADER = struct.Struct("<8sIIQII")
ENTRY = struct.Struct("<32sBBHIIIQ")
KINDS = {".spv": 0, ".res.json": 1, ".cs.spv": 2}
NAME = re.compile(r"^([0-9a-f]{64})(\.cs\.spv|\.res\.json|\.spv)$")


def sources(src):
    out = []
    with os.scandir(src) as it:
        for e in it:
            m = NAME.match(e.name)
            if m and e.is_file():
                st = e.stat()
                out.append((bytes.fromhex(m.group(1)), KINDS[m.group(2)], e.path, st.st_size, st.st_mtime_ns))
    out.sort(key=lambda t: (t[0], t[1]))
    return out


def fingerprint(files):
    n, size, newest = len(files), sum(f[3] for f in files), max((f[4] for f in files), default=0)
    return f"{n} {size} {newest} v1\n"


def pack(src, out, level):
    files = sources(src)
    if not files:
        sys.exit(f"pack-spirv: no prepared shaders in {src}")
    fp = fingerprint(files)
    try:
        if os.path.getsize(out) > HEADER.size and open(out + ".src").read() == fp:
            print(f"pack-spirv: {out} is up to date ({len(files)} entries)")
            return
    except OSError:
        pass
    part = out + ".part"
    opts = {zstd.CompressionParameter.compression_level: level, zstd.CompressionParameter.checksum_flag: 1} if zstd else None
    index, raw_total = [], 0
    with open(part, "wb") as f:
        f.write(b"\0" * HEADER.size)
        at = HEADER.size
        for key, kind, path, size, _ in files:
            data = open(path, "rb").read()
            raw_total += len(data)
            codec, body = 0, data
            if zstd and data:
                z = zstd.compress(data, options=opts)
                if len(z) < len(data):
                    codec, body = 1, z
            f.write(body)
            index.append(ENTRY.pack(key, kind, codec, 0, len(data), len(body), 0, at))
            at += len(body)
        f.write(b"".join(index))
        f.seek(0)
        f.write(HEADER.pack(MAGIC, 1, len(index), at, ENTRY.size, 0))
    os.replace(part, out)
    with open(out + ".src", "w") as f:
        f.write(fp)
    print(f"pack-spirv: {out}: {len(index)} entries, {raw_total / 1e6:.1f} MB in {os.path.getsize(out) / 1e6:.1f} MB"
          f"{'' if zstd else ' (stored: no compression.zstd in this Python)'}")


def check(pak, src):
    names = {v: k for k, v in KINDS.items()}
    with open(pak, "rb") as f:
        magic, ver, n, index_off, esize, _ = HEADER.unpack(f.read(HEADER.size))
        if magic != MAGIC or ver != 1 or esize != ENTRY.size:
            sys.exit(f"pack-spirv: {pak}: not a version 1 pack")
        f.seek(index_off)
        entries = [ENTRY.unpack(f.read(ENTRY.size)) for _ in range(n)]
        if f.read(1):
            sys.exit(f"pack-spirv: {pak}: bytes after the index")
        keys = [(e[0], e[1]) for e in entries]
        if keys != sorted(keys) or len(set(keys)) != len(keys):
            sys.exit(f"pack-spirv: {pak}: index not sorted or has duplicates")
        for key, kind, codec, _, size, stored, _, off in entries:
            f.seek(off)
            body = f.read(stored)
            data = zstd.decompress(body) if codec == 1 else body
            want = open(os.path.join(src, key.hex() + names[kind]), "rb").read()
            if data != want or len(data) != size:
                sys.exit(f"pack-spirv: {key.hex()}{names[kind]} differs")
    if n != len(sources(src)):
        sys.exit(f"pack-spirv: {pak} has {n} entries, {src} {len(sources(src))} files")
    print(f"pack-spirv: {pak}: {n} entries match {src}")


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) == 3 and a[0] == "--check":
        check(a[1], a[2])
    elif len(a) in (2, 4) and (len(a) == 2 or a[2] == "--level"):
        pack(a[0], a[1], int(a[3]) if len(a) == 4 else 15)
    else:
        sys.exit(__doc__)
