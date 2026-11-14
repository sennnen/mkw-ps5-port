# State history

The earlier status log of docs/STATE.md (2026-11-07 to 2026-11-14), moved here verbatim on 2026-11-14 and kept for reference; the current state is docs/STATE.md.

## Where it stands (2026-11-12, 14:30)

Seen working on the console today:
- **60 fps mode** (`MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1`): 57-58 fps at 0.997x and full resolution in a
  24-racer race; on the display 95-98% of frames stay one vblank (D-098). The system-call diet (D-086), the replay
  chunking (D-084) and the game's dynamic resolution left at 1.0 (D-091) got it there. Our log lines were stalling
  their threads at ~25 us a byte (klog); a writer thread takes them now (D-099, `MKW_PS5_LOG_ASYNC`, lg1/lg0): frames
  over 25 ms -33%, fps unchanged. Left: frames 1-8 ms over a vblank (throughput) and 40-200 ms replay spikes
  (PERF_60.md (l): next counters).
- **Rendering**: the title scene's garbage frames are fixed (D-094: trims keep GPU-rendered content); the purple
  backdrops (D-069); depth bias in D24 steps and uniforms snapshotted at the submit (D-085), by eye still to do.
- **Memory**: `MKW_PS5_CRAM=1` is the PS5 default (D-077). Grand Prix cup 0 with all four races (cr5), Knockout Tour
  25 min (ko1, ms1), Free Roam 27 min (fr1), no fatal error; the reclaimer is paced and fair (D-090).
- **Local multiplayer** with a fake second pad (mp1); the controller guide's grey DualSense on the pause screen
  (pad2); video capture, also of the title scene (D-092); RADV at PS5_Mesa 0f86253f674 + `wsi_videoout_handle()`;
  the display clock and `display:` lines (D-097).

Not seen on the console yet: the real `.pkg` installed (`./build-ps5-pkg.sh`, D-081); a second DualSense joining and
the DUALSHOCK 4 over USB (`MKW_PS5_DS4=1`); PS5 keyboard and save data (`MKW_PS5_IME`, `MKW_PS5_SAVEDATA`); D-078's
and D-085's rendering fixes by eye (text, depth bias); the title screen's attract scene.

- **Catch-up off, measured** (D-093, PERF_60.md (j)): `MKW_SUBMIT_CATCHUP=0 MKW_EARLY_READ=3 MKW_REG_QUEUED=1` is clean
  (no early reads, no input changes by `MKW_LATE_READ_CMP=1`, no flashes on video) but not faster (lr2 = dr1): frames are
  paced to the vsync and the tail is the replay's. Defaults stay `prev`. Next: `MKW_RELEASE_DRAIN=blit` (built): the
  replay thread no longer waits for the present's vsync before queued texture releases (2-7 ms a frame now).

- **Replay CPU per draw** (D-101, PERF_60.md (n)): ~12 us a draw on the chunk threads, ~75 % our own work. Per-draw
  reuse of a repeating frame's commands is the lever (~10 ms of chunk CPU a frame expected); first the census
  `MKW_REUSE_CENSUS=1` (built, runs rc1/rc2, rc2 with `MKW_DYN_DIFF=1`), then the reuse on the chunk threads with
  `MKW_REUSE_CHECK=1`.

Open: the last 4% of late frames (memory stalls; the submit catch-up, ~7 ms of a 23 ms traced frame: PERF_60.md);
120 Hz / VRR output (the user's other TV, tonight: docs/OUTPUT_MODES.md has the reasoning and a 4-run plan; the
D-089 switches `MKW_PS5_REFRESH=120|vrr`, `MKW_PS5_FLIP_RATE`, `MKW_PRESENT_PACE=content`, build option
`MKW_PARAM_120HZ`, built, not run); the display's vblank clock with a per-minute `display:` histogram of what the
screen showed, and `MKW_PRESENT_PACE=vblank` (D-095, built, not run: runs dv0/dv1 in OUTPUT_MODES.md section 5); pausing kstuff (the
user's decision: system calls cost 22-29 us each); native mesh shaders on the new RADV (not tried unattended);
the console's control service drops now and then (the harness restarts it).
Test scripts: `race-gp.txt` holds A between presses (a missed Auto-Accelerate toggle parked the kart in gq4, cr4).

## kstuff paused while the title runs (D-112 verified, D-113 auto mode built, 2026-11-12)

kstuff made every system call cost ~22 us; paused, 0.80-0.87 us and the kernel's CPU 0.43-0.49 cores instead of ~1.4
(kz1, 60 fps race 59.5-59.8 fps). `payloads/kstuffctl` (port 9112): `kstuff status | pause <TITLE> | resume [reason] |
auto on TITLE[,..] [SECONDS] | auto off`; it pauses only while the title runs, and its watchdog resumes once the
title is gone (verified kz3), writing nothing unless kstuff's own marks show it loaded. `MKW_KSTUFF_PAUSE=1` (set in
config/local.env): up.sh loads it, run-title.py resumes before launch/kill and pauses at `boot: guest starts`.
Auto mode (D-113, built, NOT run): `MKW_KSTUFF_AUTO=1 tools/ps5/up.sh` turns it on, kstuff paused 12 s after a
home-screen launch of PPSA99203. Recovery: `printf 'kstuff resume\n' | nc $PS5_HOST 9112`; etaHEN's Kstuff menu
"Pause Kstuff" toggle; re-injecting etaHEN last. Next three steps: (1) a home-screen launch with auto on: "auto:
paused for PPSA99203" ~12 s in; (2) the user closes the game: "kstuff resumed"; (3) decide whether auto mode is the
default (MKW_KSTUFF_AUTO=1 in config/local.env).

## One install (D-106, 2026-11-12, built and tested on the Mac, NOT run on the console)

`./build-ps5-pkg.sh --format pkg --layout full --out /Volumes/<drive>/mkw` makes one ~23.5 GB fake package with
everything (romfs.img, `spirv.pak` = the shaders in one file, the seed, texbake.pak with `--with-textures`); installed,
the title makes its own folder (`/data/mkw/game`, or `/download0/mkw/game` if `/data` cannot be written) and shows a
panel instead of crashing when files are missing. `--title-id PPSA99204` = a second title beside the folder title.
Tested with a stand-in RomFS (the Mac has ~26 GiB free: the full one needs ~45 GB on an external drive). Next: (1) test
A of docs/PS5_PKG.md tonight (split PPSA99204, env.txt pointing at the folder title's big files: install, the panel,
the sandbox's /data, saves in /data/mkw/PPSA99204); (2) test B, the full package from an external drive; (3) then
decide the release title id and move the saves.

## Output on the new TV (D-126, 2026-11-13)

The console is on a 4K 120 Hz VRR TV. VideoOut reports 3840x2160 at 119.88 Hz with the param (D-128; D-127's
retraction was wrong); the refresh follows the 60 fps frames (VRR). The TV's VRR indicator is not yet confirmed by eye. Needs our RADV patch (WSI took VRR
idling for a refusal). HDR10 (D-130, D-131): automatic when the console outputs HDR, peak from the user's calibration (4135 nits); the user
saw it "not washed". Stutter (D-132): tex_lock holders logged; the batch send no longer runs
under the lock (-16% lap frames over 25 ms). Next three steps: (1) the user's eyes on HDR (auto) and VRR; (2) the
workers' commits and image creation off tex_lock (per-entry locking); (3) the race-start hang seen once (csa1).

## Where the stutter work ends (D-122, 2026-11-13)

On screen (D-123): the laps show 2-7 repeated frames a minute (0.0-0.2% held two vblanks), the minute of the course load
and intro 0.6-0.9%. The game-side late frames (13-22 a minute over 25 ms, 1% low 44-50) are the
replay's bursts of first-use texture work for textures the game streams in. Every way of spreading or moving that work
tried so far (unlocked uploads, unlocked creation, pre-passes, smaller chunks, idle warming, upload workers D-124)
was measured and none moved the figures beyond noise. Pop-in is allowed if it looks clean (D-124 corrects D-122). The Mac's disk: `colima ssh -- sudo fstrim -av` after a day
of builds (memory note). Next three steps: (1) run inl1 (D-125's inline-upload line) and route what it names to the upload workers;
(2) image creation and the ASTC alpha off the chunks, or a clean stand-in; (3) eyes-on ground fighting, package test A.

## CPU of the replay threads (D-120, D-121, 2026-11-13)

Call-chain profile of a race: texture storage hashing 25% of the drawing threads' CPU, lock spinning 20%. Cut: hashing
-25% (game-file textures checked by a sample), spinning -47% (shared-lock fast paths), the traffic census off after frame
1800. Lap frame figures unchanged (1% low 44-52, 11-23 frames a minute over 25 ms): the spikes are first-use bursts.

## Slow frames (D-116 to D-118, 2026-11-12/13)

The race's laps run at 59.7-59.9 fps, 1% low 43-51 (best runs 51-58), 7-25 frames a minute over 25 ms, 99.6-99.9% of
frames one vblank on the display (fin1-fin3; at the start of the day 1% low 33-44 and 22-77 frames over 25 ms).
D-119: runs u0/u1, q0-q2, r1/r2 reused old profile names (another course): their numbers are void; the harness now
refuses a name whose profile exists. What did it: the ASTC BC1/BC7 decision cached by content (D-116), kept in
astc-alpha.bin and seeded for a fresh install from the texture bake's index (astc-alpha.seed.bin, D-117), and streamed
textures' uploads staged outside the texture lock (D-115, D-117). `MKW_SLOW_REC_MS=20` logs any slow recording's
anatomy. The sparse lock is off the recording path (D-118: binder thread, lock-free checks). The race start's hitches are
located (PERF_60 (t)): the game's loading on the pre-race screen, the fade-in's first frame, a 0.25 s run in the intro.
Next three steps: (1) the intro's first-use work (image creation outside tex_lock would let a pre-pass pay);
(2) entry creation outside tex_lock (would make MKW_TEX_PREPASS pay); (3) eyes-on ground fighting (`MKW_SPARSE_SKIP=0`,
`MKW_ANISO=game`).

## Texture lock (D-115, 2026-11-12)

Uploads of streamed ASTC textures are copied into staging without tex_lock (`MKW_TEX_UP_UNLOCK`, PS5 1): lock holds in
the storage check halved, lock stalls in long frames -39%, fps within noise (u1/u0, PERF_60 (q)). Long frames are now
mostly one long chunk with the other chunk threads idle. Next three steps: (1) what makes that chunk long (stall
profile of the busy chunk, per-draw costs); (2) a lock-free first-binding check; (3) eyes-on ground fighting
(`MKW_SPARSE_SKIP=0`, `MKW_ANISO=game`).

## Offline bakes on the console (D-114, 2026-11-12)

- **Pipeline seed works**: sd1 started on an empty cache dir with the uploaded seed (37 462 keys, 47.7 MiB merged in
  220 ms): 2027 creations from the cache, 17 compiled, 0 frames over 50 ms from pipeline builds. Shots fine.
- **Baked textures are slower, stay off**: tb1 (`MKW_TEX_BAKED=1`, 14.6 GB texbake.pak, kart driving) hit 100% (0
  misses, 0 failed) and looks right, but 53.0-58.4 fps, 1% low 17-27, 87-264 frames a minute over 25 ms, against kz1's
  58.4-59.8 / 34-44 / 23-77. Texture upload 0.24-0.41 ms a frame (GPU ASTC path 0.02-0.06); 100-620 MiB of BC7/RGBA8
  every 5 s in a race, 0.1-1.1 s of pread + zstd work on the uploading thread per 5 s; frames over 50 ms with replay
  their largest part 15-33 a minute (kz1 2-11). The race re-uploads streamed textures all the time, and the GPU decode
  of the much smaller ASTC is nearly free. Next (only if wanted for the BC7 quality): do the read + decode on a worker
  ahead of the replay (like texpre), keep decoded results in RAM, then measure again.
- **Next three steps**: (1) eyes-on ground fighting with `MKW_SPARSE_SKIP=0`, then `MKW_ANISO=game`; (2) package test
  A (PPSA99204, docs/PS5_PKG.md) with the seed in the package and no texbake.pak; (3) the 120 Hz/VRR plan.

## Baked textures (D-103, 2026-11-12, built; run on the console in D-114: slower, off)

`tools/ps5/bake-textures.sh scan|bake|verify` bakes the RomFS's 57 073 distinct ASTC textures (37.2 G texels) into the
form the PS5 uploads (BC7 / BC1 / RGBA8, each block the better of bc7enc and the runtime's encoder: 0 textures worse,
BC7 +3.7 dB mean), keyed by the storage's XXH3, in one `texbake.pak` (~16 GiB, ~1-1.5 h; builder stage `textures`,
`--with-textures`). Runtime `MKW_TEX_BAKED=1` (off) uploads hits with no GPU decode; `MKW_TEX_BAKED_STATIC` checks
baked images by a 4 KiB sample (230 ambiguous textures flagged, full hash). docs/TEXTURE_BAKE.md. Next: (1) the trial
pack run tb0/tb1 (D-103 has the steps): hits, misses, astc GPU ms, shots; (2) the full bake once the Mac has ~17 GiB
free; (3) `MKW_TEX_BAKED=1` as the PS5 default, and the bake's kind used at image creation (skips the alpha scans).

## Replay at 60 fps (D-084, 2026-11-12)

A race frame is one submit of 1 700-2 600 draws plus four small ones; MKW_REPLAY_PAR records the big one in chunks.
Its span was set by one long chunk (the planner never cut passes over one depth buffer). PS5 defaults since build 4:
5 chunk threads, 256-draw chunks, cuts at target changes over a one-layer depth image (MKW_REPLAY_PAR_SAMEDEPTH) and
in passes at one chunk size (MKW_REPLAY_PAR_INPASS_X), replay threads above the guest's priority (MKW_REPLAY_PRIO),
texture hash without tex_lock (MKW_TEX_HASH_UNLOCK), repeat GPU-written marks skipped (MKW_TEX_WRITTEN_MEMO), frees and
timestamp moves after the waiters wake (MKW_CB_LATE). Same-build A/B q0b/q3: 40.4/48.3/52.1 against 38.8/41.2/45.5 fps.
Tools: MKW_REPLAY_CENSUS=1, the fence-wait split, `frametime:   frames by ms`, the within/over-16.7 ms timeline
(MKW_TRACE_TL), `mkwr/tools/run/crit_path.py --sites ELF --base 400000`. Next: r0-r3 (build 5: histogram, DEPTH=0,
CATCHUP=queued with shots, PRIO=normal); the remaining long chunk; the guest's ~15 ms of the critical path; read traps
on the PS5 to drop the catch-up.

## System calls on the hand-off path (D-086, 2026-11-12)

~18 000 futex waits, ~17 500 wakes, 12-17 000 sched_yield a second in a race at ~25 us each (PERF_60.md f). PS5
defaults now: adaptive spin before condition-variable sleeps (`MKW_PS5_SPIN`, 15-200 us, 4 spinners) and guest yields
as a 2 us spin (`MKW_YIELD_SPIN_US`); batched wakes (`MKW_PS5_NWAKE`) off (nothing to batch). Same-build A/B: race
**55.8 fps against 49.9** (sys1/sys0), frames within 16.75 ms 43-68% against 6-26%, sched_yield 358 -> 6 a frame,
futex 382/371 -> 251/241. New 5 s lines: `platform: system calls a frame`, `cond waits a frame`, `sched_yield a frame
by caller`, `kernel: guest yields`. Host test `tests/ps5_sync/run.sh tsan`. Next: the ~240 hand-offs a frame that
still sleep (crit trace with the diet on: which are on the path), kstuff pause (the user's call) for the rest.

## Package builder (D-081, 2026-11-12)

`./build-ps5-pkg.sh [DUMP] [--format pkg|ffpkg|exfat] [--layout split|full] [--with-data]` runs the whole pipeline from
the user's dump to `<MKW_WORK_DIR>/pkgbuilder/out/*.pkg`, skipping up-to-date stages (`--doctor`, `--dry-run`, `--clean`,
`--force/--skip STAGE`); guide in `docs/BUILD.md`. Works with everything cached (18 s to the .pkg); fresh runs of the
long stages and `--with-data` not yet run. Decrypted dumps only: NSP/XCI/NCA are refused, no decryption, no keys (D-104).
Before a push: `tools/ci-clean.sh` (tree, history, builder tests; `tools/install-hooks.sh` once for the pre-commit check;
`docs/CLEAN_REPO.md`). Next: a first full run from a clean work dir when the Mac is free;
try `--with-data`; install the builder's .pkg on the console.

## GPU timestamps, the game's dynamic resolution, GPU profile (D-082, 2026-11-12, built, NOT run on the console)

The game measures its GPU frame from two timestamp reports (meter main+0x773c) and a controller (main+0x36390) moves a
scale from it; our submit-time reports made the meter read ~0, so the scale sat at its top. `MKW_GPU_TIMESTAMPS`
(PS5 default 1) writes a Vulkan timestamp query at each report and gives the game the GPU's time. New lines:
`dynres:` every 5 s (scale, floor, the game's GPU ms a frame, target), `vk: counter reports in 30 s`, and with
`MKW_GPU_PROFILE=1` `gpu: ms a frame` by group (shadow, depth, full, half, small, compute, mesh, copy, astc, present).
Next: runs gt0/gt1 (D-082) at 60 and 30 fps; check the scale moves and whether the 3D passes shrink with it (the
scale being the resolution is UNVERIFIED); then act on the profile (barriers before every pass, mesh as compute,
`MKW_ANISO=game`, FSR's RCAS). The pf runs were at `MKW_RESOLUTION 2160` (mkw.ini on the console).

## Now: mkw-recomp on the PS5 (2026-11-10, D-054, D-055)

The port is mkw-recomp (MIT, `mkwr/`) with a PS5 platform layer of ours. Our own lifter, runtime and
translator (below this section) are superseded and stay only for reference.

Playing it on the console: after the jailbreak, `tools/ps5/up.sh`, then start "PPSA99203" from the home screen (or
`run-title.py ... --no-upload`). For play, `game/env.txt` should hold no MKW_INPUT_SCRIPT (it presses buttons) and
no MKW_SHOTS (a screenshot stalls ~0.5 s); the built-in defaults are what the tests ran with. A DualSense drives it:
Cross = A (confirm), Circle = B, Square = X, Triangle = Y, L2/R2 = ZL/ZR, Options = PLUS (Free Roam on the title menu).

What works on the console (PPSA99203, `tools/ps5/build-mkwr.sh` then `run-title.py <out>/PPSA99203 --tag mkw`):
- **The game runs from boot to a race on the PS5** (2026-11-11): loading map, the 3D title scene, the main
  menu, character select (PlayStation button glyphs), course select, and a time trial with HUD, timer and
  mini-map. Screenshots: `MKW_SHOTS` + `tools/ps5/pull-shots.sh` (or curl the newest `game/shots/fNNNNN.png`).
- Automatic menu presses: `game/race.txt` (MKW_INPUT_SCRIPT: the quick-race presses, then A held from
  ReadyRace+300) with `MKW_SEQ_NODES=/app0/game/seq_nodes.tsv` (made by `uv run tools/analisis/bindb.py` and
  `MKW_GAME=$MKW_DUMP_DIR/base uv run tools/analisis/seq_nodes.py` in mkwr/, uploaded to game/).
- **Speed (runs 54-55, 2026-11-11): full game speed at the locked 30 fps** in a 24-racer VS race (~1.00x) once the
  diagnostics are off: the stack report (MKW_PS5_STACKS) and full-size screenshots (MKW_SHOTS, ~650 ms each) caused
  the dips seen before. Use `MKW_PS5_STATS=30` for the cheap numbers. 60 fps is not reachable yet: 35-39 fps, with
  the command replay at ~25 ms a frame (run 56). Boot to race ~45 s.
- **VS Race with Smart Steering** (run 47 on): `game/race.txt` goes Title -> VS Race -> character -> kart select
  Settings (X), Smart Steering on (RIGHT), B, kart A -> rules A -> world map A -> course A -> confirm A, then A held.
  Mario follows the course for all 3 laps with 23 CPU racers and items, and won one (run 55: FINISH 1st, results).
  Scripts: `tools/ps5/race-vs.txt` (the Smart Steering toggle is saved with the game: its "#once" lines only once),
  `tools/ps5/race-cup.txt` (A every 5 s: keeps a cup going), `tools/ps5/race-tt.txt` (time trial),
  `race-free.txt` (Free Roam: PLUS), `race-ko.txt` (Knockout Tour). The game saves its menu cursors (the title menu
  wraps around), so a blind script works only from the cursor state it was written for; PLUS for Free Roam is the
  one path that does not depend on it.
- **Free Roam** (the open world) works at full speed: PLUS on the title menu (`tools/ps5/race-free.txt`), runs 63-66.
- **Resolution**: the PS5 presents a 3840x2160 swapchain; the game rendered 1920x1080 because the window had 1080
  lines when the output patch read it. Default now `MKW_RESOLUTION=1440` (the game's own docked size). 2160 holds full
  speed in Free Roam (run 66) but a VS race then runs short of direct memory (run 67: the 33 MB screenshot buffer was
  refused). The title heap (malloc, ps5platform/heap.h) shares the 12 GiB direct pool with the guest memory we back
  (~5.1 GiB in a race) and the GPU (MKW_GPU_MEM_LIMIT 5120): `platform: title heap ...` with MKW_PS5_STATS.
- The console's run settings are built-in defaults since 2026-11-11 (the menu's rows FPS, RESOLUTION, ASYNC_PREEMPT,
  PIPE_PREBUILD in cfg.c's table under `PS5_OR`; the others in ps5_sys.c `ps5_defaults`, below env.txt):
  MESH_COMPUTE=1, PIPE_PREBUILD=0, VRAM_HEADROOM=0, ASYNC_PREEMPT=2, FPS=30, SPARSE_MIB=1536, GPU_MEM_LIMIT=6144
  RESOLUTION=1440, TEX_HASH=8 (at 1 the title idled at 0.3-0.6x, run 88), GPU_MEM_LIMIT 4608 (5120 from run 46 to 94: at 6144 the title heap ran out after 40 s of a VS race).
- DualSense light bar set red at pad open (MKW_PS5_LIGHTBAR; the call returns 0; the colour is UNVERIFIED by eye).
- The platform layer, checked piece by piece by `titles/platprobe` (DECISIONS D-055).

- **Gameplay video** (D-079, not yet run on the console): `tools/ps5/record-video.sh NAME SCRIPT SECONDS MKW_VIDEO_FRAMES=ReadyRace+0-60` streams MJPEG 1280x720 at 30 fps and the audio to this Mac (nc) and makes `logs/video/NAME.mp4`. Check the `video:` log lines (dropped frames, encode ms, host cached). D-092: a send queue and sender thread; the title screen and CATCHUP=queued captured ~1 frame in 22 before (a blocking send held the ring).

PS5-native features (D-064 to D-066; each has a switch, see DECISIONS):
- Controller guide (pause menu): a DualSense picture in the game's style in place of the Pro Controller (D-068;
  the mechanism works on the console, run pad1). The art (v4, D-074, `tools/ps5/pad_art.swift`, files in game/padart/)
  is traced from the MIT DualSense template of e7d/gamepad-viewer by `tools/ps5/pad_trace.py` (v3, drawn from memory,
  was rejected for its proportions); `MKW_PS5_PAD_ART` is off by default until the user approves the previews
  (`$MKW_WORK_DIR/mkwr/padart/v4-compare.png`, `v4-ingame.png`, `v4-overlay.png`); UNVERIFIED on the console.
- DualSense: per-player light bar, two-motor vibration, gyro, touchpad (hold 1 s or a two-finger tap opens the port's
  settings menu, styled for the PS5), optional R2/L2 accelerate/brake (`MKW_PS5_TRIGGER_ACCEL=1`), Circle-confirm swap.
- System: the PS button / home screen pause the game and fade audio; rest-mode resume; the PS5 user's name is the
  game's nickname; language mapping. Off until seen working: PS5 keyboard (`MKW_PS5_IME`), PS5 save data
  (`MKW_PS5_SAVEDATA`, copies the old save, never deletes it).
- Audio: 5.1 through an 8-channel port (stereo fallback), adaptive prefill, per-minute stats (run i2: no late grains).
- Picture: SMAA works (pushed constants reach constant bank 24), FSR 1 from 1440p to the 4K swapchain, 16x
  anisotropy, depth tiles written out after clears (GFX1013 HTILE bug).
- Packaging: `tools/ps5/make-pkg.sh` makes a ShadowMountPlus exFAT or UFS2 `.ffpkg` image (tested on the Mac), or a
  fake `.pkg` through ps5upload's fpkg crate once `tools/ps5/setup-pkgtool.sh pkg` may build it (needs the user's OK);
  home-screen art from the user's dump at build time (`tools/ps5/make-art.sh`).
- 60 fps: `MKW_SUBMIT_CATCHUP=prev` (PS5 default) + `MKW_REPLAY_PAR=1`: 42-44 fps at MKW_FPS=60 (was 32-35).
- Full speed above 30 fps (D-071, built, NOT run on the console yet): `MKW_FRAME_STEP=1` with `MKW_FPS=60` makes the
  game step by real time (1 or 2 vsyncs a frame, the game's own mode 0) instead of 1/60 s a frame, and presents hold
  one vsync: the 42-44 real frames a second should then play at ~1.00x instead of 0.72x. `MKW_FRAME_STEP=game` is the
  game's own controller fed the whole frame's time. `MKW_MINIMAP_3D=0` (Graphics tab) keeps the mini-map flat. A/B
  runs fs0-fs3 in D-071; if they hold, `MKW_FPS=60` + `MKW_FRAME_STEP=1` can become the PS5 default.

Local multiplayer (D-076, built, NOT run on the console yet): Multiplayer looked disabled because the controller applet
(asked for exactly 2 players) answered "0 players" with one DualSense. It now waits up to 300 s (`MKW_PAD_WAIT`) for
more pads: turn a second controller on, press its PS button, pick a user or guest; Back on player 1 cancels. Banner +
system notification while it waits (both UNVERIFIED). Fake pads: `MKW_PAD_FAKE=N` (players 2..; `p2 ...` script lines,
`MKW_INPUT_SCRIPT2`, `MKW_PAD_FAKE_MIRROR=1`). Run: `tools/ps5/harness.sh mp1 tools/ps5/race-mp2.txt 600
MKW_PAD_FAKE=1 MKW_SHOTS=1200-30000:600`. DUALSHOCK 4: `MKW_PS5_DS4=1` (USB cable route + scePad diagnostics), UNVERIFIED.

Play session 1 (the user, 2026-11-11 evening, D-070; fixes built, NOT yet run on the console):
- The crash after 11 min (Grand Prix, after its first race) was the direct pool run dry, reported as an access violation in our own
  fault path. A fault that finds no memory now waits up to 3 s while zero units and released/idle textures are given
  back, then says "out of memory". Grand Prix still needs less memory to last (D-063, D-067).
- Hitches: the pipeline cache was written whole every 20 s (0.3-1.9 s stops when memory is short): now saved in
  pieces (`MKW_PIPE_DELTA=1`, `pipeline-cache.bin.delta`); zero-reclaim passes ran on the replay thread (0.4-0.7 s):
  now on the reclaimer's thread; one pipeline worker: now three, one at most on optimised builds.
- Run sh1 (D-072): the pieces work on the console. The main pass waited for every new pipeline because of our own
  fresh-target rule; a pass of last frame's shape is now skipped instead (`MKW_PIPE_SKIP_SHAPE=1`, not yet run).
- To check on the console: runs d70a-d70d in D-070's hand-over (a Grand Prix with and without `MKW_PIPE_DELTA`, the
  `cache piece` and `frames over 50 ms by their largest part` lines).

Grand Prix memory (D-077): **`MKW_PS5_CRAM=1` is the console default** (runs cr3, gq4-gq7 lasted whole Grand Prix
at 0.90-0.98x; a boot stall with it was a lock cycle in vk_sync/vk_sparse, fixed). Runs to make with the new defaults:
cr4 (cup 0), ko1 (Knockout Tour), fr1 (25 min Free Roam). Earlier notes:
- `MKW_PS5_CRAM=1`: the swap's machinery with an in-memory zstd store in place of the file. Idle guest units
  (unchanged for 60 s, never GPU-imported) and cold texture storage are packed while less than 1 GiB is free; a touch
  unpacks them (fault handler, ps5_mem_touch for the kernel). Host test `tests/ps5_mem/run.sh` (plain, asan, tsan)
  passes. New log line every 30 s with or without it: `platform: mem:` (pool free, guest by region, packed, ratio,
  page-ins/s, title heap, GPU driver). Console runs to make: cr0/cr1 in D-077.

Rendering consistency (D-078, built, NOT run on the console yet): glyph caches the CPU fills (no WriteTexels) were hashed only every
8th check (more with the D-075 backoff), so new text showed late or wrong: CPU-rewritten textures now hashed every check
(`MKW_TEX_HASH_EXACT_KIB=8192`); one-level ASTC UI pictures stay RGBA8 (`MKW_ASTC_UI_RGBA=1024`, costs memory: check);
draws wait up to 3 ms a frame for a building pipeline (`MKW_PIPE_WAIT_MS=3`). Runs tx1 (with MKW_USNAP_CMP=1: the uniform
race of upstream #61) and tx0 (all three off), D-078. Next: read tx1/tx0; if tx1 shows uniform ranges changing in menus,
A/B `MKW_USNAP_AT_SUBMIT=1`; watch Grand Prix memory with the RGBA8 UI textures.

Rendering (D-085, built, NOT run on the console): depth bias of D24 targets in D24 steps (`MKW_DEPTH_BIAS_D24=1`),
`MKW_USNAP_AT_SUBMIT=1` by default (tx1/pr3), upstream PR #80 (`MKW_DUMP_DRAWS`, `MKW_RTSTATS`), 18c7c34, 649bab1.
"Meshes flashing" (07:00) fell in run r2 with MKW_SUBMIT_CATCHUP=queued: keep prev unless the fl0/fl1 videos say
otherwise; pipeline skips are ~50 draws a run (not it).

Broken / to do:
- Since D-061 the zero-unit reclaimer gives back all-zero guest memory when less than 1 GiB is free: Knockout Tour
  lasted 12 min with three rallies (h4). Free memory still runs as low as ~110 MiB there.
- **Long sessions run out of memory.** The guest's backed memory only grows (to 6.5 GiB after ~17 min of Free Roam,
  run 94) while the GPU and the title heap share the same 12 GiB direct pool; then a malloc fails ("nvn: command copy
  allocation"). Run 75 lasted 25 min, run 94 died at ~17 min. MKW_GPU_MEM_LIMIT is 4608 by default since then (half a
  GiB more for the guest: run 95 then ran 25 min of Free Roam at 0.998x with no heap fallback, guest 5.5 GiB). The fix is giving back guest pages the game no longer uses (e.g. all-zero
  64 KiB units, write-protected, checked and released) or holding textures once instead of twice.
- **Performance (D-075, built, NOT run yet)**: run crit1 shows the 60 fps frame paced by nvnQueueSubmitCommands waiting
  for the previous submit's replay + GPU (16 of 28 ms on the critical path), not by kernel wakes (0.8 ms). New PS5
  defaults to A/B: MKW_TEX_HASH_MAX=64 (hash backoff), MKW_GPU_POLL_US=200 + MKW_GPU_SPIN_US=2000 (GPU completion),
  MKW_GPU_TRIM_MIB=256 (trims before the GPU heap is full: the 60-123 ms vk_mem_relieve hitches). Runs pf0/pf1 in D-075.
- Race speed. Measured in the game: **every system call costs ~22 us** on this console (`platform: a system call
  costs` with each stack report; normally well under 1 us). Suspected cause: kstuff (etaHEN's kernel debugger hooks
  every system call; UNVERIFIED). The race makes ~11 000 futex waits and ~11 000 wakes a second (`platform: futex
  calls a second`, run 40). etaHEN's `/data/etaHEN/config.ini` has `pause_kstuff_on_open=0`; setting it to 1 (and
  `enable_kstuff_on_close=1`) or the kstuff-toggle payload would pause kstuff while the title runs: **needs the
  user's OK** (persistent console configuration), not done.
- The menus' blurred backdrops (mode select, character and kart select) are tinted: a known upstream bug. The dump
  (D-065) shows the tone-map grades the UI wallpaper as scene because the depth it samples is wrong there; the depth
  write-out after clears did not cure it yet (run i2). Being worked on.
- **Shaders translated again (D-069), not on the console yet**: upstream's translator fixes changed 6 360 of the
  11 587 prepared `.spv` (all valid) in `$MKW_WORK_DIR/mkwr/spirv`; the console still holds the old set
  (`spirv.prev`). Send them with `tools/ps5/upload-spirv.sh`, then the 73 that kept their size by name
  (`$MKW_WORK_DIR/mkwr/spirv-samesize.txt`), and run the title built after 3437cdd (it reads the new `"omap"`).
  Expected to change, UNVERIFIED: the title scene's glitches and the tint (the 640x360 depth downsample wrote a
  wrong depth, the probe cube's faces had shifted channels, products lost their x2/x0.5). The first run compiles
  most pipelines again.
- Knockout Tour runs the 12 GiB direct pool dry after its rally (back in the menus, ~7-8 min): D-059. Free Roam for
  20 min reaches 5.8 GiB of guest memory and the title heap falls back to libc a few times (run 92): long sessions
  sit near the same limit.
- Soft close-up textures: the 8192x8192x68 material arrays (4 x 1450 MiB BC7, 2 x 5802 MiB BC6H) still leave out
  their top level (MKW_SPARSE_SKIP; only images of 512 MiB or more since D-058, so no renders are dropped any more).
  Keeping the BC7 arrays whole (MKW_SPARSE_SKIP_MIB=2048) hits the 32 GiB mapping limit (runs 49, 57): RADV's zero
  views cover each array's whole Vulkan size (~5.8 GiB at full size, ~1.45 GiB one level down), so one array whole
  costs ~4.4 GiB of mappings. Not fixable without changing RADV's sparse residency on the PS5.
- Water reflections look blocky in places (run 47 frames); not looked at yet.
- Fixed 2026-11-11 (D-058): the intermittent early-menu crash (`Relocate` on null, runs 20, 23, 39) was our lazy
  backing clearing fresh memory after mapping it, wiping writes made meanwhile; it now clears through a window first.
- **Memory in Knockout Tour** (runs 69-73): the guest backs ~5.4-5.8 GiB, the GPU uses its whole budget (heap0 1152 +
  heap1 3413 MiB at MKW_GPU_MEM_LIMIT 5120), the title heap ~0.6 GiB: the 12 GiB direct pool runs dry after ~8 min
  (a malloc fails: "codec: out of memory"). Mappings: 11.4 GiB of sparse images stay alive (eight 4096x4096x68
  arrays after the level skip, plus 8192/16384 single layers), each zero-mapped whole by RADV; 1.3-3 GiB of the 32 GiB
  were left (MKW_PS5_MAP_PROBE). MKW_PS5_FAULT_KB=64 saved only ~300 MiB and doubled the boot (title at 40 s).
- Online Play and Wireless Play: no network on the PS5 port. Both used to stop the game (an unserved IPC call for
  sockets; an error applet for local wireless); now Online Play returns to the title menu and Wireless Play's error
  dialog is dismissed (runs 82, 85; ov_net.c, ov_system.c). Battle and Multiplayer were not reached in tests yet.
- With MKW_GPU_MEM_LIMIT 5632 the GPU stops evicting (3 trims instead of 24 in a 1440p cup) but the title heap falls
  back to libc twice (direct memory momentarily gone): 5120 stays. Some courses at 1440p dip to ~0.85x from
  evictions (run 80); others hold 0.98x (run 68).
- Native mesh shaders hang the GPU: `MKW_MESH_COMPUTE=1`. The pipeline prewarm stalls: `MKW_PIPE_PREBUILD=0`.
- Write watch by page protection exists but is off (a fault costs ~170 us here); textures are hashed instead.

Run settings in `game/env.txt` on the console (on top of the defaults): `MKW_SHOTS=300-90000:300`,
`MKW_SHOTS_DIR=/app0/game/shots`, `MKW_SHOTS_FULL=1`, `MKW_INPUT_SCRIPT=/app0/game/race.txt`, `MKW_SEQ_WATCH=1`,
`MKW_SKIP_MOVIES=1`, `MKW_SEQ_NODES=/app0/game/seq_nodes.tsv`, `MKW_PS5_STACKS=30`, `MKW_TEX_HASH=8`.
Diagnostics: `MKW_PS5_PROF=100` (profiler; see the crash note), `MKW_PS5_STACKS=<s>` (stack report, system-call
cost, futex rates and CPU split every s seconds).

Next three steps:
1. 60 fps (D-062): at MKW_FPS=60 on a fixed course (fresh-profile VS race) the game makes 32-35 fps; condition
   spins (150/400 us), the spin hand-off, the kernel wake changes, guest-to-host priorities and the core gate change
   nothing; MKW_REPLAY_PAR=1 (the frame's command buffer replayed on 3 more threads) gives 37-39 fps; 720p the same,
   so not the GPU. No host thread is saturated; guest threads spend ~85% of their CPU in system calls. Next: measure
   with kstuff paused (etaHEN pause_kstuff_on_open=1, enable_kstuff_on_close=1; the auto-mode safety check refused
   that config change, so it needs the user), then remove hand-offs from the guest frame chain.
2. Memory: run cr0/cr1 (D-077, `MKW_PS5_CRAM=1`) through a Grand Prix; if race 4 survives at ~1.00x, make it the
   default. Then the PS5_Mesa update (22 commits, its own memory fixes; steps in D-077). The mapping limit that keeps
   the material arrays one level down (RADV's zero views). Compare the menu backdrops with a Switch 2 capture.
3. PS5_NATIVE.md on this base (light bar done, adaptive triggers behind MKW_PS5_TRIGGERS, unverified).

## Before: our own lifter and runtime (superseded by the section above)


## Phase 0: exit criteria met (2026-11-07)

| Criterion | Result |
|---|---|
| Repo builds | `cmake -S . -B build -G Ninja && ninja -C build` builds `mkw-lift`; `make -C payloads` builds the payloads; `tools/ps5/build-title.sh capdump` builds the title |
| Lifter tests pass on the dev machine | `ctest --test-dir build` (or `python3 -I tests/lifter/run_tests.py --lift build/mkw-lift --out build/lifter-tests`): 43 hand-written cases + 967 random-encoding cases, 8,768 state vectors, 0 failures; 0 decoder disagreements with LLVM; harness catches planted bugs |
| Lifter tests on the PS5 | `payloads/liftcheck`: the same lifted C built for the console reproduces all 8,768 golden results (`logs/liftcheck-20261107-193305.log`) |
| Hello-world payload from this repo runs on the PS5, logs come back automatically | `tools/ps5/run-payload.sh build/ps5/hello.elf` (`logs/hello-20261107-193253.log`) |
| Vulkan capability dump from the PS5 driver saved | `docs/HARDWARE.md` (summary) and `docs/hardware/vulkan-capdump.md` (full), from the `capdump` title PPSA99201 |

## What works

- Lifter (`recomp/`): ARM64 integer data processing (immediate and register, all classes incl.
  bitfield, extract, conditional compare/select, multiply/divide, bit operations), branches
  (direct, conditional, compare/test, register, PAC variants), loads/stores (all addressing
  modes, integer and SIMD&FP registers, pairs, literal), exclusives (byte to doubleword),
  load-acquire/store-release, LDAPR, LSE atomics and CAS, barriers, hints, DC ZVA, NZCV/FPCR/FPSR/
  TPIDR system registers. Output is readable C with the address and encoding of each instruction.
- Console loop, fully scripted after you run the jailbreak: `tools/ps5/up.sh` (services, klog,
  etaHEN/kstuff and ShadowMountPlus when missing), `run-payload.sh`, `build-title.sh`,
  `run-title.py`.

## Not done / known gaps

- **Lifter: no SIMD&FP data processing** (FADD, FMUL, conversions, NEON integer and float, AdvSIMD
  loads LD1–LD4): every such instruction lifts to `rt_unimplemented`. No `CRC32*`, `LDXP`/`STXP`,
  `CASP`, `LDAPUR` (RCpc2), MSR immediate, `SVC` beyond calling `rt_svc`. No function discovery,
  no executable loading: nothing game-shaped yet.
- System registers other than NZCV/FPCR/FPSR/TPIDR* go to `rt_read_sysreg`, which the runtime
  does not have yet. `CNTVCT_EL0`, `CNTFRQ_EL0`, `DCZID_EL0` and `CTR_EL0` will be needed.
- Lifted code keeps all registers in memory (D-001): correct, slow.
- Title address space: plain `mmap` grants no 1 GiB reservation in a title (HARDWARE.md). The
  guest memory design (D-002) depends on what the PS5's virtual-memory calls allow.
- No ASTC/ETC2 on the PS5 GPU: texture path to be decided (EMULATION_LEDGER).
- Repository licence not chosen (DEPENDENCIES.md).
- Waiting on you: the game dump, Switch 2 firmware version, how you can capture reference
  footage.

## Risks

- **Dev machine is an 8 GB M1 MacBook Air.** Lifting a game this size may produce tens of
  millions of lines of C; compiling it for the PS5 on 8 GB will be slow and may run out of memory.
  Plan: many small translation units, parallelism capped by memory, `-O1` for most code; measure
  in Phase 1 once the size of the executable is known.
- Switch 2 formats are known only from secondary sources (REFERENCES.md); Phase 1 starts by
  establishing them from the dump.

## Phase 1 (binary analysis): exit criteria met (2026-11-07), with one interpretation

Base game only (the user's console has no update). Written map: docs/BINARY_MAP.md; runtime
surface: docs/RUNTIME_SURFACE.md. Established from the bytes: container format (NSO0, LZ4, all
hashes verify, DT_RELR, an extra MOD0 field), SDK 19.3.3, module linking (all imports resolve),
181,132 + 36,607 + 6,086 functions from unwind data (99% of `main`'s code), instruction mix and
lifter coverage (95.2% of `main` today; the rest is mostly floating point), import use (all 1,289
used), NVN2 entry pattern, GLSL compiler and Mono both present but not called directly.

Interpretation (D-013): "every service the game imports" is answered at the SDK-function level,
because the runtime replaces those functions (D-012). The IPC services under them are listed as
a static superset only; tracing gives the exact set if we ever need to go below the SDK.

Tools (all write to `MKW_WORK_DIR`, outside the repo): `tools/loader/nso.py`, `modinfo.py`,
`functions.py`, `insnmix.py`, `importuse.py`, `surface_doc.py`.

## Phase 2 (CPU recompilation): in progress

- **Lifter instruction coverage complete for the game**: `main` 100% of its 10.4M instructions
  (apart from 125 unreachable trap words, D-019), `subsdk0` and `rtld` 100%, `sdk` 99.9% (only
  SSL crypto, deliberately not lifted). Done this session: scalar floating point with Arm-exact NaN,
  conversion, FZ and rounding behaviour (D-015 to D-017); NEON (all arithmetic classes, permutes,
  table lookups, widening/narrowing/saturating ops, by-element, scalar forms, structure and lane
  loads/stores, D-018); CRC32; CASP.
- Tests: 67 hand-written + 5,901 random-encoding cases, 48,816 state vectors; 0 failures on the
  Mac (lifted code at -O1/-O2/-O3) and on the PS5 (liftcheck, -O2). The decoder never accepts an
  encoding LLVM calls unallocated.
- Found on the way: the game turns on flush-to-zero (BINARY_MAP.md); PS5 processes start with
  FTZ/DAZ on (HARDWARE.md); LLVM may rewrite NaN results (D-016).

## Whole-module pipeline (started 2026-11-07)

- `mkw-lift module` lifts every function of a module (unwind-table ranges plus PLT stubs) into C
  files with an address -> function table. `main`: 182,341 functions, 10.43M instructions, 712 MB
  of C in 122 files, 7.8 s. Jump tables: 2,158 resolved (92,100 case labels); 10,343 indirect
  tail calls; 47 BR sites unresolved (listed in `<out>/main_lift.txt`; they abort loudly if hit).
- Compiling for the PS5: one file (about 1,500 functions) takes 23 s and about 1 GB at -O1
  (29 s at -O2) and gives 7.3 MB of x86 code, about 86 bytes per ARM instruction, so all of `main`
  would be roughly 900 MB of code. **Register caching (D-001) is now the top optimisation.**
  `tools/build/compile-lifted.sh` compiles a whole module (4 jobs on this Mac). **Full build of
  `main` for the PS5 at -O1: all 123 files compile, 0 errors, 330 s with 4 jobs, 377 MB of
  objects** (2026-11-07).
- `titles/vmprobe` (PPSA99202): probes `sceKernelReserveVirtualRange`, fixed-address reservations,
  direct-memory mapping inside a reservation and aliasing. Written, not yet built or run.

## Runtime (started 2026-11-08)

- `runtime/`: guest memory map (QueryMemory view of one reservation, D-020), NSO loader with its
  own LZ4 decoder, function tables and indirect calls, SVCs 0x02/0x03/0x06/0x26/0x27/0x29,
  system registers (counter at an assumed 19.2 MHz), traps. `platform/host_posix.c` for the Mac.
- `tools/boottest/run.sh`: lifts `rtld`, builds it with the runtime for the Mac, and boots it against
  the real modules: `rtld` links everything and reaches `nn::init::Start`; all symbol relocations
  and relative relocations check out (D-022).
- Lifter: register caching (D-021); full PS5 build of `main`: 217 MB of code (230 MB before).
- vmprobe: titles get one 16 GiB reservation, hints honoured below 1 TiB, 12 GiB of direct memory
  (HARDWARE.md); guest addresses are host addresses (D-020).

## Mac boot (2026-11-08)

All four modules lifted (sdk now with all 9,637 PLT stubs) and built natively for the Mac
(`tools/boot/build-mac.sh --run`, about 9 minutes from scratch, seconds incrementally). The boot runs
rtld, then the SDK's start-up, until `svcConnectToNamedPort("sm:")`. Implemented on the way:
svcGetInfo 2-8, 11-15, 18, 21, 22, 28-30, 33 (several inferred, labelled in svc.c), SetHeapSize,
thread priority/core/ID SVCs, a thread table, NPDM parsing (main thread priority 44, core 0, 1 MiB
stack). `MKW_TRACE=1` logs every indirect call and jump.

### Services and kernel objects (2026-11-08, later)

The boot now runs the SDK's whole `nninitInitializeSdkModule` and `nn::time` start-up, and enters
the game's own `nninitStartup` in `main`. Built on the way (all in `runtime/`):
- IPC: HIPC/CMIF/TIPC parsing including receive-list (C) buffers, domains, control requests,
  object replies (`ipc.c`, `hipc.c`); sm with the NPDM's service list enforced (`services.c`).
- Services: `lm`, `appletOE` start-up (`applet.c`, new Switch 2 commands noted in BINARY_MAP.md),
  `pctl`, `time:u` with its shared clock page (`services_time.c`), `fsp-srv` RomFS storage
  (`services_fs.c`, not reached yet). Unimplemented services get a session whose first request
  is fatal and names the command.
- Kernel objects (`kobj.c`): events, waits, thread handles, shared memory; threads on host
  pthreads (`thread.c`); mutex / condition variable / address arbitration SVCs (`sync.c`);
  svcMapMemory; host commits widened to 16 KiB pages.
- RomFS (`romfs.c`): the extracted RomFS (205,781 files) presented as a RomFS image built in
  memory; `tools/romfstest` checks 1 in 53 files through the image's own hash tables (0 problems).
- Diagnostics: symbolized guest backtraces (`module_symbolize`, `rt_backtrace`), a crash handler
  with the guest view, `tools/loader/dis.py` (disassembly with symbol and PLT names).
- Lifter: PLT0 (lazy-binding entry) is now a function; tail jumps sync x16/x17 (PLT stubs and
  rtld's lazy resolver pass values in them); unchanged output files are not rewritten.

### Into nnMain (2026-11-08, latest)

The boot runs `nninitStartup` (the game's allocator set-up through the SDK's VammManager, enabled
by the NPDM's 64 MiB system resource size) and reaches `nnMain`'s graphics set-up. The graphics
boundary is native (D-024, `runtime/gfx.c`, `runtime/native.c`): `nv::` and `nn::vi::` entry
points are overridden, the game's 698 NVN function requests are answered (builder/state functions
by the SDK's own code, the rest by native slots), and the first NVN call that needs native code is
`nvnDeviceInitialize`. Right after it the game checks `nvnDeviceGetInteger` property 0 == 231
(API major) and property 1 >= 16. The name -> SDK address map is written to
`$MKW_WORK_DIR/base/nvn-map.txt` by grepping the boot log.

### Game threads running (2026-11-08, latest)

The boot now runs well into the game's start-up: in 10 s it makes ~1,800 IPC requests and ~1,300
RomFS reads (~170 MB) across ~45 guest threads, on the null NVN backend. Done since the last
entry: per-core priority scheduling (`sched.c`; the game depends on it), default-texture storage
sizes (device fields the SDK's layout code reads), accounts/network/friends (offline), the audio
renderer service with a null update in the SDK's expected layout, hwopus sizes, transfer memory,
a jump-table resolver fix, the memory-map lock, and diagnostics (lifter `--trace`, watchpoints,
native call counts, deterministic reservation when the host allows it).

**Where it stops:** a crash on the loader thread (0x40009), the same with all threads on one
core (`MKW_ONE_CORE=1`), so not a race. Chain established with the store watch (every lifted store
path covered):
- main+0xcc2bc4 reads object A (global main+0x33ee128, created by the main thread in nnMain via
  main+0xc2d9ac) field +88, which is only ever zeroed at allocation (sdk+0x696960).
- A+88 is installed by A's vtable entry 4 (main+0x79ddc8, store at main+0x79e3c0), which has not
  run.
- The main thread is meanwhile in a wait loop (main+0xe56e20, `this` = A+0x258) pumping
  main+0x24a900 and waiting for field +288 of object A+0x258+56 (at reservation +0x4842d898),
  which is only ever zeroed (main+0xcaedc4).
Tracing all 848 functions of `main` that store to +288, filtered to calls receiving that wait object
(`MKW_TRACE_MATCH`), finds only its set-up routine main+0xcaedc4 (which zeroes it twice). The setter
is therefore either never reached or writes through a derived pointer, a pair store or a register
offset (not covered by that scan). A second pass over 2,859 functions with pair, unscaled or
vector stores covering +288 finds none receiving the object either, so the flag is written through
a derived pointer (e.g. an atomic on an address computed elsewhere) or by code not yet reached.
Next idea: watch the flag with MKW_STORE_WATCH (all store paths are covered now) across a longer run,
and identify what the pump main+0x24a900 waits on (it returns 0 every ~50 ms). The wait object's class has two virtual methods (vtable
main+0x3260410), neither touching +288.
So both threads wait on a completion that never arrives: some earlier asynchronous step (a job, an
event, a service answer) does not complete as on the console. Next: find what sets that +288 flag
(the stores into objects of that class) and what it waits for; the pump main+0x24a900 is called
with x1 = 0x4c4b4 and returns 0 each time.

### PS5 (2026-11-08, latest)

- liftcheck on the console after this session's lifter changes: PASS (48,816 vectors).
- **The port runs on the PS5** as title PPSA99203 (`tools/ps5/build-mkw.sh`, then
  `tools/ps5/run-title.py $MKW_WORK_DIR/base/ps5-title/PPSA99203 --tag mkw`): rtld linking, the SDK's
  start-up, the services, graphics set-up on the null NVN backend and ~60 guest threads, natively on
  the console's CPU. In 30 s: ~28,700 SVCs, ~2,800 IPC requests, 856 RomFS reads (166 MB). It then
  stops at the same loader-thread crash as the Mac (below), so the console behaves like the Mac.
- Game files live in the title folder, which is all a title process sees: `/app0/game/exefs` and
  `/app0/game/romfs.img` (= /data/homebrew/PPSA99203/game). The RomFS image was sent with
  `tools/ps5/upload-romfs.sh` (resumable, appended 1 GiB chunks; the first plain upload broke off
  at 9 GB when the console dropped off the network, and the user re-ran the jailbreak).
- Host stacks for guest threads come from direct memory (4 MiB each): the threads library's own
  pool (flexible memory, ~420 MiB) ran out at ~57 threads.
- Exit ends with SIGSYS (`_exit` in a title): harmless for now, to tidy.

### Main loop reached (2026-11-08, latest)

The loader crash and the start-up wait are solved; the game runs its main loop and presents
frames (Mac: about 8 presents per second on the null graphics backend, stable for 90 s, ~700 MB
of RomFS streamed). Nothing is drawn yet: the null backend executes no draws. What it took:
- The "loader crash" was a missing launch parameter: the game is started with a preselected
  user (PopLaunchParameter kind 2, D-028). Without it the player-slot module (global
  main+0x33e8510, its list at +120) stays empty, a singleton's initialise method (main+0x79ddc8)
  returns early, and a module's start-up dereferences its null field.
- Save data in a host directory (D-028); offline services aoc, prepo, friend extras, acc
  IManagerForApplication, time 200, hid vibration, audio renderer extras; CTR_EL0.
- Real preemption by host signal (D-026) and a lifter fix (D-027): spin-waits had compiled to
  `b .` because the C compiler kept loaded values in registers across loop iterations. Both were
  needed for the job workers (cores 1-5) to finish each frame.
- Jump tables: unbounded hoisted tables, a reachable-target fallback, vtable tail calls
  classified; unclassified BRs: main 8, sdk 0, subsdk0 13.
- Host file cache race fixed (a slot could be closed under a concurrent reader).
- liftcheck on the PS5 after these lifter changes: PASS (48,816 vectors).

### Graphics: what drawing needs (established 2026-11-08)

- The game's shaders are GPU machine code: `nvnProgramSetShaders` gets, per stage, a GPU code
  address and a control section that the game has already turned into reflection data (bindings,
  names). Code is 16 bytes per instruction after a 0x80-byte program header (an NVIDIA
  Volta/Ampere-style layout; exact encoding to be established from the binaries).
- One exception: sead's primitive renderer
  (`romfs/Lib/sead/primitive_renderer/primitive_drawer_nvn2_shader.bin`) carries SPIR-V next to
  its machine code. It is the reference pair for building and checking a decoder.
- Diagnostics: `MKW_SHADER_PROBE=n` describes the first n programs' shader data;
  `MKW_SHADER_DUMP=k MKW_SHADER_DUMP_DIR=dir` writes program k's control sections.

### Display and speed (2026-11-08, latest)

- PS5: the title drives the TV through Vulkan (RADV, VK_KHR_display, 3840x2160 at 59.94 Hz) and
  shows the game's window texture at each present (D-029). Only clears and copies execute so
  far; draws are counted (shader translator in progress in its own session, `gfx/shader/`).
- Speed (D-030): Mac ~68 presents/s; PS5 start-up ~20 s, main loop presenting, ~1 GB of RomFS
  streamed in two minutes. The title stops cleanly (no exit(), so no crash reports).
- Diagnostics: profiler (`MKW_PROFILE=1` or `game/profile.txt`), verbose logs (`MKW_VERBOSE=1`
  or `game/verbose.txt`), per-10 s thread/core snapshots in the watchdog.

### Shader translator, first version (2026-11-08)

`gfx/shader/` (library `nvshader`, tool `nvsh`; layouts and evidence in docs/SHADER_ISA.md):
decoder for the 128-bit instruction encoding (opcode, form, predicate, registers, immediates,
constant-buffer operands, scheduling bits), program-header parser, and a translator to SPIR-V.
- Covered: FMUL/FADD/FFMA (all forms), MOV, MUFU.RCP, ALD/AST (vertex attributes), IPA
  (perspective), EXIT, NOP and the closing branch; uniform blocks (bank = binding + 3, verified);
  straight-line vertex and fragment programs.
- Tests: `shader-selftest` (hand-encoded programs, no game data) and `shader-reference`
  (dump needed, else skipped): the sead primitive-renderer pair translates, passes `spirv-val`, has
  the shipped SPIR-V's interface, and gives the same outputs as the shipped SPIR-V on 64 random
  input sets per stage (small SPIR-V evaluator in `gfx/shader/tools/spirv_eval.h`; a planted
  negate bug is caught). The three sead font pairs are further references (they stop at BSSY
  and TEX).
- Coverage on all 3,260 programs of the six `romfs/Shader/*.bfsha.zs` archives (`nvsh survey`,
  2.36M instructions; 1,043 vertex, 2,217 fragment, nothing else): the translator accepts 37.8%
  of instructions in strict mode (verified encodings only) and 74.6% in lax mode (documented
  guesses allowed); 1 program translates end to end (lax, valid). FMUL+FFMA+FADD are 67% of all
  instructions. First blockers per program: op 0xab9 (likely a uniform-register load from a
  constant buffer) 1,325, IPA with bit 76 set (unknown, on almost every perspective IPA) 873,
  BSSY (structured branches) 330, TEX 330, IMAD 149, MUFU other than RCP 128.
- Next for shaders: (1) the 0xab9 uniform-register load and IPA bit 76; (2) texture sampling
  (TEX with bindless handles from constant buffers: the font pair is the reference, and Vulkan
  needs a handle -> descriptor scheme); (3) control flow (predicates, BRA/BSSY/BSYNC, multiple
  EXITs) via structured SPIR-V; then FMNMX, LDC, LDG, integer ops, the other MUFU functions, and
  parsing BNSH for reflection. Each needs a reference: game shaders have no SPIR-V twin, so the
  check becomes run-time comparison against captures or careful hand verification.

### Session of 2026-11-08 evening: the three side sessions merged (textures, shaders, CPU)

The desktop app's data was lost mid-session; the work survived in three worktrees and is now all on
main (the worktree branches are merged and can be deleted).
- **Textures** (D-032, docs/TEXTURES.md): `gfx/texture` (nvtex): NVN format table checked against
  the SDK, block-linear layout, ASTC decoder bit-exact against the M1 GPU; the full RomFS survey
  passes (88,015 textures, 0 failures). The Vulkan backend now creates images with real formats
  and uploads guest contents (unswizzle, ASTC decode on the PS5) for textures it reads.
- **Shaders** (D-031, D-034): translator coverage over the 10,493 unique programs: lax 98.6% of
  instructions, 5,279 programs (50.3%) end to end, all spirv-val clean; strict 40.3% / 29
  programs. Top blockers: LDG (2,151 programs), F2I destination types (977), ops 0xb63/0xb6f/0xb69,
  LEA bits, TEX forms. `nvsh cache` builds the offline cache (`$MKW_WORK_DIR/shaders.cache`,
  275 MB); in the game 91.5% of program stages are in it and 68% are translated.
- **CPU** (D-033, docs/PERF.md): hash-table function lookup and inline caches at indirect call
  sites: Mac ~78 -> ~96-108 presents/s. PS5 (same build plus the draw path, draws off): first
  present within ~15 s, main loop at ~12-24 presents/s, 1.15 GB of RomFS in 110 s, clean stop.
- **Draw path v1** (D-035): NVN draw state and draws recorded and replayed on Vulkan (dynamic
  rendering, pipelines, descriptors, staging). Opt-in (`MKW_DRAWS=1` / `game/draws.txt`). On the
  Mac 7% of draws execute; frames are still black because every scene draw needs an untranslated
  shader (the final composite into the window runs every frame and samples empty targets). Frame
  dumps: `MKW_FRAME_DUMP=<dir>`. Diagnostics every 600 presents: draws per render target and why
  skipped.
- Lost with the app data and rebuilt: the Mac object caches, the PS5 payload SDK's `target/`
  (restored from the pinned release zip and fork revision; `libps5platform.a` built with Homebrew
  clang 23, regex warnings relaxed, Mac copy only), the Colima VM, build image and RADV volume
  (`tools/ps5/container-setup.sh`; the VM now starts with 4 GiB, which signing the title needs).

### Known problems

- With draws on, about half the Mac runs stall at one point (a priority-30 thread spins on core 1
  and starves a ready thread pinned there) once command buffers report memory used (D-035).
- 8.5% of the program stages the game sets are not in the shader cache (extractor misses them).
- `nvnDeviceGetTimestampInNanoseconds` must return 0 (real values slow the game ~30%).
- Mesh-shader draws (DrawMeshTasks), indirect draws, compute dispatches: counted, not executed.
  (Since then: compute D-040, indirect draws D-039, mesh-shader draws D-045, the last not yet run
  on a GPU.)
- 3D render targets are not drawn into (no 2D views of 3D images on Metal).

### First frames (2026-11-09)

- **The game renders its start-up loading screen through the port**, on the Mac (MoltenVK) and on
  the PS5 (RADV, captured from the console's GPU with `game/framedump.txt` and pulled over FTP).
  With draws on (`game/draws.txt` + `game/shaders.cache` on the console; `MKW_DRAWS=1`
  `MKW_SHADER_CACHE=...` on the Mac) the PS5 runs the whole run limit: ~2,400 presents in 4 minutes,
  ~50% of draws executed; the rest wait on shader coverage (top: LDG, op 0x291, ops 0xb63/0xb6f/0xb69).
- After the loading screen (~frame 700 on the Mac, ~1200 on the PS5) frames are black again: the
  title screen and menus need more shaders / features (next work).
- Translator coverage (lax): 6,336 of 10,704 programs; 99.4% of the stages the game sets are in the
  cache. Decisions D-036 (layouts found on the way) and D-037 (texture memory on the PS5).
- Diagnostics (Mac): `MKW_FRAME_DUMP=<dir>` (+ `MKW_FRAME_DUMP_TARGETS=1`, `MKW_FRAME_DUMP_EVERY`),
  `MKW_DRAW_LOG=n` (+ `MKW_DRAW_LOG_W=<target width>`), `MKW_DRAW_DEBUG=1..6` (debug fragment
  shaders / state off), `MKW_SHADER_OVERRIDE=<entry>:<file.spv>`, `MKW_FORCE_STANDIN=<format>`,
  `MKW_STANDIN_WHITE`, `MKW_DUMP_UPLOADS=<dir>`, `MKW_SHADER_CAPTURE=<corpus dir>`, `MKW_ASTC_TO_BC3`.
- Fixed (D-048): the intermittent early-boot crash (RomFS read into an unmapped guest buffer, ~1 run
  in 4-10 on the Mac) was guest memory placed above 2^39, which HIPC descriptors cannot carry; the
  reservation now always ends below 2^39. The draws-on stall of D-035 has not been seen since the
  memory-used change was gated.
- docs/PS5_NATIVE.md lists the native-PS5 work (accounts, controllers, local multiplayer, system
  UI, haptics, glyphs) with phases.

### Title screen (2026-11-09)

- **The title screen renders through the port** on the Mac and on the PS5 (frame 1201 captured
  from the console's GPU): the MARIO KART WORLD logo is drawn by the game's own shaders. The 3D world
  behind it (sky, terrain, lit objects) renders into its own 2048x1152 buffers but is not yet
  composited into the presented image.
- Compute shaders run (D-040): headerless programs, the per-program bank-0 table described by the
  NVN control section, workgroup and shared sizes as specialization constants, storage images,
  dispatch and indirect dispatch. PS5, 300 s: ~1.29M draws executed, ~535k GPU-driven (indirect)
  draws, ~140k compute dispatches.
- Translator: 9,737 of 10,734 programs (90.7%) translate, all valid SPIR-V (was 66.5%): compute
  instructions, PLOP3, IADD3 carries (64-bit addresses), storage-buffer bases by dataflow,
  uniform-buffer address table at bank 0 + 0x100, TLD4/TLD/TMML/TXQ.
- Images registered with nvnTexturePoolRegisterImage are now recorded; texture/sampler pools persist
  across submits.
- Shader cache format v3 (images, written buffers): rebuild with `nvsh cache` and re-upload
  `game/shaders.cache` (665 MB) after translator changes. 30 more programs were captured at run
  time (`MKW_SHADER_CAPTURE`).
- Broken / missing: the PS5 runs out of GPU memory for some 2048x1152 targets after the title
  appears ("no memory for ..."); atomics (ATOMG, RED), SHFL/VOTE (need subgroup size 32), mesh
  shaders (DrawMeshTasks, ~63k a minute) are not executed; ~92k dispatches skipped as untranslated
  on the PS5; the Mac slows to ~10 presents/s once many pipelines compile; the intermittent RomFS
  start-up crash (~1 in 4 Mac runs this session) is fixed by D-048.
- Diagnostics: `MKW_COMPUTE_LOG=n`, `MKW_COMPUTE_PROBE=n` (+ `MKW_COMPUTE_PROBE_DIR`),
  `MKW_NOSHADER_LOG=n`. `run-title.py --tag` must be `mkw` (the log prefix).

### Translator: atomics, subgroup operations, register-pair addresses (2026-11-09, D-041)

- ATOMG / RED (ADD, MIN, MAX on storage buffers), SHFL (IDX / UP / BFLY), VOTE / VOTEU ballots,
  MATCH.ALL, REDUX, UBREV / UFLO, and 64-bit register-pair addresses traced to the bank-0 buffer
  table (LDG / STG form 1, IMAD.X, LEA carry-out), plus LEA.HI.SX32, IMAD.HI, UIMAD.WIDE, ULEA,
  S2UR, indexed ULDC, HADD2.F32 and F2FP half conversions. All encodings UNVERIFIED readings of
  the game's code (SHADER_ISA.md).
- Coverage (lax, all spirv-val valid), on a frozen snapshot of the corpus (10,765 programs; the
  corpus grew by 31 compute programs during the session): 9,738 -> 10,238 programs (90.5% ->
  95.1%), no program lost. Compute, the 195 programs of the start of the session: 123 -> 184; all
  226 now: 124 -> 185 (the 31 new ones need half-precision ops 0x234 HSETP2? / 0x83b).
- **Runtime work needed** (not done here; runtime/ untouched): programs with `NVSH_NOTE_SUBGROUP`
  (1 << 6, stored in the cache reflection) must run with subgroup size 32
  (VK_EXT_subgroup_size_control `requiredSubgroupSize`, full subgroups for compute; UNVERIFIED that
  the PS5's RADV offers 32 for every stage); fragment shaders with atomics need
  `fragmentStoresAndAtomics`, fragment shuffles need subgroup operations in the fragment stage.
  The shader cache must be rebuilt (`nvsh cache`) to pick these up.
- Still refused: path-dependent buffer bases (7 compute programs), 16-bit stores, a VOTE predicate
  result, SHFL mode 2. Subgroup operations in programs with branches run inside the dispatcher
  loop and are only right where lanes stay converged.

### Controllers, language, user name (2026-11-09, D-044)

- **What the game uses from hid** (logged): supported ids 0-7 + 0x20, styles 0x1f, hold type 1;
  every frame `GetNpadStates(full key, 16, id 0)` (the whole history); the full-key pad's six-axis
  sensor (16 states); vibration through the SDK's VibrationTarget -> IHidServer 214 (two X
  buffers: handles, values). All at the function level: the game never reads hid shared memory.
- runtime/hid.c samples every npad at most every 4 ms into a 16-state history (sampling numbers,
  stick-direction bits); npad 0 always connected; host pads 1-7 as further full-key npads;
  six-axis states and vibration routed to the host (`host_pads`, `host_rumble`).
- PS5 (platform/ps5/host_ps5.c, **not yet run on the console**): scePad per logged-in user (the
  launching user = player 1), buttons by meaning (or the system confirm button /
  `MKW_BUTTON_LAYOUT`), sticks with a 10% radial dead zone, motion, `scePadSetVibration`; system
  language -> am GetDesiredLanguage; launching user's name -> acc nickname. First pad reads are
  logged raw to check the (UNVERIFIED) ScePadData layout.
- Any host: `MKW_INPUT_SCRIPT` / `game/input.txt` ("f=2400:A;f=2430:-A", t= for seconds),
  `MKW_USER_NAME`, `MKW_LANGUAGE`, `MKW_HID_LOG=1`. `MKW_BOOT_OUT` sends `build-mac.sh`'s binary
  elsewhere (sessions running in parallel).
- Mac evidence: see D-044's result line (scripted A read by the game at the title screen).
- Seen on the way (not from this change): with draws on, two of three long Mac runs stalled
  (main thread in `WaitLightEvent`, frames stop at ~600 / ~1200 presents, core 1 held by thread
  40008 while a priority-44 thread waits for it): the D-035 stall is back, or a new one.

### Translator, second batch merged with D-041 (2026-11-09, D-042)

- **10,621 of 10,765 corpus programs translate** in lax mode, all spirv-val valid (D-041 alone
  10,238; this batch alone 10,448; no program that translated on either is lost). Added on top of
  D-041: uniform-predicate guards for uniform-datapath instructions and PLOP3 bit 67 (both change
  already translated programs), sub-word I2F (also a correction), UPLOP3, sub-word LDC / LDS,
  LDL / STL local memory, TEX texel offsets (constants from a register-constant dataflow), STG.U16,
  IABS with constant / uniform operands, SHF form 2, BREAK, point-sprite header bits.
- **Rebuild the shader cache** (`nvsh cache`) to pick all of this up.
- Still refused: FSWZADD-like op 0x022 (37 programs, quad derivatives in compute) and half-precision
  op 0x234 (21), EXIT with a predicate operand (10), ISETP.EX (6), IPA indexed by a uniform register
  (4), TLD4 per-texel offsets (3), LDSM/HMMA programs, tess and geometry stages.

### Start-up crash fixed: guest memory below 2^39 (2026-11-09, D-048)

- The intermittent early-boot crash (`romfs: short read ... into 0xd87a3d40`) was guest memory
  above 2^39: the game's HIPC descriptors carry 39 address bits, so a buffer at 0x80d87a3d40
  reached fsp-srv as 0xd87a3d40. The Mac's reservation now always ends below 2^39 (one mmap at
  0x7000000000; when libmalloc's random placement leaves no room, about 1 process in 20, the
  process restarts itself and logs `host: no free ... restarting`); mem_init refuses a range above
  2^39; the PS5 drops its 0x8000000000 hint (PS5 behaviour UNVERIFIED, rebuild needed to pick it up).
- No lifted code changes; the runtime/platform change needs a relink on the Mac and a PS5 rebuild.

### PS5: GPU loss fixed, heap on first touch, what the dark world is (2026-11-09/10, D-049, D-050)

- **The GPU loss on the PS5 is fixed** (D-049): it was the runtime's memory-pool list (4,096 slots,
  never given back), not a shader. After it filled, buffers in new pools were read from another
  pool and a compute shader looped on those bytes. With the fix the console ran the whole 330 s
  twice: 1,561 presents, 6,500 submits, 1,047,289 draws and ~120k dispatches executed, no failure.
  Not yet run for longer than 330 s.
- **The heap is committed on first touch on the PS5** (D-050): the game sets a 7,598 MiB heap and
  had touched 2,560 MiB of it by present ~720. Before, all of it was committed at once and image
  allocations failed at ~2 GB ("no memory for ..."); with the change there were no allocation
  failures in the run (1,208 images, 1,521 MB at the end). `game/eagerheap.txt` switches it off.
- **Stencil reference/masks and blend colour** are recorded and replayed (D-049); conditional
  rendering is counted and always draws in this title so far.
- **Controllers on the console** (D-044, first console run): the DualSense is opened and read
  (`pad: player 1 read ...`), vibration calls reach `scePadSetVibration`, the system language is
  read. Not yet checked: that button presses get the game past the title screen.
- **svcCancelSynchronization** (0x19) is implemented; the game called it for the first time once a
  controller was connected (PS5 run pending at the time of writing).
- **What the PS5 shows**: frame 601 captured from the console is the MARIO KART WORLD logo on
  black. Behind it, missing: (1) mesh-shader draws (78,545 DrawMeshTasks in a Mac run to the title
  screen; counted, not drawn: D-045 in progress); (2) the world's sparse textures (4096x4096x68
  ASTC arrays and others, flag 0x20, mapped page by page with MapVirtual: not made, every draw
  that samples one uses the stand-in: 165,857 such draws by present 720; D-051 in progress).
- **Leaving the title screen** (console, scripted input `game/input.txt`, A at frame 1000): the
  game reads the press, loads the next screen (two new program stages, 256 new pipelines, new
  2048x1152 target sets, menu icons) and about 30 frames later the console logs "Killing Shell UI
  since HP3D has timed out" and our next submit loses the device. Repeatable 3 of 3, also with
  the heap committed up front (so not D-050). The compute inputs of the failing submit are all
  sane. Open; next: skip all compute (`skipcs.txt` = -1) and then classes of draws to find the
  job that runs for seconds. Suspects: compute entries 9299 / 4584 / 10649, which are dispatched
  but untranslated, may be the ones that write indirect draw arguments. After such an event the
  console's UI restarts and may suspend the next launch once; the launch after that works.
- **Mesh-shader draws on the console** (D-045 merged, first runs 2026-11-10): the PS5's driver has
  VK_EXT_mesh_shader with task shaders (256 vertices, 256 primitives, 128 output components, 256
  invocations, payload 16,384 bytes); pipelines are created and three program combinations draw
  (task 3042 / mesh 3950, task 7966 / mesh 10414, mesh 5607): 8,871 mesh draws by present 601.
  Eight mesh programs that draw into the title scene's 128x128 targets (2594, 8714, 1965, 142,
  8279 with tasks, 6 workgroups; 3468 with 30 workgroups; 7825; 8409) make a GPU job run for
  seconds: Shell UI killed, device lost. At least two of them do it independently. They are
  skipped on the console for now (`game/skipmesh.txt`); cause being looked for.
- **Sound on the console** (D-047 merged): the PS5 audio port opens and takes grains in real time
  ("1000 grains in 5325 ms"), 7-11 voices mixed, no underruns. Not listened to yet. One run in
  about four stalls for good at present ~361: the game's sound thread spins walking one of its
  lists (main+0x129a14), which did not happen before the merge; being looked for.
- nv::InitCheck / nv::GetGraphicsMemoryInfo are answered natively (the SDK's InitCheck aborted the
  game once sound and a controller were active).
- Speed on the PS5: ~5.5 presents per second on the title screen (1,801 in 330 s). D-043 in
  progress (asynchronous submits, descriptor set cache).
- In progress in helper worktrees (branches `worktree-agent-*`): D-043 speed, D-045 mesh shaders,
  D-046 remaining shader blockers and correctness items from the other NVN 2 port's notes
  (REFERENCES.md), D-047 audio, D-051 sparse textures. Merged: D-044 controllers, D-048 start-up
  crash.
- Still dropped NVN calls that may matter (D-049 has the counts): depth clamp, polygon offset
  clamp, rasterizer discard, depth bounds, PushGraphicsConstants.
### Sound (2026-11-10, D-047)

- **The game's audio is rendered natively** (`runtime/audio_renderer.c`, structures and evidence in
  docs/AUDIO.md): RequestUpdate feeds a renderer that a host thread runs at 48 kHz (voices: PCM16
  and DSP ADPCM with loops and per-buffer contexts, pitch, volume ramps, voice biquads; splitters;
  submixes; aux and capture effects through the game's own buffers; the device sink folded to
  stereo), with the voice feedback the game's streams need. Before, the service was a clock and
  nothing else.
- **Mac**: `MKW_AUDIO_WAV=<file>` records the mix (no device is opened). A run to the title screen
  without draws gives loading sounds, a vocal cue and then continuous music; judged by analysis
  (music-like spectrum, in tune, no seams), **not yet listened to**. 1-3.5% of one core.
- **PS5** (`host_audio_open` / `host_audio_output` in platform/ps5/host_ps5.c, **not yet run on
  the console**): one `sceAudioOut` main port, 48 kHz 16-bit stereo, 256-frame grains, the mixer
  thread raised to priority 256. PS4-style prototypes: UNVERIFIED. The log lines starting
  `audio out:` show every first call's result and whether 1000 grains take 5.3 s.
  `game/noaudio.txt` (`MKW_NO_AUDIO=1`) keeps the device closed without a rebuild.
- **Missing**: I3DL2 reverb (passes through), other DSP effects, depop, surround output, Opus
  (`hwopus`: opening a decoder is still fatal; not reached by the title screen), volume level
  checked against a console. Next for sound: listen on the console; a reverb from the SDK's own
  DSP code; a host Opus decoder when the game first opens one.

### Mesh-shader draws (2026-11-10, D-045): written, not yet run on a GPU

- **The path exists end to end**: `nvnCommandBufferDrawMeshTasks` is recorded (`OP_MESH`) and
  replayed with `vkCmdDrawMeshTasksEXT` on a pipeline of task (optional), mesh and fragment stages;
  VK_EXT_mesh_shader is enabled when the device has it and its limits are logged
  (`vk: mesh shaders ...` or `vk: no mesh shaders ...`). Task and mesh programs translate: **24 of
  24** (3 task and 17 mesh programs of the Drive archive, 4 task programs captured at run time).
  Corpus: **10,645 of 10,765** programs translate (was 10,621); 10,433 modules are byte-identical
  to the previous cache, the 24 new ones and 188 compute modules that lost a dead constant were
  all re-validated with spirv-val.
- **Verified on the Mac** (no mesh shaders in MoltenVK, so nothing draws there): builds and runs to
  the title screen with the new cache; `MKW_MESH_DRYRUN=<dir>` links every program combination the
  game draws exactly as a pipeline would (10 combinations in the first 361 frames: 7 with a task
  stage, 3 without; up to 13 per-primitive components) and all 20 linked modules pass spirv-val;
  the per-primitive maps read at run time equal the headers in the archive. The PS5 toolchain
  compiles the runtime (objects only; no title was built or uploaded).
- **UNVERIFIED, everything that needs a GPU**: that the PS5's driver offers VK_EXT_mesh_shader with
  task shaders at all; pipeline creation; the scalar per-primitive outputs linking to vec4
  fragment inputs; 32-lane subgroups for task and mesh stages; that the output-memory layout and
  the payload layout are read correctly (they come from the programs' own address arithmetic);
  winding and culling of the mesh output.
- **To test on the console**: rebuild the shader cache (`nvsh cache`, or take the one this
  session built), rebuild the title, upload both. First run: read the `vk: mesh shaders` line and
  the `nvn-vk: mesh draws:` line (every 120 presents). If the GPU is lost or the picture breaks:
  `game/nomesh.txt` restores the old behaviour without a rebuild; `game/skipmesh.txt` with mesh
  cache entries (or -1) narrows it down; `game/meshlog.txt` describes the first 20 program
  combinations drawn (entries, limits, per-primitive map, bound storage buffers). The entries of a lost submit's
  last mesh draw are logged with the compute diagnostics of D-049.
- Not drawn: `first` other than 0, the indirect and 3D variants (the game used neither up to the
  title screen; logged once if called), points and lines, per-primitive system values.
### Translator, third batch; shader interfaces follow the pipeline (2026-11-10, D-046)

- **10,721 of 10,765 corpus programs translate** in lax mode (main with D-045: 10,645), all
  spirv-val valid, no program lost. New: FSWZADD (quad derivatives), ISETP.EX, EXIT with a
  predicate operand, TLD4 per-texel offsets, TLD.MS, TEX packed-half results, IPA form 2, HSETP2,
  op 0x19f (image atomic add), and RET successors from the CALL sites (buffer bases of 7 compute
  programs). All UNVERIFIED readings (SHADER_ISA.md). The six untranslated entries the PS5
  executes around the title screen (cache entries 9299, 4584, 10649, 4620, 3650, 10561) all
  translate now. What the three compute ones write: 9299 only a 2D storage image (an atomic add
  of 1 at each thread's (x, y) where x / 64 >= a per-row value); 4584 and 10649 (2,470 and 2,268
  instructions, 20 texture samples each, no atomics) per-element records of floats and packed
  bytes in storage-buffer slots 13 to 16 and 22. None writes counters or indirect draw records.
- **Integer vertex attributes**: per pipeline the runtime retypes the vertex module's inputs fed
  by integer formats to uvec4 / ivec4 (`nvsh_vinput.h`, `runtime/nvn_vinput.c`), so the shader
  gets the raw words the code expects. Mac, first 601 presents: 216 refused pipelines (197 for
  an input without an attribute, 19 for the type mismatch) -> 0; no MoltenVK error left.
- **Float rules** (every translated module changes, rebuild the cache): the
  `SignedZeroInfNanPreserve` execution mode on every module (stripped by the runtime where the
  device lacks it; MoltenVK and, UNVERIFIED, RADV have it), FSEL on raw words, NaN-ignoring
  saturate, zero-initialised local memory, generic vertex outputs starting as (0, 0, 0, 1).
- **Pipeline state from the shaders**: colour write-mask bits are cleared for targets and
  components the fragment program's header does not list (1,871 of 7,022 fragment programs);
  flat inputs (532 fragment programs) take the last vertex where VK_EXT_provoking_vertex exists
  (not on MoltenVK: untested on the Mac; UNVERIFIED on the PS5's RADV and against the console).
- Shader cache format unchanged (version 3). The new runtime with an old cache still runs
  (integer attributes then stay unretyped, with a log line); a new cache needs the new runtime
  only on a device without the float-controls property.
- Still refused (44 programs): 30 compute programs with packed-half matrix ops (HMMA 0x23c, LDSM
  0x83b, HADD2 0x230, 0x240, 0x840, a VOTE predicate result), 6 geometry programs, 4 task
  programs with header outputs, one STG through an untraced pointer, op 0x158, one program
  starting with op 0x000 and one misaligned branch.
- **Inputs without a vertex attribute** (the program reads a location the NVN state enables no
  attribute for) become the constant (0, 0, 0, 1) in the same per-pipeline variant (UNVERIFIED
  value); Metal refused those pipelines, other drivers read undefined data.
- Not handled: float fragment outputs into integer colour targets (the same mismatch as integer
  attributes; the runtime logs it when a pipeline does it), fragment inputs the vertex shader does
  not declare at all, multisampled textures behind `NVSH_TEXF_MULTISAMPLE` when the bound texture
  is not multisampled, compute shared memory read before it is written.

### Mesh-shader draws on the console: the title scene's hang (2026-11-10, D-045 continued)

- **Seen on the console** (lead's runs): mesh and task shaders exist, three program combinations
  draw; the eight mesh entries the title scene adds (2594, 8714, 1965, 142, 8279, 3468, 7825,
  8409) stop the GPU for seconds, then the device is lost. The kernel's dump at the hang says
  where: geometry engine, shader exporter and primitive assembly busy; scan converter and
  compute idle. So a graphics job stuck in its geometry stage, not a long shader: none of the
  shaders of these draws has a loop except our own two bounded copy loops.
- **What these draws are**: quads (wave particles) splatted into the five layers of 128x128
  arrays, one pass per layer. Traced on the Mac (`MKW_FRAME_TRACE`, which now lists what every
  mesh draw is given): 934 records in 30 workgroups (mesh 3468), 170 in 6 task workgroups (the
  five task-fed variants), 8 and 2 records in one workgroup (7825, 8409). The record counts match
  the workgroup counts the game passes, so the buffers and counts are read correctly.
- **Likely cause, UNVERIFIED until the console confirms**: mesh workgroups that output **no
  primitive**. Mesh 3468's test on the dumped buffers of a Mac frame (`MKW_MESH_DUMP`, evaluated
  by hand from its code): of its 30 workgroups 30, 30, 21, 21 and 11 have no passing thread in
  layers 0 to 4. AMD's first NGG hardware is known to hang when a geometry-stage shader exports
  no primitive, and the PS5's GPU is of that generation (DECISIONS.md D-045, second part).
- **Fix**: an empty workgroup now outputs one degenerate triangle (translator, mesh `main`).
  17 mesh modules change, nothing else (compared entry by entry, all re-validated). **The shader
  cache must be rebuilt and uploaded.**
- **Console run wanted** (one run decides): new cache, title rebuilt from this branch, no
  `skipmesh.txt`, `game/meshlog.txt`, `game/gpumarks.txt` containing 3. If the title scene runs:
  confirmed; then drop gpumarks (slow). If it still hangs, the D-043 report names the mesh draw
  the GPU was in and this branch adds what that draw was given (uniform words, storage buffers)
  under it: send that part of the log.
- **Not a hang, but wrong pictures: render-target views are dropped.** The five wave passes, the
  three-layer shadow maps and the cube arrays all render into layer 0, and a clear of one layer
  clears every layer, because nvnCommandBufferSetRenderTargets' view arguments are not recorded.
  Not changed here; it is the next thing these passes need.

### Renderer speed: frames in flight (2026-11-10, D-043)

- **Works (Mac):** submits are no longer waited for. Work is recorded into a frame, each NVN
  submit goes to the GPU at once, the frame ends at present with a fence, and up to 3 frames (Mac)
  or 2 (PS5) are in flight, each with its own command pool, staging buffer and descriptor pools.
  nvnQueueFenceSync / nvnSyncWait / nvnQueueFinish are real waits now. Descriptor sets are cached
  per frame, redundant binds, dynamic state and barriers are left out, lookups are hashed or
  bisected. Numbers: docs/PERF.md (Mac menus about twice the presents per second; the renderer's
  CPU time per present is a quarter of what it was). Frames match: frame 1 byte for byte against
  main, the title screen byte for byte against the same build waiting at every submit.
- **Switches, no rebuild** (environment variable or a file in the game folder):
  `MKW_FRAMES_IN_FLIGHT=1` / `frames.txt` containing `1` = wait at every submit, the old behaviour
  (first thing to try if the PS5 picture or stability changes); `MKW_UBO_IN_PLACE=1` /
  `uboinplace.txt` = uniform buffers bound in place instead of copied at replay;
  `MKW_GPU_MARKS=0..3` / `gpumarks.txt` = how finely the GPU marks its progress for the failure
  report (below); `MKW_FAKE_GPU_LOSS=<present>` shows that report; `MKW_SYNC_LOG=<n>`.
- **Finalized resources:** nvnMemoryPoolFinalize waits for the last frame that bound the pool
  (one place, `nvnvk_pool_destroyed`); texture objects are destroyed when their frame completes.
  In the Mac runs ~800 pools were finalized per run and none had to wait.
- **GPU failure report names the failing submit:** the GPU writes each submit's number into a
  small buffer when it starts and when it has finished it (and each dispatch's number before it
  starts; with `MKW_GPU_MARKS=3` each mesh draw's, slow). The report prints the submit that
  started and did not finish, with every compute entry's last dispatch, the dispatch the GPU was
  in, the mesh draws and the entries not run (D-049's trace, kept per submit in flight). Seen
  working on the Mac with the fake loss only; mesh marks cannot be tried on the Mac (no mesh
  shaders in MoltenVK).
- **Mesh draws (D-045, merged in):** adapted to frames in flight (uniform copies, write notes,
  bound-state cache reset); not executed on the Mac, so UNVERIFIED everywhere.
- **UNVERIFIED on the PS5 (not built into the title or run there by this change):** everything
  above; in particular the present path (per-frame acquire semaphore, per-image "rendered"
  semaphore, present queued before the blit has run), `vkQueueWaitIdle`, the fence on the frame's
  last command buffer standing for the kicked ones, the progress marks (written in order by
  RADV's command processor, readable after a loss), memory with two 64 MB staging buffers, and
  how much faster it is. The runtime compiles with the PS5 compiler and flags (objects in a
  private directory; `tools/ps5/build-mkw.sh` not run). The first PS5 run's "CPU over the last N
  presents" lines say where the console's time goes.
- **Broken / open:** the draws-on stall (Known problems) still happens on the Mac: 3 of 16 runs
  of the new code stopped presenting at the end of the loading screen (481, 721 and 841
  presents), none of 3 runs of main in the same session. It is not in the renderer: one to three
  worker threads spin for good in an SDK lock loop (sdk+0x143e20, called from main+0x26a060, all
  on one lock object; once sdk+0x142e20) while a ready lower-priority thread waits for the core
  a spinner occupies and the main thread sits in WaitLightEvent; in the one process sample taken,
  a thread had been preempted inside main+0x26a060 and no thread was in nvn_vk.c or vk.c. Faster
  frames may make it likelier (a suspicion, not shown). Pipelines
  still compile on the replay thread (9-12 s of a 150 s Mac run). Barrier masks are still
  ALL_COMMANDS. Syncs are per frame, not per submit.

### Sparse textures (2026-11-10, D-051): the world arrays have images; not yet run on the console

- **What the game does** (D-051 has the evidence): 30 sparse textures at the title screen, 21.6 GiB
  of virtual range, 2.1 GiB of it mapped; the six big arrays (ASTC 8x8 and BC6H, 8192x8192 x 68
  layers) are **filled by `CopyTextureToTexture`, one copy per mip level and layer**, not through
  the mapped pages, which stay zero. The SDK's tile layout is modelled exactly
  (`nvtex_desc_pick_sparse`, self-test).
- **What works** (Mac): each array gets an ordinary image from the first mip level that fits 128 MB
  (ASTC: level 2, 2048x2048; BC6H: level 3; with `MKW_ASTC_TO_BC3=1`, the PS5's path, all from
  level 3, 1024x1024: 91 MB each), the copies are replayed with their level and layer
  (2,238 of 2,301; the rest belong to left-out levels), views and samplers are shifted by the
  levels left out. Stand-in draws at present 1201: **158,880 -> 36,903** (51,872 with ASTC as
  BC3); on sparse textures at present 1321: 143,890 -> 22,911. Images hold 1,677 MB instead of
  1,085 MB at present 1201 (2,147 MB with ASTC as BC3). Runs of 200 s reach 2,041 presents; no
  crash, stall or GPU error in the runs of this session. `MKW_SPARSE_DUMP=<dir>` reads the arrays
  back from the GPU: the streamed texture atlases are there.
- **What the Mac cannot show**: the PS5 itself (RADV, BC3 for ASTC, its memory), and the world on
  screen: the presented image is still the logo over black on the Mac (the 3D buffers are not
  composited, as before).
- **Still the stand-in** (all that is left on sparse textures, 71,923 draws in 200 s): the four
  RG16 8192x8192 textures. Nothing writes them before the title screen (no copy, not a render
  target, no storage image), so the console reads zeros there too as far as the calls show, and so
  does the stand-in. They, the R16 / R8 clip maps and the 6144x6144 RGBA8SN render target need
  the whole texture (341 to 384 MB each) once something draws into them: not made, draws into
  them skipped (`nvn-sparse: ... no image: ...` says why per texture).
- **To test on the console**: nothing to upload beyond the title. Read `vk: sparse (not used): ...`
  (what the driver offers, for a later sparse-image path), `nvn-sparse: on; budget ...`,
  `nvn-sparse: image for texture ...` (six lines with 8192x8192 x68, "from level 3", 91 MB), and
  every 600 presents `nvn-sparse: present N: ... copies: 2301 into sparse textures (.. done ..)`
  and `stand-ins: ...`. `nvn-vk: copy between VkFormat ...: not done` or a GPU loss right after
  the first `image for texture` lines would point at the copies. Switches: `game/nosparse.txt`
  (as before D-051), `game/sparse.txt` with `<MB in all> <MB per image> <ms per frame>`
  (defaults 1536 128 8; e.g. `1024 96` if memory is short, `2048 400` shows the arrays from
  level 2), `MKW_SPARSE_LOG=1` on the Mac for the per-texture table.
- **UNVERIFIED**: everything on the PS5; partial-block copy regions on RADV; that later scenes keep
  to copies (if the CPU ever writes tiles, the upload path in `nvn_sparse.c` takes over: it has
  only been exercised by the self-test of the tile addressing); most programs bind the arrays
  through 2D bindings and so sample layer 0 (translator question, see D-051).

### Research of the other MKW ports; bank 24 and conditional rendering; the black scene (2026-11-10, D-053)

- Read the other Mario Kart World ports (REFERENCES.md): **mkw-recomp** (MIT, same 1.0.0 binary,
  NVN2 over Vulkan, reaches races on RADV), **kartnative** (MIT, Mac, whole cups at 60 fps),
  MKW-THWOMP (1.8.0), eden-nx2 (the emulator that first ran MKW, 149 documented blockers).
- D-053: PushGraphicsConstants fills constant banks 24-31 (agl's SMAA programs read zeros before);
  conditional rendering and ReportCounter in replay order (the console skips ~40% of the game's
  conditional clears now). Console runs reach present 2,281 in 335 s without failures.
- Fixed: the intermittent PS5 crash on the render thread (thread 0x40008, a fault at 0x20xxxxxxxx):
  a use-after-free of recorded command buffers (a recycled ring slot freed while a submit on another
  thread walked it); frees now wait until no submit reads (`seg_use`).
- `game/env.txt` on the console: KEY=value lines set as environment variables at boot.
- **Still black behind the logo on the console.** Render-target dumps of frame 1201
  (`game/framedumptargets.txt`): the scene targets (1024x576 and 2048x1152) hold only their clear
  values although tens of thousands of draws are attributed to them; with `MKW_DRAW_DEBUG=2` (solid
  magenta, full viewport, every test off) the 1024x576 target still holds its clear colour while the
  presented image turns magenta. So the scene's draws either land outside the screen (vertex stage)
  or go into other images than the ones tracked as those targets. The user saw broken but visible
  3D on the console in earlier sessions: this is a regression of ours, not yet bisected.
- Mesh draws: eight mesh programs still hang the PS5's GPU (skipped by `game/skipmesh.txt`); the
  hang depends on which earlier mesh draws ran, not on the program body (cut at instruction 0 it
  still hangs).

## Next three steps

1. The world behind the title: merge and test on the console D-045 (mesh-shader draws) and D-051
   (sparse textures), then find what still keeps the 3D buffers out of the presented image
   (`MKW_FRAME_DUMP_TARGETS`), and add depth clamp / polygon offset clamp / rasterizer discard.
   For D-051 the section "Sparse textures" above says what to read in the log; if the console
   has the memory, its follow-up is host sparse images (the `vk: sparse (not used)` lines say
   whether the driver offers them), which would give the arrays their full resolution and the
   clip-map textures an image at all.
   For D-045 the section "Mesh-shader draws" above has what to upload, what to read in the log
   and the switches; once it works, fold the mesh path's copies of do_draw's descriptor and
   dynamic-state code into shared helpers.
2. Speed on the PS5: D-043 is in; build, run and read the "CPU over the last N presents" lines
   (presents per second, where the time goes; `frames.txt` with 1 is the fallback); get past the
   title screen with the DualSense (D-044) and see what the next screen needs.
3. Sound on the console (D-047); D-046 on the console (the code is in: rebuild the shader cache
   and the runtime together, upload both, read the `vk: float controls` and `vk: provoking
   vertex` lines, check that the six entries of the title screen run and what the screen after
   the title does; `game/provokingfirst.txt` / `game/nofloatpreserve.txt` (`MKW_PROVOKING_FIRST` /
   `MKW_NO_FLOAT_PRESERVE` on the Mac) switch the two new modes off if a picture gets worse); a run longer than 330 s.
