#!/usr/bin/env python3
"""Seed of the runtime's ASTC alpha cache (D-117, vk_tex_image.c MKW_ASTC_ALPHA_CACHE) from texbake.pak's index.

The texture bake (tools/ps5/bake-textures.sh, D-103) decided for every ASTC texture of the RomFS whether the runtime
makes it BC1 or BC7, keyed by the XXH3 of its storage. The runtime's alpha cache keys the same decision by that hash,
the block size and the storage's length. This writes those answers as astc-alpha.seed.bin ("MKWAAC01", then pairs of
little-endian u64: key, answer + 1), which the title loads beside astc-alpha.bin, so a fresh install meets no texture
whose alpha it has to decode. Only the footer and the index of the pack are read (~3 MB of a ~15 GB file).
The output is derived from the game's data: it goes to the title's staging folder, never into the repository.

  tools/ps5/alpha-seed.py PAK OUT [KNOWN]

KNOWN (D-121): tex-known.bin, every texture of the index as "MKWTKN01" then pairs of u64: XXH3 of the storage xor its
length, flags (1: another texture shares its storage sample, TEXBAKE_F_SAMPLE_AMBIGUOUS). The runtime checks a texture
whose content is one of these by a 4 KiB sample instead of hashing all of it (MKW_TEX_ROMFS_STATIC).
"""
import struct
import sys

MAGIC = 0x314b4142585444
ASTC = [(4, 4), (5, 4), (5, 5), (6, 5), (6, 6), (8, 5), (8, 6), (8, 8), (10, 5), (10, 6), (10, 8), (10, 10), (12, 10),
        (12, 12)]
KIND_BC7, KIND_BC1 = 1, 2
M64 = (1 << 64) - 1


def main():
    pak, out = sys.argv[1], sys.argv[2]
    with open(pak, "rb") as f:
        f.seek(-32, 2)
        magic, version, count, index_off, index_bytes = struct.unpack("<QIIQQ", f.read(32))
        if magic != MAGIC or index_bytes != count * 48:
            sys.exit("alpha-seed: %s is not a texbake.pak (magic %#x, %d entries, %d index bytes)" %
                     (pak, magic, count, index_bytes))
        f.seek(index_off)
        idx = f.read(index_bytes)
    recs = {}
    known = {}
    skipped = 0
    for i in range(count):
        (h, _off, _zb, _raw, storage, _nf, fmt, w, hgt, _d, _lv, _ly, kind, _tg, fl, _pad) = \
            struct.unpack_from("<QQIIIIHHHHHHBBBB", idx, i * 48)
        kk = (h ^ storage) & M64
        known[kk] = known.get(kk, 0) | (fl & 1)
        # the runtime asks only under 4096 a side (above that the image is BC7 without asking)
        if not 0x79 <= fmt <= 0x94 or kind not in (KIND_BC7, KIND_BC1) or w >= 4096 or hgt >= 4096:
            skipped += 1
            continue
        bw, bh = ASTC[(fmt - 0x79) % 14]
        key = (h ^ (bw << 56) ^ (bh << 48) ^ storage) & M64
        recs[key] = 2 if kind == KIND_BC1 else 1   # answer + 1: BC1 = alpha 1 everywhere (or opaque), BC7 = not
    with open(out, "wb") as f:
        f.write(b"MKWAAC01")
        for k, v in recs.items():
            f.write(struct.pack("<QQ", k, v))
    print("alpha-seed: %d answers from %d index entries (%d not asked at runtime) -> %s (%d bytes)" %
          (len(recs), count, skipped, out, 8 + 16 * len(recs)))
    if len(sys.argv) > 3:
        with open(sys.argv[3], "wb") as f:
            f.write(b"MKWTKN01")
            for k, v in known.items():
                f.write(struct.pack("<QQ", k, v))
        print("alpha-seed: %d known textures (%d sharing their sample) -> %s" %
              (len(known), sum(1 for v in known.values() if v & 1), sys.argv[3]))


if __name__ == "__main__":
    main()
