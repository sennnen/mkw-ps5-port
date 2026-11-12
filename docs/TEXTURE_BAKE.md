# Baked textures: ASTC transcoded at build time (MKW_TEX_BAKED, D-103)

The PS5 has no ASTC. Today every ASTC texture is decoded on the GPU as it is uploaded (`vk_astc.c`) and, over
256x256, encoded again as BC7 mode 6 or BC1 on the GPU (`bc7_encode.comp`, `bc1_encode.comp`); small ones and the UI
stay RGBA8 (D-078). Scene loads burst at 50-70 M texels/s and frames of 500-770 ms were put on these bursts. The bake does
the same work once, on the Mac, with better encoders, and the runtime copies the result into the image.

All numbers are from the 1.0.0 RomFS on this Mac (tools/ps5/bake-textures.sh, 12/11/2026). The console side is
**UNVERIFIED** until the run in "Console check" passes.

## What the RomFS holds

`bake-textures.sh scan` (12 s, 6 threads): 58 399 candidate files (`.bntx.zs`, SARC `.blarc.zs`/`.sarc.zs`, the BNTX
inside `Effect/` and `Font/`), 58 331 BNTX, **88 718 textures**: 59 802 ASTC, 11 010 BC (6.0 GiB, uploaded as they are),
17 906 other (11.9 GiB: RGBA, R8, ...). Of the ASTC ones 2 729 are duplicates (one storage in several files):
**57 073 distinct ASTC textures, 37.2 G texels (all levels), 10.5 GiB of ASTC**. Every one's layout (level offsets,
size) is what the runtime's `nvn_tex_layout` computes from its description: 0 differ.

The kind each gets, by `create_tex`'s rules with the PS5's defaults (`texbake_kind`, shared with the runtime):

| Kind (what the image holds) | Textures | M texels | ASTC MiB | Baked MiB raw | zstd ratio seen | Baked MiB zstd (est.) |
|---|---|---|---|---|---|---|
| RGBA8, under 256x256 | 34 582 | 570 | 517 | 2 174 | 4.0-6.4x | 340-540 |
| RGBA8, UI (one level, <= 1 M texels) | 1 987 | 333 | 477 | 1 270 | 4.7x | 270 |
| BC7 (alpha, or 4096+ a side) | 5 808 | 22 322 | 5 729 | 21 303 | 1.67-2.77x | 7 700-12 800 |
| BC1 (opaque) | 14 696 | 13 996 | 4 016 | 6 689 | 2.3-2.4x | 2 750-2 950 |
| **all** | **57 073** | **37 222** | **10 738** | **31 436** | | **~11-16.5 GiB** |

The zstd ratios come from a 1 % sample (every 100th file: BC7 1.67x) and `Stage_FirstCircuit` (one course; which one in the game is not checked) plus all of `Layout/`
(BC7 2.77x); plan with the upper figure, **~16 GiB**.

Not baked (keep the GPU path): textures the game makes or fills itself (render targets, sparse terrain arrays filled by
copies, the glyph caches, generated maps), storage that differs from the file (none expected for ASTC), and the
controller guide pictures when `MKW_PS5_PAD_ART` replaces them.

## The pack (texbake.pak)

One file, beside `romfs.img` (`/data/mkw/game` for the package, `/data/homebrew/PPSA99203/game` for the development
title; else `<exe dir>/game`, or `MKW_TEX_BAKED=<path>`). Format in
`mkwr/runtime/gfx/vk/tex/vk_texbake.h`: blobs, then a sorted index of 48-byte entries, then a 32-byte footer.

- **Key**: the XXH3-64 of the texture's storage over its runtime size (`t->L.size`), the hash `MKW_TEX_HASH` takes
  anyway before the first upload, so a lookup costs a binary search. The entry also carries the NVN format, size,
  levels, layers and kind; the runtime takes it only when all match the image it made. One storage may have entries for
  several shapes.
- **Blob**: the upload's regions in its order (levels, then layers), each cut into zstd frames of whole block rows of at
  most 2 MiB (a 3D level: one frame), then the frame table. A frame is one `VkBufferImageCopy`; the upload reads and
  decodes frames in chunks of at most `MKW_STAGING_MAX_MIB` (32 on the PS5), so no texture needs more staging than
  today's banded path. Chunks of 4 MiB or more decode on 4 threads.
- **Kinds**: exactly what the runtime makes (BC7, BC1, RGBA8), so texture memory is the same as today. RGBA8 entries
  are the ASTC decode itself (the runtime's `astc_decode_ldr`, bit-exact with the GPU decoder).

## Quality

Every BC block is encoded twice, by the offline encoder and by a C port of the runtime's GPU encoder, and the one with
the smaller squared error against the decoded ASTC texels is kept: **a baked texture is never worse than today's**, by
construction, per block. Offline encoders: BC7 `bc7enc.cpp` (already in the tree, MIT / public domain; modes 1, 5, 6, 7,
all partitions, uber level 4, linear weights); BC1 ours (the runtime's endpoints, least-squares iterations from them
and from the bounding box, the three-colour mode, a solid block).

PSNR per texture against the ASTC decode (all levels; `--psnr` writes one line per texture):

| Set | BC7: baked / runtime encoder | BC1: baked / runtime | Worst baked | Textures worse than the runtime |
|---|---|---|---|---|
| `Stage_FirstCircuit` + `Layout/` (180 BC) | 47.65 / 43.93 dB (+3.7 mean, +0.14 least) | 39.49 / 39.14 dB (+0.35, +0.03 least) | 30.69 dB (BC1, `Stage_FirstCircuit_A_Far_Body_Mix`; runtime 30.43) | 0 |
| 1 % sample (201 BC) | | | 25.90 dB (BC1, a baked-light tile `RBake_..._X04_Z11_d0_t0.min`; runtime 25.63) | 0 |

BC1 gains little: four colours on a line is the limit, and the runtime's endpoints were already decent. The worst
textures are packed-channel maps ("Mix") and baked light kept as BC1 by today's rule; baking them as BC7 instead would
cost twice the memory (not done: same memory as today).

RGBA8 as BC7 (memory): the 4 183 RGBA8 textures of `Layout/` would average 42.3 dB as offline BC7 (39.1 with the
runtime's), only 458 reach 50 dB and the worst is 14.9 dB (a wave mask): kept RGBA8, as D-078 decided. All of the
RomFS's RGBA8 ASTC is 3.4 GiB as RGBA8 against 0.88 GiB as BC7; resident in one Grand Prix it was 351 MiB (gpe0): a
gated option (BC7 only where it reaches 50 dB) would save part of that; not built.

## Cost

- **Bake**: ~1-1.5 h on this Mac at 8 threads (measured: 11-19 M texels/s, BC7 dominating; 37 G texels), plus a
  10-s pre-pass. Memory ~300 MB (one texture level as RGBA8 at a time; 256 MiB for an 8192x8192 level). Incremental:
  sources finished are listed in `texbake.pak.done` and skipped; the index is rewritten every minute, so an interrupted
  bake goes on where it stopped. A change of the baker's sources starts again (the builder's key).
- **Disk**: ~16 GiB in `$MKW_WORK_DIR/texbake` and the same on the console's `/data/mkw/game`. The data stage's copy
  is an APFS clone (no new disk on the Mac). This Mac has ~4 GiB free: **the full bake does not fit now**.
- **Console**: the upload reads zstd and decodes on the CPU (1-2 GB/s a thread) instead of the GPU's ASTC decode and
  BC encode; a menu load of ~1 GiB decoded is ~0.3-0.5 s of CPU on 4 threads (UNVERIFIED on the PS5).

## Part B: the "never changes" knowledge (MKW_TEX_BAKED_STATIC)

The runtime hashes texture storage to see CPU writes (no write watch on the PS5): 99.9 % of hashes find it unchanged
(D-075 backs them off, D-078 keeps an exact set for what the CPU rewrites). From the code, the textures the CPU rewrites
are glyph caches and generated maps (linear or plain formats), never ASTC from the RomFS. So an image whose last upload
came from the bake holds file data. What can still change its storage: the game loading another texture into the same
memory (a course change reuses pools), or freeing it for something else. There is no hook on the NVN texture object
being initialised again inside our scope, so the check stays, but cheaper: a due check (the same cadence as today)
hashes **a 4 KiB sample (64 pieces of 64 bytes spread over the storage)** instead of all of it; equal, the check counts
as unchanged ("checks skipped as baked-static" in the 5-s `vk: texture hash:` line); different, the full hash runs as
before and a re-upload follows.

Is the sample enough? The baker checks it on the whole RomFS: among the 57 073 distinct ASTC textures, **230 share their
shape and sample with another of other content** (variants that differ in a small area). The bake flags those
(`TEXBAKE_F_SAMPLE_AMBIGUOUS`) and they keep the full hash. For the rest, a swap to any other texture of the RomFS of the
same shape changes the sample, by the check. WriteTexels, the take-back after a release (D-094) and the CPU-rewritten
set (D-078) always hash all of it. `MKW_TEX_BAKED_STATIC=0` off, `=2` no check at all (not recommended).

## Use

```
tools/ps5/bake-textures.sh scan                      # the numbers above, nothing written
tools/ps5/bake-textures.sh bake [--filter S]... [--psnr TSV] [--out PAK]   # default $MKW_WORK_DIR/texbake/texbake.pak
tools/ps5/bake-textures.sh verify [--out PAK]        # read back as the runtime reads it
./build-ps5-pkg.sh --with-data --with-textures       # stage "textures": bake, verify, clone to out/data/texbake.pak
```

On the console: `texbake.pak` in `/data/mkw/game` and `MKW_TEX_BAKED=1` in `env.txt` (default off until the console
check passes). Log lines: `vk: baked textures: N in <path>` at the first ASTC upload; `vk: baked textures: N uploads
from the bake so far` at 1, 2, 4, ...; every 5 s `vk: baked textures in 5 s: ... uploads from the bake, ... ASTC
uploads not in it, ... of another shape or kind, ... failed; ... storage checks of baked images by a sample`; the first
16 misses with their shape and hash.

## Console check (not run)

A trial pack of `Stage_FirstCircuit` and all of `Layout/` (4 473 textures, 433 MiB) is at
`$MKW_WORK_DIR/texbake/trial/texbake.pak`. Steps in D-103.

## Risks

- **The key**: that a texture's storage in memory is its BNTX data byte for byte over `L.size` (the game maps the
  file's data block as the texture pool memory; `pad_art.c`'s level-0 hashes taken from the RomFS matched at run time:
  run pad1, D-068).
  If not, every lookup misses (the 5-s line shows it) and nothing changes on screen.
- Textures the game creates from a BNTX with another description (fewer levels, another format view) miss: counted as
  "of another shape or kind".
- The CPU decode of big bursts on the replay thread (the GPU path cost the CPU little): watch the frame times at loads.
- Disk: 16 GiB on the console's data partition.
