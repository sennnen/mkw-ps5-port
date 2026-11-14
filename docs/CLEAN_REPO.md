# A clean repository

What this repository holds, why each part is ours or licensed, what is made from the owner's copy of the game at
build time (and where it lives), what the builder does and does not do, and the questions left for the owner. This is
an engineering record, not legal advice: it states facts about the tree and marks the places where a judgement is
needed. Audit of 2026-11-12, D-104.

## The rule

Only our own code and documents and properly licensed third-party code are committed. Everything that comes from the
game is produced on the owner's machine, from the owner's own copy, when the build runs, and stays outside the
repository (`MKW_DUMP_DIR` for the dump, `MKW_WORK_DIR` for everything made from it, both in `config/local.env`, which
is gitignored).

## What is in the repository

About 780 tracked files, all text except one font. No file over 1 MiB (the largest: Dear ImGui's `imgui.cpp`, 0.9 MB). No
pictures, audio, video, archives, executables or databases are tracked, now or in any past commit.

| Part | What | Whose |
|---|---|---|
| `recomp/`, `runtime/`, `gfx/`, `platform/`, `payloads/`, `titles/`, `tools/`, `tests/`, `docs/`, `config/local.env.example`, `CMakeLists.txt`, `build-ps5-pkg.sh` | the first lifter and runtime, the shader and texture libraries, the PS5 platform, test titles, the console loop, the package builder, documents | ours, GPL-3.0-or-later (`LICENSE`, D-138) |
| `mkwr/` | adriadam10/mkw-recomp at `e3f3b99` (`mkwr/UPSTREAM.md`), MIT (`mkwr/LICENSE`), plus our PS5 files listed in `UPSTREAM.md` | upstream (MIT) and ours (GPL-3.0-or-later); code upstream took from other MIT projects: `mkwr/THIRD_PARTY_NOTICES` |
| `mkwr/recomp/LICENSE.totk-pc-recomp`, `mkwr/runtime/LICENSE.totk-pc-recomp` | parts upstream took from totk-pc-recomp | MIT, notice kept |
| `mkwr/runtime/third_party/imgui`, `volk`, `bc7enc` | Dear ImGui 1.91.9, volk `b8f91c0`, bc7enc_rdo `b9438627` | MIT, each with its licence file |
| `mkwr/runtime/shaders/ffx` | AMD FidelityFX FSR 1 | MIT (`LICENSE.txt`) |
| `mkwr/runtime/gfx/vk/spv/*_spv.h` | SPIR-V compiled from upstream's own shaders in `mkwr/runtime/shaders` (the source's sha256 is in each header) | upstream / AMD, MIT |
| `mkwr/runtime/ui/fonts/Roboto-Medium.ttf` | the menu font, the only binary file | Apache-2.0 (`LICENSE-Roboto.txt`) |
| `mkwr/runtime/gfx/nvn/procs/nvn.h` | NVN API types and enums | h1k421, MIT (notice at the top of the file) |
| `mkwr/runtime/gfx/nvn/tex/nvn_tex.c` | block-linear layout maths | deko3d (fincs, zlib, notice reproduced) via MacNativeGames (MIT) |
| `mkwr/sm86/decode`, `mkwr/sm86/spec` | parts of the offline shader decoder | DocumentSASS, nvsass-disassembler, MIT (`LICENSE.*`) |
| `tools/ps5/pad_art.swift` | our DualSense drawing; outlines traced (as numbers) from e7d/gamepad-viewer's template | ours; reference MIT (`tools/ps5/LICENSE.gamepad-viewer`) |
| `runtime/nvn_vk.c` | four debug fragment shaders as SPIR-V words, compiled from the GLSL in the comments above them | ours |

Every dependency, vendored or not, is in `docs/DEPENDENCIES.md` with its licence. Projects read for facts are in
`docs/REFERENCES.md`: links and short descriptions, no code. A line-by-line comparison of our tree with the GPL
projects cloned locally (EglantinePS5, Hookshot, echora, eden-nx2 notes; 2026-11-12) found no copied code: the two real
overlaps, `nvn.h` (486 lines, with Hookshot) and `nvn_tex.c` (48 lines), are the MIT and zlib sources above, which
both projects took from the same origin. Projects REFERENCES.md lists as read for field layouts only (shadPS4,
PS5_RetroArch, Linux `hid-playstation.c`, the payload SDK's samples) were not on this machine and were not compared.

## What is made at build time, from the owner's copy

The owner's dump (`MKW_DUMP_DIR`, a decrypted `exefs/` + `romfs/`) is read, never copied into the repository. The
builder (`./build-ps5-pkg.sh`, `docs/BUILD.md`) writes everything it makes under `MKW_WORK_DIR`:

| Made | From | Where |
|---|---|---|
| lifted C of the game's code | the ExeFS (`mkwr/recomp/gen.py`) | `$MKW_WORK_DIR/mkwr/generated`; its objects in `mkwr/build/obj-ps5` (gitignored) |
| SPIR-V of the game's 11,561 shader programs | the RomFS's shader archives | `$MKW_WORK_DIR/mkwr/shaders`, `$MKW_WORK_DIR/mkwr/spirv` |
| home-screen art (icon, background) | the RomFS's title logo and menu pictures (`tools/ps5/make-art.sh`) | `$MKW_WORK_DIR/mkwr/art` |
| the home-screen name | `MKW_TITLE_NAME`, else the dump's control data (`tools/pkgbuilder/title_name.py`), else the neutral default in `titles/mkw/param.json` | the title's `sce_sys/param.json` |
| baked textures, pipeline cache seed, ASTC alpha seed/cache (`astc-alpha*`) | the RomFS; a console's cache | `$MKW_WORK_DIR/texbake`, `$MKW_WORK_DIR/mkwr/pipelines`, the title's game/ |
| the RomFS image, the package | the dump; all of the above | `$MKW_WORK_DIR/pkgbuilder/out` |
| NVIDIA's SM86 instruction spec | CUDA 12.8 `nvdisasm`, fetched from NVIDIA (sha256-pinned), run in a container | `$MKW_WORK_DIR/mkwr/nvidia` |

The `.gitignore` and `tools/pkgbuilder/check-clean.sh` keep all of it out of commits.

## What the builder does and does not do

- It takes **decrypted dumps only**: `exefs/` + `romfs/` folders, a RomFS image, a decrypted ExeFS PFS0, or a zip, tar
  or 7z of these. NSP, XCI, NCA, NSZ and XCZ containers are recognised by their bytes only to say "this is a container:
  provide a decrypted dump"; the builder stops there.
- It **does not decrypt**, does not call any tool that decrypts, reads no keys and takes no key paths (the optional
  `MKW_HACTOOL`/`MKW_KEYS` route was removed in D-104).
- It **downloads no game content**. Its downloads are build tools and libraries at pinned versions (`docs/DEPENDENCIES.md`):
  zstd, xxHash, Opus, libvpx, VMA, Vulkan headers, NVIDIA's `nvdisasm`, and for packaging ps5upload's package crates
  (GPL-3.0, built and run as a program), UFS2Tool (BSD-2) and a user-local .NET SDK (MIT). Each goes to `MKW_WORK_DIR`;
  none is committed.
- It checks the dump is version 1.0.0 by the main module's build id prefix and the RomFS's file count, then works on it
  in place.

## Third-party licences in short

The repository's own code is GPL-3.0-or-later (`LICENSE`, D-138); the inventory and the reasoning are in
`docs/LICENSING.md`.

- MIT, BSD, zlib, Apache-2.0: the code in `mkwr/` (mkw-recomp and what it took from others), with the notices above
  and in `mkwr/THIRD_PARTY_NOTICES`.
- GPL-3.0, **linked** into the PS5 title: the PS5 payload SDK and mihawk-99/PS5_Vulkan (toolchain, CRT, link recipe).
  This matters only if a built title is ever given to anyone; our own code is GPL-3.0-or-later to match
  (`docs/LICENSING.md`). `tools/ps5/patches/ps5_vulkan-build-radv.patch` is GPL-3.0-or-later as PS5_Vulkan's.
- GPL and LGPL tools **run as separate programs**, not linked and not copied: ps5upload's package crates, FFmpeg, 7-Zip,
  the console-side homebrew (elfldr, ftpsrv, klogsrv, ps5vkctl).
- NVIDIA's EULA: `nvdisasm`, fetched at build time on the owner's machine, never distributed.

## The guard

- `tools/pkgbuilder/check-clean.sh [tree|staged|history]` (`check_clean.py`). Never allowed, allowlist or not: dump
  containers and game executables (NSO, NRO, PFS0, HFS0, NCA, XCI, NPDM, RomFS), game asset formats (BNTX, BFRES, SARC,
  Yaz0, zstd, BARS, BWAV, BFSTM, ...), SPIR-V files, GPU textures (ASTC, KTX, DDS), packages and disk images, ELF,
  Mach-O, PE and SELF binaries, SQLite, lifted C, key material (hactool-style key lines, title keys, private keys,
  certificates, access tokens), and forbidden names and folders (`romfs/`, `exefs/`, `generated/`, `logs/`, `dump/`,
  `pipeline-cache.*`, ...). Allowed only for paths in `tools/pkgbuilder/clean-allow.txt`, each with its reason: any
  binary file, files over 2 MiB, pictures over 32 KiB, fonts, audio and video, SPIR-V embedded as text. A warning
  (not a failure) names text files with over 1000 32-bit hex literals.
- `tools/install-hooks.sh`: installs it as `.git/hooks/pre-commit` (staged content); an existing hook is kept and run
  after it.
- `tools/ci-clean.sh`: tree, the whole history and the builder's dump tests, as a CI job would.

History scan (2026-11-12, all refs, 272 commits, 2,182 blob/path pairs): **no problem found**. The only binary ever
committed is the Roboto font; no blob in the history is over 1 MiB; the two files deleted in the past
(`runtime/hwopus.c`, `tools/ps5/pad_art.py`) are our own code. No history rewrite is needed. Should the owner decide to
drop a file from every past commit anyway (for example a judgement call below), the command is, on a fresh clone and
after a backup: `git filter-repo --invert-paths --path <path>` (or `--strip-blobs-with-ids <file of blob ids>`), then
every clone must be re-made. Not run.

## Judgement calls for the owner

Facts about the game that the tree holds today, with what each is and the alternative. None is a copy of the game's
code or assets; each is a number, a name or a short excerpt the port needs.

1. **Patch sites** (`mkwr/recomp/patches-mkw.txt`, `mkwr/runtime/core/boot/patches.c`, `game.c`): ~120 addresses of
   spin loops and ~30 patch sites, each with the 32-bit instruction word expected at the site and the word put there
   (~60 words in all), and ~10 guest addresses. Functional facts for interoperability with the owner's binary.
   Alternative: keep only addresses and the new words, and have the build read the expected words from the owner's
   binary (they then serve only as a version check, which the build id already does).
2. **Item ids** (`mkwr/runtime/core/hacks/unlock_ids.c`, from upstream): 1,370 32-bit ids of drivers, outfits, vehicles
   and stickers in the game data's order (Product.100), taken by upstream from Ca1nM/mario-kart-world-save-editor (MIT;
   no licence file beside it). The largest table of game data in the tree; `check-clean.sh` warns on it. Alternative:
   generate it at build time from the owner's RomFS, or drop the "Unlock everything" setting from the repository.
3. **NVN2 driver answers** (`mkwr/runtime/gfx/nvn/procs/nvn2_devinfo.inc`, from upstream): 170 integers read out of
   the game's bundled graphics driver (the `sdk` module) by `mkwr/tools/gpu/gen_nvn2_devinfo.py`; `nvn2_procs.inc`
   lists API names. Alternative: run the generator at build time against the owner's dump (it already exists).
4. **Symbol names** (`mkwr/tools/docs/progress.json`, `docs/RUNTIME_SURFACE.md`): the SDK functions `main` imports,
   with call counts. Names of the system's programming interface, needed to reimplement it.
5. **Internal names and identifiers**: the game's sequence node names (`TitleMenuMain`, `PartsSelectEx`, ...) in the
   input scripts `tools/ps5/race-*.txt` and `mkwr/tools/analisis/seq_nodes.py`; texture names (`GuideController_00`
   ...) with FNV-1a hashes of their pixels in `mkwr/runtime/ui/glyphs/pad_art.c`; RomFS file names in
   `tools/ps5/make-art.sh`; the 1.0.0 build id prefix and RomFS file count in `tools/pkgbuilder/dump.py`. Hashes and
   names identify content; they do not reproduce it.
6. **The title name and trademarks**: `titles/mkw/param.json` now holds a neutral default ("Native Port"); the owner's
   build takes the real name from `MKW_TITLE_NAME` in `config/local.env` (set to the game's name on this Mac, so the
   owner's package is unchanged) or from the dump's control data. The game's name still appears as a descriptive
   reference in the README, the documents, comments, the folder name `mkwr` and the content id `MKWPORT`.
7. **API reconstruction provenance**: `nvn.h` (MIT, h1k421) says its types were reconstructed from another game's
   debug information.
8. **The DualSense drawing**: traced from e7d/gamepad-viewer (MIT), whose README says its skins are largely reworked from
   gamepadviewer.com's assets (`docs/REFERENCES.md`); the controller's shape is Sony's design, drawn "in the look of the
   game's controller pictures" (colours and tag positions read as numbers). No pixel of either is in the tree.
9. **Console operational notes**: the tracked documents and scripts describe running the port on a console prepared
   for homebrew: `docs/HARDWARE.md` (elfldr, etaHEN, kstuff, ShadowMountPlus), `docs/PS5_PKG.md` (fake packages),
   `tools/ps5/up.sh` (starts them), `tools/ps5/build-mkwr.sh` (fake-signs the title with PS5_Vulkan's tool), the
   builder's closing message, and the working notes in `docs/STATE.md`, `DECISIONS.md`, `PERF_60.md` and `CLAUDE.md`.
   None holds exploit code or says how to obtain the jailbreak; they assume it. What described the jailbreak entry and
   the dumping route (two entries of `REFERENCES.md`, a line of `BUILD.md` and of `BINARY_MAP.md`) moved to
   `docs/private/CONSOLE_AND_DUMP.md`, gitignored. Moving the rest out would take the development loop's notes out of
   version control (keep a backup of `docs/private/` either way).
   Earlier entries of the append-only `DECISIONS.md` (D-081 and around) still name the dumping tool and the removed
   decryption route, and the moved lines remain in past commits; changing either means editing the log or rewriting
   history (the command above), the owner's call.
10. **Package signing material**: ps5upload's crates, fetched at build time, carry publicly circulated fPKG key
    material (`src/keys.rs`); PS5_Vulkan's tool fake-signs the title. Neither is in the repository; the scripts fetch
    and run them.
11. **Pins**: the library tarballs (`tools/ps5/deps-mkwr.sh`), VMA and the Vulkan headers are pinned by version tag, not
    by sha256 (NVIDIA's tools and .NET's installer are sha256-pinned; git sources by commit).
