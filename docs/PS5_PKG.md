# Packaging the PS5 title as one file

Goal: install the port from one file the console's homebrew loader shows on the home screen, instead of FTPing the
title folder (`/data/homebrew/PPSA99203`) file by file. Script: `tools/ps5/make-pkg.sh`. Everything it writes is
game-derived (the eboot holds the lifted game code; the image may hold the game's files) and goes to
`$MKW_WORK_DIR/mkwr/pkg/`, never into the repository (the script refuses an output path inside it).

## One install (D-106): what "load it on any PS5" means now

`./build-ps5-pkg.sh --format pkg --layout full --out /Volumes/<drive>/mkw` makes **one fake package (~23.5 GB)** that
holds everything the title reads: eboot, `sce_sys`, `game/exefs`, `game/romfs.img` (21.7 GB), `game/spirv.pak` (the
23 149 prepared shader files in one indexed, zstd-compressed file, 93 MB), the pipeline cache seed when current
(D-102) and, with `--with-textures`, `game/texbake.pak` (D-103). On a jailbroken PS5 that installs fake packages
(kstuff running: etaHEN's package installer or Debug Settings > Game > Package Installer) it is installed and started
from the home screen; nothing is copied by hand. The title makes its writable folder itself at the first start
(`/data/mkw/game`; with `--title-id PPSA99204`, `/data/mkw/PPSA99204`), keeps saves, `mkw.ini`, logs and caches there
(an update or reinstall replaces only `/app0`), and when something is missing it shows a panel saying what and where
instead of crashing.

Why one package and not a game package plus a data package: the fpkg crate builds and verifies packages of any size we
need (its inner image covers far more than 23.5 GB; `build.rs` notes a 234 GiB build, and ps5upload reports retail
games played from its packages, Spider-Man 2 stored, Minecraft Kraken-compressed, on a 5.10 console: UNVERIFIED by us);
a single file has no 4 GiB limit in PFS; 21 files instead of ~23 000. A second package (additional content) would need
an entitlement/DLC mechanism we have not seen working for fake packages, and a USB copy at first boot needs a drive at
every fresh install. Both stay fallbacks if the console refuses a 23.5 GB fake package.

How it is built without filling the Mac: `make-pkg.sh` stages the package as a tree of **symbolic links** (fpkg_build
follows them; `rm -rf` of the stage removes only the links), so nothing is copied; `romfs.img` must exist as a file
once: `--romfs-img FILE`, else it is written from the dump by `build/tools/romfstest` to `--romfs-cache` (default
`<out>/romfs.img`, with `romfs.img.ok`; reused while the dump's RomFS is unchanged). The check after the build extracts
the package with `tree_extract` but sends every `game/` file over 16 MiB through a named pipe into `shasum`, so it
needs no second copy either. Disk at `--out`: ~45 GB (the package + romfs.img); the Mac's internal disk has ~26 GiB
free, so `--out` must be an external drive. Kraken level `fast` for the full layout (`PS5UPLOAD_FPKG_LEVEL` overrides;
on a stand-in, balanced took 3.7x the CPU for 2 % less). Time, estimated from the stand-in (400 MB in 12 s with
`fast`, 4.3 cores): romfs.img ~5-10 min, the package ~10-15 min, the check ~10 min. **Run at full size on 2026-11-14
(D-137)** to a USB 2 drive: romfs.img 23.3 GB in ~12 min, the package 23.25 GB (22 172 MiB) in ~30 min, the round trip
~45 min (romfs.img, spirv.pak, exefs/main and the seed matched): ~76 min in all; then copied to the console as
`/data/pkg/mkw-full.pkg`.
Memory: fpkg_build streams (its writer reads source blocks as it goes).

Tested on the Mac (2026-11-12): `pack-spirv.py` on the real `spirv/` (23 149 entries, 359 MB into 93 MB, 40 s; its
`--check` and a C test of the runtime's reader `gfx_spirv_pack.c` against every file: 0 differences, a missing key
missing); `make-pkg.sh --format pkg --layout split --title-id PPSA99204` (95 MiB, verified, extracted, param.json
reads PPSA99204 / UP9000-PPSA99204_00-MKWPORT000000001 / conceptId 99204 / "... (pkg)", packaged.txt
`/data/mkw/PPSA99204`); `--layout full` with a 20 MB stand-in RomFS and the real spirv.pak (203 MiB, verified; romfs.img,
spirv.pak and exefs/main matched through the pipes; second run reused romfs.img); `build-ps5-pkg.sh --layout full
--format pkg --title-id PPSA99204 --dry-run`; the title built with the runtime changes.

## What kind of "package"

There are two different things called a PS5 package:

1. **A real `.pkg`** (a fake package, fPKG: Sony's container as a finalized *debug* image, signed byte 0x00, whose
   mount key is derived from the content id and the all-zero debug passcode, so no licence file). Installed by
   etaHEN's package installer or Settings > Debug Settings > Game > Package Installer, into the console's own storage
   (`/user/app/PPSA99203`, mounted as `/app0`). Needs fake-package support in the kernel (kstuff, which etaHEN 2.5B
   loads). Community reports (ps5upload README, kstuff-lite guides, fetched 2026-11-11): fPKGs install on firmware up
   to 13.x and start up to 11.60; 9.00 is inside both ranges. **UNVERIFIED on our console.** Made by
   `make-pkg.sh --format pkg` (below, "Building the .pkg").
2. **A filesystem image that ShadowMountPlus mounts** and registers like a folder title. This is what the PS5
   homebrew scene uses for fake packages today, and what the PS5_Vulkan tooling we already build with produces
   (`docs/FFPKG.md` there: `.ffpkg` and `.ffpfsc`, reported launching via ShadowMountPlus on 6.02 and 12.70).
   ShadowMountPlus (GPL-3.0, already on the console, v1.6beta9) mounts `.ffpkg` (UFS2, its preferred format),
   `.exfat`, `.ffpfs` and `.ffpfsc` files found in `/data/homebrew/`, `/data/etaHEN/games/`, and the `homebrew/` and
   `etaHEN/games/` folders of USB drives (`/mnt/usb0`-`usb7`) and extended storage (`ext0`, `ext1`). The mount mode
   is set per image in its `profiles.ini` (`default`, `ro`, `rw`). From its README (fetched 2026-11-11).

**Formats** (`--format`): `exfat` (default; macOS's own tools: `mkfile`, `hdiutil`, `newfs_exfat`, `diskutil`),
`ffpkg` (UFS2, ShadowMountPlus's preferred format; SvenGDK/UFS2Tool at commit `b5307a60` as PS5_Vulkan pins it,
built by `tools/ps5/setup-pkgtool.sh ffpkg` with a user-local .NET 10 SDK), and `pkg` (the fake package).
`setup-pkgtool.sh` puts every tool under `$MKW_WORK_DIR/tools` (docs/DEPENDENCIES.md); the user agreed to the downloads
on 2026-11-11. `ffpkg` is checked after it is written: `fsck_ufs -nf`, then extracted again and compared with the
staged tree file for file (tested 2026-11-11: 361 MiB, 14 files, match).

## Building the .pkg (`--format pkg`)

Tool: the package crates of **ps5upload** (phantomptr/ps5upload, GPL-3.0-or-later, pinned at `51660dbe`):
`engine/crates/ps5upload-fpkg` and `ps5upload-pkg`, fetched sparsely and built natively with Rust by
`tools/ps5/setup-pkgtool.sh pkg` into `$MKW_WORK_DIR/tools/ps5upload-fpkg/bin` (`fpkg_build`, `fpkg_verify`,
`tree_extract`, its example programs). Pure Rust: its own Kraken encoder (no RAD Oodle), SHA3 and AES from crates.io.
The key material is built into the crate (`src/keys.rs`): the public RSA-3072 metadata modulus and fixed format
constants that every fPKG builder uses (taken from LibProsperoPKG, which publishes them); nothing of it is copied into
this repository. ps5upload reports retail games played from its packages on a 5.10 console; an older note of its
called the deeper indirect-block levels (inner images over ~570 MiB) unverified; its `build.rs` now describes large
games played from its Kraken layout (Spider-Man 2 stored, Minecraft compressed). The full layout (23.5 GB) relies on
those levels: UNVERIFIED on our console. Built here since 2026-11-12 (`tools/ps5/setup-pkgtool.sh pkg`).

What `make-pkg.sh --format pkg` does: stages the layout as symbolic links (see "One install"), runs `fpkg_build` (which
fake-signs raw ELFs and keeps modules that are already SELF: our eboot carries PS5_Vulkan's 0x1D3D154F magic, the one
ps5upload's own fake-signer writes; libc.prx has 0xEEF51454; both kinds are what the folder title already loads),
`fpkg_verify`, then `tree_extract` and compares eboot.bin, libc.prx, game/ (big files by hash through pipes) and
param.json's ids with the staged tree. Output: `<out>/UP9000-PPSA99203_00-MKWPORT000000001.pkg` (split ~0.1 GB, full
~23.5 GB) and its `.sha256`.

Why not LibProsperoPkg (SvenGDK/LibProsperoPKG 2.6.0, `748eabf`, tried first on 2026-11-11, then removed): .NET has
no SHA3-256 on macOS (`PlatformNotSupportedException`; it ran in the Linux build container instead); its builder writes
the naps `u2c` group base as one byte and refuses layouts of more than ~255 blocks of 256 KiB; it stores inner images
over ~114 MiB with the dinode's ib[1..4] as further single-indirect blocks, which its own notes call uncorroborated and
its own reader (ib[1] double-indirect, as ps5upload and PS4 PFS) then misreads; and its extractor cannot read back
Kraken-compressed packages, so a build could not be checked. It also stores only 0xEEF51454 SELFs uncompressed.

## What is in the image

The image root is the title folder (ShadowMountPlus wants the files at the image root, not in a subfolder):

| Path | From | Layout |
|---|---|---|
| `eboot.bin` | `$MKW_WORK_DIR/mkwr/ps5-title/PPSA99203` (build-mkwr.sh, signed by `ps5-native-tool self --sign`) | both |
| `sce_sys/param.json` | `titles/mkw/param.json` via the build | both |
| `sce_sys/icon0.png` (512x512), `sce_sys/pic0.png` (1920x1080) | `--icon0`/`--pic0`, `MKW_PKG_ICON0`/`MKW_PKG_PIC0`, or `titles/mkw/art.env` (`MKW_PKG_ICON0=$MKW_WORK_DIR/...`), else the built title's `sce_sys` | both |
| `sce_module/libc.prx` | the build | both |
| `game/exefs/` | `$MKW_DUMP_DIR/base/exefs` (39 MB) | both |
| `game/packaged.txt` | written by the script: the console's writable data folder (default `/data/mkw/game`) | both |
| `game/spirv.pak` | `tools/ps5/pack-spirv.py` from `$MKW_WORK_DIR/mkwr/spirv` (the 23 149 `.spv`/`.res.json`/`.cs.spv` the title reads, 93 MB; cached as `$MKW_WORK_DIR/mkwr/spirv.pak`, or `--spirv-pak`) | full |
| `game/romfs.img` | from `$MKW_DUMP_DIR/base/romfs` by `build/tools/romfstest` (21.7 GB), or `--romfs-img`; a `.pkg` links it from `--romfs-cache` | full |
| `game/texbake.pak` | `--texbake FILE` (the builder: full layout with `--with-textures`, D-103) | full |
| `game/pipeline-cache.seed.*` | the current seed (D-102) | both |

- **split** (default): ~370 MiB. romfs.img and spirv/ stay on the console in the data folder, uploaded once; a new
  build only replaces the small image. Recommended: the Mac has ~27 GiB free and the console already holds the 23 GB.
- **full**: one ~23.5 GB file holding everything (a fresh console: "One install" above). `.pkg`: ~45 GB free at
  `--out` (the package and romfs.img); exfat ~24 GB, ffpkg ~48 GB (a staged copy).

param.json fields the script checks: `titleId` (`PPSA99203`), `contentId` (`UP9000-PPSA99203_00-MKWPORT000000001`:
2 letters + 4 digits, the title id + `_00`, 16 upper-case letters/digits), `contentVersion` (`NN.NNN.NNN`; bump it for
a release-worthy change), an en-US `titleName`. `applicationCategoryType` 0 (game) and `applicationDrmType` "free"
are as before. A real `.pkg` may want more (e.g. a drm type other than "free"): UNVERIFIED.

## The title's packaged mode (mkwr/runtime/platform/ps5_sys.c)

A mounted image may be read-only, and an update replaces it whole, so the title must not write into `/app0`. Today it
writes beside its "executable" `/app0/game/mkw`: the profile (saves), `mkw.ini`, `logs/`, `pipeline-cache.bin`,
`texpre/`, the resolution overlay, flight dumps, screenshots. When `/app0/game/packaged.txt` exists (only in an image
made by this script), `layout()` makes the folder its first line names (default `/data/mkw/game`) the executable's
folder, so all of those go there; `env.txt` is read from `/app0/game` and then from that folder (the console's own
wins); `MKW_EXEFS`, `MKW_ROMFS` and `MKW_SPIRV` default to `/app0/game/<name>` when the image has it, else
`<data folder>/<name>` (`MKW_SPIRV`: `spirv.pak` in either place, then `spirv/`). Without the file nothing changes (the
folder title works as before). The kernel log says `platform: packaged title, writable files in /data/mkw/game`.

D-106, for an installed package (built, NOT run on the console):
- **The writable folder is made and tested at start**: `mkdir -p`, then a file written and removed. When it cannot be
  written (an installed title's sandbox may not see `/data`: UNVERIFIED; a ShadowMountPlus folder title can write
  `/data/mkw`, run sw1), `/download0/mkw/game` is tried (the title's download-data area, `downloadDataSize` 256 MiB in
  param.json: UNVERIFIED that an fPKG title has it; logs and the pipeline cache may outgrow it). The klog says
  `platform: <folder> cannot be written (errno N)` for each that fails.
- **The working directory** becomes that folder (relative paths: `MKW_SHOTS_DIR` ".", `video.mkwv`), `TMPDIR` its
  `tmp/` (the default was `/data/mkw/tmp`).
- **The first start without the game's files** (`ps5_data_gate`, called by main.c before the boot, packaged titles
  only): `exefs/main` + `main.npdm`, `romfs.img`, the shaders (`spirv.pak` or `spirv/`) and the writable folder are
  checked; anything missing is shown as a panel on black (the menu's banner over the boot's black frame,
  `gfx_present.c` now draws a banner without a game image) with what is missing and where to put it, plus a system
  notification; it checks again every 2 s and starts the game once everything is there (the split layout's data copied
  in while it waits). Klog: `platform: the title cannot start, missing:` and the list.
- **Read paths**: the DualSense guide pictures are read from `/app0/game/padart` when the data folder has none
  (`pad_art.c`); the pipeline seed (D-102) and `texbake.pak` (beside `romfs.img`, D-103) were already found in the
  package.
- **Write audit**: everything the title writes is named from `plat_exe_path` (= the data folder: `mkw.ini`, `logs/`,
  `pipeline-cache.bin` and its pieces, `pipeline-keys.*` with the use history, `pipeline-vsouts.bin`, `texpre/`,
  `cache/resolution-*`, flight dumps), `MKW_PROFILE_DIR` (`<data folder>/profile`), `TMPDIR`, the working directory
  (shots, video) or `/data/mkw/swap.bin` (`MKW_PS5_SWAP`, off). Nothing writes to `/app0` or beside `MKW_ROMFS`. The
  folder title (no `packaged.txt`) takes none of these paths.

## Remote install: what the console said (D-133, 2026-11-14)

Test A's package was built and verified on the Mac (`make-pkg.sh --format pkg --layout split --title-id PPSA99204`,
127 MB, 20 s, extracted and compared) and copied to `/data/pkg/mkw-test.pkg` on the console. Installing it without
anyone at the console was tried from a payload (`sceAppInstUtilInitialize` then `sceAppInstUtilInstallByPackage`, the
AppInstUtil ABI as ps5upload documents it, MetaInfo with its zeroed tail), on firmware 9.00 with etaHEN 2.5B:

| URI | process | answer |
|---|---|---|
| `/data/pkg/mkw-test.pkg` | elfldr payload (authid 0x48000000100000e), ShellCore authid for the call | 0x80B2150F |
| `file:///data/pkg/mkw-test.pkg` | same | 0x80B21106 |
| `http://127.0.0.1:<port>/mkw-test.pkg` (our own server on the console, which answered the Mac's HEAD and ranges) | same; then escalated as ps5upload's daemon is (uid 0, root and jail dir, all caps, system-install authid) with and without the ShellCore swap | 0x80B22404, and no request ever reached the server |

Solved the next day (D-139): the system's installer sees the console's data folder as `/user/data`, so the form it
takes is `/user/data/pkg/<name>` with ShellCore's authid, from a fully escalated payload. `tools/ps5/install-pkg.sh
PKG` copies the package to `/data/pkg/` and installs it; test A's package installed that way. The installed title then
stops at its start (`mDBG: Waiting for debug suspend`, D-139): open, needs a look at the TV. The first suspect is
etaHEN's game options (`etaHEN_Game_Options=1` in `/data/etaHEN/config.ini` on this console): with it on, etaHEN
holds an installed game at its start while it shows its options on the screen, which nobody saw. etaHEN's logs say
nothing of it (its play-time counter ran for PPSA99204 the whole time). UNVERIFIED; the user's setting is left as it is.
To check: start PPSA99204 from the home screen with the TV on.

## Installing the .pkg: the safe console test (for the main session; UNVERIFIED)

The test package is a **second title, PPSA99204** "<name> (pkg)" (`--title-id PPSA99204`), so it never shares a title
id with the ShadowMountPlus folder title PPSA99203 (no unregistering, no clash), and its data folder is
`/data/mkw/PPSA99204`: it never writes to `/data/homebrew/PPSA99203` (the user's saves: `game/profile*`). Nothing here
touches firmware; installing a fake package is what etaHEN/kstuff are for. `F=ftp://$PS5_HOST:$PS5_FTP_PORT`.

**Test A, tonight (split package, 95 MiB; the big files read from the folder title, read-only):**
0. Insurance: copy the saves to the Mac, `mkdir -p $MKW_WORK_DIR/saves/$(date +%Y%m%d)` and for each file
   `curl -s $F/data/homebrew/PPSA99203/game/profile/` lists (pull them with `curl -s -o`; also `mkw.ini`).
1. Build: `tools/ps5/build-mkwr.sh` (if the runtime changed), then
   `tools/ps5/make-pkg.sh --format pkg --layout split --title-id PPSA99204` ->
   `$MKW_WORK_DIR/mkwr/pkg/UP9000-PPSA99204_00-MKWPORT000000001.pkg` (~18 s, verified and extracted by the script).
2. Console: jailbreak (user), `tools/ps5/up.sh` (etaHEN, kstuff, ShadowMountPlus).
3. Copy: `curl -T <pkg> --ftp-create-dirs $F/data/pkg/` and compare the size (`curl -sI`); or the root of an exFAT USB
   drive. Install with etaHEN's package installer, or Settings > Debug Settings > Game > Package Installer (which of
   them lists `/data/pkg` and which only USB: UNVERIFIED; the USB root is the Debug Settings route).
4. First start with no data (tests the gate and the sandbox): start "<name> (pkg)" from the home screen. Expect a
   panel "The game cannot start: files are missing" naming `/data/mkw/PPSA99204/romfs.img` and `spirv.pak`, and a
   notification. Klog: `platform: PS5 title start`, `platform: packaged title, writable files in /data/mkw/PPSA99204`,
   `platform: the title cannot start, missing:`. If it says `/data/mkw/PPSA99204 cannot be written (errno N)`, the
   installed title's sandbox has no `/data` (note N and whether `/download0/mkw/game` worked); if the klog has the
   lines but the screen stays black, the banner without a game image failed (gfx_present.c). Close the title.
5. Point it at the folder title's big files without copying them (read-only use), from the Mac:
   `printf 'MKW_ROMFS=/data/homebrew/PPSA99203/game/romfs.img\nMKW_SPIRV=/data/homebrew/PPSA99203/game/spirv\n' > /tmp/env.txt;
   curl -T /tmp/env.txt --ftp-create-dirs $F/data/mkw/PPSA99204/env.txt` (add the usual play settings if wanted).
6. Start it again: it boots to the title screen. Klog: `platform: env.txt sets MKW_ROMFS=...`, `gfx_shader: prepared
   SPIR-V from /data/homebrew/PPSA99203/game/spirv`, the log file under `/data/mkw/PPSA99204/logs/`. Play a race, let
   the game save, close it. Check over FTP: `/data/mkw/PPSA99204/profile/` has the save, `mkw.ini` exists, and
   `/data/homebrew/PPSA99203/game/profile/` is unchanged (same listing and times as step 0).
7. Update path: install the same .pkg again over it (or one built after a change); start; the save is still there.
8. The folder title still works: start PPSA99203 as usual (`run-title.py ... --no-upload` or the harness).

**Test B, when there is room (full package, one install):** on the Mac, an external drive with ~50 GB free:
`./build-ps5-pkg.sh --format pkg --layout full --title-id PPSA99204 --out /Volumes/<drive>/mkw` (~76 min on a USB 2 drive, D-137; not yet
run at full size). The console needs ~24 GB free for the installed title (+24 GB while a copy sits in `/data/pkg`;
from an exFAT USB drive's root no copy is needed). Remove `/data/mkw/PPSA99204/env.txt` (`curl -Q 'DELE
/data/mkw/PPSA99204/env.txt' $F/`), install the big package over the small one, start: no panel; klog `gfx_shader:
shader pack /app0/game/spirv.pak: 23149 entries`, `prepared SPIR-V from /app0/game/spirv.pak (pack)`, the romfs from
`/app0/game/romfs.img`. Compare boot and course-load times with the folder title (reads through the package's
Kraken/PFS layer: UNVERIFIED speed).

**Going back:** delete "<name> (pkg)" on the home screen (Options > Delete: removes `/user/app/PPSA99204` only), then
optionally `/data/mkw/PPSA99204` and `/data/pkg/*.pkg` over FTP. PPSA99203 and its folder are never touched.

**Later, the real release** (PPSA99203 as a package): the folder title must leave ShadowMountPlus's scan paths first
(same title id), and its data moved: `RNFR /data/homebrew/PPSA99203/game/profile` `RNTO /data/mkw/game/profile` (and
`mkw.ini`), or the user starts fresh.

Unverified: etaHEN 2.5B + kstuff on 9.00 installing and starting this builder's packages (split and 23.5 GB); the SELF
magics loading from an installed package; an installed title's sandbox reading and writing `/data` (the folder title
can) and having `/download0`; icon0/pic0 on the home screen; reinstalling over an older version keeping
`/data/mkw/...` (it is outside the package, so it should); read speed of romfs.img from the package.

## Installing an image (console steps, for the main session; UNVERIFIED)

1. Build the title (`tools/ps5/build-mkwr.sh`), then `tools/ps5/make-pkg.sh` (or `--layout full`).
2. Split layout, once: move the existing data on the console, which keeps the saves:
   `RNFR /data/homebrew/PPSA99203/game` / `RNTO /data/mkw/game` over FTP (same file system, so a rename, not a copy).
   `upload-spirv.sh`, `pull-shots.sh`, `harness.sh` and `run-title.py`'s pulls then need `/data/mkw/game` paths.
3. Take the folder title out of ShadowMountPlus's scan paths (rename `/data/homebrew/PPSA99203` to e.g.
   `/data/mkw/PPSA99203.folder`): PS5_Vulkan's notes say not to keep a folder and an image with the same title id in
   the scan paths at once.
4. Copy `$MKW_WORK_DIR/mkwr/pkg/PPSA99203.exfat` to `/data/homebrew/` (FTP, temporary name then rename as
   `run-title.py` does) or to a USB drive's `homebrew/` folder. Check `PPSA99203.exfat.sha256`.
5. Wait for ShadowMountPlus to register it, start "MKW port" from the home screen, and check the klog line above.
   If the image mounts read-only and the title still writes to /app0, packaged mode did not engage.

Unverified: that ShadowMountPlus v1.6beta9 mounts an exFAT image made by macOS's `newfs_exfat` (whole device, no
partition table, 64 KiB clusters, or 32 KiB when most files are small: SMP advises 64 KiB); whether it mounts it
read-only or read-write by default; that the home screen shows icon0/pic0 from an image; replacing an image under the
same name (PS5_Vulkan notes ShadowMountPlus may keep the old mount cached: close the title first, maybe restart
ShadowMountPlus); performance of reading the 23 GB romfs.img through the exFAT mount compared with /data.

## Script reference

```
tools/ps5/setup-pkgtool.sh [pkg|ffpkg|all]     # once: the tools, under $MKW_WORK_DIR/tools
tools/ps5/make-pkg.sh [--layout split|full] [--format exfat|ffpkg|pkg] [--title DIR] [--out DIR]
                      [--exefs DIR] [--spirv DIR] [--romfs DIR | --romfs-img FILE]
                      [--icon0 PNG] [--pic0 PNG] [--data-dir /data/...] [--cluster BYTES] [--dry-run]
                      [--pipelines DIR | --no-pipelines] [--title-id PPSAnnnnn [--title-name NAME]]
                      [--romfs-cache FILE] [--spirv-pak FILE] [--texbake FILE]
tools/ps5/pack-spirv.py SRC_DIR OUT.pak [--level N]   # the shaders in one file (skips when OUT.pak.src matches)
tools/ps5/pack-spirv.py --check OUT.pak SRC_DIR        # every entry against its file
```

Output: `$MKW_WORK_DIR/mkwr/pkg/PPSA99203.exfat` (or `.ffpkg`, or `UP9000-PPSA99203_00-MKWPORT000000001.pkg`) and
its `.sha256`. An image is named after the title id, as PS5_Vulkan names its images, and has the extension
ShadowMountPlus recognises; only a real package is called `.pkg`. Overrides: `MKW_UFS2TOOL` (the UFS2Tool runner),
`MKW_FPKG_BIN` (the folder with `fpkg_build`, `fpkg_verify`, `tree_extract`). It is copied without macOS extended attributes and checked
for `._*` files and for the byte count of everything that went in; the script removes a half-made image on failure.
Tested 2026-11-11: split exFAT, 371 MiB, contents checked by mounting it read-only on the Mac; split ffpkg, 361 MiB,
fsck and extract round trip. The pkg route: split since 2026-11-12 (D-081), full with a stand-in RomFS (D-106).
