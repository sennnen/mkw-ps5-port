# 60 fps in a race: where the frame goes, by design (D-084)

Written 2026-11-12 from runs m0-m4, n0-n3, p0-p4, q0b-q3, r0-r4 (VS race, `MKW_FPS=60 MKW_REPLAY_PAR=1
MKW_FRAME_STEP=1`, 2160p output) and the code. Numbers are means over race windows unless noted; "the path" is the
frame's critical path from `mkwr/tools/run/crit_path.py --sites` on crit-q1/q2 (frames 5000-5300, under
`MKW_TRACE=sched`, which slows the frame to ~25-29 ms). Everything about the Switch 2 below is UNVERIFIED.

## 0. Correctness first: what can make meshes flash

The user saw meshes flashing on the TV at ~07:00, during r2 (`MKW_SUBMIT_CATCHUP=queued`), with r1
(`MKW_REPLAY_PAR_DEPTH=0`) before and r3 (the build-4 defaults, `MKW_REPLAY_PRIO=normal`) after.

- **`MKW_SUBMIT_CATCHUP=queued` is the prime suspect, and it must not become a default as things stand.** It lets
  the game run while the GPU still has the previous submit to do and the replay records later than before. Two things
  in our design are applied in game order, not queue order, and go wrong when the replay falls further behind:
  - *Texture and sampler registrations are applied at once* (`MKW_REG_QUEUED` is 0): a replay behind the game
    resolves a slot to what the game registered there for a *later* frame (vk_backend.c's own comment: "a target not
    rendered yet has no image and binds a stand-in"). That is a texture or a whole draw changing for one frame.
  - *Vertex, index, storage and indirect data are read by the GPU when it runs the part*, from the game's memory,
    never snapshotted (only uniform blocks are, by vk_usnap.c, at the start of the recording). The game's rings are
    guarded by its own syncs, which we honour; but anything it rewrites assuming "the GPU is done with N-1 by the time
    I submit N" is what prev was there to protect (D-066).
- **The build-4 defaults, checked against the code:** a chunk starts with nothing bound and dirty state (as after
  any split), ends its pass, ends with a full barrier and reopens the next pass with LOAD, so a cut inside a pass
  (`MKW_REPLAY_PAR_INPASS_X=1`, 256-draw chunks) is the same mechanism the 2x cut used before, only more often;
  per-chunk replay state comes from the walk's copy (viewport, scissor, stencil, blend constants, bound handles,
  push constants); the mesh-as-compute scratch is per recording thread and per submission (vk_mesh_cs.c `cur`,
  given back at the fence), so two chunks never share a region; uniform-snapshot drops carry positions and the join
  records again any chunk that bound a copy after a drop (`wrong_hits`). What grows with more and smaller chunks is
  how often these paths run, not a new path: the cut where colour targets change over a one-layer depth image
  (`MKW_REPLAY_PAR_SAMEDEPTH`) is the one new kind of cut, and it is the same as a cut at any target change.
  `MKW_TEX_HASH_UNLOCK` (hash outside tex_lock) can only make a texture show a write one check later or upload twice;
  `MKW_TEX_WRITTEN_MEMO` skips a GPU-written mark only within one submission for the same entry (gpu_owned is never
  cleared, wr_fence already holds the fence); `MKW_CB_LATE` moves only timestamp reports (read two frames later),
  arena returns and profiling reads. None of these makes a mesh flash by itself, as far as the code shows.
- **A real data race in MKW_REPLAY_PAR, fixed after this was written** (mkw-recomp PR #141, merged by hand): the
  replay thread wrote the part's end timestamp into the last chunk and ended every chunk's command buffer, while the
  chunk threads were already recording their next chunks from the same VkCommandPools (Vulkan requires one thread at
  a time per pool); send_ready also ended a chunk before recording it again. On RADV a pool's command buffers share
  allocation state, so this can corrupt a command stream: garbage or missing draws for a frame, or a crash. Build 4's
  5 threads and smaller chunks made the overlap likelier: a prime suspect for the flashing meshes along with queued.
  Now each chunk thread ends its own command buffer and the end timestamp goes into a command buffer of the replay
  thread's pool, submitted after the chunks.
- The coordinator's two videos (defaults against queued, frame differencing) decide it. If the defaults flicker too,
  bisect by switch, `MKW_REPLAY_PAR_INPASS_X=2` and `MKW_REPLAY_PAR_SAMEDEPTH=0` first (they change what each chunk holds).

## (a) Every place a guest thread waits for the replay or the GPU within a frame

| Wait | Where | Per frame | Why it exists | Ours or the game's |
|---|---|---|---|---|
| Submit catch-up | nvn_api_core.c, `MKW_SUBMIT_CATCHUP=prev` | ~2.5 waits, 15-19 ms summed over the threads (build 3), 1.3+1.4 ms each at build 4 | the game reads GPU results right after its next submit; the replay is later than the Switch's GPU | **ours**: on the Switch a submit never blocks |
| nvnSyncWait | the game's own fences | ~2 calls, ~0.5 ms/frame (r4: 24-28 ms/s) | the game waits for GPU work it needs | the game's; it costs more here because a fence means replay + GPU |
| nvnQueuePresentTexture | vk_backend.c frame bound (replay one frame behind at most) | 1.5 ms on the path | bounds the queue | ours |
| nvnWindowAcquireTexture | window texture pacing | 0 in the race; 160-480 ms/s in menus | vsync pacing | the game's (here host pacing) |
| Pool finalize / MapVirtual / ReadTexels / WriteTexels / queue finish | replay_drain causes | rare in a race (pool_fini 14-31 a minute at ~17 ms each: hitches, not the mean) | the GPU state they free or read must be done | ours: the Switch has no replay queue to drain |
| Texture/sampler registration | vk_texture_register takes tex_lock | r4: 9-40 ms/s on guest threads (~90 calls a frame waiting behind chunk threads) | the replay's texture state is shared | ours |
| Small GPU-to-CPU write-backs | vk_texture_write_back_small inside syncs, mirror write-backs at fences (cb_done) | small | VRAM mirrors and shadows | ours (unified memory on the Switch) |

The submit catch-up is the one that shapes the frame: with prev, each submit after the big one waits for the big one's
recording and GPU tail, so the guest's next work cannot start until the replay has caught up. It is an artefact of
the replay running after the game, not of the game.

## (b) What the game reads back, and what the replay still reads from guest memory at replay time

GPU to CPU each frame (what the game can see): counter reports (~5 a submit: timestamps for its GPU meter, D-082; no
samples-passed in a race), event signals (~3.75 a submit), the buffers the GPU writes in guest-visible pools (compute
and transform output, copies, clears; MKW_EARLY_READ on Linux lists them by page), and with VRAM mirrors their
write-back. D-066's flicker (trees and cacti dark for a frame with the replay ~3 submits behind) is the game reading
one of these before the replay produced it.

What the replay reads from the game's memory *at replay time* rather than at the submit (each one is a reason the game
must not run ahead):
1. Uniform blocks: snapshotted at the start of the submission's recording (vk_usnap.c), not at the submit;
   `MKW_USNAP_AT_SUBMIT=1` moves that to the submit (0.3-1 ms of the game's thread a submit).
2. Texture storage: hashed and uploaded when a draw first binds the slot in the submission (vk_tex_upload.c).
3. Texture and sampler *registrations*: applied at once unless `MKW_REG_QUEUED=1` (section 0).
4. Vertex, index, storage and indirect buffers: read by the GPU when it runs the part, from imported memory or the
   shadow copy made just before the part is queued (vk_mem_shadow_sync), never versioned per submit.
5. Memory pool contents behind mirrors and shadows: copied at each part's submit.
6. Ops and their payloads: copied at record time (safe).

To make submits never wait, every item 1-5 must be taken as of the submit (or kept in queue order) and the reads of
GPU output must be made precise. 1 and 3 have switches already; 2 needs the storage check at the submit (hash on the
game's thread: expensive, ~3 ms a frame) or a write watch (read/write traps); 4 is the expensive one: per-frame dynamic
vertex data cannot be copied wholesale (tens of MB). The precise alternative is Linux's: read traps on the pages the
GPU writes (MKW_EARLY_READ=3: a CPU read of a page an unfinished submit writes waits for that submit only). On the PS5
they are missing because `plat_mem_poke` (writing through the protection) is not implemented; ps5_mem.c already maps
units through windows to clear them, so a poke through a second mapping of the unit's direct memory is the way.
With traps, the catch-up becomes a wait only where the game really reads GPU output early, and the game's frame can
overlap the replay of the previous one.

## (c) The guest side: ~15 ms of the path

- Six virtual cores (kernel_int.h NCORE 6, the Switch 2's application cores 0-5), a guest thread holds one while it
  runs guest code. On the path (crit-q2, 24.9 ms): guest code running 14.9 ms spread over ~17 threads (main 2.1;
  0x105c-0x1066 10.6, among them the four render workers that submit; 0x1012-0x1016 2.2), waiting for a virtual core
  1.7, wake latency 1.0, host calls 7.1 (submits 5.0, present 1.6). The path hops thread to thread at 0.6-1.7 ms a hop:
  the game's job system handing work along.
- **System calls are the hidden cost.** In a race: 27 000 kernel wakes a second (r0), 18 000 futex waits and 18 000
  futex wakes a second, 18 000-19 000 sched_yield a second at 25-29 us each, nanosleep 100 us taking 230 us. A
  system call costs ~22 us on this console with kstuff (D-075), against ~1 us without. That is ~0.8 s of CPU a second
  in futex calls and ~0.5 s in yields, ~27 ms of CPU a frame at 48 fps, and every hand-off in the guest's chain pays
  at least one (the waker's wake call) plus the wakee's return: the 1.0 ms of wake latency on the path is 10-20 such
  hand-offs, and the "run" time includes the wake calls the running threads make. On the Switch 2 these are cheap
  kernel operations. This is the deep, ingrained cost: our emulated kernel and our replay both hand work between
  threads through the host kernel, and on this console with kstuff each hand-off costs 20-30x what it does elsewhere.
- The host side of the nvn* recording calls (r4, `MKW_HOST_TIME=1`, race window): ~175 ms/s over the guest threads,
  ~3.7 ms a frame (nvnCommandBufferCallCommands 56 ms/s for 94 000 calls/s, nvnTexturePoolRegisterTexture 40 ms/s,
  EndRecording 22, BindTexture 12, AddControlMemory 10, GetTextureHandle 9, memcpy 23). A real share but not the
  bulk of the 15 ms; RegisterTexture's cost is tex_lock (ours).
- r5 (`MKW_PS5_PROF=500 MKW_PS5_PROF_WALL=1`) died at boot (`rt_dispatch: no function at guest pc 0x25f52cd30`,
  SIGPROF at 500 Hz in a bad place): no game-code/runtime split from it; 200 Hz CPU mode worked in m2.

## (d) Lifted code at -O1

GEN_FLAGS in mkwr/tools/build/build.py are -O1 (-march=x86-64-v3); the guest code is ~15 ms of the path, of which an
unknown part is lifted code proper (the rest: our host calls, system calls, dispatch). -O2 typically gives 5-20% on
such code (register allocation across the lifted basic blocks, inlining of small helpers); 10% of ~10 ms of lifted
code would be ~1 ms a frame, at a 30-50 minute rebuild and a correctness risk on 8 GB of RAM. Worth it only after the
system-call cost is known (it may dominate "run"); measure first with a CPU-weighted profile at 200 Hz of the guest
threads (game code vs runtime, m2's mode, which works).

## (e) 59.94 Hz FIFO quantisation

r0's histograms of the game's present intervals (race, 1 ms bins): most frames are 16-19 ms (window 4: 613 at 16-17,
787 at 17-18, 367 at 18-19 ms, a second hump at 22-25 ms); only 18-44% are within 16.75 ms. The game is not paced
by the vsync in a race (no acquire waits there): it produces at ~17-21 ms and FIFO shows each frame for one or two
refreshes. A 120 Hz output turns a 17-19 ms frame into 25 ms on screen instead of 33.3; VRR shows it at its own
length: at the r0 distribution the shown rate would be ~48-55 fps with even pacing, with no work saved. Cutting
1-2 ms of work would move ~40% of frames under 16.7 ms on a 60 Hz output.

## (f) The hand-off path's system calls, accounted (D-086)

From the code and r0/r4 (stats over 60 s, race-heavy), q2 (`MKW_TRACE=sched` lines, crit-q2.bin), m1/m2. A frame below
is one of ~47 a second; a system call costs 22-29 us (kstuff).

| Kind | A second | A frame | Who makes them |
|---|---|---|---|
| futex wait | 17 800-19 400 | ~380 | ~365 condition-variable sleeps (`plat_cond_wait*`: a guest thread's own `t->cv` in `wait_woken` (WaitForAddress, the other waits) and `core_take_gated` (a virtual core), plus the replay's threads), ~13 lock sleeps (`lk_sleep`, 30 us spin first) |
| futex wake | 17 300-18 900 | ~370 | ~350 signals that found a sleeper (most of the kernel's ~27 000 deferred signals a second: 19 000 grants of a free core with the wake, the core-queue grants, the address waits' wakes), ~19 lock releases |
| sched_yield | 12 000-17 000 | ~300 | `plat_yield` and `plat_sleep_ns`'s last 100 us; of the callers, `rt_spin_gate` made 0 core hand-offs (q2), the recorder's drains ~1-5 a second (m1), the window acquire 0 in a race, `plat_sleep_ns` only the stats threads, the present thread's `wait_until` at most ~1 ms of yields when a frame is early (<= ~1 700 a second): **the rest, >= 11 000 a second, are the guest's own yields** (SVC 0x0B with 0/-1/-2 and no waiting thread to give the core to). Inferred, UNVERIFIED until the new caller line |
| nanosleep | ~1 000 | ~20 | vsync, audio, input, the completion thread's idle polls; the guest's sleeps (51 a frame, 91% <= 50 us) already spin (`sleep_ns` <= 120 us) |

Waits per frame in q2's trace (25 ms frames under tracing): 512 WaitForAddress, 192 waits for a virtual core, 28 lock,
6 condvar, 5 WaitSynchronization, 51 sleeps. The ~500 address waits are the game's own (its job system's hand-offs:
it really signals that often, on the Switch too); the 192 core waits are ours (six virtual cores among ~17 busy
threads; `MKW_KWAKE_CORE` already leaves 4 000 a second asleep in the core queue instead of waking them twice); the
global lock G costs few calls (~13 lock sleeps a frame). What makes each hand-off expensive is not how many there are
but that ~65% of them end in a sleep: the 15 us spin catches 35% of the address waits; then the waiter's sleep is one
call, the waker's wake another (on the waker's thread, before it goes on), and the woken thread runs ~70 us later.
Duration of the guest's waits (q2): address waits 27% <= 10 us, 50% <= 57 us, 60% <= 100 us, 73% <= 200 us, 81% <= 400
us; core waits median 51 us, 85% <= 200 us. A fixed 200 us spin would catch 73% of the address waits but burn ~45 ms of
CPU a frame on the rest (the sweep of D-062, `MKW_PS5_CV_SPIN_US=400`, burned 6 cores and gained nothing); per-thread
windows that double when a spin of up to 200 us would have caught the signal and halve otherwise catch ~64% for ~19 ms
of spinning a frame in a replay of the trace (at 100 us: 58% for 11 ms), against ~9 ms spun now.

The diet (D-086), each behind a switch, PS5 defaults on:
1. `MKW_PS5_SPIN` adaptive (ps5_sync.c): the haltpoll window above, per thread and condition variable, 15 us floor,
   `MKW_PS5_SPIN_MAX_US` 200, at most `MKW_PS5_SPINNERS` 4 threads beyond the floor at once. A caught hand-off costs
   no call on either side (the signaller sees no sleeper: the counted-sleeper word of D-055 is the "spinning flag").
   Expected: ~150-200 fewer sleeps and as many fewer wakes a frame, the woken threads ~70 us sooner each.
2. `MKW_YIELD_SPIN_US` 2 (kernel_svc.c): a guest yield nobody takes the core for spins 2 us instead of a sched_yield,
   with a real sched_yield once a millisecond in a yield loop; G is taken only when some thread waits for a core.
   Expected: ~280 fewer calls a frame (~7 ms of CPU) and polling loops that see their condition ~25 us sooner per pass.
3. `MKW_PS5_NWAKE` 1 (ps5_sync.c, kernel.c): the deferred signals of one lock release go out in one umtx NWAKE call
   when two or more find sleepers (self-tested at the start; how often a release wakes several is what the new line
   counts).
Measured (runs sys0/sys1/sys2, one build, D-086): race 49.9 fps with the diet off, **55.8 with it**, 53.6 with a
wider spin; frames within 16.75 ms 6-26% -> 43-68%; a frame's futex waits 382 -> 251, wakes 371 -> 241, sched_yield 358
-> 6 (the 361 a frame were all the guest's SVC 0x0B, as inferred above); kernel CPU 2.1 -> 1.4 cores, user 4.5 -> 5.7
(0.9 of it spinning). NWAKE never had two signals to batch: default off.
Not done, and why: direct core hand-off (wake_to_core already grants or queues under G; the cost was the signal, which
1 removes when the woken thread spins); a timer for the guest's sleeps (they are already spun); the present thread's
yield loop (gfx/vk, the rendering helper's files; at most ~1 ms a frame off the path); RADV's own yields (not ours).
New lines every 5 s: `platform: system calls a frame` (futex wait/wake with the locks' share and NWAKE, sched_yield,
nanosleep, CPU user/kernel), `platform: cond waits a frame` (caught in the floor / longer, slept, timed out, kept from
spinning by the cap, spinning cores, mean window), `platform: sched_yield a frame by caller` (exe+ offsets: subtract
0x400000 and symbolize the ELF), `kernel: guest yields a second` (gave the core / spun / sched_yield; deferred signal
sends with 2+ signals). Host test: `tests/ps5_sync/run.sh tsan` (relay ring, fan-out with batched wakes, window growth
and shrink, the spinner cap, the NWAKE self-test; a lost wake fails it, checked by breaking the batched wake).

## (g) After the diet: what is left, the 1% low, NWAKE (runs sys0/sys1/sys2, logs and code only)

**The ~250 futex waits and ~245 wakes a frame left (sys1).** The counters count only our own primitives
(`plat_cond_*`, `plat_mutex_*` in ps5_sync.c): RADV's and libc's own waits are not in them (they are in the "kernel"
CPU). Split: 12 lock sleeps and 17 lock wakes (G, the address queues, tex_lock and the other runtime locks after their
30 us spin); the rest condition-variable sleeps, ~241 of 530 waits. Signals a frame: ~600, of which ~490 are the
kernel's deferred signals to guest threads (`deferred signals: 27 700 sends a second`), so ~110 are the runtime's own
(replay, chunk, completion, recorder, present threads); at that ratio ~40 sleeps a frame are host threads and ~200 are
guest threads asleep on their own `t->cv`: in a WaitForAddress (the game's light events and semaphores, its job
system: 512 of the ~560 guest waits a frame in q2's trace; ArbitrateLock 28, WaitProcessWideKey 6, WaitSynchronization
5) or waiting for a virtual core (192 in q2). Of the guest's address waits 27% last over 200 us and of the core waits
15%: ~170 a frame, close to the ~200 sleeps left, so what still sleeps is mostly threads that really idle (workers
between bursts, 0.2 to several ms), which no affordable spin catches (sys2: a 400 us window, 6 spinners: 45 sleeps
fewer for 0.5 core more, no gain). Per-thread parking with a state word and wake elision for a spinning target are
what the counted-sleeper word already does; a hand-off without a wake is impossible once the target sleeps in the
host kernel. What could take the next slice:
- **Pre-waking by phase**: a worker's long waits end at about the same point of each frame (the game's job bursts).
  A per-thread predictor keyed on time since the frame's start (not on the wait's length) could start the spin ~100 us
  before the predicted wake: haltpoll's window applied to a phase. Worth up to the wake latency (~70 us) on each of
  the ~170 a frame, of which the path holds perhaps 5-15 (0.3-1 ms). Speculative; needs the crit trace below first.
- **Waking from a helper**: the waker pays the ~25 us wake call on its own thread before it goes on; a dedicated
  thread (spinning while the game is in a frame: ~1 core) could make the call instead. The woken thread's latency is
  unchanged; the waker's path loses ~25 us per sleeper it wakes (~10-15 on the path: 0.25-0.4 ms). Costs a core.
- **Pausing kstuff** (the user's call): every remaining call ~1 us instead of ~24: ~500 calls a frame, ~12 ms of CPU
  and the 70 us latencies, in one switch.

**The 1% low of ~29 fps.** It is a quantisation, not a stall: 1% low reports the 1st percentile frame, and as long as
more than 1% of frames take two vsyncs (33.4 ms -> 29.9 fps) it stays near 29.4. In sys1's race windows 42-52 frames a
minute took 33 ms or more (1.2-1.5%; 16-17 a minute 40 ms or more), 79-102 took 25-32 ms. Not periodic: the stats
thread runs once a minute (one frame at most), the reclaim thread made no pass in sys1 (0 "zero reclaim" lines; r0 had
19, at 65-90 ms each, when the pool was shorter), pipeline waits were 0.2-2.5 ms per 5 s in all, and the worst frames
(6756, 7317-8, 7816, 8495, 9824, 10682, 10988, 13037, 13131, 13330, 13519) have no common spacing. What they are:
- **Memory pool finalizes** (`vk: replay queue at frame N: pool_fini`): 37-83 a half minute, 9-17 of them waited
  81-150 ms in all, ~9 ms each: ~25-30 frames a minute get ~9 ms longer, enough to push a 20-25 ms frame past 33 ms.
  The game frees pools mid-race; on the Switch that does not wait for anything (ours: the replay must finish with the
  pool first). Fix direction: a finalize that only waits for the submits that use the pool, or defers the free.
- **Replay spikes** of 40-133 ms (~4 a minute in the race, more at the map change: frames 14480-14800 load the next
  course, `PreloadCourse`): `frametime: worst frame` puts them in "replay" with no pipeline build and no upload, so
  something inside the replay thread's work (RADV allocation or binding, a texture hash, a lock) for tens of ms:
  `MKW_TRACE=perf` (the op-class split) is the measurement.

**Why NWAKE was never used.** It passed its self-test on the console (`umtx NWAKE: on`, a sleeper woke in 0.09 ms),
but every deferred flush carried exactly one signal (0 of ~28 000 a second with two or more): the game's
SignalToAddress wakes one waiter per call (count 1), a core release grants one core, and the broadcasts
(SignalProcessWideKey to all) are ~6 a frame. Batching would need holding signals across SVCs, which adds latency.
Off by default since; the code stays (`MKW_PS5_NWAKE=1`).

**Next batch (three runs, this build, defaults on):**
1. `crit-s1`: `MKW_TRACE=sched MKW_CRIT=5000-5300 MKW_CRIT_OUT=/app0/game/crit-s1.bin`: the critical path with the diet
   on (wake latency and core waits on the path now; which sleeps remain on it); decides pre-waking vs a wake helper.
2. `perf-s1`: `MKW_TRACE=perf MKW_TRACE_TL=300`: the replay spikes and the pool finalize waits by op class.
3. `sys0b`: a second `MKW_PS5_SPIN=fixed MKW_YIELD_SPIN_US=0` run, to put a noise bar on the +6 fps (sys0's later
   60 s windows came within 2-5 fps of sys1's).

## (h) crit-s1, perf-s1 and the pool finalize without a wait (D-088)

**Critical path with the diet on** (crit-s1, frames 5000-5300 under `MKW_TRACE=sched`, `crit_path.py --sites`): a frame
is 22.96 ms (q1 at build 4: 28.8): guest code running 11.21 (15.2: the yields' system calls were inside "run"), host
calls 8.85 (9.8), waiting for a virtual core 1.56 (2.6), wake latency 0.66 (1.0), sleeps 0.66. Host time on the path is
`nvnQueueSubmitCommands` 7.0 ms over the four render workers and the present thread (the catch-up waiting for the
previous submit's replay and GPU) and `nvnQueuePresentTexture` 1.75. So the sleeps still on the path are ~0.66 ms of
wake latency (~10 hand-offs that slept, ~70 us each) and 1.56 ms of virtual-core waits; the larger half of the path is
the replay catch-up (host) and the game's own code. A wake helper or pre-waking could take at most the ~0.66 ms; the
catch-up (read traps, section b) stays the big structural item.

**The replay spikes** (perf-s1, `MKW_TRACE=perf`). The largest (frames 6541-6548: 62, 272, 440, 80, 154, 400 ms; the
replay's chunks took up to 387 ms for one submission) sit inside a `zero reclaim` pass that took 2 472 ms (487 MiB given
back, 86 MiB packed by the store) with 11 failed device-local allocations of physical pool chunks and an image
out-of-memory relief around them: the replay's threads fault on guest memory the reclaimer holds, and the GPU heap is
at its cap. The others are out-of-memory reliefs (`vk: out of memory for an image ... GPU waited for`: 1.5-27 ms each,
8 in sys1, 28 in perf-s1) and failed chunk allocations (64 in sys1). perf-s1 ran with more memory in use than sys1
(no reclaim pass in sys1); the spikes are memory pressure, not the replay's own work. Frames 9001, 10801, 12601 and
14401 (~195 ms, "fence/present wait 150") are `MKW_TRACE=perf`'s own every-1800-frame log (`replay_log`), absent
without it. Direction: keep the reclaimer's pass off the replay's pages (or shorter passes), keep the GPU heap below
its cap (MKW_GPU_TRIM_MIB earlier).

**The pool finalize waits.** `vk_be_pool_fini` drained the whole replay queue (`replay_drain`) and then `vk_pool_fini`
ran `vkQueueWaitIdle` for every pool whose GPU storage is guest memory (an import), "since the guest gets the storage
back on return". On the PS5 every CPU-visible pool is an import of the guest's pinned pages (`mem: mode import`;
placed pools 0; `ps5_mem_pin` keeps them backed for good). The waits: 9-28 of 37-100 finalizes a half minute, 80-296 ms
in all (~10 ms each), plus the GPU idle wait that the line does not count. What it waited for is everything queued
and in flight, while NVN's rule (the game finalizes a pool only after waiting for the GPU's last use of it, which the
runtime already relies on for physical pools, shadows and MapVirtual) says none of that names the pool. On the Switch
a finalize returns at once. **Change, `MKW_POOL_FINI_WAIT`** (PS5 default 0; 1 = as before; elsewhere 1): an import that
is not placed finalizes without the drain and without the idle wait: it leaves the pool index at once (a later replay
that still resolved an address in it binds nothing and logs "resolved in a pool finalized with the replay still
queued", the existing check), its images go through the deferred destruction as before, and its VkBuffer and imported
memory are destroyed when the submissions issued so far plus the one being recorded are done (the mirrors' path,
`vk_completion_add(issued + 1, mirror_retire)`). A placed pool keeps the wait: giving the guest its pages back
(`placed_release`) must finish before the game writes them again. Expected: the ~10 ms finalize stalls gone from the
guest thread (~25-30 frames a minute that crossed 33 ms), so a better 1% low; the mean moves little.
Risk: a game that frees a pool its queued work still uses (it would have been a bug on the Switch too) now shows as a
missing draw for a frame instead of a stall; the log line names it, and `MKW_POOL_FINI_WAIT=1` restores the wait.
Verification run: the defaults, `pf1` below; look for `pool_fini ... 0 waited`, no "finalized with the replay still
queued" lines, and the frames over 33 ms a minute against sys1 (42-52).

## (i) The memory stalls, from the code (D-090)

**The reclaimer's pass.** perf-s1's worst frames sit inside a 2 472 ms pass that gave back 487 MiB of zero units one
unit at a time, three VM calls each under back_lock (~270 us a unit). back_lock's waiters spun, then yielded, and caught
the lock only when it happened to be free (the pass let go of it for a few hundred ns between units); the reclaimer ran
below the replay's priority, so once preempted holding the lock it could not run while its higher-priority waiters kept
their cores by yielding. Faults that wait on it: a unit being given back (the fault handler waits on reclaim_addr), a
packed unit (page_in takes the lock twice), a fresh unit's backing, a write to a cold unit, the texture cache's cold
calls. Now: waiters counted and given way to between steps, waiters nap after 64 yields, the reclaimer at the replay's
level and paced (50% in 1 ms slices), zero units in runs of 16, marks on the free memory in all (perf-s1 passed every
10 s for 20 minutes on its largest block alone), packing ahead at 4 MiB/s below 2 GiB free. Lines: `platform: mem
stalls in 5.0 s` (waits, fault time, pass time) and the pass's own figures on the `zero reclaim` line.

**The GPU heap.** The device-local heap (3 072 MiB of the 4 608 cap) held 958 render targets (1.5 GiB) at frame 6450:
the game's dynamic resolution makes targets at each new scale (22-44 MB; the reliefs' sizes) and releases the old ones
within frames, but the present's trim gave back only released entries idle for 64 submissions, 32 MiB a present. So
the replay's threads met the cap (vk_mem_relieve: 1.5-27 ms of GPU waits, 28+ in perf-s1) and physical pool chunks were
refused (123 in perf-s1, 60 in a row in pfin1: missing GPU data until a later request). Now a present gives back what is
missing to the 256 MiB margin, released entries idle for 16 submissions, and a refused chunk makes the next present a
level-2 trim. Line: `vk: GPU memory in 5.0 s` (reliefs, refused chunks, frees, the least room). A budget that moves
between the GPU and the guest was not done: ko1 went down to 356 MiB free with the store carrying it, and GPU memory
cannot be taken back while live targets hold it; a larger `MKW_GPU_MEM_LIMIT` (5120) is the experiment after these.

**Other repeated 33 ms+ frames in these logs.** pfin1 (newest build, no reclaim pass, pool finalizes 0 waited after
D-088) still has 9-50 frames a minute over 50 ms, all "replay" by the worst-frame split, with image reliefs (29) and
refused chunks (90) the only memory events: the GPU heap, above. The 30 fps soak runs (ko1, cr5) have 35-111 frames over
50 ms a minute and a pass every 10 s of median 550 ms (p90 ~900 ms): the pass work, above. `MKW_TRACE=perf`'s own
every-1800-frame log (~195 ms) is an artefact of the trace.

## (j) Dropping the submit catch-up: traps, snapshots or a mix (D-093)

**What the catch-up protects, split by direction.** With `prev`, submit N returns once N-1 is replayed and done on the
GPU. Relaxing it (to `queued` or `0`) exposes four things; they need different tools:
1. *Read-backs* (GPU to CPU): the game reads what N-1 wrote (copies, clears, storage-buffer writes, texture-to-buffer
   copies into CPU-visible pools, event words) right after submit N, as on the console. Linux runs without a catch-up on
   `MKW_EARLY_READ=3`: the destinations a submit lists are made inaccessible at the submit, and a read by the game of a
   byte the previous writer has not finished waits for that writer alone. Upstream's own numbers (cwb3, lwab1): ~60
   touches of watched pages a frame, 12 real waits per 600 frames. These are *reads of GPU output*, not of inputs: read
   traps do nothing for (2)-(4).
2. *Inputs read late* (CPU to GPU): vertex, index, storage, indirect and copy-source bytes are read by the GPU when it
   runs the part, CPU-rewritten textures when the replay records; uniforms are taken at the submit (D-085), indirect
   arguments without a count too. A byte the game rewrites before that, without waiting for N's sync, is drawn as the
   next frame's: the one-frame flash. Whatever the game guards with its syncs is safe at any lag (our sync values cover
   replay and GPU, in queue order).
3. *Registrations* (texture and sampler slots): applied in game order unless `MKW_REG_QUEUED=1`, which exists and is
   complete (the replay thread applies them between submissions, as releases).
4. *Texture storage* of the CPU-rewritten set (D-078: ~33 small linear textures in a race, ~1.5 MiB, most of them in
   threes: the game already rotates them over three frames).

**Why not write traps on inputs.** The bound ranges a race frame references (`mem: traffic`, dr1): vertex 68-113 MiB,
index 2-3 MiB, storage 4-7 GiB summed over bindings (whole pools bound per draw), almost all in CPU_CACHED pools. A
write trap must arm every input page at the submit and disarm it at the fence: one `mprotect` (25-60 us with kstuff) per
run per submit each way, a ~120-170 us fault for every write that comes while armed, and the GPU reads imported memory
in place, so a trapped write cannot be redirected to a copy after the recording: the writer can only wait, which is the
catch-up again for every ring the game rewrites. One MiB of rewritten vertex data is 64 host pages, ~10 ms of faults a
frame. Snapshots cost a copy (~0.1 ms a MiB) of what really changes, and only where something does.

**Why read traps for read-backs are still right here.** The set is small (the destinations a submit lists, only pages
the GPU wrote before, only while their previous writer is unfinished) and the alternative, a catch-up at every submit,
costs ~7 ms of the path. The PS5 specifics: no `plat_mem_poke` (not needed: watches never write through), and the
protection unit is the 16 KiB host page, so a watch covers a block of four 4 KiB pages, watched and released together;
a touch of a filler page lifts the watch without counting or waiting (`memory_early.c`, `plat_mem_watch_page`). A
no-access protection keeps the GPU's access (pinned pools); whether `sceKernelMprotect` takes CPU none with GPU
read-write is UNVERIFIED: ps5_mem.c checks each one and logs `platform: no-access protection ... not taken` (the watch is
then dropped). Event words are listed as destinations on the PS5 (`MKW_EARLY_READ_EVENTS`): the completion thread
writes them, the game may poll them raw (nobody calls nvnEventGetValue). Cost per watch: one `mprotect` at the submit,
one fault (~150 us) and one `mprotect` at the first touch. If lr1 shows ~60 touches a frame as on Linux that is ~10 ms of
CPU a frame spread over threads: the run decides whether to narrow the watched kinds (by the `mem: early reads` line's
split by kind and reader) or keep `queued` for the submits whose destinations the game reads.

**The plan, each step a switch, defaults unchanged until a run passes:**
- Step 1 (built): `MKW_EARLY_READ=3` on the PS5 (PS5 default 0) and the detector `MKW_LATE_READ_CMP=<MiB>` (1 = 4 MiB a
  submission): at the submit the submission's input ranges are merged and cut into 64 KiB chunks, up to the budget hashed
  (chunks seen changing first, the rest in turn by address); at the fence, before its waiters are released, hashed
  again; a change no GPU work in flight explains (the replay's `vk_mem_gpu_pending` writes and the submit's listed
  destinations) is logged as `vk: late read: <address>` with kind and pool class. CPU-rewritten textures are hashed at
  each submit and compared where the replay checks them for that submission. Its census gives the distinct MiB a
  submission references by kind, the size any snapshot would have to handle. An upper bound: a binding covers a whole
  buffer, a draw may read part of it.
- Runs: lr1 `MKW_SUBMIT_CATCHUP=0 MKW_EARLY_READ=3 MKW_REG_QUEUED=1 MKW_LATE_READ_CMP=1` (the relaxed mode with both
  detectors), lr2 the same without the detector (fps, and a 60 fps video counted for one-frame flashes), lr0 the
  defaults with the detector (what changes even under `prev`).
- Step 2, by the result: if no input changes and the early-read cost is affordable, `MKW_SUBMIT_CATCHUP=0` with
  `MKW_EARLY_READ=3` and `MKW_REG_QUEUED=1` as the PS5 default after a video. If input chunks change: a per-submit copy
  of exactly those buffers (the chunks the detector finds changing, learnt as D-078's exact set is, plus their pools'
  neighbours), bound from an arena as the uniform snapshot is (vk_usnap.c), with the detector left on in a run to prove
  the copy covers them. If the early reads are too costly: watch only the kinds the game was seen reading early and
  keep `prev` for the submits that write the others. A bound on the run-ahead (`queued`) stays the fallback.
- What stays out: write traps on inputs (above); hashing all inputs at every submit (tens of MiB a frame on the game's
  thread).

**Results (lr0-lr2, build c080c3c, VS race, 2026-11-12).**
- *Read-backs*: with the catch-up off and `MKW_EARLY_READ=3` (lr1, lr2) the only destinations ever watched were event
  words (152-172 pages); the game read none of them early: `early reads: none`, **0 waits** in either run. The only
  touches were the completion thread's own event writes (~1 a frame, a fault each). No `no-access protection ... not
  taken` line: the CPU-none, GPU-read-write protection works on pinned memory.
- *Inputs*: a submission references ~13 MiB of vertex, 0.4-1.2 MiB of index and ~23.5 MiB of storage ranges (distinct,
  merged; indirect and copy sources ~0). ~2 MiB a submission were hashed at the submit and at the fence, the whole set
  every ~10 submissions: **0 chunks changed** in lr1 (relaxed) and in lr0 (`prev`), over a whole race each. So the
  game guards its vertex, index and storage rewrites with its syncs; no per-submit copy is needed for them.
- *Textures* (CPU-rewritten set): the same changes between the submit and the recording under `prev` (lr0) as relaxed
  (lr1): a pair of 16x16 linear textures alternating at boot (8 times) and a 1024x8192 R8 linear texture (8 MiB,
  0x3ccc4f000) 4 times a race. An existing late read, not one the relaxation adds; a copy at the submit would fix it
  for both (its change check costs ~0.65 ms a submission if hashed: the detector's own cost was mostly this texture).
- *Frame rate*: same build and detector overhead, `prev` (lr0) 42.8/46.7/48.4 fps in the race windows, relaxed (lr1)
  42.8/48.1/49.4; without the detector, relaxed with a 60 fps video (lr2) 54.9/58.4/56.9 against today's default dr1
  (`prev`, no video) 52.5/57.8/56.9: equal within noise (lr2 ~15% fewer frames over 25 ms). The video (frame
  differencing over 60 s of race): **0 one-frame flashes**.

**Where the catch-up's 7 ms went (lr2 against dr1, the same race windows).**
- The guests' fence waits fell from ~500 ms a second (169 waits of ~3 ms: the catch-up) to 21 ms a second; no
  early-read wait; the frame bound at the present never waited (`frame bound 1800 calls, 0 waited`) in either run. So
  the game's threads stopped waiting, and the displayed frame did not get shorter.
- The displayed frames are paced: in both runs the 16-17 ms bin holds ~1 700 of ~3 400 frames a minute, 58-66% within
  16.75 ms, and the frame step holds a frame that is ready early to its vsync. The 7 ms of crit-s1 were measured under
  `MKW_TRACE=sched` (23-29 ms frames, nothing held to a vsync); at full speed most of that wait sat in a frame's slack
  before its vsync. Removing it moves the game's work earlier, not the present.
- The fps lost to 60 is the tail, and it is the same in both modes: ~100-150 frames a minute over 25 ms and 9-12 over
  50 ms, the latter all "replay" by the worst-frame split (spikes of 30-120 ms in the replay's own work, not periodic:
  frames 6392, 6775, 7717, 8003, 9454, 10473, 11578, a cluster 12728-12941 at the finish). The catch-up never caused
  these: a submission the replay takes 50 ms over delays its present whatever the game does.
- Is the replay the pure bottleneck? Not on average: its work is 7-9 ms a frame. But the replay thread also stops in
  `vk_present_drain` before every queued texture release (~15 a frame: 26 000-36 000 releases per 1 800 frames), and
  that drain waits until the present thread is idle, i.e. through its pacing wait to the vsync target and the flip, not
  only until the blit is submitted. The frame split shows 2.3-6.6 ms a frame of "drain" in lr2 with every replay-queue
  drain cause at 0 waits, so it is most likely this (the other callers that drain the same way are game threads:
  `vk_be_cpu_synced` after a fence wait when small mirrored targets are dirty, `guest_read`; the split does not say
  which thread). A replay thread that waits for the vsync in the middle of the next frame's
  submissions starts them late, and a frame with a longer submission then misses its vsync: the 18-30 ms frames.
  The release only needs the blit submitted (the release marks the entry; images go later through the sweep's deferred
  destruction, whose fence follows the blit). `MKW_RELEASE_DRAIN=blit` (built, default off) makes it wait for that only.
- Not the early-read watches: 330 faults a second in lr2 against 0 in dr1 (37 ms a second, ~110 us each) are the
  completion thread writing the watched event words (~1 a frame) and lr2's video encoder's memory; on the completion
  thread, off the game's path. Not REG_QUEUED's queue (no queue-full waits); it adds ~290 condition signals a frame
  (874 against 583), cheap.

**Late-read lines (12 in lr1, 10 in lr0).** All are textures of the CPU-rewritten set, none are input chunks: a pair of
16x16 linear textures (0x3955c7100/7900, 2 KiB, alternating) at boot, 6-8 times, and the 1024x8192 R8 linear texture at
0x3ccc4f000 (8 MiB) 4 times a race at the same frames in both modes (around fences 13 800, 17 000, 55 000, 61 000).
"GPU at fence-1": the replay was recording right behind the GPU, so it is not the relaxation; the game rewrote these
between its submit and the replay's check, under `prev` as much as without it. A real hazard under `prev` too, small:
the texture shows the next frame's content one frame early (an R8 data texture rewritten 4 times a race; what it holds
is UNVERIFIED). The fix is a copy at the submit for that set; its change check is the cost (hashing 8 MiB at each
submit ~0.65 ms of the game's thread); worth it only if the content turns out visible.

**So:** relaxing the catch-up is clean (both detectors, the video) and buys nothing measurable now, because the frame
was paced and the tail is the replay's. Defaults stay `prev`; `MKW_SUBMIT_CATCHUP=0 MKW_EARLY_READ=3 MKW_REG_QUEUED=1`
is a proven candidate for when the replay stops being the tail. The next lever is the replay thread's own stalls:
`MKW_RELEASE_DRAIN=blit` (one run decides: the frame split's "drain" should fall to ~0 and the share within 16.75 ms
rise), then the replay spikes (`MKW_TRACE=perf` on one of the spike frames).

## (k) When frames reach the display: the grid's phase and a vblank lock (D-095, docs/OUTPUT_MODES.md section 5)

rd0's `present:` line: 3402 host presents a minute, 89.7% at ~16.7 ms, 7.3% at ~25, 1.5% at ~33.3, 0.7% under 12.5.
From the code (nvn_api_obj.c `pace`, vk_backend.c `present_main`, RADV's flip thread): a frame that waited for its
slot and is then L ms late on the present thread makes its vblank only if L is below the time from the slot to that
vblank, and with slots on a 60.000 Hz grid against 59.94 Hz vblanks that time drifts through 0..16.7 ms every
~16.7 s. So small lateness costs a whole vblank for part of each cycle (and the next frame queues behind it): the
coordinator's reading, which corrects D-089's "latency only". Bound: over time the doubled vblanks cannot be fewer
than 59.94 minus the frames made (3.2 a second, 5.7% of rd0's frames); the pacer decides which frames take them, the
queue's latency, and whether a frame the pacing held keeps its vblank.

Built (not run): the display's own clock and a `display:` line each minute of how many vblanks each flip stayed on
screen against the steps its frame advanced (always on), and `MKW_PRESENT_PACE=vblank` (slots a chosen slack before
the display's vblanks, period measured, slips fed forward; slack auto from the lateness). Runs dv0/dv1 in
OUTPUT_MODES.md section 5. Expected: fewer two-vblank frames down toward the 5.7% floor and more "even" frames, at
~S ms of latency (auto, 2..12).

dv0/dv1 (D-096): the clock did not start (our 4 ms start-up poll was shorter than a vblank; fixed), so dv1 ran the
default grid like dv0: their 59-59.9 fps against rd0's 56.7-57.9 is not the lock. The only code change on the
default path between rd0 and them is none in effect; the rebuilt RADV emptied the pipeline cache and the dv runs had
about half rd0's page faults (UNVERIFIED as the cause). Next: dv2 (default, cache warm, `display:` lines), dv3
(`MKW_PRESENT_PACE=fifo`); OUTPUT_MODES.md section 5.

dv2-dv4 (D-097): with the pipeline cache warm, grid (dv2), fifo (dv3) and the lock (dv4) all 57-58 fps; the dv0/dv1
59-59.9 went with the empty cache. dv4's lock ran on a garbage phase (an uninitialised residual in the vblank thread,
which also stopped the `display:` lines); fixed, dv5 for the display truth.

## (l) The late frames are our own log lines (D-099)

Data: tl1 (`MKW_REPLAY_CENSUS=1 MKW_TRACE_TL=300`, build d4d6d4b), dv5 (the same build, plain), perf-s1 (`MKW_TRACE=perf`),
logs/klog.txt; all a 24-racer VS race at `MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1`.

**(1) Structured, and ours.** tl1 has 14-23 frames a minute over 50 ms that the frame split puts in "none of these"
(dv5: 1-12), of 107-118 ms with only 7-10 ms of replay. Their frame numbers against the 5 s `game: speed` lines (frame
index of each line rebuilt from the lines' frame counts, pinned by the `timeline at frame N` and `seq:` lines):
5467, 6195, 6448, 6674 fall on the line's frame (calibration error ±2), 5018, 5234, 7692, 8470, 9268, 10122, 10967,
11532, 12114 within the calibration error (±8-40). A 5 s cadence, and the one thing tl1 adds on a 5 s clock is the
census: 12 lines, ~2 250 bytes, written by the replay thread at a present (`vk_census_frame`). Frame + ~92 ms. The same
in perf-s1: frames 9001, 10801, 12601 and 14401 (193.6-196.6 ms, "fence/present wait" ~150) follow the 27-28 lines
(~3 800 bytes) that `MKW_TRACE=perf` logs at every 1800th frame on the present path: + ~176 ms. Two independent
bursts give the same price: **~40-46 us a byte, ~6-8 ms a line**, on the thread that logs. Every line goes out through
`sceKernelDebugOutText` on its caller's thread (and a `write` to mkw.log), and the console log never carried more than
~12 KB/s in klog.txt (our lines between the system's timed lines): the pace of a serial console. Why the call is that
slow (a synchronous UART console behind the kernel log) is UNVERIFIED; the new minute line measures the call.
D-075's "logging is not a problem" counted bytes, not what a line costs the thread.

**How much of the tail.** dv5's race logs ~63 KB a minute: **~2.8 s of every minute** at that price (4.7% of the wall
time, about the distance from 57.5 to 59.94 fps), and nearly all of it on threads the frame waits for: the replay thread
(`vk: ASTC:` progress every 1024 regions, ~1.5 a second at ~4 ms; the texture hash's two lines, ~640 bytes, ~29 ms;
`vk: GPU memory`; pipeline waits; `a draw waited`), the present path (`game: speed`, `frame step`, the three
`platform:` system-call lines, ~40 ms together), the game's main thread (`dynres:`, ~13 ms), the guest's kernel
(`kernel: wakes`, `guest yields`, ~18 ms), the render workers (`nvn: queue order`, `nvn: submits`), and once a minute
the `frametime`, `present:` and `display:` blocks (~70 ms on the present path). Each source keeps its own 5 s clock,
so their stalls fall on different frames: ~120 stalls of 4-40 ms a minute plus ~90 ASTC lines, against 110-150 frames a
minute over 25 ms. Spread over sources with different phases, the late frames looked random in a list of the worst
five (dv5's worst frames show no common spacing, 4 of 20 near a `game: speed` line), while each source is periodic.
With `MKW_FRAME_STEP` a frame held 4-40 ms makes the game step 2 and the display hold a frame for two vblanks: the
1.5-4.7% of two-vblank frames on dv5's `display:` lines.

**What the late frames are not** (from the same logs): the texture hash's deadlines (texture upload 0-13.6 ms in the
worst frames, 0.03-0.08 ms a frame on average: no frame gets everything due at once); the pipeline cache's piece
writer (4 lines a race, pipeline build 0.0 in the late frames); the reclaimer (no pass in the race, `mem stalls` 0 ms of
passes, 2.3 GiB free); the stats thread (once a minute). The game's own cadence (AI, physics, 24 karts' animation on
2nd/4th/8th frames) cannot be tested from these logs: there is no per-frame series, only the worst five a minute and
300-frame averages; what is left after this change is where to look for it.

**(2) Which part grows in a late frame.** tl1's timeline lines, race windows, frames over 16.7 ms against within:
the game to its last submit 14.1 against 12.2 ms, the replay 5.4-24.1 against 4.4-20.8 ms from the frame's first
submit (CPU 7.8 against 6.9), released 27.8 against 24.3. The difference is spread over guest and replay because a
log stall lands on whichever thread logged; 300-frame averages cannot name it. The counter that can: the time spent
writing log lines in the frame. Added: `log lines` on every `frametime: worst frame` line and in the `mean per frame`
line (all threads' time in log writes since the previous present; `plat_log_spent_ns`).

**(3) The change, `MKW_PS5_LOG_ASYNC`** (PS5 default 1; 0 = as before; ps5_sys.c): a line costs its caller a copy into a
1 MiB ring under a spin lock; a "ps5 log" thread, below normal priority, polling every 5 ms (the callers never pay a
wake), writes the console log line by line and mkw.log in one write a batch. No line is dropped: a full ring makes the
caller wait (counted). A line from a signal handler on a thread inside the ring goes out at once; `plat_exit`,
`rt_fatal` and a fatal signal flush the ring first, so the crash report and `done` still reach the harness in order.
`platform: log writer in 60 s` gives the console log's lines, KiB, ms, us a byte and longest call, the file's writes,
the ring's peak and the waits for room. Expected: the frames over 25 ms a minute fall by most of the ~120-200 log
stalls, two-vblank frames toward the floor of the frames made, fps toward 59.9; the minute line should show ~45 us a
byte on the writer thread and `log lines` ~0 in the frame lines. If the minute line shows a fast console log instead
(a few us a byte), the stalls were the file's `write`, which the same thread now takes too.

**Results, lg1 (defaults) and lg0 (`MKW_PS5_LOG_ASYNC=0`), the same build, the same scene (ReadyRace 69.6/70.5 s).**
- The price is confirmed and measured: the console log took **22-30 us a byte** (longest call 15-46 ms) and the file
  0.2-1.0 s a minute (longest write 3-6 ms): 1.7-2.0 s of klog plus 0.3-0.6 s of file a race minute. In lg0 that time
  is on the callers: worst frames with `log lines` 47-80 ms (frame 9674: 69.2 ms, replay 12.8, log lines 65.5; 3541:
  124.8 ms, 69.0 of it log). In lg1 it is on the writer (ring peak 3-7 KiB, 0 waits for room) and `log lines` is 0.0
  in every frame.
- **The tail shrinks, the frame rate does not move.** Race minutes, lg1 against lg0 (and dv5): frames over 25 ms
  144/125/66/95 against 227/154/116 (236/149/113/131), over 50 ms 22/16/5/10 against 23/11/8 (32/10/12/11); mean fps
  53.7/55.0/57.3/57.3 against 51.9/54.4/58.5 (52.2/56.6/58.5/57.5): within run-to-run noise. Two-vblank frames on the
  display 9.0/7.8/4.0/3.3% against 11.9/8.5/1.7%: noise too. From the histograms, the time over 16.7 ms in frames of
  25-40 ms fell by ~0.5 s a minute and the same time reappeared in frames of 17-25 ms: a frame that lost its 6-15 ms log
  stall still misses its vblank, because what it is late by without the stall is the 1-8 ms of the body below.
- So the log lines were a real, structured part of the tail (each 5 s source, the census and `MKW_TRACE=perf` bursts,
  the ASTC progress line on the replay thread) and are gone from the frames; they were not the fps gap. D-099 keeps
  the writer on (it also makes diagnostic runs like tl1 and perf-s1 honest: their own lines no longer add 90-180 ms
  frames). My "4.7% of the wall time" counted every thread's log time as if it were on the path; most of it was not.

**What is left, by the same histograms (lg1 race minutes, time over 16.68 ms a minute):** frames of 17-20 ms 0.7-1.6 s,
20-25 ms 1.2-2.6 s, 25-40 ms 0.6-1.4 s, and 16-31 frames of 40 ms and more (8-16 a minute over 50 ms, all "replay"
by the split, 40-200 ms, `log lines` 0, texture upload under 12 ms). Two different things:
1. *The body*: most of the lost vblanks are frames 1-8 ms over a vblank, i.e. the pipeline's throughput (the game to
   its last submit ~12-14 ms, the replay's 7-9 ms of CPU starting ~4-5 ms after the first submit, the replay thread's
   `drain` 3-6.5 ms a frame), not a stall. No single periodic source shows in them.
2. *The replay spikes*: 40-200 ms with no log, pipeline or upload time, ~8-16 a minute. One counter would name them:
   per frame, the replay thread's longest single wait or call and its kind (waiting for a chunk thread, a
   vkQueueSubmit2, a lock, a fault in guest memory, the present drain), on the worst-frame line. For the game's own
   cadence (AI, 24 karts' animation), the measurement is a per-frame series of the guest's time to its last submit
   (MKW_FLIGHT's per-frame records, or a 2 000-frame ring dumped once) to autocorrelate; the 300-frame averages and
   the five worst frames a minute cannot show a 2nd/4th/8th-frame pattern.

## (m) After the log writer: what lg1's late frames are (D-100)

lg1's 66-144 frames a minute over 25 ms and 5-22 over 50 ms, with `log lines` 0.0 in every worst frame:
- **No 5 s cadence any more.** The worst frames against the `game: speed` lines (as in (l)): deltas of -116..+136
  frames with calibration errors of ±2..±120, no cluster at 0 (tl1's ±2 cluster is gone with the census).
- **All "replay".** Every worst frame of the race is 54-219 ms with 28-197 ms of replay, texture upload 0-11.5, pipeline
  build 0-3.4, fence/present 1.4-8.9 ms. "Replay" is `vk_exec_record` of one submission (vk_sync.c, recording and the
  chunk threads it waits for). What is ruled out by the lines around them: pipeline waits (0.6-41 ms per 5 s, under
  9 ms a draw), slow `vkAllocateMemory` (one in the race, 6.2 ms), GPU heap reliefs (0), reclaimer passes (0), log.
  Still possible and not measured per frame: page faults on the replay's threads (`mem stalls`: 40-456 faults and
  6-76 ms per 5 s, longest 0.2-2 ms each, threads not split), the texture churn (the presents give back 6-588
  released textures, up to 319 MiB per 5 s, and ~40 new ASTC images a second are made: VkImage creation, VMA,
  deferred destruction), tex_lock against the guests' registrations, RADV's own work in a submit.
- **The fps gap is mostly the body, not the spikes.** Time over 16.68 ms a race minute in lg1: frames of 17-20 ms
  0.7-1.6 s, 20-25 ms 1.2-2.6 s, 25-40 ms 0.6-1.4 s, 40 ms and over (16-31 frames) ~1-2 s.
- **Measurement built (D-100): the profiler's stall mode.** `MKW_PS5_PROF=500 MKW_PS5_PROF_STALL_MS=25` samples the
  "vk " threads only while a recording has run 25 ms (the spikes); `=12` takes the long body frames as well. Runs st1
  and st2; tools/ps5/prof.py gives the functions (RADV included).

## (n) Reusing the translated commands of a frame that repeats (D-101)

From the code, tl1/m4/m2 (this race at `MKW_FPS=60 MKW_REPLAY_PAR=1`) and upstream's measurements on PC captures (mkw-recomp's
own notes in vk_exec_reuse.c, vk_exec_dcache.c, docs/roadmap.md; not this console). The census that measures it here
(`MKW_REUSE_CENSUS=1`) is built; the numbers marked "census" come from its run.

**What the replay costs, and whose it is.** A race frame is ~2 200 draws and dispatches in the big submission (tl1's race
windows: 9.5-12.5 chunks of 200-250, 2.3-2.8 ms of CPU each: **24-35 ms of chunk CPU a frame, 11-13 us a draw**), ~25 000-34 000
vkCmd* a frame. Of the ~12 us, the serial split of m4 (MKW_TRACE=draw, the recorder thread making the driver calls) gives
**~8.6 us of our own work a draw** (prepare_draw 7.7: resources 4.5 = textures 2.05, c0/support 0.6, uniform blocks 0.5,
signature 0.33, storage 0.23, sets and pushes ~0.8; feedback 0.8-0.9, pipeline bind and dynamic state 0.7, vertex buffers 0.5,
pass 0.4, shaders 0.3, pipeline 0.3; then the op itself). So the driver plus the threads' contention are ~3 us a draw
(~25 %), our own work ~75 %. The census replaces this estimate with the chunk threads' own stage split and the driver's
time per command (one call in eight timed, chunk threads recorded through local packets).

**How much repeats** (upstream, PC captures of a race; the census measures it on the console):
- NVN level: a race frame draws what the frame **two** before drew, 87.5 % of its draws in equal runs once the uniform
  block addresses are left out (recruns.py; the game alternates two sets of buffers, so period 2, not 1).
- Descriptors: 96-98 % of draws find their descriptor set made in an earlier frame once uniform buffers are dynamic
  (MKW_DRAW_CACHE_PROBE); 10 % as they are (the uniform blocks come from a linear allocator and our snapshot copies
  move every submission).
- Key stability: after normalising the state objects' undefined bits and the targets' view padding (ru4-ru14), 95-97 % of a
  draw's key repeats two submissions later; upstream's MKW_REUSE took **-4.3 ms of a 19 ms serial replay** on PC.
- What changes every frame is data the GPU reads from memory (uniform blocks, bone palettes, instance data, GPU-written
  indirect arguments), plus the per-submission copies' offsets. The commands around them do not.

**The options, against this design:**
- (a) **Per-draw reuse** (upstream's MKW_REUSE, serial only, needs MKW_DRAW_CACHE): a draw whose key and inputs equal an
  earlier one's takes its captured Vulkan packets instead of prepare_draw. Validation it cannot skip: every memory range
  resolved again to the same buffer and offset, every texture slot's token (a slot re-registered each frame with the same
  texture is fine), samplers, destroyed handles, the slots its packets rely on, and the once-per-submission texture check;
  the uniform blocks, c0, the support buffer and pushed constants are made again for this submission and patched in. Its
  saving is our part only (the driver calls stay): at ~85 % hits and a hit at ~3 us instead of ~8.6, **~4.8 us a draw,
  ~10 ms of chunk CPU a frame (~-40 %), ~2.5-3.5 ms off the big submission's span** (5 threads), and the same share off
  two-player split screen's doubled recording. Cost: ~1 KiB an entry (~30 MiB for 12 frames), capture ~0.5-1 us on a miss.
- (b) **A pass's command buffer reused** (secondary command buffers): the pushed descriptors carry the uniform copies'
  buffer offsets, which move every submission (D-085's snapshot at the submit), and they are *in* the command stream;
  making them stable needs per-draw fixed uniform slots (a frame-parity ring keyed by draw position) or shaders reading
  the blocks through an index (the translator's, not ours). A pass is reusable only when every draw in it repeats: at 85 %
  per draw and 100-700 draws a pass that is near 0 except perhaps the shadow passes; each draw would still need (a)'s
  validation to know. The extra saving over (a) is the driver's ~3 us a draw. Not now: the census says which passes repeat
  whole; RADV's secondary execution on the PS5 (IB chaining in its winsys) is UNVERIFIED.
- (c) **Descriptor sets kept by contents** (MKW_DRAW_CACHE): upstream measured it slower than pushes (dcp1: sets and
  pushes 0.38 -> 0.8 us a draw with 98 % found: hashing the descriptors costs more than the push it spares), and the PS5 path
  pushes through templates (max push descriptors 32) with an equal-push skip already. No.
- (d) **Cheaper recording.** The repeated dynamic state: ~740 dynamic-state sets a frame x ~19 commands (SetCullMode..
  PolygonMode, VertexInput, two Bools, two StencilOps, three blend commands) are **~14 000 of the ~30 000 commands**, nearly
  all with the value the command buffer holds already; `MKW_DYN_DIFF=1` (upstream, built, per thread, reset at each chunk's
  new command buffer, so chunk-safe by the code) records only the changed ones and skips vertex_input()'s build. Expected
  1-2 ms of chunk CPU a frame; risk low (every pipeline the replay binds lists the same dynamic states; native task/mesh
  pipelines go the old way). Its D-066 "worse" was one run at 42-44 fps before chunks, the recorder ring then on the path.
  The census counts the repeats by command and what the driver takes per call, with and without it.

**Built now (D-101): the measurement, and the piece (a) needs on the chunk threads.**
- `MKW_REUSE_CENSUS=1` (gfx/vk/device/vk_rec_census.c), on the serial replay and on the chunk threads. Per draw (or
  dispatch): its NVN run (the ops since the previous draw) strict and loose (uniform addresses and inline data, indirect
  arguments read at record time, render-condition addresses, the state objects' undefined bits, unused handle slots and
  the targets' view padding left out); the Vulkan state it is made with (pipeline, vertex/index buffers, every dynamic
  state, the pass, push constants, the descriptor contents of its sets) strict and loose (uniform buffers' buffer and offset
  left out); the Vulkan command run since the previous draw. Every 16th large submission is compared with the two before,
  at the same place and anywhere (multisets); of the draws whose loose NVN run equals the same place two frames before, the
  share whose loose Vulkan state is equal too, and which part differs when not. Also: commands that set the value the
  command buffer already holds, per command and frame; the driver's ns per command; prepare_draw's and bind_resources'
  stages summed over every recording thread. `rcn:` lines every 5 s. It costs the recording ~1 us a draw (hashes, a copy per
  command): compare shares, not frame rates.
- **Local packets** (vk_rec.c `rec_local_begin`): a chunk thread's command buffer goes through the recorder's packet
  encoding, made and run at once on that thread. The census uses it; (a) on the chunk threads needs exactly this to
  capture a draw's commands (upstream captures from the ring, which only the serial replay uses).

**Gate for (a), from the census run:** build it when the loose Vulkan state repeats anywhere for >= 70 % of draws, the
loose NVN run predicts it for >= 95 % (else the key needs more), and our own stages are >= 60 % of the chunk CPU. Design for
the chunk threads (on top of upstream's key, inputs and validation): entries stored in per-thread lists during the
recording and published to the shared table at the next submission's start (the table read-only while chunks record: no
lock); push descriptors kept (no MKW_DRAW_CACHE): the captured template data with its uniform-buffer descriptors made again
through ubo_info/c0_info/support_info/push_info and patched, which also logs them in the chunk's snapshot log, so
`wrong_hits` and the re-record after a snapshot drop work unchanged; deps on the bound state by the census's slot model per
thread; `vk_exec_draw_forget` after a hit. **`MKW_REUSE_CHECK=1`**: a hit is recorded normally as well and the strict
Vulkan state hash at its draw (the census's: every slot, the descriptors' contents with this submission's uniform copies)
is compared with the one the cached packets would have made; any difference is logged with the part (pipeline, vertex,
index, dynamic, pass, descriptors, draw) and the run fails the check. One race with it proves the equivalence of every hit
in it (tens of thousands); then a run without it, with a 60 fps video counted for one-frame flashes, before any default.

**Runs asked (this build):** rc1 `MKW_REUSE_CENSUS=1` (the numbers above); rc2 `MKW_REUSE_CENSUS=1 MKW_DYN_DIFF=1` (the
repeated dynamic state gone: commands a frame, the driver's time and the chunk CPU a draw against rc1).

**Results, rc1 (`MKW_REUSE_CENSUS=1`) and rc2 (+ `MKW_DYN_DIFF=1`)**, same build and scene (ReadyRace 69.5/68.8 s,
results 235/238 s), race windows of 5 s:
- **Positions do not line up**: the big submission holds 1 600-2 650 draws from one window to the next, so the n-th draw
  is rarely the n-th of two frames before (0-3 % equal at the same place). Repetition is as multisets ("anywhere").
- **NVN runs** (loose): 71-79 % of draws find theirs in the frame before, **83-90 % in the frame two before**, 86-92 % in
  either (strict, byte for byte: 64-77 % two before). Upstream's period 2 holds here.
- **Vulkan state a draw is made with** (loose: uniform buffers left out): 40-56 % one before, **57-76 % two before**, 63-78
  % in either; strict 0-1.7 % (every draw's uniform copies move). **Vulkan command runs** between draws: 5-13 %: what is
  emitted depends on what the previous draw left bound, so the stream itself does not repeat. That settles (b).
- **Whose time**: prepare_draw 9.6-13.4 us a draw summed over the recording threads (census included); the driver
  3.7-6.1 ms a frame over 20 000-35 000 calls, 171-181 ns a call: DrawIndexed ~710 ns, BindPipeline ~700, BeginRendering ~800,
  PipelineBarrier2 650-810, BindVertexBuffers2 ~450, PushTpl ~310, DrawIndexedIndirect ~1 100, VertexInput ~120, every
  other dynamic-state command 24-50. **Our own work is 80-85 % of the chunk CPU.**
- **Repeated commands**: 51-58 % of all commands set the value bound already, the dynamic-state commands 95-99 % each.
  rc2 (`MKW_DYN_DIFF=1`): **12 000 commands a frame instead of 22 000-34 000**, 11 % repeats left (BindIndexBuffer,
  viewport/scissor); pipeline bind and state **1.0-1.1 us a draw instead of 1.8-2.2**; the driver 3.4-3.7 ms a frame against
  3.7-4.4 in rc1's comparable windows. Frame rate rc2 against rc1: +0.9 / +1.2 / +0.8 fps in the three race windows.
  **`MKW_DYN_DIFF=1` is now the PS5 default** (one thread-local record per command buffer; no other path binds a graphics
  pipeline into the replay's command buffers; native task/mesh pipelines go the old way).
- **Textures** (a draw): 5.6-6.2 memo hits, 0.4-0.8 first bindings in the submission (these take the texture lock and the
  storage check), 0.1-0.5 misses at 1.5-3.4 us; **the texture lock costs 0.3-1.5 us a draw**: the chunk threads queue on it.

**The gate for per-draw reuse, read:** repetition 57-76 % (the 70 % bar is met in about half the windows); prediction by
the NVN run is not measured (the census tested it at the same place, which the moving positions defeat; it needs a
key-based test); own work 80-85 % (met). **Recomputed gain:** a hit skips shaders, the pipeline lookup, feedback, the
pass checks, the signature, storage and vertex resolution and the state (~3.5-4 us of ~8.5 with DYN_DIFF); it keeps the
textures' first-binding checks and lock, the uniform copies, c0 and support, the push and the draw, and adds the key and
the validation (~1 us) to every draw. At ~70 % hits: **~3 ms of chunk CPU a frame, ~0.6-0.8 ms of span**, not ~10. For a
mechanism whose failure mode is a one-frame flash that is the wrong trade now; **not built**. Better ratios first: the
texture lock contention and first-binding checks (0.3-1.5 + ~0.5 us a draw), uniform blocks (0.9) and c0/support (0.7)
in bind_resources. Reuse stays on file with its design above (local packets and the census's state hash are in place
for it) if those are done and the replay is still the limit (two-player split screen).

## (n) What the replay's long recordings wait for: the texture lock (st1-st3, D-108)

st1/st2 (stall mode, recordings of 25 / 12 ms or more): the replay thread asleep in a futex in 85% of its samples, the
five chunk threads in 92%. The first return address of a sleeping sample is the futex wrapper, so st3 took call
chains (5 return addresses) and the lock profiler (MKW_LOCK_PROF=1), build with MKW_TEX_LEASE on. tools/ps5/prof_chains.py
on st3's race reports (recordings of 20 ms or more: 0.1-0.7 s a minute of them):
- **Chunk threads** (3 053 samples): 2 136 idle in `take_chunks` (no chunk to take: the recording is waiting on the ones
  taken); ~450 asleep on **tex_lock** (`plat_rmutex_lock` from `sampled_sub` 248, `bind_resources` 142, `vk_texture_get`,
  `vk_texture_by_id`, `vk_exec_target_view`, `refresh`, `vk_texture_gpu_written`); ~250 on the uniform snapshot's lock
  path (`vk_usnap_find`); a little CPU: RADV's `radv_ps5_memory_alloc` (a new BO), XXH3, `create_tex`.
- **Replay thread** (544): 285 in `send_ready` waiting for its chunks, ~80 on tex_lock directly, ~60 on the usnap path,
  ~38 on the queue lock (`vk_queue_lock`), ~50 in RADV's submit (`radv_ps5_submit`: clock reads).
- **Who holds tex_lock** (lock holds that made a thread sleep, a race minute): chunk threads in `sampled_sub` 1.0-2.1 s
  (7-14 k holds) and in `refresh` (vk_tex_upload.c: the storage check's hash and upload under the lock, `XXH3` and
  `ps5_mem_cold_begin`'s mprotect on the chains) 0.85-1.1 s (2.4-3.5 k holds, ~0.35 ms each). Waits on tex_lock a race
  minute: 1.3-3.2 s from each of `sampled_sub`, `bind_resources` (two sites), `vk_exec_target_view`, and 1.5-1.7 s on the
  game's threads in `vk_texture_register`: **~8-10 s of threads asleep on one lock every minute**, with the leases on.
- So a long recording is a convoy: one chunk thread checks a texture (hash, upload, mprotect) holding the global
  texture lock, the other chunks block on it at their next binding, the replay waits for the chunks, and the game's
  own registrations wait behind all of them (which also delays its next submit: the body of 17-25 ms frames).
  The fix is in the texture lookup/check path (vk_exec_bind.c, vk_exec_draw.c `sampled_sub`, vk_tex_upload.c
  `refresh`/`make_fresh_snap`): the check's hash and upload outside tex_lock for every size (MKW_TEX_HASH_UNLOCK is 256
  KiB and up now; `make_fresh_snap` hashes the small ones under it), per-entry state instead of one lock for the
  lookup, registrations not behind the draw path. Those files belong to the texture-lock work in progress (not
  changed here).
- **The queue lock** (`g_ql`, gfx_present.c): 2.8-6.2 s of waits a race minute (4.6-6.2 k waits, ~0.6-1 ms each) and as
  much in holds, all named `vk_queue_lock` because the lock profiler named the wrapper. Holders: the replay's submits,
  the submit thread's part flushes, the present's blit submit and `vkQueuePresentKHR`, uploads, sparse binds
  (`radv_ps5_map_fixed` was on st1's chains). Built: `vk_queue_lock` passes its caller (`plat_rmutex_lock_from`), so the
  next run names who waits and who holds.

## (o) Ground and road "fighting" while moving fast; the texture lock's long holds (D-109)

**What the user sees** (eyes, not video: whole-frame differencing finds nothing): two contents in turn on the road and
the ground, only while moving fast. Not the depth-bias change (an A/B with `MKW_DEPTH_BIAS_D24=0` looks the same).

**Candidates, from the code:**
1. *Late read of CPU-rewritten texture storage* (D-093's detector): the replay reads D-078's set when it records a
   submission, not at the submit, and the game rewrites some of it right after its submit. lr0 (`prev`) and lr1 found
   it for a pair of 16x16 linear textures (boot) and a 1024x8192 R8 linear texture (8 MiB, 4 times a race); the
   detector only looked at the set, and only from a texture's first change on. **Fixed in principle, `MKW_TEX_AT_SUBMIT`**
   (below): the content is taken at the submit.
2. *Stale by the hash interval* (MKW_TEX_HASH=8 checks, the backoff to MKW_TEX_HASH_MAX checks or 250 ms, D-103's
   baked sample, D-064's cold stamp): a texture's change shows when its next due check comes. D-078 makes a texture of
   up to 8 MiB exact (hashed at every check) after its first observed change, so what stays exposed is the first change
   of each texture (up to ~250 ms) and anything over 8 MiB at every change. Double-buffered textures stale by different
   amounts would show two ages in turn while their content moves. D-105's leases are sound for this: an exact texture
   never gets a lease (its lazy branch is skipped, so no checks are counted ahead), and a lease covers only checks the
   interval would skip anyway (the same staleness, not more). **Measured by `MKW_TEX_STALE_CMP=1`** (below).
3. *The streamed ground array* (8192x8192x68 BC7, three of them; the game maps its pages and copies its levels while the
   kart moves): on the PS5 its Vulkan image leaves out the top level (`MKW_SPARSE_SKIP=1`, D-056: the 32 GiB mapping
   budget), and binds, copies and targets of that level are dropped; the shaders sample guest level g at Vulkan level
   g-1. If the game's shaders pick levels or tile coordinates themselves (explicit LOD, texel math on the size), a
   moving camera crosses between content of two levels. Only eyes or a dump can tell; `MKW_SPARSE_SKIP=0` costs a
   quarter more mappings per array (watch for an out-of-memory line).
4. *A temporal pass one frame off*: nothing in the code shows one. The game's SMAA is the 1x variant (three passes:
   edges, blend weights, neighbourhood blend; nvn2.c's metrics), no jittered projection or history resolve has been seen,
   and the replay renders every render target in the game's order (GPU-only state cannot be a frame off). Low; to
   measure, `MKW_DUMP_PASSES` on two consecutive moving frames, comparing a pass that reads the previous frame's output.
5. Anisotropy and re-encoded ASTC (`MKW_ANISO` PS5 16; BC7/BC1 from ASTC): shimmer at grazing angles, which looks like
   texture fighting in motion; an eyes-on toggle (`MKW_ANISO=game`).

**`MKW_TEX_AT_SUBMIT=<KiB>`** (PS5 1024, elsewhere 0; vk_tex_atsubmit.c): at each submit (the game's thread, before the
submission is queued) every texture of D-078's set up to the size is hashed and, when changed, copied, the copy stamped
with the submit's number. The replay's check for submission S uploads from the newest copy stamped at or before S
(`refresh`: the content the submit saw, neither earlier nor later). Copies older than the newest one at or before the
replayed submits are freed. Cost: the set's bytes hashed per submit (~1.5 MiB without the 8 MiB texture: ~0.12 ms of
the submitting thread) plus the copies of what changed; one line every 3 600 submits. Larger textures keep the
record-time read.

**`MKW_TEX_STALE_CMP=1`** (a measurement): every check that skips the hash hashes anyway; a change it skipped makes the
texture stale on screen until the check that uploads it. Per 5 s: checks that skipped a change, uploads that came late
(average and maximum, in submissions: ~5 a frame), and per texture the format, size, layers, levels, linear, the
reasons (1 interval, 2 backoff, 4 baked sample, 8 cold stamp) and the largest pass it was checked in (a 3D scene's
is the output size). Leases are off meanwhile. Run it with `MKW_TEX_PRECHECK=0`, or the pass sizes read 0x0 (the
pre-check runs outside any pass).

**The texture lock (D-108's convoy).** A slot's freshness check runs once per submission, under tex_lock, on whichever
chunk thread binds it first; at ~0.35 ms a hold (hash, upload, cold-begin mprotect) the other chunks slept behind it
(~8-10 s a race minute). **`MKW_TEX_PRECHECK`** (PS5 1; vk_tex_slots.c): before a parallel submission's chunks start,
the replay thread checks every slot the submission binds (OP_BIND_TEX and OP_BIND_IMG handles), one lock per slot, so
the game's registrations get in between. The chunks' first bindings then find the slot checked in this submission
(`vk_texture_checked`, unchanged) and keep their descriptor memo without the lock; what still takes the lock on a chunk
(memo misses, the feedback scan's `sampled_sub`) is a lookup with no check left in it, microseconds instead of 0.35 ms.
The same function runs earlier, in the same order of effects: storage read closer to the submit; a slot registered again
afterwards is checked again where it is bound (its schk no longer matches). D-094 (take-back), D-078 (exact set), D-103
(baked sample) and D-105 (leases) are unchanged: the pre-check is the locked lookup they already go through.
`MKW_TEX_PRECHECK=2` verifies it: every binding that skipped its check because of it also takes the locked lookup, which
must upload nothing (`vk: texture bind check: ... uploaded at a binding that skipped its check` otherwise).
Not done: the lookup itself per entry instead of one lock, `vk_texture_register` off the draw path's lock (its waits were
behind the long holds, which the pre-check removes from the chunks), the hash and the cold-begin mprotect outside the lock
below MKW_TEX_HASH_UNLOCK's 256 KiB (now on the replay thread before the chunks, where only the game's registrations
wait for them). The queue lock g_ql (2.8-6.2 s a minute) is not touched.

**Runs pc2, tx2, st4 (build fbf1329) and the revision.**
- pc2 (`MKW_TEX_PRECHECK=2`): no binding that skipped its check uploaded: the pre-check is correct.
- tx2 (`MKW_TEX_STALE_CMP=1 MKW_LATE_READ_CMP=1`): **0 checks skipped changed storage, 0 late uploads, 0 input chunks
  changed, 1 CPU-rewritten texture changed between submit and recording in the whole run.** For this race the
  CPU-written texture classes (candidates 1 and 2) are cleared: the ground fighting is not texture content the CPU
  writes. What remains is GPU-side: the streamed ground arrays with their top level left out (candidate 3), filtering
  (5); eyes-on with `MKW_SPARSE_SKIP=0` and `MKW_ANISO=game`.
- st4 (the new defaults with the profiler) ran 45-52 fps against st3's 57 on the previous build. The pre-check did
  remove the chunks' convoy (st3's top tex_lock waits, `bind_resources` ~4.3 s and `sampled_sub` ~2.4 s a profiler
  period, are no longer among st4's), but its 1 055 slots took 2.8 ms a big submission serially on the replay thread,
  before the chunks: the work moved onto the critical path. The game's `vk_texture_register` waited 2.1 s a period
  (st3: 0.8) behind its 14-25 000 one-slot holds. `MKW_TEX_AT_SUBMIT` cost 0.08-0.23 ms a submit (1-2.5 MiB hashed) for
  0.04 copies and no uploads from a copy: in a race the set hardly changes.
- **Revision (defaults now):** `MKW_TEX_PRECHECK` 0. The expensive parts of a chunk's check leave the lock where they
  happen: storage of 16 KiB or more is hashed with tex_lock dropped (`MKW_TEX_HASH_UNLOCK`, PS5 16, was 256: the
  existing path with its generation recheck), and D-064's cold-begin mprotect runs in the same unlocked window (it must
  come before the hash, not under the lock). What a chunk still holds the lock for is the lookup, the upload when there is
  one, and hashes under 16 KiB (~1 us). `MKW_TEX_AT_SUBMIT` stays on but takes only textures seen changing in the last
  ~1 800 submissions (a change found by the replay's check or by a capture): the others are not hashed at the submit and
  are read at the recording as before, so a quiet race costs nothing and a texture rewritten per frame is taken exactly.
  Old behaviour for an A/B: `MKW_TEX_AT_SUBMIT=0 MKW_TEX_HASH_UNLOCK=256`.

## (p) The queue lock and the game's registrations (D-111)

**Who waited on whom** (st4's lock report, symbolized; ms per one-minute profiler period): g_ql was held, so that others
slept, by `submit_main` ~3 700 ms, the submit thread sending the replay's parts (each `vkQueueSubmit2` ~0.3 ms on RADV
PS5) with the queue lock held; the waiters were the replay thread itself, `vk_sync_submit` ~2 760 ms and
`vk_sync_split_with` ~840 ms, which take the lock only to give their part its place in queue order (the sparse order
values and a slot in the parts ring), and `submit_main` ~340 ms. In other words, the replay thread waited ~0.8 ms a frame for
the thread that exists to take submits off it. In addition, the last part of each submission was sent by the replay thread
itself, and every taker of the lock first sent whatever parts were waiting (the replay included).

**`MKW_QUEUE_SPLIT`** (PS5 1, elsewhere 0; =2 checks the order of what is sent; gfx_present.c, vk_sync.c): the queue lock
only orders, a second lock (g_vkq) sends.
- The parts ring is single producer / single consumer with growing counters: the producer appends under the order lock
  (g_ql), the consumer sends under the sending lock. The submit thread sends holding g_vkq alone, so the replay
  appending meanwhile never waits for a `vkQueueSubmit2`.
- The replay takes the order lock without sending (`vk_queue_order_lock`) when no sparse bind is pending; a pending bind
  is a queue call of its own, so then it takes both as before. The submission's last part goes through the ring too:
  the replay thread no longer calls `vkQueueSubmit2` at all.
- Whoever calls the queue itself (`vk_queue_lock`: the present's blit and `vkQueuePresentKHR`, upload batches, sparse
  binds, waits for idle) takes both locks, sends the ring first, takes its order values, and lets the order lock go
  before the slow call (`vk_queue_order_done`: present, blit, upload batch). Correct because what is appended after its
  order point can only be sent by the next g_vkq holder, after its call. Lock order: g_ql before g_vkq; the submit thread
  never takes g_ql.
- `=2`: every send checks that its value never goes below one already sent and that the sparse order values it signals
  strictly rise (parts, upload batches, sparse binds); out-of-order sends are logged (`vk: queue order check`).

**`MKW_REG_QUEUED`** now PS5 default 1: the game's `vk_texture_register` waited 1.5-2.1 s a period on tex_lock (st3/st4).
Queued, the game's thread appends an item and the replay applies it between submissions, in the console's order (D-093's
lr1/lr2 ran with it: no flashes, no late reads). Registrations do not wake an idle replay thread (lazy, at most 64 owed),
since only the next submission needs them; a drain wakes it as before.

Not done: per-draw costs (c0 refilled per draw ~0.7 us, a snapshot lookup per uniform block ~0.9 us: ~3 ms of CPU a frame
over the chunk threads, not on one thread's path); per-entry texture locks (registrations no longer contend; the chunks'
remaining lookups are short since D-109).

## (q) The texture lock after D-109/D-111: uploads staged without it (st5, u1/u0, D-115)

**st5** (the D-111 build, lock profiler and stall mode, race-vs-fresh): 58.4-59.8 fps, as kz1. tex_lock is still the
lock threads wait on most: ~24-28 s of waits in the run (bind_resources ~12 s, sampled_sub ~6 s, vk_exec_target_view
~4.8 s, vk_texture_get ~4.3 s), but mostly short: bind_resources ~240 k waits a minute at ~7 us, i.e. the 30 us spin of
`lock_at` (ps5_sync.c), not sleeps. The holds that made others wait: `sampled_sub` ~4 s (lookups that reach the
freshness check or create an entry) and `refresh` after its unlocked hash ~3 s (6.8 k a minute, ~90 us: the deswizzle
of the upload into staging and the staging buffer's allocation, under tex_lock and the upload batch's cmd_lock). Per-draw
stats (rc1/rc2): ~5.6 memo hits a draw, ~0.65 first-in-submission bindings, ~0.1 misses: the lock is taken mostly for
the first binding's check.

**`MKW_TEX_UP_UNLOCK`** (PS5 1, elsewhere 0; vk_tex_upload.c): when a check hashes without the lock (MKW_TEX_HASH_UNLOCK,
16 KiB and up) and finds the storage changed, the same unlocked window plans the upload's pieces, allocates a staging
buffer of its own (`vk_staging_try`, not fatal) and deswizzles the storage into it; after the lock is taken again the
staging is handed to the open batch (`vk_upload_adopt`) and only the GPU decode is recorded. Only GPU-decoded ASTC of one
staging chunk (the streamed course textures; not the bake, texpre, MKW_ASTC=check, the pad art, MKW_TRACE_ADDR). Used only
if the entry is the one it was made for (tex_unlock_mod unchanged, same storage, image, shape and descriptor) and no other
thread uploaded it meanwhile (n_up); otherwise the locked upload as before.

**u1/u0** (the same new build, `MKW_TEX_UP_UNLOCK=1/0`, profiler as st5; CORRECTION 13/11: both runs reused old profile
names, so the game loaded an old save, skipped its first-boot sequence and the script raced other courses: the frame
numbers below compare two different races, the lock figures less so): 23 487 uploads staged without the lock in u1,
0 fell back. Holds of tex_lock in `refresh` 2.8 s -> 1.5 s; stall-mode samples of the replay and chunk threads in
lock/texture paths during recordings of 20 ms or more 180 -> 110 (st5, the old build: 431). Frames: u1 57.1/59.7/59.8/
58.5/59.3 fps, 253 frames over 25 ms, 29 over 50 ms; u0 54.1/55.4/58.1/59.0/58.0, 344 and 38. The direction is the same
in every measure but run-to-run variance is as large (st5 with the old build: 207 over 25 ms). Total waits on tex_lock
did not move (~24 s): they are the many short first-binding checks, which this does not touch.

**What the long recordings are now:** in u1 the chunk threads of a recording of 20 ms or more are idle in
`take_chunks` in 1 030 of 1 149 samples (waiting for one long chunk), lock paths ~8%. The texture lock is no longer
the main reason a frame is late; one long chunk of a submission is. Next: what makes that chunk long (per-draw costs,
the chunk split), then a lock-free first-binding check (the write-watch snapshot answer without tex_lock when the entry
is uploaded and clean).

## (r) The long chunk behind a slow recording: streamed texture creation (sl1-sl3, ac1, D-116)

**`MKW_SLOW_REC_MS=N`** (diagnosis; vk_sync.c, vk_exec_par.c, ps5_sync.c): every recording of N ms or more logs its wall
and CPU time, the replay thread's lock and condition waits with its longest lock wait (lock@caller, exe+ offsets for
llvm-symbolizer at -0x400000), and per chunk of a parallel submission: thread, draws, start, wall, CPU, lock waits,
condition waits, time resolving texture entries (creation included), checking their storage (hash, upload) and deciding
the ASTC alpha (BC1 or BC7), and its longest lock wait. rt_log cuts lines at ~300 characters: the chunks follow on
lines "slow recording <fence> |...". Reader: scratchpad slowread.py (not in the repo).

**sl3** (race-vs-fresh, 60 fps): 71 recordings of 20 ms or more in the race. In each, one chunk of ~200-256 draws runs
12-120 ms (normally ~3) while the other chunk threads finish in a few ms and wait. That chunk is CPU-busy (6-75 ms) and
waits on tex_lock (1-62 ms); its texture work is 4-43 ms resolving entries and 2-35 ms checking storage. Over the
slow chunks: wall 5.2 s, CPU 3.4 s, lock waits 2.4 s, texture resolve 0.7 s, texture check 1.2 s. The game streams the
course in and out: ~12 000 images made in a race (~60 a second), and the ASTC alpha decision at creation decoded
1.5 s of blocks on the recording threads (`ASTC BC1` line). Longest lock waits: tex_lock from bind_resources,
sampled_sub, refresh, vk_texture_gpu_written; cmd_lock from vk_upload_begin/flush_over; g_vkq from vk_upload_flush.

**`MKW_ASTC_ALPHA_CACHE`** (default 1; vk_tex_image.c): the alpha answer per content (XXH3 of the storage with the
block size and length), so a texture that comes back at a new address is hashed (~0.1 ms a MiB) instead of decoded.
**ac1**: alpha decoding in the race 1.5 s -> 0.3 s (~10 000 hits, 535 misses), recordings of 20 ms or more 71 -> 49,
slow chunks' wall 5.2 -> 3.1 s (texture resolve 0.7 -> 0.3 s). Laps 2-3: 59.8 fps, 1% low 44-49 (sl3 40-43), 15-20
frames a minute over 25 ms (sl3 23-33). Lap 1 still meets every texture for the first time.

**Kept across runs** (`astc-alpha.bin` beside the pipeline cache, "MKWAAC01" + (key, answer+1) pairs, written by the
pipeline autosave thread at most every 20 s when it has new answers, and at shutdown). ac2 (empty file) then ac3 (1 778
answers loaded): misses in the race 1 765-1 218 -> 125-4, i.e. ~121 against ~550; what the `ms decoding` figure still
counts is mostly the hash (~20 us a texture). Lap 1 (the race's first minute) keeps ~45 frames over 25 ms in every run
(ac1-ac3): its slow chunks are the creation and first upload of the textures streamed in, not the alpha decision.
Laps 2-3 in ac3: 59.8-59.9 fps, 1% low 46-49, 14-21 frames a minute over 25 ms.

## (s) Lap 1: the alpha cache seeded, first uploads staged without the lock (pp0/pp1, q0-q2, D-117)

Built and measured on one build (race-vs-fresh, 60 fps, `MKW_SLOW_REC_MS=20`; minutes 2-5 are the race):
- **`astc-alpha.seed.bin`** (tools/ps5/alpha-seed.py, staged into game/ by build-mkwr.sh when a texbake.pak exists):
  the BC1/BC7 answer of every ASTC texture the runtime asks about (20 118), from the texture bake's index (its kind,
  keyed by the same XXH3 of the storage). Checked against the console's own cache: 1 904 of its 1 910 answers in the
  seed, 0 disagreeing. Loaded beside astc-alpha.bin (/app0/game first on the PS5), kept in memory only. q0/q2: 0
  misses in the race (ac3: 125).
- **First uploads without the lock**: `refresh`'s path with no hash (a texture never uploaded, or written per the
  write watch) stages its storage outside tex_lock as MKW_TEX_UP_UNLOCK does after a hash (16 KiB and up, GPU-decoded
  ASTC of one chunk), with the same generation check (a change meanwhile: the lookup is made again).
- **`MKW_TEX_PREPASS`** (default 0): the submission's slots whose entry is still to be made, never uploaded or taken back,
  prepared by every recording thread before the chunks. Worse: the entries are made under tex_lock one at a time and
  the chunks started 15-107 ms late (pp1; q1 race 1% low 34-39, 43-56 frames a minute over 25 ms). Kept as a switch.
- **`MKW_UPLOAD_SEAL`** (default 0): a full upload batch closed and queued for the next flush instead of sent by the
  recording thread under cmd_lock. q2 (on) and q0 (off) the same within noise. Kept as a switch.

**CORRECTION (13/11, D-119): q0, q1 and q2 reused old profile names: the game loaded an old save, skipped its
first-boot sequence and the script raced another course. Their figures below are not comparable with pp0 or with each
other; the pre-pass verdict rests on pp1 against pp0 (both valid), and the final defaults' figures are fin1-fin3.**

| race minutes 2-5 | q1 prepass + seal | q2 seal | q0 neither | pp0 (no seed, no unlocked first uploads) |
|---|---|---|---|---|
| mean fps | 58.9-59.4 | 59.9 | 59.8-59.9 | 59.3-59.8 |
| 1% low | 34-39 | 52-56 | 51-58 | 38-48 |
| frames over 25 ms a minute | 43-56 | 4-12 | 3-11 | 16-39 |

**Final defaults confirmed** (fin1 with 5 screenshots, fin2 plain, fin3 with `MKW_SLOW_REC_MS=20`): laps 2-3 at
59.7-59.9 fps, 1% low 43-51, 7-25 frames a minute over 25 ms; on the display 99.6-99.9% of frames one vblank, 0.1-0.3%
two. q0/q2 (3-12, 1% low 51-58) were the good end of the run-to-run spread, not a setting (fin3 = q0's settings). The
race's first minute (60-120 s) keeps 35-44: it holds the course load (60-68 s) and the intro; its recordings of 20 ms or
more are ~11, two of them 50-92 ms (a chunk's texture checks 14-35 ms). New in it: a 14 ms wait on sp_lock from
vk_sparse_written (the streamed ground arrays' binds).


## (t) The sparse lock off the recording path; the race start, measured frame by frame (sp1, w*, b*, D-118)

**sp_lock.** The chunk threads' 12-20 ms waits on sp_lock (pp0, q2, fin3) came from `vk_sparse_written`, a
measurement (which slots a copy or pass writes) taken on every write into a sparse image, waiting behind the replay
thread issuing the queued binds (vkQueueBindSparse ~37 us a block, 12-24 ms with sp_lock and both queue locks held).
- `vk_sparse_written` runs only with `MKW_CAPTURE` (a capture saves the written slots) or `MKW_SPARSE_WRITTEN=1`.
- `vk_sparse_is` reads a lock-free table of the live sparse images (null slots on removal, so a scan never misses one).
- **`MKW_SPARSE_BINDER`** (PS5 1): the binds the game's page mappings queue are issued by a thread of their own, at most
  `MKW_SPARSE_BIND_MAX` (32) blocks a call, soon after the mapping; sp_lock and the order lock go before the call, the
  sending lock stays for one bounded call (0.7-1.7 ms). Queue order as before (each call waits for the order value before
  it and signals its own; later submissions wait for bind_val). The replay still issues what is pending when it records
  a submission (copies into freshly mapped tiles must land after their bind): ~2 recordings a race, when a big remap
  arrives just before.
- sp1: no sp_lock waits left in the slow recordings (fin3: 55 ms of them); 512 binder calls, 11 844 blocks in a race.
  Lap frame statistics unchanged within the run-to-run spread (w0/w0b: 1% low 43-48, 12-23 frames a minute over 25 ms).

**The race start** (`MKW_TRACE=perf MKW_PERF_SLOW_MS=25`, frames against the sequence; b0/b0b):
- ReadyRace (the pre-race screen while the course loads): 6-8 frames over 25 ms, the game's own threads (no texture,
  pipeline or fence part).
- The first frame of the fade-in from black (CallFader): ~81 ms (texture 5-7 ms on the replay thread, the rest the
  chunks' first-use work).
- ~1.4 s into the intro flyover: a run of ~8 frames of 25-44 ms (0.25 s), then 1-2 at the countdown.
- Tried, none better: the new-slot pre-pass on every submission (q1, worse), after bursts only (`MKW_TEX_PREPASS=1`,
  b1/b1b: intro 11 and 18 slow frames against 12 and 11), and idle threads making registered ASTC textures ahead
  (w1: a read of storage the game had registered but not mapped yet killed the run; w1b no better; removed). What
  remains is the first use of the course's content (images, first uploads, views) as the intro shows it.
- Screenshots (`MKW_SHOTS`) cost a 70-80 ms frame each: leave them out of timing runs.

## (u) Plain copies staged outside the texture lock; creation timed (rwa*/rwb*, D-119)

`MKW_TEX_UP_UNLOCK` covered GPU-decoded ASTC only; `MKW_TEX_UP_RAW=1` stages block-compressed (BCn) plain copies the
same way (never render targets: a first version that took every plain format re-uploaded mirrored render targets over
what the GPU drew). Four valid runs alternating: no difference (intro window 11/10 slow frames with it, 11/13 without;
laps within the spread). Default 0. The slow log now splits a chunk's texture creation into the image and its memory
(`img`, vma_image) and the first layout (init_image). In the intro's slow chunks the texture lock waits are about half
the time and the rest is spread over creation, first uploads and the draws' own recording: no single part left that a
change of lock scope removes.

## (v) The replay threads' CPU, profiled with call chains (cpa1, cha1, chb1; D-120, D-121)

`MKW_PS5_PROF=1000 MKW_PS5_PROF_STALL_MS=1` (stall mode at 1 ms: call chains for nearly all recording time) on the chunk
and replay threads, read with tools/ps5/prof_chains.py. Busy samples of a race (cha1, ~37 s): XXH3 9.1 s (all from
`refresh`, the texture storage checks: 25%), lock spinning 7.2 s (bind_resources 2.5, sampled_sub 1.9, pipe_graphics
1.3, vk_exec_target_view 1.0), the walk `plan` 3.3 s, vk_exec_op_draw 3.1, vk_usnap_find 2.1, bind_resources 1.8,
descriptor updates 1.6. A flat profile without chains (cpa1) put 15-19 s on `__emutls_get_address`: a symbolizer
artefact (the PS5 lock wrappers' addresses); the chains show none.
- `vk_mem_count` (the traffic census, adds from every chunk thread on shared counters): counted only while a census can
  report (up to frame 1800, or with MKW_TRACE=perf): 5.8 s -> 0.2 s (cpb1).
- `pipe_graphics`: a hit on a finished pipeline under P.lock shared (pipe_find only reads); `sampled_sub`: a slot already
  checked in this submission looked up under tex_lock shared (`vk_texture_by_id_peek`). Spinning 7.2 s -> 3.8 s (chb1).
- `MKW_TEX_ROMFS_STATIC` (PS5 1, D-121): a texture whose storage hashes to a texture of the game's files (tex-known.bin
  from the bake's index, 57 058, 380 sharing their sample) is checked by its 4 KiB sample: hashing 4.6-4.8 -> 3.3-3.5 GB
  per 5 s. The rest (2.7 GB) are the ~64 textures D-078 hashes at every check (CPU-rewritten or linear), rarely changed.
- The per-thread blocks' macros (B, RS, DS, BRA, SM, PM, UPD) read their thread-local pointer once per function (an
  emulated thread-local is a call on the PS5); native thread-locals would need a PT_TLS segment the build's linker script
  and SELF converter do not have.
- Frame figures unchanged within the spread (sha/shb, tla/tlb, rsa: laps 1% low 44-52, 11-23 frames a minute over 25 ms):
  these costs are spread over every frame; the remaining spikes are bursts of first-use texture work.
- `MKW_UPLOAD_SEND_FREE` (upload batches sent without cmd_lock, ordered by tickets): sfa/sfb on and off the same, default 0.

## (w) What the late lap frames are, and the last ways of spreading a burst (tma1, bd*, cza1, pmb*; D-122)

- `frametime: frames of 25-50 ms by their largest part` (new, perf.c): in the laps 11-18 a minute are the replay, 0-2 the
  fence or present, 0-4 the game's own threads: the late frames are ours.
- The slow log now splits a chunk's first-use texture work: storage hashes, staging fills, upload recording. In the longest
  chunk of each slow recording (tma1, 83 recordings, 1 302 ms in all): CPU 956, lock waits 434, texture resolve 325
  (image 99, alpha 56), checks 468 (hashes 56, fills 126, upload recording 166); ~60% texture work spread over many small
  parts, the rest the draws themselves.
- `MKW_REPLAY_PAR_BURST_DRAWS` (chunks of 96 draws for 20 submissions after a burst of new textures): bda/bdb, intro 9/11
  slow frames against 12/8, laps the same. Default 0.
- Entries made without tex_lock for the pre-pass (`create_tex_dry`, adopted by entry_of under it, D-122): works (pmb1:
  16 384 made and taken, 41 not needed), but the burst pre-pass is still worse in the laps (21-37 frames a minute over 25
  ms against 16-22) and no better at the intro (10 against 12). MKW_TEX_PREPASS stays 0.
- Not tried, and why: texture pop-in (the user declined it, 13/11); recording submissions in parallel with each other (the
  frame waits for all of its submissions, so a 20 ms chunk would still make a late frame).

## (x) What reaches the screen; the pacing modes re-measured (lva, lvb, lvc, ffa; D-123)

The `frametime:` counts are the game's frame intervals. The `display:` lines (the vblank clock, D-097) say what the
screen showed: in today's plain runs (pmb0, cza1, sha, shb) the laps hold 0.0-0.2% of frames for two vblanks (2-7 a
minute) and the race-start minute 0.6-0.9%: the queue and pacing absorb most of the 13-22 intervals over 25 ms.
Re-measured now that most late frames are 25-35 ms (dv6 was at 52-57 fps):

| shown for two vblanks | laps | race-start minute |
|---|---|---|
| grid (default) | 0.0-0.2% | 0.6-0.9% |
| `MKW_PRESENT_PACE=vblank`, slack auto (settled at 2 ms) | 0.2-0.5% | 0.9-1.1% |
| `MKW_PRESENT_PACE=vblank MKW_PACE_SLACK_MS=12` | 0.1-0.2% | 0.7% |
| `MKW_PRESENT_PACE=fifo` | 0.1-0.2% | 0.8% |

The grid stays the default. What is left on screen: 2-7 repeated frames a minute in the laps, ~20-35 in the minute of
the course load, the intro and lap 1.

## (y) Upload workers and the late frame's anatomy (ujc/ujd, ujs*, rla*, rdb/rdc, inl1; D-124, D-125)

`MKW_REPLAY_LATE_MS=20` (rla1-rla3): every late lap frame is one submission whose recording took 21-57 ms; the replay
thread itself is not idle-bound. Inside the longest chunks of those recordings (rla3, ms summed over the race's slow
recordings): resolve 207 (image creation 64, ASTC alpha 41), checks 310 (hash 34, fill 80, upload 118), tex_lock waits
344. Upload workers (D-124) took the first uploads and then the due checks off the chunks: slow recordings 60-83 to 37.
Frame counts and the display did not move beyond noise:

| run | upjob | laps over 25 ms a minute | display one vblank (race start; laps) |
|---|---|---|---|
| ujc1 | 1 | 17, 14, 23 | 99.2%; 99.1, 99.9, 99.8% |
| ujc0 | 0 | 20, 19, 23 | 99.1%; 98.7, 99.2, 99.9% |
| ujd1 | 1 | 18, 15, 18 | 99.0%; 99.9, 99.9, 99.8% |
| ujd0 | 0 | 10, 14, 19 | 99.2%; 100.0, 99.9, 99.8% |

The release drain by blit (rdb1/rdc1 against flip rdb0/rdc0): 55/55 lap late presents against 43/51: no gain.
Next: the inline-upload line (D-125) names which refresh sites still upload on the chunks; then image creation and the
remaining tex_lock waits. A stand-in texture for a frame (pop-in) is allowed if it looks clean (D-124).

## (z) tex_lock holds by taker (lk2a-lk8a, hla/hlb, csa-csd, cla/clb; D-132)

The waits were known (D-108); the holders were not. The hold log (MKW_SLOW_REC_MS) names them: storage_hash's
re-lock carrying the upload commit, whose batch send at 64 MiB waited 5-44 ms for the queue lock with every chunk
thread asleep; cold storage uploaded in pieces under the lock; image creation at the course load. The send is now
deferred to the part's send (-16% laps over 25 ms, 4 vs 3 races); cold storage on the upload workers measured no
gain (MKW_TEX_UPJOB_COLD, off).
What is left under the lock: the workers' commits (ASTC recording), image creation, write_back_small.

D-136: the switches of sections (q)-(y) that measured no gain are removed from the code: the burst pre-pass
(MKW_TEX_PREPASS, create_tex_dry), MKW_REPLAY_PAR_BURST_DRAWS, MKW_UPLOAD_SEAL, MKW_UPLOAD_SEND_FREE, MKW_TEX_UP_RAW
(the workers' raw copies stay), MKW_RELEASE_DRAIN=blit and MKW_TEX_PRECHECK (section o).

## Ranked plan (expected ms a frame on the path, risk)

1. **System-call cost** (section c; D-086 took ~6 fps of it in our code, section f; what is left: ~250 futex waits and
   wakes a frame, of which ~240 are hand-offs no spin of up to 200 us catches): with kstuff paused after boot (the user's decision, etaHEN), each call drops
   from ~22 us to ~1 us: the wake latency and the hand-off calls on the path (estimated 2-5 ms) and ~25 ms of CPU a
   frame across threads. One run answers it; risk: kstuff may be needed later (fself page-ins: UNVERIFIED): the
   user's call. In our code, without kstuff changes: cut the 18 000 yields a second (kernel spin hand-off yields, the
   present thread's yield loop) and the futex calls of the replay's own hand-offs (chunk workers' condition variables,
   the recorder, the submit and completion threads); 1-3 ms, low-medium risk.
2. **Catch-up off** (sections b, j): built and measured (lr0-lr2): no early reads, no input changes, no flashes on
   video, and no gain: the frame is paced and the tail is the replay's. The replay thread's vsync drains before queued
   releases (`MKW_RELEASE_DRAIN=blit`: no gain, D-125, removed D-136) and its spikes come first.
3. **Queue-ordered state** (`MKW_REG_QUEUED=1`, `MKW_USNAP_AT_SUBMIT=1`): prerequisites for any catch-up relaxation and
   removes RegisterTexture's tex_lock waits from the guest threads; ~0.5-1 ms; low risk, needs a visual check.
4. **Balance the big submit by time, not draws** (`MKW_REPLAY_PAR_COST=1`, implemented, off): the longest chunk is
   still ~2x the average (6.4 ms, 221 counted draws plus mesh-as-compute draws, which the count misses); ~1-2 ms when
   the recording is on the path; low risk.
5. **-O2 lifted code**: ~1 ms (guess); after 1.
6. **RADV** (report upstream to PS5_Mesa): ~23 us per vkGetQueryPoolResults (an os_time clock read per query: 1 ms a
   frame on the completion thread, now after the release), ~0.29 ms per vkQueueSubmit2 (~7 clock reads per submit in
   radv_ps5_cs_submit/radv_ps5_submit, the emulated timeline semaphores), the kick thread's ~0.3 ms suspend point
   before each submission starts: ~1.5 ms a frame on the replay thread, plus GPU start latency.
7. **120 Hz / VRR output**: no work saved, the largest visible gain for frames of 17-25 ms.
8. **Replay CPU per draw** (section n): `MKW_DYN_DIFF=1` now the PS5 default (rc2: ~1.7 ms of chunk CPU a frame, +1 fps);
   next the texture lock contention and first-binding checks (0.3-1.5 us a draw), then bind_resources' uniform and c0
   work; per-draw reuse measured at ~3 ms of chunk CPU a frame for a flash-prone mechanism: on file, not built.
   Texture leases (`MKW_TEX_LEASE`, D-105, built): a slot's first binding in a submission without the texture lock when
   its lookup would change nothing; expected most of rc1's 0.3-1.5 us a draw of lock waits.

Ideas from other projects (GPL sources, ideas only, no code; docs/REFERENCES.md): Hookshot reached the same reading
of the same architecture (not GPU-bound, no thread saturated, the frame paced by hand-offs) and recorded every blocking
wait with the signal that ended it, walked back from each present; it moved the present's GPU wait to a presenter
thread, put the game's sub-millisecond SleepThread on a timer instead of a yield loop (our SVC 0x0B path: on the PS5
each yield is a ~25 us system call, 18 000 a second in a race), and made a CPU read-back wait only for the part that
writes its range. Lichii made an idle guest core's poll adaptive (double the spin when a longer one would have caught
the wake, halve when not): on the PS5 blocking is the expensive side (~22 us call + ~70 us until the woken thread runs),
so an adaptive spin before blocking in the core hand-off (kernel.c wake_to_core/core_take) addresses item 1 in our
code. nxnative found its MKW at ~40 fps because the frame-step hold stepped up after three late frames: check that
MKW_FRAME_STEP never holds two vsyncs for stretches.
