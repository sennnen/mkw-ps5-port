# State

Last updated: 2026-11-14 (after D-137). Read this and DECISIONS.md first. The earlier dated status log, including
our own lifter's history before mkw-recomp, is in [STATE_HISTORY.md](STATE_HISTORY.md).

## Summary

The port is mkw-recomp (MIT, `mkwr/`, D-054) with a PS5 platform layer of ours, running natively on a jailbroken PS5
(firmware 9.00, etaHEN 2.5B). The game plays from boot through VS, Grand Prix, Knockout Tour, Free Roam and time
trial; in 60 fps mode a VS race runs at 59.2-59.9 fps. Output is 4K at 119.88 Hz with VRR, and HDR10 follows what
the console outputs, both chosen automatically. Upstream mkw-recomp was merged on 2026-11-14 (D-133, 314 commits) and the merged build
races on the console (mg1a, mg2a: no errors, 59.2-59.5 fps). What is left: a few late frames a minute in the laps,
the merged HDR path not yet seen on the TV, the package not yet installed on the console, and one unexplained hang at
race start seen once.

## How to build and run

- **One-command package** from your own decrypted 1.0.0 dump: `./build-ps5-pkg.sh` (prerequisites, dump forms,
  stages, layouts: [BUILD.md](BUILD.md); packaging and the console tests: [PS5_PKG.md](PS5_PKG.md)).
  `./build-ps5-pkg.sh --doctor` lists what is missing.
- **Development loop** (the folder title PPSA99203, served by ShadowMountPlus): `tools/ps5/build-mkwr.sh` builds the
  title into `$MKW_WORK_DIR`; it also makes the home-screen art from the dump when missing (D-133, `MKW_ART=0` skips).
- **Console**: the user runs the jailbreak (elfldr on 9021); then `tools/ps5/up.sh` (klog, FTP, title control,
  etaHEN/kstuff, ShadowMountPlus, kstuffctl). Start "PPSA99203" from the home screen, or
  `tools/ps5/run-title.py <out>/PPSA99203 --tag mkw` (`--no-upload` to run what is there).
- **Test runs**: `tools/ps5/harness.sh NAME SCRIPT SECONDS [KEY=VALUE ...]` (fresh profile; refuses a name used
  before, D-119), `tools/ps5/ab.sh PREFIX "A" "B"` (short alternating A/B races, D-133), `tools/ps5/race_stats.py
  logs/mkwr-NAME.txt` (race figures; flags a run whose frames stopped). Input scripts: `tools/ps5/race-*.txt`. In the
  Bash tool's zsh, several KEY=VALUE settings must be separate arguments (D-115).
- **Before a push**: `tools/ci-clean.sh` (D-104, [CLEAN_REPO.md](CLEAN_REPO.md)). After a day of builds:
  `colima ssh -- sudo fstrim -av`.
- **kstuff recovery** if it stays paused: `printf 'kstuff resume\n' | nc $PS5_HOST 9112` (D-112).

## What works now (seen on the console unless marked)

Gameplay
- Boot to the title screen, menus with PlayStation glyphs, character and course select, races with HUD and 23 CPU
  racers. VS race, Grand Prix (a whole cup, cr3/cr5), Knockout Tour (25 min, ko1), Free Roam (26.7 min, fr1), time
  trial; no fatal error in those runs (D-083, D-087). Idle guest memory is packed in memory (`MKW_PS5_CRAM=1`,
  D-077); without it a Grand Prix died in race 4.
- Local multiplayer with a fake second pad (mp1, D-076). The game saves (profile in the title's data folder).
- Gameplay video to the Mac: `tools/ps5/record-video.sh` (D-079, D-083).

Performance (60 fps mode, the usual VS race)
- Merged build: 59.2-59.5 fps (mg1a, mg2a, D-133). Laps 59.7-59.9 fps before the merge (D-122).
- Late frames: laps 13-25 frames a minute over 25 ms (mean 19.3, 1% low ~45.7; 23.0 and ~44.2 before D-132's
  change). On the screen 99.6-99.8% of lap frames are shown for one refresh under VRR (D-126); at 60 Hz 0.0-0.2% are
  held two vblanks, the race-start minute 0.6-0.9% (D-123).
- Race intro: one ~80-120 ms frame at the fade-in and ~10 frames of 25-45 ms in the flyover remain (D-118, D-119).
- What got it here: the system-call diet (D-086), kstuff paused while the title runs (a system call 0.80-0.87 us
  instead of ~22, D-112, D-113), the log on its own thread and quiet by default (D-099, D-100), replay chunking
  (D-084), the queue split (D-111), uploads and hashing outside the texture lock (D-115, D-117, D-121, D-124, D-132),
  the ASTC alpha cache and its seed (D-116, D-117).
- Pipelines: the offline-baked pipeline cache seed ships with the title: 17 compiles out of 2027 creations on an
  empty cache, no pipeline-build frames over 50 ms (D-107, D-114).

Output (the user's 4K 120 Hz VRR TV; [OUTPUT_MODES.md](OUTPUT_MODES.md))
- 3840x2160. The game renders at the console's mkw.ini `resolution` (2160 there, D-083); the built-in default is 1440
  with FSR 1 up to the 4K swapchain. The game's dynamic resolution stays at 1.0 (D-091).
- 119.88 Hz with VRR, chosen automatically (`MKW_PS5_REFRESH=auto`, param attribute3 0x40040; D-126, D-128).
  VideoOut reports refresh code 13 (119.88 Hz). The TV reads 60 Hz under VRR because the game makes 60 frames a
  second; fixed 120 Hz (attribute3 0x40, `MKW_PS5_REFRESH=120`) was seen as 120 Hz on the TV (D-129). Needs our RADV
  patch `tools/ps5/patches/ps5_mesa-videoout-vrr-hdr.patch`. The game simulates 60 fps: 120 Hz does not make 120 fps.
- HDR10 follows the console (D-133): upstream's `gfx_hdr.c` with `wsys_hdr()` answering from VideoOut's output
  status; peak from the console's HDR calibration (4135 nits on this TV, D-131), paper white 203. HDR off on the
  console gives SDR; a refused HDR10 swapchain falls back to SDR. Before the merge the user saw the HDR picture
  "not washed" (D-131); **the merged HDR path is not yet seen on the TV: UNVERIFIED by eye.**
- Audio: 5.1 from the game's own mix through an 8-channel port, stereo fallback (D-066; run i2: 0 late grains).

Controller and system
- The DualSense drives the game (the user's play sessions, D-070): Cross = A, Circle = B, Square = X,
  Triangle = Y, L2/R2 = ZL/ZR, Options = PLUS. The controller guide shows a DualSense on the pause screen (pad2,
  D-087). Built in D-064 to D-066: per-player light bar, two-motor vibration, gyro, the touchpad's settings menu,
  the PS button pausing the game, the PS5 user's name as the nickname.

Package and build
- `build-ps5-pkg.sh` runs the whole pipeline from a decrypted dump (no decryption, no keys: D-104).
- Both test packages (PPSA99204) are built and verified on the Mac and copied to the console's `/data/pkg/`: the split one
  (`mkw-test.pkg`, 128 MB) and the full one-install one (`mkw-full.pkg`, 23.25 GB, built at full size for the first
  time, round trip matched: D-137). Not installed yet: see Known problems.

## Known problems and open items

- **Package not installed on the console.** Installing from a payload was refused on 9.00 in every form tried
  (PS5_PKG.md, "Remote install"); the code was removed. The package waits in `/data/pkg/mkw-test.pkg` for etaHEN's
  installer (`DPI=1` in `/data/etaHEN/config.ini`, a change to the user's setup: the user's call) or the home screen's
  package installer by hand; `/data/pkg/mkw-full.pkg` is test B's full package. An installed title's sandbox and
  `/data` access are UNVERIFIED.
- **One hang at race start** (csa1, D-132): frames stopped ~1 s into the race, on the old commit path
  (`MKW_TEX_COMMIT_SEND=1`); not seen in 12 other races. UNEXPLAINED.
- **Late lap frames**: the replay's first-use texture bursts for textures the game streams in (D-122). The upload
  workers' commits and image creation still hold tex_lock (D-132). Many ways of spreading the work measured no gain
  (D-117 to D-125, D-132). Texture pop-in is allowed if it looks clean (D-124).
- **Not seen by eye**: the merged HDR path, the TV's own VRR indicator (D-128), ground "fighting" in motion with
  `MKW_SPARSE_SKIP=0` and `MKW_ANISO=game` (D-109), the DualSense light bar colour.
- **Not seen on the console**: a second real DualSense joining, a DUALSHOCK 4 over USB (`MKW_PS5_DS4`), the PS5
  keyboard (`MKW_PS5_IME`), PS5 system save data (`MKW_PS5_SAVEDATA`), kstuffctl's auto mode for home-screen
  launches (`MKW_KSTUFF_AUTO`, D-113).
- **Frame generation** (upstream's `MKW_FRAMEGEN`) runs on the PS5 but costs the game 9-11 fps (D-135): off.
- **Shaders not translated again** with the merge: the merged translator changes 39 % of the programs, whose
  pipelines would then build at first use until a new seed is baked, and their rendering is not yet looked at
  (D-133, mkwr/UPSTREAM.md says how to do it). The user's call.
- No network on the PS5 port: Online Play returns to the title menu, Wireless Play's error is dismissed; upstream's
  LAN play (merged) is not tried on the PS5.
- Native mesh shaders hang the GPU (`MKW_MESH_COMPUTE=1` runs them as compute). The 8192x8192x68 material arrays
  leave out their top level (`MKW_SPARSE_SKIP`): the mapping limit with RADV's sparse residency.
- Baked textures (`MKW_TEX_BAKED`) render right but make the race slower: off (D-114).
- The console's control service drops now and then (harness.sh brings the services back).

## Settings that matter

Play: `tools/ps5/env-play.txt` goes to the console's `game/env.txt` (the built-in defaults plus `MKW_PS5_STATS=60`
and vibration off for quiet nights). No `MKW_INPUT_SCRIPT` (it presses buttons) and no `MKW_SHOTS` (a screenshot
stalls ~0.5 s) for play. 60 fps mode (`MKW_FPS=60`, `MKW_REPLAY_PAR=1`, `MKW_FRAME_STEP=1`) and 2160 lines are
the PS5's built-in defaults since D-134 (before, a home-screen start ran the built-in 30 fps, no frame step and no
replay chunks: only test runs, which set them, had 60). `config/local.env` sets `MKW_KSTUFF_PAUSE=1`.

On by default on the PS5 (switch to the old way in parentheses where useful):
- Output: `MKW_PS5_REFRESH=auto`, `MKW_PARAM_120HZ` vrr (0x40040), `MKW_PARAM_HDR=1`, `MKW_HDR=auto` (`off`);
  `MKW_HDR_PEAK_NITS` and `MKW_HDR_PAPER_WHITE` override the levels.
- Logging: `MKW_LOG=quiet` (`verbose`; harness.sh writes verbose), `MKW_PS5_LOG_ASYNC` (`0`).
- Memory: `MKW_PS5_CRAM=1`, `MKW_GPU_MEM_LIMIT` 4608, `MKW_GPU_TIMESTAMPS=0` (D-091).
- Replay and textures: `MKW_SUBMIT_CATCHUP=prev`, `MKW_DYN_DIFF=1`, `MKW_QUEUE_SPLIT=1`, `MKW_REG_QUEUED=1`,
  `MKW_TEX_LEASE`, `MKW_TEX_UP_UNLOCK=1`, `MKW_TEX_UPJOB=1`, `MKW_TEX_ROMFS_STATIC=1`, `MKW_ASTC_ALPHA_CACHE=1`,
  `MKW_SPARSE_BINDER=1`, `MKW_TEX_COMMIT_SEND=0` (D-132; 1 restores the send under tex_lock).
- Pipelines: the seed (`MKW_PIPE_SEED=0` turns it off), `MKW_PIPE_WARM=1`, `MKW_PIPE_DELTA=1`, `MKW_PIPE_PREBUILD=0`,
  `MKW_MESH_COMPUTE=1`.
- Off: `MKW_TEX_BAKED`, `MKW_PS5_SAVEDATA`, `MKW_PS5_IME`, `MKW_FRAMEGEN`.

Diagnostics: `MKW_SLOW_REC_MS` (slow recordings, tex_lock holders), `MKW_REPLAY_LATE_MS` (late frame anatomy),
`MKW_TRACE=perf MKW_PERF_SLOW_MS=25` (slow frames for race_stats.py), `MKW_PS5_PROF` (profiler).

## Next three steps

1. The user's eyes on the TV with the merged build: HDR (auto) and the VRR indicator. Then the package: the user
   picks the install route (etaHEN `DPI=1` or the home screen's installer) for tests A and B of PS5_PKG.md
   (both packages are in `/data/pkg/`).
2. Stutter: take the upload workers' commits and image creation off tex_lock (per-entry locking, D-132), measured
   with `tools/ps5/ab.sh`.
3. The race-start hang (csa1): keep `race_stats.py` flagging stopped runs; if it comes back, take the stacks of the
   stopped threads before anything else.
