# Dependencies

Nothing in this table is vendored into the repository; paths are configured in
`config/local.env`.

| Dependency | Version | Licence | How it is used | Linked into our binaries? |
|---|---|---|---|---|
| LLVM / Clang / lld (Homebrew) | Clang 23.1.3 | Apache-2.0 WITH LLVM-exception | Host compiler for the lifter; assembler and `llvm-mc` decoder oracle for lifter tests; backend of the PS5 SDK wrappers | Compiler runtime only (exception applies) |
| Apple Clang (Xcode) | 21.0.0 | Apache-2.0 WITH LLVM-exception | Builds and runs the Mac differential harness | No |
| CMake, Ninja | 4.4.3, system | BSD-3-Clause, Apache-2.0 | Build | No |
| Python 3 (stdlib only) | 3.15.0 | PSF | Test generation, tools | No |
| zstd (Homebrew) | 1.5.7 | BSD-3-Clause | `textool` reads the RomFS's `.zs` archives (gfx/texture) | No (tool only) |
| ps5-payload-dev/sdk (as installed by the PS5_PayloadSDK fork) | v0.42 base, fork `b83202be` | **GPL-3.0-or-later** | Toolchain for payloads and titles (CRT, libc stubs, headers) | **Yes**: payloads and titles |
| mihawk-99/PS5_Vulkan | `5b5e4fc2d80` | **GPL-3.0-or-later** | Title link recipe, app CRT, packaging/signing tool, `libc.prx` (D-007) | **Yes**: titles |
| mihawk-99/PS5_Mesa (RADV, PS5 winsys) | `7b59ef27c1b` (Mesa 26.2.0) | MIT | The Vulkan driver, linked into titles | Yes: titles |
| Vulkan headers (from PS5_Mesa) | 1.4.354 | Apache-2.0 OR MIT | Headers for capdump; parsed by `capdump_decode.py` | Headers only |
| Debian trixie packages (container image) | trixie | various (GPL/LGPL/MIT toolchain packages) | Build environment for titles only | No |
| SPIRV-Tools `spirv-val` (Homebrew) | v2026.3 | Apache-2.0 | Validates translated shaders in the `shader-*` tests | No (command-line tool) |
| Console runtime: elfldr, klogsrv, ftpsrv (ps5-payload-dev), ps5vkctl (PS5_Vulkan), etaHEN 2.5B + kstuff, ShadowMountPlus v1.6beta9 | as on the console | GPL-3.0 (elfldr, ftpsrv, klogsrv, ps5vkctl); etaHEN, ShadowMountPlus: not checked | Run on the console; we only send them | No |

## Licence flag (needs your decision)

The PS5 payload SDK and PS5_Vulkan are GPL-3.0-or-later, and both are linked into every binary
we build for the console. For a personal build that is never distributed, the GPL imposes no
obligation. It does constrain this repository's own licence if the repository is ever published:
our code must be GPL-compatible (MIT, BSD, Apache-2.0 or GPL-3.0 itself). Recommendation:
license this repository GPL-3.0-or-later for simplicity, or MIT if you want the lifter reusable
elsewhere. No licence file is in the repository until you choose.

## Not used, deliberately

No code from Eden, Eglantine, EglantinePS5, Ryujinx/yuzu, LASRecomp, EoWRecomp, N64Recomp,
nxnative or OunceCake is in this repository. Eden-lineage projects are GPL-3.0; studying them
for formats is fine (REFERENCES.md), copying is not.
