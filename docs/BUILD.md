# Building the PS5 package from your dump

One command turns your own Mario Kart World **1.0.0** dump into a PS5 package:

```bash
./build-ps5-pkg.sh /path/to/your/dump          # default: --format pkg --layout split
```

The script (`tools/pkgbuilder/build.sh`) runs every stage of the port's pipeline, skips what is up to date, writes one
log per stage and ends with the package's path, size, sha256 and the install steps. It is a local tool: it runs on your
Mac against your own dump. **Never upload a dump, keys or anything the build makes to GitHub** (not even a private
repository): this repository holds the tools only, and `tools/pkgbuilder/check-clean.sh` refuses anything that looks
game-derived or secret.

## Prerequisites

- A Mac on Apple silicon, macOS with the Xcode command line tools (`xcrun swiftc`, `sips`, `hdiutil`). 8 GB of RAM
  works (the compile runs 2 jobs, the shader translation 4 processes); 16 GB is faster.
- Homebrew: `brew install python uv llvm ninja shaderc spirv-tools imagemagick colima docker cmake`
- Rust (`rustup`, for `--format pkg`); `--format ffpkg` installs a user-local .NET SDK itself.
- The PS5 toolchain and driver sources, as `docs/DEPENDENCIES.md` lists them (all GPL-3.0 or MIT, never vendored
  here): the PS5 payload SDK, mihawk-99/PS5_Vulkan, mihawk-99/PS5_Mesa and the PS5_PayloadSDK fork.
- `config/local.env` (copy `config/local.env.example`): `PS5_PAYLOAD_SDK`, `PS5_LLVM_BIN`, `PS5_VULKAN_DIR`,
  `PS5_MESA_DIR`, `PS5_SDK_FORK_DIR`, and `MKW_WORK_DIR`, a folder **outside** this repository for everything the build
  makes (`--work DIR` overrides it). `MKW_DUMP_DIR` is the default dump when none is given.
- Disk: see the table below (~5 GB in the work dir plus ~8 GB in Colima's VM for a first build; +23 GB with
  `--with-data` or when the dump is an image or a container that has to be unpacked).

`./build-ps5-pkg.sh --doctor` lists what is installed and what is missing; `--dry-run` prints the plan (each stage's
state, what would run, its time and disk) without changing anything.

## Dump forms

The form is read from the file contents (magic bytes), not from names. Several inputs may be given, e.g. an ExeFS folder
and a RomFS image: `./build-ps5-pkg.sh dump/exefs romfs.img`.

| Form | How it is detected | What happens |
|---|---|---|
| Decrypted folder: `exefs/` + `romfs/` (also `<label>/exefs`, `<label>/romfs`; any depth up to 3) | `exefs/main` starts `NSO0`, `main.npdm` starts `META` | Used in place (`base/` preferred over `update/`); no copy |
| An ExeFS folder of loose NSOs + a RomFS | as above, any folder name | Linked into `<work>/pkgbuilder/dump/base` |
| RomFS image (`romfs.img`, `romfs.bin`) | Switch RomFS header (0x50) | Extracted into the work dir (pure Python, ~23 GB) |
| ExeFS as a PFS0 (`exefs.nsp` / `.pfs0`, decrypted) | `PFS0` holding `main` + `main.npdm` | Unpacked |
| `.zip`, `.tar(.gz/.bz2/.xz/.zst)` of any of these | archive magic | Unpacked into the work dir; `.7z` needs `7zz`/`7z` |
| NSP, XCI, NCA, NSZ, XCZ | `PFS0` of `.nca`, `HEAD` at 0x100, `NCA3` at 0x200 or the name | **Refused**: "provide a decrypted dump" |

The builder takes **decrypted dumps only**. It does not decrypt, does not call any tool that decrypts, reads no keys
and downloads no game content (D-104, `docs/CLEAN_REPO.md`). A container is recognised only so that the builder can say
what it is and stop.

Version check (as mkw-recomp's `tools/prepare/prepare.py`): `exefs/main`'s NSO build id must start with
`9e244438c3d8ef1c` (1.0.0) and the RomFS must have at least 95 % of 1.0.0's 205,660 files; anything else stops the
build at once with the reason. Only 1.0.0 is supported (an update's ExeFS is a different program).

## Stages

| # | Stage | What | First run (8 GB Mac) | New disk |
|---|---|---|---|---|
| 1 | dump | detect, normalise, check 1.0.0 (cached) | seconds (an image/container: 10-30 min) | 0 (unpacked: ~23 GB) |
| 2 | pydeps | mkw-recomp's Python (`uv sync`) | ~1 min | ~0.4 GB |
| 3 | generate | lift the game's code to C (`mkwr/recomp/gen.py`) | ~3 min | 0.9 GB |
| 4 | spec | NVIDIA's SM86 spec, nvdisasm in an x86-64 container | ~7 min | 0.15 GB |
| 5 | shaders | extract + translate 11,561 programs to SPIR-V | ~1 h | 1.2 GB |
| 6 | container | the Linux build image and RADV (`container-setup.sh`) | ~1-1.5 h | ~8 GB in Colima's VM |
| 7 | deps | zstd/xxHash/Opus/libvpx for the PS5, VMA, Vulkan headers | ~5 min | 0.1 GB |
| 8 | art | home-screen art from the dump (`make-art.sh`) | seconds | - |
| 9 | title | compile on the Mac, link and sign (`build-mkwr.sh`) | ~75 min + ~5 min | 1.4 GB |
| 10 | pipelines | the pipeline cache seed: shipped when made by the RADV linked here (`pipeline-seed.sh check`) | seconds | - |
| 11 | pkgtools | ps5upload's fpkg crates (pkg) or UFS2Tool (ffpkg) | ~5-10 min | 0.9 GB |
| 12 | package | `make-pkg.sh`: build, verify, extract again and compare | ~1 min (full: ~15 min) | 0.1-0.4 GB (full: 25 GB) |
| 13 | data | `--with-data`: `romfs.img` + `spirv/` for the console | ~10 min | ~23 GB |
| 14 | textures | `--with-textures`: every ASTC texture baked for the GPU, `texbake.pak` for the data folder (D-103) | ~1-1.5 h | ~16 GB |

A first build from nothing takes about **3.5-4 hours** and ~5 GB in the work dir plus ~8 GB in Colima (and the 23 GB
dump itself). A re-run with nothing changed takes seconds; after a change to the port's runtime only the title (an
incremental compile and the link) and the package run again.

Caching: each stage keeps a key in `<work>/pkgbuilder/stamps` (the dump's identity plus a hash of the scripts it runs);
the title is checked against ninja and file times. Output made before the builder existed is adopted once.
`--force STAGE[,STAGE]` runs stages again, `--skip STAGE` takes their current output as is. Logs:
`<work>/pkgbuilder/logs/NN-stage.log`. `MKW_BUILD_LOCK=DIR` makes every building stage wait for a lock directory shared
with other builds on the Mac; the builder also holds its own lock (`<work>/pkgbuilder/lock`).

Other options: `--out DIR` (default `<work>/pkgbuilder/out`; never inside the repository), `--layout split|full`,
`--format pkg|ffpkg|exfat`, `--jobs N`, `--with-data`, `--with-textures`, `--clean` (the builder's own state: logs, stamps, unpacked
dumps) and `--clean all --yes` (also every stage's output: hours to make again; without `--yes` it only lists them).

## Baked textures (D-103)

`--with-textures` runs `tools/ps5/bake-textures.sh bake` and `verify`: the 57 073 distinct ASTC textures of the RomFS in
the form the runtime uploads them (BC7, BC1, RGBA8), ~16 GB in `<work>/texbake/texbake.pak`, cloned to
`<out>/data/texbake.pak`. It resumes where it stopped (`texbake.pak.done`); a change of the baker starts it again. On
the console the file goes beside `romfs.img` with `MKW_TEX_BAKED=1` in `env.txt`. Details, numbers and the check:
`docs/TEXTURE_BAKE.md`.

## Pipeline cache seed: no compile stutter on the first play (D-102)

The SPIR-V is made at build time (stage 5), but RADV compiles each GPU pipeline on the console at its first use
(30-60 ms, some seconds) and keeps it in `pipeline-cache.bin`. That file is thrown away whenever the driver build
changes, and a new console starts with none: the first session then hitches while ~2 000+ pipelines compile. The
seed is a console's cache, shipped in the title's `game/` folder, which the title takes when its own cache is missing
or was made by another driver, and only if the seed was made by the same RADV (every PS5 has the same GPU; the
cache's UUID is RADV's build id, which our RADV build sets to its Mesa revision). It is game-derived (compiled game
shaders): it lives in `<work>/mkwr/pipelines`, never in the repository.

1. Play (or let `tools/ps5/harvest-tour.sh` drive every cup and mode overnight) on a console running a title built
   with the RADV you will ship.
2. `tools/ps5/harvest-pipelines.sh` pulls `pipeline-cache.bin` and its pieces, `pipeline-keys.bin` (what to build),
   `pipeline-keys.use` (which runs used what) and `pipeline-vsouts.bin` (vertex output unions) over FTP and writes
   `pipeline-cache.seed.{bin,keys,use,vsouts,txt}`; it refuses a cache made by another RADV than the one this build
   links (`--force` takes it anyway; it is still not shipped).
3. `tools/ps5/build-mkwr.sh` copies a current seed into the title folder's `game/`; `make-pkg.sh` and this builder's
   `pipelines` stage put it in the package. `tools/ps5/pipeline-seed.sh check` says whether the seed matches; a stale
   one (after a RADV update) is left out with a warning until it is harvested again.

On the console the title logs `vk_pipeline: driver pipeline cache UUID ...` and `... the seed /app0/game/pipeline-cache.seed.bin
taken: N records`, and builds the recorded pipelines in the background at low priority (`MKW_PIPE_WARM`, PS5 default 1:
the most used first, at most 4 ms of build time per 16.7 ms on one worker; `vk_pipeline: warm ...` lines). With the
seed each of those builds is a cache lookup. Off: `MKW_PIPE_WARM=0`, `MKW_PIPE_SEED=0` (no seed), `MKW_PIPE_SEED=<dir>`
(another folder).

## Layouts and formats

- `--layout split` (default): the package holds the title, its exefs and its art (~0.1 GB as a `.pkg`). The 23 GB
  `romfs.img` and the `spirv/` shaders live in the console's data folder `/data/mkw/game`, copied once per game version
  (`--with-data` makes them in `<out>/data/`).
- `--layout full`: everything in one ~23.5 GB package or image. With `--format pkg` it is the **one install**: the
  console needs nothing else (no FTP; the title makes its folder, shows a panel if something is missing; D-106).
  `--out` on a drive with ~50 GB free (the package and its romfs.img); `--title-id PPSA99204` makes it a second title
  beside the development folder title (`docs/PS5_PKG.md`, "the safe console test").
- `--format pkg`: a fake package (fPKG) for etaHEN's package installer. `ffpkg` / `exfat`: images ShadowMountPlus
  mounts. Details and what is unverified: `docs/PS5_PKG.md`.

## On the console (UNVERIFIED on a fresh console; `docs/PS5_PKG.md` has the details)

Preparing the console to run homebrew is not covered here (the owner's private notes, `docs/private/`, not in the
repository: D-104). With a console that installs fake packages:

1. Split layout: put `romfs.img` and `spirv/` in `/data/mkw/game` (FTP or a USB drive; from `--with-data`, or move an
   existing `/data/homebrew/PPSA99203/game` there).
2. `.pkg`: copy it to the console (`/data/pkg/` or a USB drive), check its sha256, install it with etaHEN's package
   installer or Settings > Debug Settings > Game > Package Installer. `.ffpkg`/`.exfat`: copy it to `/data/homebrew/`.
   Take an older folder install of PPSA99203 out of ShadowMountPlus's paths first (same title id).
3. Start the title from the home screen. Its name: `MKW_TITLE_NAME` in `config/local.env`, else the dump's control data
   when it has any, else the neutral default of `titles/mkw/param.json` (`tools/pkgbuilder/title_name.py`, D-104).

Saves and settings live in the data folder: `/data/mkw/game/profile` (the game's save) and `/data/mkw/game/mkw.ini`;
reinstalling or updating the package keeps them. (`MKW_PS5_SAVEDATA=1` uses PS5 system save data instead: off by
default, UNVERIFIED.)

## Keeping the repository clean

`docs/CLEAN_REPO.md` says what the repository holds and why. `tools/pkgbuilder/check-clean.sh` (tree, `staged`,
`history`) refuses game containers and formats, compiled shaders, textures, executables, key material and lifted C
everywhere, and binaries, large files, pictures, fonts and media outside `tools/pkgbuilder/clean-allow.txt`.
`tools/install-hooks.sh` installs it as the pre-commit hook; `tools/ci-clean.sh` runs the tree, the whole history and
`tools/pkgbuilder/test_detect.py` (the dump detection on small synthetic inputs).
