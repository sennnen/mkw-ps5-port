# Packaging the PS5 title as one file

Goal: install the port from one file the console's homebrew loader shows on the home screen, instead of FTPing the
title folder (`/data/homebrew/PPSA99203`) file by file. Script: `tools/ps5/make-pkg.sh`. Everything it writes is
game-derived (the eboot holds the lifted game code; the image may hold the game's files) and goes to
`$MKW_WORK_DIR/mkwr/pkg/`, never into the repository (the script refuses an output path inside it).

## What kind of "package"

There are two different things called a PS5 package:

1. **A real `.pkg`** (Sony's container, installed by etaHEN's package installer or Debug Settings). No tool on this
   Mac builds one (searched 2026-11-11: ps5-framegen, PS5_Vulkan and its `.deps`, the build container, Homebrew, the
   payload SDK). The open-source route people use is Drakmor's **LibProsperoPkg** (.NET; its licence was not found)
   behind a command-line front end such as `fpkg` (GBAtemp, macOS/Linux). By its own notes it needs the **PS5 debug
   package keys** and **RAD's Oodle Kraken**, which the user would have to supply; those are not ours to add. Whether
   etaHEN 2.5B installs such a package on firmware 9.00 is **UNVERIFIED**. `make-pkg.sh --format pkg` stops (exit 3)
   with this explanation. Going ahead needs the user's OK for the download and the licences.
2. **A filesystem image that ShadowMountPlus mounts** and registers like a folder title. This is what the PS5
   homebrew scene uses for fake packages today, and what the PS5_Vulkan tooling we already build with produces
   (`docs/FFPKG.md` there: `.ffpkg` and `.ffpfsc`, reported launching via ShadowMountPlus on 6.02 and 12.70).
   ShadowMountPlus (GPL-3.0, already on the console, v1.6beta9) mounts `.ffpkg` (UFS2, its preferred format),
   `.exfat`, `.ffpfs` and `.ffpfsc` files found in `/data/homebrew/`, `/data/etaHEN/games/`, and the `homebrew/` and
   `etaHEN/games/` folders of USB drives (`/mnt/usb0`-`usb7`) and extended storage (`ext0`, `ext1`). The mount mode
   is set per image in its `profiles.ini` (`default`, `ro`, `rw`). From its README (fetched 2026-11-11).

**Choice: a ShadowMountPlus image, `.exfat` by default.** macOS can make one with its own tools (`mkfile`, `hdiutil`,
`newfs_exfat`, `diskutil`), so nothing has to be downloaded. `.ffpkg` (UFS2) works too once UFS2Tool exists:
`--format ffpkg` with `MKW_UFS2TOOL` pointing at its runner (SvenGDK/UFS2Tool, built with the .NET 8 SDK, which this
Mac does not have; PS5_Vulkan's `tools/setup-packaging-dependencies.sh ffpkg` fetches and builds it at commit
`b5307a60`; downloading it needs the user's OK).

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

## Installing (console steps, for the main session; UNVERIFIED)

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
tools/ps5/make-pkg.sh [--layout split|full] [--format exfat|ffpkg|pkg] [--title DIR] [--out DIR]
                      [--exefs DIR] [--spirv DIR] [--romfs DIR | --romfs-img FILE]
                      [--icon0 PNG] [--pic0 PNG] [--data-dir /data/...] [--cluster BYTES] [--dry-run]
```

Output: `$MKW_WORK_DIR/mkwr/pkg/PPSA99203.exfat` (or `.ffpkg`) and its `.sha256`. The image is named after the
title id, as PS5_Vulkan names its images, and has the extension ShadowMountPlus recognises: calling it `.pkg` would
make it look like a Sony package to etaHEN's installer. It is copied without macOS extended attributes and checked
for `._*` files and for the byte count of everything that went in; the script removes a half-made image on failure.
Tested 2026-11-11: split exFAT, 371 MiB, contents checked by mounting it read-only on the Mac.
