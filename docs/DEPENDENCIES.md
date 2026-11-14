# Dependencies

Nothing in this table is vendored into the repository except mkw-recomp and volk (in `mkwr/`,
with their licences); paths are configured in `config/local.env`.

| Dependency | Version | Licence | How it is used | Linked into our binaries? |
|---|---|---|---|---|
| LLVM / Clang / lld (Homebrew) | Clang 23.1.3 | Apache-2.0 WITH LLVM-exception | Host compiler for the lifter; assembler and `llvm-mc` decoder oracle for lifter tests; backend of the PS5 SDK wrappers | Compiler runtime only (exception applies) |
| Apple Clang (Xcode) | 21.0.0 | Apache-2.0 WITH LLVM-exception | Builds and runs the Mac differential harness | No |
| CMake, Ninja | 4.4.3, system | BSD-3-Clause, Apache-2.0 | Build | No |
| Python 3 (stdlib only) | 3.15.0 | PSF | Test generation, tools | No |
| zstd (Homebrew) | 1.5.7 | BSD-3-Clause | `textool` and `tools/ps5/bake-textures.c` (D-103, with xxHash 0.8.3's header from `$MKW_WORK_DIR/ps5-deps`) read the RomFS's `.zs` archives; `tests/ps5_mem` links it statically (with xxHash's header from `$MKW_WORK_DIR/ps5-deps`) | No (tool and test only) |
| ps5-payload-dev/sdk (as installed by the PS5_PayloadSDK fork) | v0.42 base, fork `b83202be` | **GPL-3.0-or-later** | Toolchain for payloads and titles (CRT, libc stubs, headers) | **Yes**: payloads and titles |
| mihawk-99/PS5_Vulkan | `5b5e4fc2d80` | **GPL-3.0-or-later** | Title link recipe, app CRT, packaging/signing tool, `libc.prx` (D-007) | **Yes**: titles |
| PS5 platform layer `libps5platform.a` (the PS5_PayloadSDK fork's `platform/`) | as the fork's install | **GPL-3.0-or-later** (SPDX lines in `platform/src/*.c`) | libc functions no system module exports (heap, threads' stacks, locale, directories), bound by PS5_Vulkan's `tools/radv-link.sh` | **Yes**: titles |
| PS5_Vulkan `tooling/native/app_crt.cpp`, `app_cpp_runtime.cpp` | `5b5e4fc2d80` | **GPL-3.0-or-later** (SPDX lines; BlackBearReloaded, Mihawk-99) | The title's start-up code and C++ runtime glue, the first objects of the link (`tools/ps5/build-mkwr.sh`) | **Yes**: titles |
| PS5_Vulkan `runtime/libc.prx` | `5b5e4fc2d80` | **GPL-3.0-or-later** (`runtime/README.md`: generated stubs and loader metadata, no Sony code) | The C library companion module the console's loader expects | Shipped beside the title (`sce_module/`) |
| libunwind (from the payload SDK), Clang builtins `libclang_rt.builtins-x86_64.a` (the build container's Clang) | as in the SDK / container | Apache-2.0 WITH LLVM-exception | Unwinding for RADV's ACO (C++); `__emutls_get_address` (`radv-link.sh`) | Yes: titles |
| zlib (Mesa's meson subproject, inside the RADV archive) | 1.3.2 | zlib | RADV's shader cache compression (PS5_Vulkan `tools/build-radv.sh`: `-Dzlib=enabled --force-fallback-for=zlib`) | Yes: titles |
| mihawk-99/PS5_Mesa (RADV, PS5 winsys) | `7b59ef27c1b` (Mesa 26.2.0) | MIT | The Vulkan driver, linked into titles | Yes: titles |
| Vulkan headers (from PS5_Mesa) | 1.4.354 | Apache-2.0 OR MIT | Headers for capdump; parsed by `capdump_decode.py` | Headers only |
| Debian trixie packages (container image) | trixie | various (GPL/LGPL/MIT toolchain packages) | Build environment for titles only | No |
| SPIRV-Tools `spirv-val` (Homebrew) | v2026.3 | Apache-2.0 | Validates translated shaders in the `shader-*` tests | No (command-line tool) |
| **mkw-recomp** (adriadam10/mkw-recomp), in `mkwr/` | `e3f3b99` | MIT (its parts from totk-pc-recomp, MacNativeGames, LAS Recomp keep their `LICENSE.*`) | The base of the port since D-054: generator, runtime, shader translator; vendored with its licences (`mkwr/UPSTREAM.md`) | **Yes**: the title |
| volk (zeux/volk), in `mkwr/runtime/third_party/volk` | `b8f91c0` (header 368) | MIT | Vulkan entry points from RADV's ICD on the PS5 | Yes: the title |
| NVN API header `mkwr/runtime/gfx/nvn/procs/nvn.h` (h1k421, inside mkw-recomp) | 2020 | MIT (notice at the top of the file) | NVN types and enums the runtime implements; its comment says they were reconstructed from another title's debug information | Yes: the title |
| Block-linear layout maths in `mkwr/runtime/gfx/nvn/tex/nvn_tex.c` (deko3d by fincs, via MacNativeGames) | as vendored upstream | zlib (deko3d, notice reproduced in the file) and MIT (MacNativeGames) | Texture storage sizes and offsets | Yes: the title |
| AMD FidelityFX FSR 1 (`mkwr/runtime/shaders/ffx`, inside mkw-recomp) | as vendored upstream | MIT (`LICENSE.txt`) | Upscaling shaders, compiled into `mkwr/runtime/gfx/vk/spv/fsr_*_spv.h` | Yes: the title |
| Roboto Medium (`mkwr/runtime/ui/fonts`, inside mkw-recomp) | as vendored upstream | Apache-2.0 (`LICENSE-Roboto.txt`) | The in-game menu's font | Yes: the title |
| DocumentSASS, nvsass-disassembler (inside mkw-recomp's `sm86/`) | as vendored upstream | MIT (`LICENSE.DocumentSASS`, `LICENSE.nvsass-disassembler`) | Parts of the offline SM86 decoder and spec builder (`mkwr/sm86`, build time only) | No (tools) |
| Item ids of `mkwr/runtime/core/hacks/unlock_ids.c` (Ca1nM/mario-kart-world-save-editor `mkw_ids.py` at `b12cbe6`) | b12cbe6 | MIT (as upstream cites it; no licence file kept beside it: see docs/CLEAN_REPO.md) | The "unlock everything" setting | Yes: the title |
| e7d/gamepad-viewer DualSense template (read as data, `tools/ps5/LICENSE.gamepad-viewer`) | `5635529` | MIT | Outlines traced into `tools/ps5/pad_art.swift` (numbers only) | No (our drawing) |
| stb_image (nothings/stb, `mkwr/runtime/third_party/stb`, inside mkw-recomp) | 2.30 @ `048d2aa5` | MIT or public domain (the end of `stb_image.h`) | Decodes the Mods page's preview pictures (JPEG, PNG) on the start screen | Linux/Windows start screen; the PS5 has none (`launcher_ps5.c`) |
| NXFormat reader (fab918/nxformat, `mkwr/runtime/third_party/nxformat`, inside mkw-recomp) | `208b815` | MIT (`LICENSE`) | Reads `.nx` dump archives (`sdk/fs/nx.cpp`) | Yes: the title |
| Frame generation from NotRexed/SkyboundTotk (`mkwr/runtime/gfx/vk/device/vk_framegen.c`, `mkwr/runtime/shaders/fg_*.comp`, inside mkw-recomp) | `a4495f9` | MIT (`mkwr/THIRD_PARTY_NOTICES`) | `MKW_FRAMEGEN` (off on the PS5, D-135) | Yes: the title |
| Code ported inside mkw-recomp from LAS Recomp, MacNativeGames, d2r-mobile, SavageWindRecomp, nxnative, mkw-neo, Ryujinx.Audio, switch2-mod-merger, AMD display-library | as each file's header gives | MIT (`mkwr/THIRD_PARTY_NOTICES`) | Lifter, runtime, audio, NVN, menu, input; each file names its source | Yes: the title (the mod merger and ADL declarations are not in the PS5 build) |
| Dear ImGui, bc7enc (inside mkw-recomp) | as vendored upstream | MIT | The in-game menu; BC7 encoding; bc7enc also in the texture baker (`tools/ps5/bake-textures-bc.cpp` includes `bc7enc.cpp` for its encoder and tables, D-103) | Yes: the title; the baker (a Mac tool, not distributed) |
| Vulkan Memory Allocator | 3.4.0 (`$MKW_WORK_DIR/mkwr/vma`) | MIT | mkw-recomp's GPU memory | Yes: the title (header-only) |
| Vulkan headers (`$MKW_WORK_DIR/vk-include`) | 1.4.357 | Apache-2.0 OR MIT | mkw-recomp's runtime on the PS5 | Headers only |
| zstd, xxHash, Opus, libvpx (VP9 decoder) | 1.5.7, 0.8.3, 1.5.2, 1.15.2 | BSD-3, BSD-2, BSD-3, BSD-3 | Built for the PS5 by `tools/ps5/deps-mkwr.sh` into `$MKW_WORK_DIR/ps5-deps` (not in the repository) | Yes: the title |
| libc++, libc++abi (from the payload SDK) | as in the SDK | Apache-2.0 WITH LLVM-exception | The runtime's C++ (menu, VMA) | Yes: the title |
| FFmpeg (Homebrew, with libx264) | 9.0.2 | LGPL-2.1+ / GPL-2+ with x264 (run as a program, not linked) | `tools/ps5/video_demux.py` turns MKW_VIDEO's stream into an mp4; `tests/vk_jpeg/run.sh` checks the JPEG encoder (D-079). The JPEG encoder itself (`vk_jpeg.c`) is ours, no third-party code | No (tools) |
| BLAKE3 (from PS5_Mesa `src/util/blake3`) | 1.8.2 | CC0-1.0 OR Apache-2.0 | Compiled on the Mac with `tools/ps5/pipeline-seed-tool.c` into `$MKW_WORK_DIR/tools` (D-102): RADV's pipeline cache UUID for a Mesa revision, to tell a stale pipeline cache seed | No (tool) |
| shaderc `glslc`, SPIRV-Tools (Homebrew) | as installed | Apache-2.0 | mkw-recomp's offline shader translation (`tools/shaders/translate.py`) | No (tools) |
| CUDA 12.8 `nvdisasm` (NVIDIA, fetched by `sm86/spec/spec.py`) | 12.8 | NVIDIA EULA: fetched to `$MKW_WORK_DIR/mkwr/nvidia`, run in an x86-64 container, never distributed | Builds the SM86 instruction spec the translator decodes with | No |
| macOS `mkfile`, `hdiutil`, `newfs_exfat`, `diskutil`, `sips` | as in macOS | Apple (system tools) | `tools/ps5/make-pkg.sh` makes the exFAT image ShadowMountPlus mounts (docs/PS5_PKG.md); `sips` also encodes `tools/ps5/pad_art.swift`'s pictures to ASTC 4x4 | No |
| Swift compiler and Core Graphics / ImageIO (Xcode command line tools, macOS) | Swift 6.4.2 | Apple (system tools and frameworks) | `tools/ps5/pad_art.swift` draws the DualSense guide pictures (D-073), compiled and run by `build-mkwr.sh` | No (tool only) |
| UFS2Tool (SvenGDK/UFS2Tool) | `b5307a60` (as PS5_Vulkan pins it) | BSD-2-Clause | `make-pkg.sh --format ffpkg`: source in `$MKW_WORK_DIR/tools/UFS2Tool`, built by `tools/ps5/setup-pkgtool.sh ffpkg` into `$MKW_WORK_DIR/tools/UFS2Tool-bin` (user's OK for the download, 2026-11-11) | No |
| DokanNet, LTRData.Extensions (NuGet, UFS2Tool's dependencies) | 2.3.0.3, as UFS2Tool pins | MIT | Restored by the UFS2Tool build into `$MKW_WORK_DIR/tools/nuget`; DokanNet is UFS2Tool's Windows mount support, unused here | No |
| .NET 10 SDK (Microsoft, user-local) | 10.0.404 (runtime 10.0.15), osx-arm64 | MIT (runtime and SDK; some Windows-only parts have their own terms) | Builds and runs UFS2Tool; installed by Microsoft's `dotnet-install.sh` (sha256 `082f7685...6eb2e`, recorded in `setup-pkgtool.sh`) into `$MKW_WORK_DIR/tools/dotnet`, no PATH change | No |
| ps5upload package crates (phantomptr/ps5upload `engine/crates/ps5upload-fpkg`, `ps5upload-pkg`) | `51660dbe` (main after v12.4.8) | **GPL-3.0-or-later** | `make-pkg.sh --format pkg`: sparse checkout in `$MKW_WORK_DIR/tools/ps5upload`, built with Rust by `setup-pkgtool.sh pkg` into `$MKW_WORK_DIR/tools/ps5upload-fpkg/bin` (`fpkg_build`, `fpkg_verify`, `tree_extract`); its crates.io dependencies (aes, sha2, sha3, hmac, flate2/zlib-rs, libdeflater, lz4_flex, num-bigint, toml, serde, blake3, ...: MIT/Apache-2.0/BSD/Zlib) go to `$MKW_WORK_DIR/tools/cargo-home`. Carries the publicly circulated fPKG key material (public RSA modulus, format constants) in `src/keys.rs`. **Not built yet: needs the user's go-ahead** (docs/PS5_PKG.md) | No (a tool; its output is our package) |
| Console runtime: elfldr, klogsrv, ftpsrv (ps5-payload-dev), ps5vkctl (PS5_Vulkan), etaHEN 2.5B + kstuff, ShadowMountPlus v1.6beta9 | as on the console | GPL-3.0 (elfldr, ftpsrv, klogsrv, ps5vkctl); etaHEN, ShadowMountPlus: not checked | Run on the console; we only send them | No |
| 7-Zip `7zz` (optional, user-installed) | as installed | LGPL-2.1+ (run as a program) | `tools/pkgbuilder/dump.py` unpacks `.7z` dumps | No |
| Docker image `python:3.14-slim` (+ Debian gcc) | 3.14 | PSF, GPL (toolchain packages) | `tools/pkgbuilder/build.sh` stage spec: runs `sm86/spec/spec.py` (nvdisasm) under x86-64 emulation | No |
| Vulkan-Headers (KhronosGroup) fetched to `$MKW_WORK_DIR/vk-include` | v1.4.357 | Apache-2.0 OR MIT | the deps stage fetches it when missing (same headers as the row above) | Headers only |

## Licence (decided, D-138)

The PS5 payload SDK and PS5_Vulkan are GPL-3.0-or-later, and both are linked into every binary
we build for the console, so a binary given to anyone would be GPL-3.0 as a whole. The repository's
own code is GPL-3.0-or-later (`LICENSE`, D-138); every dependency above is GPL-3.0-compatible
(MIT, BSD, zlib, ISC, Apache-2.0, public domain; zstd used under BSD). The inventory and the
reasoning: `docs/LICENSING.md`.

## Not copied

No code from Eden, Eglantine, EglantinePS5, Ryujinx/yuzu, LASRecomp, EoWRecomp, N64Recomp,
nxnative or OunceCake is in this repository outside `mkwr/` (mkw-recomp's own borrowings keep their
licences inside `mkwr/`, in `mkwr/THIRD_PARTY_NOTICES` or beside the code). Since D-138, code under
a GPL-3.0-compatible licence (GPL-3.0, GPL-2.0-or-later, LGPL, MIT, BSD, zlib, Apache-2.0, ...) may
be taken with its copyright notice and licence kept and a REFERENCES.md line; GPL-2.0-only code,
code without a licence or "all rights reserved", and anything from Nintendo, Sony or NVIDIA never
(CLAUDE.md).
