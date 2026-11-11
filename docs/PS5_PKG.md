# Packaging the PS5 title as one file

Goal: install the port from one file the console's homebrew loader shows on the home screen, instead of FTPing the
title folder (`/data/homebrew/PPSA99203`) file by file. Script: `tools/ps5/make-pkg.sh`. Everything it writes is
game-derived (the eboot holds the lifted game code; the image may hold the game's files) and goes to
`$MKW_WORK_DIR/mkwr/pkg/`, never into the repository (the script refuses an output path inside it).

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
this repository. ps5upload reports retail games played from its packages on a 5.10 console; its own notes call the
deeper indirect-block levels (inner images over ~570 MiB) unverified, which our ~290 MB package does not reach.

**Not built yet (2026-11-11): the Rust build of ps5upload's crates was stopped by this session's command
classifier ("code from external"), so it needs the user's explicit go-ahead.** Then:
`tools/ps5/setup-pkgtool.sh pkg` (downloads ~100 crates into `$MKW_WORK_DIR/tools/cargo-home`, build ~5-10 min at
`-j 2`), then `tools/ps5/make-pkg.sh --format pkg`.

What `make-pkg.sh --format pkg` does: stages the split layout (as for the images), runs `fpkg_build` (which
fake-signs raw ELFs and keeps modules that are already SELF: our eboot carries PS5_Vulkan's 0x1D3D154F magic, the one
ps5upload's own fake-signer writes; libc.prx has 0xEEF51454; both kinds are what the folder title already loads),
`fpkg_verify`, then `tree_extract` and compares eboot.bin, libc.prx, game/ and param.json's ids with the staged tree.
Output: `$MKW_WORK_DIR/mkwr/pkg/UP9000-PPSA99203_00-MKWPORT000000001.pkg` (~0.3 GB) and its `.sha256`. `--layout full`
is refused for pkg (a 25 GB package installed into internal storage; use an image for that).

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
| `game/spirv/` | `$MKW_WORK_DIR/mkwr/spirv` (57,859 files, 965 MB) | full |
| `game/romfs.img` | streamed from `$MKW_DUMP_DIR/base/romfs` by `build/tools/romfstest` (23.3 GB), or `--romfs-img` | full |

- **split** (default): ~370 MiB. romfs.img and spirv/ stay on the console in the data folder, uploaded once; a new
  build only replaces the small image. Recommended: the Mac has ~27 GiB free and the console already holds the 23 GB.
- **full**: one ~25 GB file holding everything (for a USB drive or a fresh console). Needs ~25 GB free on the Mac.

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
`<data folder>/<name>`. Without the file nothing changes (the folder title works as before). The kernel log says
`platform: packaged title, writable files in /data/mkw/game`. Not yet built or run on the console.

## Installing the .pkg (console steps, for the main session; UNVERIFIED)

1. Build it (above). The split layout's data folder is the same as for the images: move
   `/data/homebrew/PPSA99203/game` to `/data/mkw/game` first (step 2 of the image steps below).
2. Take the folder title out of the way: an installed app with the same title id as a ShadowMountPlus-registered
   folder (`/data/homebrew/PPSA99203`) would collide. Rename the folder out of ShadowMountPlus's scan paths (e.g.
   `/data/mkw/PPSA99203.folder`) and let ShadowMountPlus unregister it, or uninstall the registered title first.
3. Copy the `.pkg` to the console (FTP to `/data/pkg/` or a USB drive's root), check the `.sha256`, then install it
   with etaHEN's package installer or Settings > Debug Settings > Game > Package Installer (kstuff must be running:
   `tools/ps5/up.sh` starts it). It installs to `/user/app/PPSA99203`.
4. Start "MKW port" from the home screen; the klog should show `platform: packaged title, writable files in
   /data/mkw/game`. Updating = installing a newer package over it (bump `contentVersion`, maybe needed).

Unverified: that etaHEN 2.5B + kstuff on 9.00 install and start a package from ps5upload's builder; that the title's
SELF magics load from an installed package as they do from a folder; whether an fPKG title may read `/data` (the
folder title can); icon0/pic0 on the home screen; reinstalling over an older version.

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
```

Output: `$MKW_WORK_DIR/mkwr/pkg/PPSA99203.exfat` (or `.ffpkg`, or `UP9000-PPSA99203_00-MKWPORT000000001.pkg`) and
its `.sha256`. An image is named after the title id, as PS5_Vulkan names its images, and has the extension
ShadowMountPlus recognises; only a real package is called `.pkg`. Overrides: `MKW_UFS2TOOL` (the UFS2Tool runner),
`MKW_FPKG_BIN` (the folder with `fpkg_build`, `fpkg_verify`, `tree_extract`). It is copied without macOS extended attributes and checked
for `._*` files and for the byte count of everything that went in; the script removes a half-made image on failure.
Tested 2026-11-11: split exFAT, 371 MiB, contents checked by mounting it read-only on the Mac; split ffpkg, 361 MiB,
fsck and extract round trip. The pkg route is written but not yet run (see "Building the .pkg").
