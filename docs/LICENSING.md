# Licensing

Which licence the repository's own code carries and why: every licence in play, with where it was read, what links
with what, the options, the recommendation, and what was applied. Research of 2026-11-14; the owner chose
GPL-3.0-or-later the same day (D-138, section 4). This is an engineering record, not legal advice: it states facts
about the trees and marks where a judgement is needed.

## In short

**Applied (D-138): GPL-3.0-or-later for everything the repository's authors wrote**, including the PS5 files and
changes inside `mkwr/`. Upstream's files in `mkwr/` stay MIT and every third-party file keeps its own licence.

- Every console binary we build already links GPL-3.0-or-later code (the payload SDK, its platform layer,
  PS5_Vulkan's CRT and `libc.prx`), with no linking exception. A copy given to anyone would have to be GPL-3.0 as a
  whole, so our code has to be GPL-3.0-compatible whatever we pick. GPL-3.0-or-later says that plainly.
- The repository already holds GPL-3.0-derived material: `tools/ps5/patches/ps5_vulkan-build-radv.patch` is a
  modified excerpt of PS5_Vulkan's `tools/build-radv.sh`.
- Everything else linked into the title or the payloads is MIT, BSD, zlib, ISC, Apache-2.0 (with or without the
  LLVM exception) or public domain. All of these can go into a GPL-3.0 work. **No GPL-2.0-only code is in the
  repository or linked into a console binary.**
- The cost: mkw-recomp (MIT, which takes code from MIT projects only) could not take our code from this repository
  as it stands. The owner can still send any change they wrote to upstream under MIT, because they hold its copyright.

## 1. Inventory

### 1a. In the repository (935 tracked files)

| Path | What | Licence | Evidence |
|---|---|---|---|
| everything outside `mkwr/`: `recomp/`, `runtime/`, `gfx/`, `platform/`, `payloads/`, `titles/`, `tools/`, `tests/`, `docs/`, `config/`, `CMakeLists.txt`, `build-ps5-pkg.sh` | the authors' code and documents | **GPL-3.0-or-later** since D-138 (none before) | `LICENSE`, `NOTICE`; no per-file headers (section 4) |
| `mkwr/` (upstream's files) | adriadam10/mkw-recomp, merged to `8dd7801` | MIT, "Copyright (c) 2026 Adrià" | `mkwr/LICENSE`; `mkwr/UPSTREAM.md` |
| `mkwr/` PS5 files and changes (`runtime/platform/ps5*.c`, `gfx_window_ps5.c`, `swkbd_ps5.c`, `vk_pipe_delta.c`, ...; the list is in `mkwr/UPSTREAM.md`) | the authors' | **GPL-3.0-or-later** since D-138 (`UPSTREAM.md` said "MIT like the rest of the repository" before any licence existed; corrected) | each file's header says "Ours"; `ps5_sync.c` and `ps5_fs.c` build on upstream's `linux_sync.c` / `linux_fs.c` (MIT) |
| `mkwr/recomp/`, `mkwr/runtime/` parts from totk-pc-recomp | lifter, runtime | MIT, Valiantsin Dzerakh | `mkwr/recomp/LICENSE.totk-pc-recomp`, `mkwr/runtime/LICENSE.totk-pc-recomp` |
| `mkwr/` parts from LAS Recomp, MacNativeGames, d2r-mobile (jhaizhou), SavageWindRecomp, nxnative, mkw-neo, SkyboundTotk, Ryujinx.Audio, switch2-mod-merger | lifter, CPU, kernel, audio, NVN, Vulkan, menu, controller protocol, frame-generation shaders | MIT | copyright lines in each file's header (e.g. `mkwr/recomp/gen.py:1`, `mkwr/runtime/audio/audio_effects.c:1-5`, `mkwr/runtime/shaders/fg_luma.comp:4`); `mkwr/docs/research.md`, "Sources". The headers cite only the copyright line; the MIT texts are now in `mkwr/THIRD_PARTY_NOTICES` (D-138) |
| `mkwr/runtime/core/diag/perfmon.c` ADL declarations (Windows only) | AMD display-library | MIT, Advanced Micro Devices | the file's header, lines 14-17; `mkwr/THIRD_PARTY_NOTICES` |
| `mkwr/runtime/third_party/imgui` | Dear ImGui 1.91.9 | MIT | `LICENSE.txt` |
| `mkwr/runtime/third_party/volk` | volk `b8f91c0` | MIT | `LICENSE.md` |
| `mkwr/runtime/third_party/bc7enc` | bc7enc_rdo `b9438627` | MIT or public domain | `LICENSE` |
| `mkwr/runtime/third_party/stb` | stb_image 2.30 | MIT or public domain | end of `stb_image.h` |
| `mkwr/runtime/third_party/nxformat` | NXFormat reader | MIT | `LICENSE`, SPDX line in `nx_reader.hpp` |
| `mkwr/runtime/shaders/ffx` | AMD FidelityFX FSR 1 | MIT (AMD) | `LICENSE.txt` |
| `mkwr/runtime/ui/fonts/Roboto-Medium.ttf` | the menu font | Apache-2.0 | `LICENSE-Roboto.txt` |
| `mkwr/runtime/gfx/nvn/procs/nvn.h` | NVN API types | MIT, h1k421 | the notice at the top of the file |
| `mkwr/runtime/gfx/nvn/tex/nvn_tex.c` | block-linear maths | zlib (deko3d, fincs), via MacNativeGames (MIT) | the notice in the file (line 5, 25) |
| `mkwr/sm86/spec`, `mkwr/sm86/decode` | SASS spec and decoder parts (build-time tools) | MIT | `LICENSE.DocumentSASS`, `LICENSE.nvsass-disassembler` |
| `mkwr/runtime/core/hacks/unlock_ids.c` | item ids | MIT (Ca1nM save editor, as upstream cites it) | `docs/CLEAN_REPO.md`, judgement call 2 |
| `tools/ps5/pad_art.swift` | our drawing, outlines traced as numbers | ours; reference MIT | `tools/ps5/LICENSE.gamepad-viewer` |
| `tools/ps5/patches/ps5_mesa-*.patch` (3) | our changes to PS5_Mesa's WSI and winsys | ours, offered under MIT like the files they change (`tools/ps5/patches/README.md`) | the patched files say `SPDX-License-Identifier: MIT` (`src/vulkan/wsi/wsi_common_videoout.c`, `src/amd/vulkan/winsys/ps5/*`) |
| `tools/ps5/patches/ps5_vulkan-build-radv.patch` | our change to PS5_Vulkan's `tools/build-radv.sh`, with its context lines | **GPL-3.0-or-later** (a modified excerpt of a GPL-3.0-or-later file) | PS5_Vulkan `NOTICE.md`, "This project's own code"; `LICENSE` |
| `tools/ps5/build-title.sh`, `build-mkwr.sh`, `build-mkw.sh` | the title link, which "follows PS5_Vulkan's tools/build-radv-title.sh and tools/radv-link.sh" (`build-title.sh:4`) | ours; the recipe is GPL-3.0-or-later upstream | judgement: mostly a list of linker inputs and flags, which has thin protection; under GPL it is not a question |

Two more things are in the repository, documented in `docs/CLEAN_REPO.md` (judgement calls 1-5): facts about the
game (patch sites, item ids, driver answers, names). They are not under any licence of ours and no licence fixes
them; they stand or fall as interoperability facts.

### 1b. Linked into the console binaries, not in the repository

The title link is in `tools/ps5/build-mkwr.sh` (lines 55-80) and PS5_Vulkan's `tools/radv-link.sh`. The payloads
are built with the SDK's `prospero-clang` (`payloads/Makefile`), which links the SDK's CRT and libc.

| Component | Licence | Linked into | Evidence |
|---|---|---|---|
| ps5-payload-dev/sdk v0.42 (CRT, libc wrappers, Sony library stubs) and the PS5_PayloadSDK fork over it (`PS5_SDK_FORK_DIR`, local `b5efad5`) | **GPL-3.0-or-later**; `include/freebsd` and FreeBSD-derived libc files BSD | payloads (CRT, `libc.a`); title (stub `.so` files, `libc++` from the SDK) | fork `LICENSE` (GPLv3 text), `README.md` "License"; headers such as `crt/crt.c`, `include/ps5/kernel.h` ("either version 3, or (at your option) any later version"). No linking or runtime exception anywhere in either tree (searched) |
| `libps5platform.a` (the fork's `platform/`) | **GPL-3.0-or-later** (Mihawk; one file from BlackBearReloaded) | title (`radv-link.sh`, in the link group) | `platform/src/*.c`: 25 files with `SPDX-License-Identifier: GPL-3.0-or-later` |
| PS5_Vulkan `tooling/native/app_crt.cpp`, `app_cpp_runtime.cpp` (`PS5_VULKAN_DIR`, local `7d5642e` = `5b5e4fc` plus our patch) | **GPL-3.0-or-later** (BlackBearReloaded, Mihawk-99) | title (the first objects of the link) | the file headers' SPDX lines; `NOTICE.md` |
| PS5_Vulkan `runtime/libc.prx` | **GPL-3.0-or-later**, generated stubs and loader metadata, "no Sony runtime implementation" | shipped beside the title in `sce_module/` | `runtime/README.md`, `NOTICE.md` "Independently authored runtime shim" |
| PS5_Vulkan's `ps5-native-tool` (ELF converter, fake-SELF signer) | GPL-3.0-or-later | no: run as a tool | `NOTICE.md` |
| PS5_Mesa / RADV with the PS5 winsys (`PS5_MESA_DIR`, local `f835fb546a6`) | MIT; Mesa's `licenses/` also lists Apache-2.0, BSL-1.0, GPL-1.0+, GPL-2.0-only and SGI-B-2.0 for other components | title (whole archive) | `docs/license.rst`; 791 `SPDX-License-Identifier: MIT` lines and nothing else in `src/util`, `src/amd`, `src/compiler`, `src/vulkan/runtime`; the PS5 winsys files say MIT |
| inside RADV: xxHash (`src/util/xxhash.h`), BLAKE3, SHA-1 | BSD-2-Clause; CC0-1.0 or Apache-2.0; public domain | title | the file headers |
| zlib 1.3.2 (Mesa's subproject, for the shader cache) | zlib | title (inside the RADV archive) | PS5_Vulkan `tools/build-radv.sh:100-106` (`-Dzlib=enabled --force-fallback-for=zlib`) |
| libc++, libc++abi, libunwind (from the SDK), Clang builtins (`libclang_rt.builtins-x86_64.a`) | Apache-2.0 WITH LLVM-exception | title | PS5_Vulkan `NOTICE.md`; `radv-link.sh` |
| Vulkan Memory Allocator 3.4.0 | MIT | title (header-only) | `docs/DEPENDENCIES.md` |
| zstd 1.5.7 | BSD-3-Clause OR GPL-2.0-only (dual: we take BSD) | title | `docs/DEPENDENCIES.md`; zstd's `LICENSE`/`COPYING` |
| xxHash 0.8.3, Opus 1.5.2, libvpx 1.15.2 | BSD-2, BSD-3, BSD-3 (Opus and libvpx with royalty-free patent grants) | title (`tools/ps5/deps-mkwr.sh`) | `docs/DEPENDENCIES.md` |
| Vulkan headers 1.4.357 | Apache-2.0 OR MIT | headers only | `docs/DEPENDENCIES.md` |
| the console's system libraries (libkernel, libSceVideoOut, libScePad, ...) | Sony, proprietary | imported at run time from the console's OS, not shipped | the stub `.so` files hold names only; GPL-3.0 section 1 "System Libraries" covers this kind of import (a judgement, see 2b) |

Not linked into a console binary: Mesa's Linux UAPI headers (`include/drm-uapi/dma-buf.h`, `sync_file.h`,
GPL-2.0 WITH Linux-syscall-note). Their only user, `wsi_common_drm.c`, is compiled only with libdrm, and the PS5
build turns DRM off (PS5_Mesa `meson.build:346`, `src/vulkan/wsi/meson.build:8`; read from the build files, not from
a build log).

### 1c. Read or run, never linked or copied (for the record)

- **Run as programs** (no licence effect on our code): ps5upload's package crates, LibProsperoPKG (GPL-3.0-or-later),
  FFmpeg with x264 (GPL-2+), 7-Zip (LGPL-2.1+), UFS2Tool (BSD-2), .NET (MIT), NVIDIA `nvdisasm` (EULA, never
  distributed), and on the console elfldr, klogsrv, ftpsrv, ps5vkctl, kstuff (GPL-3.0), etaHEN and ShadowMountPlus.
- **Read for facts and ideas only** (`docs/REFERENCES.md`, `mkwr/docs/research.md`), with no code copied by our
  records and by the 2026-11-12 comparison (`docs/CLEAN_REPO.md`):
  - GPL-3.0: Eden / eden-nx2, Eglantine and its forks, EglantinePS5, Hookshot, echora, Lichii, MKW-THWOMP, oboromi,
    Switch Toolbox, ShadowMountPlus, the payload SDK's samples.
  - GPL-2.0-or-later: shadPS4 (ImeDialog, SaveData, AudioOut layouts); Dolphin (an idea).
  - **GPL-2.0-only or unclear GPL-2.0**: the Linux kernel's `hid-playstation.c` (DS4 report layout), Atmosphère
    (kernel argument checks, upstream's research), AnyPS5 (SaveData layouts; "GPL-2.0" without "or later" in our
    notes).
  - No licence or "all rights reserved": NX2navi's additions, EdGlantine-PS5.
  - Specifications and data: Switchbrew (CC BY-SA), psdevwiki, libnx's enum values (ISC).

## 2. Analysis

### 2a. The GPL-3.0 SDK already decides what a shared binary must be

The title is one statically linked executable that contains GPL-3.0-or-later objects (`app_crt.o`,
`app_cpp_runtime.o`, `libps5platform.a`) beside our code, mkw-recomp, RADV and the libraries. The payloads contain
the SDK's GPL-3.0-or-later CRT and libc wrappers. Neither SDK tree has a linking exception (searched for "special
exception", "runtime library exception", "linking exception": none). So:

- A built title or payload **given to anyone** must be conveyed under GPL-3.0 as a whole: every part must be
  GPL-3.0-compatible, and the complete corresponding source (ours included) must be offered.
- **Kept to oneself** it carries no obligation: GPL-3.0 section 2 lets anyone make and run covered works they do not
  convey "without conditions". The owner's own builds are untouched by the GPL.
- **The source repository** does not have to be GPL. It has to be under a licence that lets it be combined into a
  GPL-3.0 binary: MIT, BSD, Apache-2.0, MPL-2.0, LGPL, GPL-3.0 and AGPL-3.0 all are. **GPL-2.0-only is not**, and
  neither is any licence that forbids redistribution.

The title cannot lawfully be given away anyway: it contains the game's own code, lifted to C and compiled, and
its package holds the RomFS. GPL-3.0 section 12 would also forbid conveying a GPL combination that includes
Nintendo's proprietary code. So the licence decides only what others may do with **the source**. The payloads
(`kstuffctl`, `pkginst`, `df`, `hello`, `liftcheck`) are all ours plus the SDK and could be shared, under GPL-3.0.

### 2b. Is GPL-3.0-or-later compatible with everything?

Yes, with everything in the repository and everything linked into the title and the payloads (section 1):

- MIT, BSD-2/BSD-3, zlib, ISC, public domain / CC0: permissive. They can go into GPL-3.0 if their notices are kept.
- Apache-2.0 (Roboto, Vulkan headers) and Apache-2.0 WITH LLVM-exception (libc++, libunwind, builtins): compatible
  with GPL-3.0 (FSF and Apache both say so). They are **not** compatible with GPL-2.0-only, so a GPL-2.0-only licence
  for the repository would be wrong on two counts: the SDK, and these.
- zstd is dual BSD-3 / GPL-2.0-only: we use it under BSD-3.
- Sony's system modules are imported from the console's OS at run time, not shipped. GPL-3.0's "System Libraries"
  definition (section 1) is written for that case. The SDK's authors and every PS5 homebrew project under GPL-3.0
  read it that way too (a judgement, not tested anywhere).

**No incompatibility found.** No GPL-2.0-only code is linked or copied. The GPL-2.0 material in section 1c was read,
not copied. Mesa's GPL-2.0 UAPI headers are not compiled for the PS5.

### 2c. The options

| | MIT | GPL-3.0-or-later | AGPL-3.0-or-later | MPL-2.0 |
|---|---|---|---|---|
| A shared title or payload would be | GPL-3.0 anyway (the SDK) | GPL-3.0 | AGPL/GPL-3.0 | GPL-3.0 (via MPL's secondary-licence clause) |
| Others may take our code into closed software | yes | no | no | per file: the files stay open, the rest can be closed |
| mkw-recomp (MIT; its rule: code only from MIT sources) may take our code | yes | no (the owner can still license their own patches to it under MIT) | no | no |
| Fits the GPL-3.0 patch already in the tree | needs a per-file exception | yes | yes | needs a per-file exception |
| GPL-3.0-compatible code that slips in (see 2d) | a licence conflict for the files concerned | no conflict, if its notice is added | no conflict | a conflict |
| Matches the PS5 homebrew it builds on (payload SDK, PS5_Vulkan, kstuff, ShadowMountPlus) | no | yes | close | no |
| Extra duties | none | source with any binary given away | also source for users over a network (the port serves no one over a network; upstream's LAN play is peer-to-peer) | per-file source |

AGPL-3.0 adds a network-use clause that has nothing to act on here and makes reuse a little harder. MPL-2.0 is
copyleft per file only and does not give the property the owner wants. The real choice is between MIT and
GPL-3.0-or-later.

### 2d. "It protects us if something was accidentally copied"

This is partly true. What GPL-3.0-or-later does and does not do:

- **It does:** if code under GPL-3.0, GPL-2.0-or-later, LGPL or any permissive licence ended up in the tree by
  mistake, our licence no longer conflicts with it. The tree as a whole can be shared under GPL-3.0. Under MIT the
  same mistake would leave files that are not really MIT.
- **It does not remove the duty to credit.** GPL and MIT both require the original copyright notice and licence to
  be kept, and GPL-3.0 section 5 requires modified files to say so. Code copied without its notice is a breach under
  any licence until the notice is added. The fix is the same as today: find it, add the notice and a
  `REFERENCES.md` line.
- **It does not cover GPL-2.0-only code** (the Linux kernel, Atmosphère, possibly AnyPS5). That cannot be combined
  with GPL-3.0 or with the SDK at all.
- **It does not cover code with no licence or "all rights reserved"** (NX2navi's additions, EdGlantine-PS5), and
  **nothing at all from Nintendo, Sony or NVIDIA**: the game's code, data, art or shaders; Sony SDK headers,
  libraries or documents; `nvdisasm` or its output. No licence we choose grants rights we were never given.
- **It does not shield the project from claims about its purpose** (trademarks, the game's copyright, how the
  console is prepared). A licence grants rights to others; it is not a defence.

So the real protection stays what it is today: the rule of never committing anything from the game
(`CLAUDE.md`, `.gitignore`, `tools/pkgbuilder/check-clean.sh` as the pre-commit hook, `tools/ci-clean.sh`), and
recording every source with its licence (`REFERENCES.md`, `DEPENDENCIES.md`). GPL-3.0-or-later is a modest extra
safety margin for one class of mistake: free code under GPL-3.0-compatible terms.

## 3. Recommendation

**GPL-3.0-or-later for the repository's own code** (applied, D-138), for these reasons, in order:

1. Every binary the code exists to build is GPL-3.0-or-later already through the SDK and PS5_Vulkan. Saying so in
   the licence is honest and leaves nobody guessing.
2. The tree already contains GPL-3.0-derived material (the PS5_Vulkan patch, and link scripts that follow its
   recipe). Under GPL these need no exceptions.
3. It is what the owner wants: others cannot take the port's code into closed software. It also gives the extra
   margin of 2d.
4. "-or-later", not "-only", matches the SDK and PS5_Vulkan exactly and keeps the door open to code under a later GPL.

What it costs: mkw-recomp and other MIT projects cannot copy from this repository. The owner holds the copyright to
their own changes and can offer any of them upstream under MIT as a separate grant (for example a PS5 platform file
or the depth-bias fix), as long as the change contains no third-party GPL code. If upstreaming the PS5 platform
layer becomes a goal, the files the owner wrote inside `mkwr/` could instead be dual-licensed
`MIT OR GPL-3.0-or-later`. That is not recommended now, because it complicates the rule for little gain.

The rule in `CLAUDE.md` changed from "copying GPL code would make the port GPL, so ask first" to: code under
GPL-3.0-compatible licences (GPL-3.0, GPL-2.0-or-later, LGPL, MIT, BSD, zlib, Apache-2.0, ...) may be taken with
its notice and a `REFERENCES.md` line. GPL-2.0-only code, code without a licence and anything from Nintendo, Sony or
NVIDIA never.

## 4. What was applied (D-138)

1. **`LICENSE`** at the root: the GPL-3.0 text, copied from PS5_Vulkan's `LICENSE` after checking it is the
   unmodified GNU text (sha256 `3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986`, the same as the
   COPYING of independent GNU packages such as m4, mpfr and xz installed on this Mac).
2. **`NOTICE`** at the root and the README's "Licences" section: Copyright (C) 2026 the mkw-ps5-port authors;
   GPL-3.0-or-later; `mkwr/` is mkw-recomp, MIT, with the port's changes under GPL-3.0-or-later as listed in
   `mkwr/UPSTREAM.md`; third-party files keep their own licences.
3. **No per-file headers.** Our files carry no SPDX or copyright lines; the root `LICENSE` covers them. Ours are:
   - outside `mkwr/`: `recomp/`, `runtime/`, `gfx/`, `platform/`, `payloads/`, `titles/`, `tools/` (but for
     `tools/ps5/LICENSE.gamepad-viewer`, the reference's licence, and the patches of item 4), `tests/`, `docs/`,
     `config/`, `CLAUDE.md`, `README.md`, `CMakeLists.txt`, `build-ps5-pkg.sh`, `.gitignore`;
   - inside `mkwr/`: the files `mkwr/UPSTREAM.md` lists as the port's (`runtime/platform/ps5*`,
     `runtime/platform/ps5/`, `gfx_window_ps5.c`, `input_ps5.c`, `swkbd_ps5.c`, `launcher_ps5.c`, `vk_pipe_delta.c`,
     `UPSTREAM.md`, ...) and our changes to upstream's files listed there.
   Everything else in `mkwr/` is upstream's (MIT, `mkwr/LICENSE`) or third-party under the licence beside it, in its
   header or in `mkwr/THIRD_PARTY_NOTICES`. Upstream's files we changed keep no new header: `mkwr/UPSTREAM.md`
   records the changes (the "prominent notice" of GPL-3.0 section 5a).
4. **Patches**: `tools/ps5/patches/README.md` says `ps5_vulkan-build-radv.patch` is GPL-3.0-or-later (PS5_Vulkan's)
   and the three Mesa patches are offered under MIT, like the files they change.
5. **Statements brought in line**: `README.md` "Licences"; `docs/DEPENDENCIES.md` ("Licence (decided, D-138)" and
   "Not copied"); `mkwr/UPSTREAM.md`; `docs/CLEAN_REPO.md` (the table and "Third-party licences in short"); the rule
   in `CLAUDE.md`; decision D-138 in `docs/DECISIONS.md`.
6. **Gaps closed:**
   - `mkwr/THIRD_PARTY_NOTICES`: the MIT text with the copyright lines of LAS Recomp, MacNativeGames, d2r-mobile,
     SavageWindRecomp, nxnative, mkw-neo, SkyboundTotk, Ryujinx, switch2-mod-merger and AMD's display-library, taken
     from the headers in the tree. switch2-mod-merger has no copyright line in the tree; it names its author as
     `mkwr/docs/research.md` does.
   - `docs/DEPENDENCIES.md` rows: `libps5platform.a`, `app_crt.cpp`/`app_cpp_runtime.cpp` and `libc.prx`
     (GPL-3.0-or-later), libunwind and the Clang builtins (Apache-2.0 WITH LLVM-exception), zlib inside RADV,
     stb_image, NXFormat, the SkyboundTotk frame generation and the other ported MIT code.

## Uncertain

- **Copyright in AI-written code.** Much of the owner's code was written with an AI assistant. How far such code is
  protected by copyright is unsettled (in the US, protection needs human authorship). The licence is still the right
  statement of terms, but its force, and the owner's standing as "copyright holder" for those parts, are unclear.
- **"Linking makes a derivative work"** is the FSF's reading and the common practice, not settled law everywhere.
  This document assumes it, which is the cautious side.
- **The System Libraries reading** for Sony's modules (2b) is the community's practice, not something tested.
- **AnyPS5's exact licence** (GPL-2.0-only or -or-later) and **etaHEN's licence** were not checked. Neither matters
  unless code from them is ever copied (AnyPS5) or linked (etaHEN): neither is.
- **The SDK version.** `docs/DEPENDENCIES.md` names the fork at `b83202be`; the local fork tree is at `b5efad5` and
  the installed SDK under PS5_Vulkan's `.deps` is the one the title links. Their licence terms are the same: the
  fork's `LICENSE` and headers, and v0.42's README statement.
