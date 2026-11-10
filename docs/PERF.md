# CPU performance: where the time goes and what was done

Measurements are on the dev Mac (M1, 8 GB) unless they say PS5. "Presents per second" is the
rate of `nvnQueuePresentTexture` calls in the main loop (the watchdog's per-10 s log and
`nvn-vk: present N` lines); start-up time is from launch to the first present.

## History

| Change | Mac presents/s | PS5 | Decision |
|---|---|---|---|
| Per-core scheduling, one shared condition variable | ~8-10 | start-up 60-110 s, presents every few s | D-025 |
| Per-thread wake-ups | ~68 | start-up ~20 s | D-030 |
| Function table as a hash table, inline caches at indirect call sites | ~96-108 (from ~78) | first present ~15 s, ~12-24 presents/s | D-033 |
| Draws on: frames in flight, cached descriptors, fewer barriers | menus ~23-26 (from ~13); renderer CPU per present 60 ms -> 12-15 ms | not measured yet (4.7 presents/s before) | D-043 |

## Indirect calls and jumps (D-033)

Every BLR, BR and PLT call in lifted code goes through the runtime to find the lifted function
for a guest address. The game makes many of them (virtual calls, function pointers, PLT stubs
through the GOT). The lookup used to be a binary search over ~224k entries, preceded by a
native-slot range check, and every transfer also asked `ft_is_runtime` (a second search).

Now:
- `runtime/functable.c`: one open-addressing hash table (linear probing, at most half full,
  Fibonacci hashing of `addr >> 2`) holds lifted functions, overrides and native slots. Runtime
  entries have bit 0 of the key set (lifted functions are 4-byte aligned), so one probe answers
  both "which function" and "is it runtime code". Lookups take no lock; the table only grows during
  boot (registration), and later inserts (native slots, overrides) use reserved room and publish
  the key last.
- `recomp/rt/cpu.h` (`RT_INLINE_CACHE`, defined by whole-module game builds): each indirect call
  site keeps a pointer to the table entry it first resolved and calls the function directly while
  the target matches the entry's key. Only lifted functions are cached; runtime code, tracing
  (`MKW_TRACE`), statistics and the fatal message for a missing function stay on the slow path.
  An override installed later sets the entry's runtime bit, so cached sites miss and take the
  slow path. A filled cache is never rewritten (a site with several targets keeps its first and
  takes the slow path for the others), so cores do not fight over cache lines.
- Native call counts are per guest core (8 shards), not one shared counter per function.
- `MKW_INDIRECT_STATS=1`: counts indirect transfers per target; the watchdog prints the top 60.
- Test: `runtime-functable` (ctest): lookups, duplicates, overrides, runtime entries, the inline
  cache and the fatal message.

## Measurements

2026-11-08, Mac, `MKW_SECONDS=60`, two runs each, same lifted code apart from the macros, both
with `-DRT_STORE_WATCH` (the Mac debug build). Presents per 10 s from the watchdog lines:

| Build | 10-20 s | 20-30 s | 30-40 s | 40-50 s | first present |
|---|---|---|---|---|---|
| before (binary search, no caches), run 1 | 1201 | 720 | 840 | 720 | after 10 s |
| before, run 2 | 1201 | 720 | 840 | 720 | after 10 s |
| hash table + inline caches, run 1 | 1920 | 1200 | 1080 | 1080 | after 10 s |
| hash table + inline caches, run 2 | 1440 | 1080 | 960 | 960 | before 10 s |

Steady state (30-50 s): ~78 presents/s before, ~96-108 after (+25-40%). Counts are read at a
granularity of 120 presents (the backend logs every 120th).

Calls per 60 s that dominate the NVN boundary (baseline run): nvnCommandBufferBindTexture 40M,
nvnDeviceGetTextureHandle 40M, BindUniformBuffer 22M, nvnBufferGetAddress 16M, BindStorageBuffer
6.9M, DrawElementsInstanced 4.7M, BindVertexBuffer 4.0M. These are native calls through the
runtime (`runtime_call`): the next CPU candidates are making them cheaper (no lock, no
in_runtime bookkeeping for leaf natives) and the scheduler paths in the profiler output.

PS5, 2026-11-08 (title PPSA99203, draws off, 120 s): first present within 15 s; presents per 10 s
240 early in the main loop, 120 while the RomFS streams (~1.15 GB in 110 s); clean stop. No PS5
number for the build before D-033 exists in the same conditions.

Lesson: `nvnDeviceGetTimestampInNanoseconds` returning the recorded counter timestamps (instead
of 0) slowed the Mac from ~102 to ~72 presents/s: the game paces on the GPU time it sees.

## Renderer with draws on (D-043)

Before D-043 every NVN submit, image creation and texture upload was a Vulkan submit that the
CPU waited for. The backend now logs, every 120 presents, where the CPU's time went:
`nvn-vk: CPU over the last N presents (wall ms): ... in submits, ... recording, ... in
vkQueueSubmit, ... compiling pipelines, ... waiting for the GPU, ... acquiring and presenting`,
and every 600 presents what waited (syncs, CPU reads of GPU-written memory, pool finalizes,
upload bursts) with the descriptor-set cache's hits. "Waiting for the GPU" counts every wait,
also those outside submits (nvnSyncWait, a frame slot coming free).

2026-11-10, Mac (M1, 8 GB), `MKW_DRAWS=1 MKW_SECONDS=150`, each run from its own copy of the same
pipeline cache file, frame dump every 300 presents, one run at a time, nothing else heavy on the
machine (load average ~4). "main" is 1b60553 with only the timing lines added.

| Build | Presents by 140 s | Draws executed |
|---|---|---|
| main | 1,921 | 657,915 |
| D-043, run 1 | 3,721 | 1,134,479 |
| D-043, run 2 | 3,361 | 1,507,304 |
| D-043, run 3 | 3,241 | 970,243 |

In the menus after the loading screen (from present ~600: about 500 draws and 110 dispatches per
present in 4 submits), medians over the 120-present intervals with under 300 ms of pipeline
compiles:

| Per 120 presents | main | D-043 (3 runs) | D-043 with `MKW_FRAMES_IN_FLIGHT=1` (*) |
|---|---|---|---|
| Wall time | 9.2 s (13 presents/s) | 4.6-5.3 s (23-26 presents/s) | 8.2 s (15 presents/s) |
| In submits | 7,240 ms | 1,430-1,760 ms | 5,850 ms |
| Recording (replay less compiles, waits and vkQueueSubmit) | 710 ms (11 us per draw or dispatch) | 870-1,080 ms (13-18 us) | 1,050 ms (17 us) |
| vkQueueSubmit | counted with the waits | 340-385 ms | 340 ms |
| Waiting for the GPU (all waits) | 6,060 ms | 1,330-1,650 ms | 4,200 ms |

(*) one run of an earlier build of the branch on a busier machine (load average 5-15): the old
way of waiting, with the per-draw changes. Earlier series on the busy machine, for the record:
main 1,321 and 1,441 presents by 140 s / 320 s, D-043 2,281 / 3,001 / 2,641 by 140 s.

What the numbers say:
- The old renderer spent 50 ms of every present waiting for the GPU, a wait per submit. With
  frames in flight the waits left are the game's own (two nvnSyncWait per present, one of them
  finding the GPU still busy with an earlier frame) and a slot coming free. No CPU read of
  GPU-written memory and no pool finalize (about 800 per run) had to wait in any run; 5-8 upload
  bursts per run passed the 128 MB limit and waited.
- Recording costs more per draw than before, because it now runs while the GPU works: on the Mac
  most of it is MoltenVK making an image's Metal texture at its first descriptor write (a kernel
  call that takes longer while command buffers are running) and `vkQueueSubmit`, where MoltenVK
  encodes the command buffer. Neither exists in that form on RADV. The descriptor-set cache finds
  about a quarter of the sets (273,556 reused, 811,645 written in run 1): the rest differ in a
  uniform offset, which dynamic-offset uniform buffers would remove (not done).
- What is left on the Mac is pipeline compiles on the replay thread (7-11 s of a 150 s run even
  from a filled cache file) and the game's own CPU time.
- Binding uniform buffers in place (`MKW_UBO_IN_PLACE=1`) instead of copying them saves 5.5 MB of
  copies per present (staging peak 0.66 MB instead of 6.1 MB) and makes no measurable difference
  on the Mac.

Frames: frame 1 is byte-identical between main and D-043 (every run, also with one frame in
flight and with uniform buffers in place); frame 301 is byte-identical in some pairings and
differs by a mean of 0.54 of 255 per channel in others, which is also the difference between two
runs of main (the loading map moves with time, not with frame count); frame 601 shows the same
map at another scroll position, as two runs of main do. Later frames are not comparable by
number: D-043 presents more often during loading, so a frame number is a different moment of
the game. The title screen (static on the Mac: the logo on black) is byte-identical between
D-043 with three frames in flight and the same build waiting at every submit; main does not get
that far in 330 s.

Stalls: 3 of the 16 runs of D-043 builds stopped presenting at the end of the loading screen
(481, 721 and 841 presents), none of the 3 runs of main in the same session; main has the same
stall in other sessions (STATE.md, Known problems). In each, worker threads spin in an SDK lock
(sdk+0x143e20 or sdk+0x142e20) for good while the main thread sits in WaitLightEvent, and no
thread is in the renderer (process sample of the first one). Two of the three were among the
four runs with `MKW_GPU_MARKS=2`, the other two of those ran through: too few runs to say
whether the marks matter. The last seven runs at the default settings had none.

Dispatch-level marks (`MKW_GPU_MARKS=2`, the PS5's default) cost nothing measurable on the Mac:
3,121 presents by 140 s, 4.6 s per 120 presents in the menus.

**PS5: nothing of D-043 is measured there yet (UNVERIFIED).** Expected to carry over: the wait
per submit goes away (4.2 submits per present in the lead's 330 s run at 4.7 presents/s), and the
per-draw savings (set cache, shared constant blocks, bind and state caching, pool lookup by
bisection: the old lookup walked every pool slot several times per draw, and a run has
thousands of pools). Not expected to carry over: the Mac's share of time in MoltenVK. Unknown
until the console's own "CPU over the last N presents" lines are read: how much of the PS5's
213 ms per present is the game's CPU, recording, GPU time or the flip.

Switches (no rebuild; environment variable or a file in the game folder):
`MKW_FRAMES_IN_FLIGHT=1` / `frames.txt` containing `1` waits for the GPU at every submit and at
present, as before D-043 (2 or 3 choose the depth); `MKW_UBO_IN_PLACE=1` / `uboinplace.txt`
binds uniform buffers where the game wrote them instead of copying them at replay;
`MKW_GPU_MARKS=0..3` / `gpumarks.txt` sets how finely the GPU marks its progress for the
failure report (0 none, 1 submits, 2 and dispatches, 3 and mesh draws: slow);
`MKW_FAKE_GPU_LOSS=<present>` prints the GPU-failure report from that present on without a
failure; `MKW_SYNC_LOG=<n>` logs who fences and waits for syncs.
