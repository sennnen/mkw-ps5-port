# Output modes: 60 Hz, 120 Hz, VRR, HDR (D-089, D-126 to D-133)

## Now (2026-11-14)

On the user's 4K 120 Hz VRR TV (D-126, D-128, D-129):
- The build declares 120 Hz and VRR (param.json attribute3 0x40040) and HDR (attribute 0x62000000, D-130).
  `MKW_PS5_REFRESH=auto` (the default) measures the output RADV configured: idling in the VRR range before the first
  flip means VRR, a fixed 8.34 ms vblank means 120 Hz FIFO (flip rate 1), no 119.88 Hz mode means 60 Hz.
- VideoOut reports 3840x2160 at 119.88 Hz (refresh code 13); under VRR the TV reads 60 Hz because the game makes
  60 frames a second; with VRR off the TV reads 120 Hz. Every mode is paced by the 60 Hz grid (content pacing held the
  game at 30 fps under VRR, D-126; `MKW_PRESENT_PACE=content` still turns it on).
- RADV needs `tools/ps5/patches/ps5_mesa-videoout-vrr-hdr.patch`: without it the WSI takes VRR idling for a refused
  120 Hz mode. HDR follows the console's output (upstream's `gfx_hdr.c`, D-133).
- Upstream's frame generation (`MKW_FRAMEGEN`) could fill 120 Hz with 120 frames a second: not yet run on the console.

Sections 1-5 below are the history of how this was worked out (D-089 to D-097); figures there are from before the
60 fps work.

Where we are: `MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1` renders ~57.5 fps at full game speed on a 59.94 Hz
output; ~96% of frames make one vsync, ~4% take two (33.3 ms on screen), most frames' work is 16-19 ms. The game's
simulation steps a fixed 1/60 s; the host's frame step (game.c, D-071) hands it 1 or 2 steps a frame from real time.
This file says what each output mode does with that, from the code and public sources; anything not seen on our
console is marked UNVERIFIED. The test plan for the 120 Hz/VRR TV is at the end.

## 1. Today's path (59.94 Hz, current settings): is it plain FIFO at interval 1?

Yes, from the code and the logs:

- **Present mode**: `MKW_VK_PRESENT` defaults to `mailbox`, but PS5_Mesa's VideoOut WSI offers FIFO only
  (`videoout_surface_get_present_modes`), so the swapchain is FIFO; every PS5 log says
  `gfx: present mode fifo (MKW_VK_PRESENT=mailbox)`.
- **Flip rate**: RADV calls `sceVideoOutSetFlipRate(handle, 0)` when it registers the first buffer set (0: a flip may
  show from the next vblank) and we never changed it until D-089. Each present goes to RADV's flip thread, which waits
  for the frame's fence and calls `sceVideoOutSubmitFlip(..., VSYNC)`: shown at the next vblank after the blit ends.
- **Our pacing** (`nvn_api_obj.c` `pace`, `vk_backend.c` `present_main`): the host present is held to a slot on a
  60.000 Hz grid only when the frame is **early**; a frame late by less than a period goes at once and keeps the
  phase, one later than a period restarts the grid at now. `MKW_FRAME_STEP` makes the hold one period whatever step
  the game took (`frame_step_hold`). So nothing of ours holds a late frame past the first vblank after its blit.
- **Can the grid cost a vblank?** For an early frame only latency (slots 16.667 ms apart never span two vblanks of
  16.683). But the grid's phase is also **the slack of every frame that waits for its slot**: a frame released at its
  slot and then L ms late (replay, blit) makes the vblank it was meant for only if L is below the time from the slot
  to that vblank, and that time drifts through 0..16.7 ms every ~16.7 s (60.000 against 59.94 Hz). So for part of
  every cycle a few ms of lateness costs a whole vblank, and the next frame then queues behind it in the FIFO
  (+1 vblank of latency until a later miss drains it). This corrects D-089's "latency only" (coordinator, run rd0);
  section 5 has the measurement and the vblank lock.
- **The image acquires**: the NVN acquire sleeps until the image's previous present plus one period (2+ frames ago:
  already past) and for the GPU fence of the frame that replaced it (`MKW_ACQUIRE_GPU`); RADV's acquire waits a
  vblank only when all 5 buffers of the set are queued or on screen. Neither holds a late frame.

So the two-vsync frames are frames whose work exceeded 16.7 ms plus the blit, **or** frames a few ms late at a phase
of the grid that left them no slack. Over a long stretch the count of doubled vblanks cannot be below the display's
rate minus the frames produced (59.94 - 56.7 = 3.2 a second = 5.7% of the frames at rd0's 3402 a minute): no pacing
shows frames that were not made. What pacing decides is which frames take the doubles and how much latency the queue
holds; a phase with slack can also let frames that would have made it keep their vblank, which raises the shown rate
only where the game was held by the pacing (it was: 89.7% of host presents at ~16.7, "pacing 0.99 ms" a frame).

## 2. 120 Hz output

### What the title needs

- **param.json `attribute3` bit 0x40** ("high frame rate"). PS5_Mesa's WSI (`wsi_common_videoout.c`, our RADV at
  `0f86253f674`, which has `12d03913d06` and `47e9eb61ee7`) reads `attribute3` from `/app0/sce_sys/param.json` (or
  `PS5_VIDEOOUT_PARAM_JSON`) and tests **0x40 only**. Earlier notes (D-061 era, PS5_Vulkan R92) said 0x80040: 0x80000
  is, per PS5_Mesa `12d03913d06`, "a 120 Hz mode that requires VRR" and **turned the system's VRR off**; retail VRR
  titles carry **0x40 | 0x40000**. The bit meanings come from PS5_Mesa/PS5_Vulkan observations, not from Sony
  documentation (a web search found none): UNVERIFIED on our console. Whether VideoOut grants mode 15 to 0x40 without
  0x80000 is UNVERIFIED (R92 saw refusals 0x80290016 without the declaration; `47e9eb61ee7`'s 119.9 fps run does not
  say which value its title carried).
- **Build option** (default unchanged, `titles/mkw/param.json` keeps 0): `MKW_PARAM_120HZ=1` (0x40), `=vrr`
  (0x40040), or a number, in `tools/ps5/build-mkwr.sh`; only the title folder's `sce_sys/param.json` changes
  (`--link-only` is enough).
- **Who reads which copy**: (a) the WSI's check reads `/app0/sce_sys/param.json`, i.e. the uploaded folder
  (`/data/homebrew/PPSA99203/sce_sys/param.json`): a new upload is enough for it. (b) VideoOut's own grant of mode 15,
  and the system's decision to apply VRR, may read the registered metadata (`/user/appmeta/PPSA99203/param.json`,
  the app database) instead: UNVERIFIED. D-080 found that `/user/appmeta` is not refreshed by an upload and that the
  database's copy (title name) changes only on a new registration. If mode 15 is refused with the new param in
  `/app0`: copy it to `/user/appmeta/PPSA99203/param.json` as well, then re-register the folder title (rename
  `/data/homebrew/PPSA99203` out of ShadowMountPlus's scan path, wait for it to unregister, rename it back; or
  reboot and `tools/ps5/up.sh`). An installed fpkg/ffpkg carries its param in the image: rebuild the image.
- **Console settings**: Settings > Screen and Video > Video Output: **120 Hz Output: Automatic**, resolution
  Automatic (or one the TV takes at 120 Hz: 4K120 needs HDMI 2.1 on the TV's port, 1440p/1080p120 work on more TVs;
  PS5_Mesa `47e9eb61ee7`: a 1440p display answered "not supported" while the console sent 1080p and took 120 Hz once
  it sent 1440p). The TV's HDMI port must be in its enhanced/"Input Signal Plus"/game mode. The Video Output
  Information page must list 120 Hz for the TV.

### How RADV selects and reports it

At the first `vkGetDisplayModePropertiesKHR` the WSI opens VideoOut and, if the title declares 0x40, asks
`sceVideoOutIsOutputSupported(15)`; only a positive answer is followed by `sceVideoOutConfigureOutput(15)`; only a 0
from that counts; then it times 6 vblanks and keeps 119.88 Hz only if the median is <= 12.5 ms (else restores mode 1).
Only then are 119.88 Hz modes listed, each before its size's 59.94 Hz mode. **The output is configured when the modes
are listed, whichever mode the title then takes**: with a 119.88 Hz mode listed the output IS at 119.88 Hz, and a
59.94 Hz mode taken flips on that 120 Hz output. RADV's own messages go to stderr, which our log does not get, so the
mode list is the evidence: `gfx: display mode 0: 3840x2160 at 119.88 Hz` means it worked.

### What our code does (D-089)

`gfx_window_ps5.c`: `MKW_PS5_REFRESH=60` (default) | `120` | `vrr` | `first`. 120 and vrr take the fastest mode. The
output rate is the fastest listed (see above) and is what `gfx: monitor refresh rate` now reports. New log lines:
`gfx: output 119.88 Hz (...)` or `gfx: output 59.94 Hz (...)`, and `gfx: output mode 120 Hz FIFO | 60 Hz FIFO | VRR:
..., flip rate N (each frame shown >= N+1 vblanks), present paced by ...`. `MKW_PS5_FLIP_RATE=0|1|2` calls PS5_Mesa's
`wsi_videoout_set_flip_rate` (default: **1 on a 119.88 Hz output** without vrr, else 0 and not called).

### Timing at 120 Hz: why flip rate 1, why the step stays as it is

The game's content moves in steps of 16.67 ms. At 120 Hz FIFO a frame shows for a whole number of 8.33 ms vblanks.

- **A 17.5 ms frame**: at 59.94 Hz it shows at the 33.3 ms vblank; at 119.88 Hz at 25 ms. That is the gain: the
  late frames' hold drops from 33.3 to 25 ms, and the error between shown time and content time is at most one 120 Hz
  vblank (8.3 ms) instead of one 60 Hz vblank. Frames of 16-19 ms (most of ours) show at 16.7 or 25.
- **Never one vblank**: a frame that comes less than 16.7 ms after the previous (after a late frame, the grid pacer
  lets the next one go as soon as its slot, which can be ~8 ms after the late present) would show for 8.3 ms while
  the content moved a whole 16.7 ms step: a visible jerk. `sceVideoOutSetFlipRate(1)` (each flip shows >= 2
  vblanks) makes 16.7 the minimum while keeping 8.3 ms granularity above it: 16.7, 25, 33.3. Hence the default 1.
- **The step**: keep the debt rule. The host's debt is real time minus content time; whether a 25 ms shown frame
  carries 1 step (8.3 ms behind) or 2 steps (8.3 ms ahead), the error is the same size, and the debt keeps the
  average exact. The display interval is not known when the step is chosen (it depends on when the frame finishes),
  so no rule can match each frame; the error is bounded by the 8.3 ms quantum either way.
- **"40 fps" cadence (flip rate 2 at 120 Hz, every frame 25 ms)**: worse for this game. With fixed 1/60 s content,
  25 ms frames must alternate 1 and 2 steps (1.5 on average): a permanent ±8.3 ms beat at 20 Hz on every frame,
  where 60/30 mixing has an error only at the occasional late frame. 40 fps modes suit games with a variable time
  step; MKW's is fixed. Not offered as a default (`MKW_PS5_FLIP_RATE=2` exists for a look).
- **Present interval**: FIFO with flip rate 1 and our grid pacer: a frame ready at 17.5 ms is presented at once (it
  is late on the grid) and RADV flips it at the next 120 Hz vblank, 25 ms; nothing of ours holds it to 33.3.

## 3. VRR

### How a PS5 title gets VRR (public sources; on our console UNVERIFIED)

- System: Settings > Screen and Video > Video Output > **VRR: Automatic**, and **Apply to Unsupported Games: On**
  for titles that do not declare it. Sony's text: unsupported games may show visual artefacts. Reported range
  **48-120 Hz** on a 120 Hz output (48-60 Hz on a 60 Hz one); below 48 fps reports differ on low framerate
  compensation. VRR is reported not to apply to PS4 titles (ours is a PS5 title: param `PPSA`).
- The title: retail VRR titles declare attribute3 0x40 | 0x40000 (PS5_Mesa note; UNVERIFIED meaning). No title-level
  VRR call exists in the SDK's libSceVideoOut stub (`llvm-nm -D`: no `*Vrr*`, REFERENCES). So VRR is the system's
  decision from the title's metadata and the settings; PS5_Mesa's WSI does nothing for it and needs nothing more than
  the 120 Hz mode (PS5_Vulkan README reports VRR behaviour 48-120 Hz in the 120 Hz mode).
- What `sceVideoOutSubmitFlip(VSYNC)` does under VRR (refresh when the flip comes, or still on a 120 Hz grid) is
  UNVERIFIED; the TV's own refresh readout (most VRR TVs show the live Hz in an info/game bar) is the only way to see
  it. A readout that follows the frame rate (~55-60 Hz) means VRR is active; a fixed 120 means it is not.

### What the present path must do under VRR, and does (MKW_PS5_REFRESH=vrr)

The display shows a flip when it comes, so **when** we present is what the eye sees. With fixed-step content,
presenting each frame as soon as it is ready is not enough: a 17.5 ms frame carrying a 16.67 ms step makes motion
run 5% slow for ~20 frames, then a 2-step frame jumps a whole step: the same 16.7 ms error FIFO has, moved elsewhere.
What VRR allows is to show each frame at its **content time**:

- `frame_step_hold` returns the step the game took (1 or 2) instead of 1 (`MKW_PRESENT_PACE=content`, on with
  `MKW_PS5_REFRESH=vrr`): the pacer's slot advances by the frame's own content time, an early frame waits for it,
  a late one goes at once (its error is only its lateness), and the next frame is back on the content clock.
- The step rounds the debt (2 steps from half a vsync, `MKW_FRAME_STEP_AT`, default 0.5 under content pacing): the
  content clock stays within ±half a step of real time, so frames are early about as often as late and the early ones
  are shown exactly on time. Expected error: 0 to ~8 ms of lateness on the late frames, instead of a 0-16.7 ms
  sawtooth.
- No 60 Hz grid sleeps beyond the content slot; flip rate 0 (`MKW_PS5_FLIP_RATE` default under vrr), so VideoOut does
  not hold flips to vblanks (if VRR is really active). The frame step's clock is already real time (`kern_now_ns`).
- `MKW_PRESENT_PACE=grid` with vrr gives "present as soon as ready" for comparison; `MKW_PRESENT_PACE=content` works
  on any output.
- Cost: an early frame waits up to ~8 ms for its slot (latency); the acquire of an image can wait for its slot plus
  the frame's steps, which caps the game at its content rate as today's grid does.

### Logs

Every 60 s next to `frametime:` (the game's present intervals) the present thread now logs the **host present**
intervals (when `vkQueuePresentKHR` went out; on FIFO the display rounds them up to its next vblank):

```
present: 3420 host presents in 60.0 s (output 119.88 Hz FIFO, flip rate 1, pace grid); by ms (<10, 10..39, >=40): ...
present:   intervals: under 12.5 ms 0.0%, ~16.7 90.1%, ~25 8.0%, ~33.3 1.7%, longer 0.2%
```

`MKW_PRESENT_LOG=0` turns it off. `game: frame step host: N frames at 1 vsync, M at 2` stays the content side.

## 4. Test plan for tonight (≤ 4 runs, a race of ~3 minutes each; same course and settings as the 57.5 fps runs)

Before: two title folders are not needed; only `sce_sys/param.json` differs between run 1 and runs 2-4. Build once
(`tools/ps5/build-mkwr.sh`, done), upload as usual for run 1; for runs 2-4 rebuild with
`MKW_PARAM_120HZ=vrr tools/ps5/build-mkwr.sh --link-only` and upload again (run-title.py uploads param.json last).
Common env.txt lines: the play set (`tools/ps5/env-play.txt`) plus `MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1`.

On the PS5 (Settings > Screen and Video > Video Output): Resolution Automatic, **120 Hz Output: Automatic**, VRR as
each run says. On the TV: the PS5's HDMI input in enhanced/game mode (HDMI 2.1 port), VRR/FreeSync/G-Sync on, and
its info bar ready to read the live refresh.

1. **Baseline on this TV** (default param, `VRR: Off`): no new lines. Look for `display mode ...: at 59.94 Hz`,
   `gfx: output mode 60 Hz FIFO ... flip rate 0 ... the 60 Hz grid`, then the `frametime:` and `present:` minute
   lines: ~96% at ~16.7, ~4% at ~33.3, as on the old TV. Proves the 60 Hz path unchanged and gives this TV's numbers.
2. **120 Hz FIFO** (param 0x40040 uploaded, `VRR: Off`), `MKW_PS5_REFRESH=120`. Look for
   `gfx: display mode 0: 3840x2160 at 119.88 Hz`, `gfx: output 119.88 Hz`, `output mode 120 Hz FIFO ... flip rate 1`,
   `gfx: flip rate 1 (MKW_PS5_FLIP_RATE): taken`. `present:` should move the ~33.3 share to ~25; "under 12.5 ms"
   must stay ~0. TV readout 120 Hz. On screen: the hitches softer. **If only 59.94 Hz modes are listed**: check the
   Video Output Information page says 120 Hz is supported; copy the param to `/user/appmeta/PPSA99203/param.json`
   and re-register (section 2), then repeat; if still refused, `MKW_PARAM_120HZ=0x80040` (R92's value, known to be
   granted there, but it turns the system's VRR off: run 3 then cannot work) and repeat.
3. **VRR, content pacing** (same param; Settings: `VRR: Automatic`, `Apply to Unsupported Games: On`),
   `MKW_PS5_REFRESH=vrr`. Log: `gfx: output mode VRR ... flip rate 0 ... the game's content clock`,
   `game: present paced by the content clock`, `game: frame step: 2 steps from a debt of 0.50 vsyncs`. `present:`
   lines: intervals ~16.7 and ~33.3 by the content (no ~25), speed in `game: speed` still 1.00x. TV readout: varies
   with the frame rate (55-60) = VRR active; fixed 120 = not applied (then this run equals run 2 with worse pacing:
   note it and skip run 4). On screen: the smoothest of the four if VRR is active.
4. **VRR, as-soon-as-ready** (as run 3 plus `MKW_PRESENT_PACE=grid`): the comparison that says whether content
   pacing is what helps. If run 3 looked worse than 2, instead repeat run 2's settings with
   `MKW_PRESENT_PACE=content` (120 Hz FIFO with content slots).

Keep the setting that looks best in `game/env.txt`; the param stays a build option until one of these is chosen.

## 5. Vblank lock (D-095): the display's own clock, and what the screen showed

### What was missing

Every statistic so far was host-side (`frametime:` the game's presents, `present:` our `vkQueuePresentKHR` calls).
Neither says how long each frame stayed on the screen; the coordinator's reading of rd0 (7% of host presents 3-10 ms
past their slot, then the grid catching up in 14-15 ms intervals) predicts that some of those lost a whole vblank and
some did not, depending on the drifting phase. Only the display's own counters tell.

### The display's clock (always on, `MKW_DISPLAY_LOG=0` turns it off)

`gfx_window_ps5.c` starts a "vblank" thread after the second present. VideoOut's handle is RADV's: the title probes
handles 0..63 with `sceVideoOutGetFlipStatus` (read-only; the process has one output open; UNVERIFIED that the
handle is in that range: the log says `display: no VideoOut handle 0..63 answered` if not, and then
`tools/ps5/patches/ps5_mesa-videoout-handle.patch` adds `wsi_videoout_handle()` to PS5_Mesa: rebuild RADV as D-080
does and build mkwr with `-DMKW_RADV_VIDEOOUT_HANDLE`; the title's link refuses a weak reference to a symbol the
archive lacks, so it cannot be optional at run time). Once a vblank it reads `sceVideoOutGetVblankStatus` (word 0,
the vblank count: the PS4 layout, checked at start against the output's rate, UNVERIFIED on the PS5 until the first
run) and the flip status (word 3, the flip on screen: what RADV itself reads); every 32nd vblank it polls from 0.6 ms
before the predicted vblank until the count moves, which times the vblank to ~0.1 ms. The period comes from the count
over seconds (59.94 or 119.88 measured, not assumed); the phase from the smallest residual of the recent precise
observations (a poll only ever sees a move late). Cost: ~2 system calls a vblank plus ~6 every 32nd (~150 a second at
60 Hz, logged as "status calls/s").

RADV numbers its flips 1, 2, ... in order; each of our successful `vkQueuePresentKHR` is one (`gfx_flip_record`), with
the steps its frame advanced (the game's interval under the frame step). Each minute:

```
display: 3402 frames shown over 3596 vblanks in 60.0 s (vblank 16.6834 ms, output 59.94 Hz FIFO, flip rate 0, pace grid):
  on screen 1 vblank 94.6%, 2 5.1%, 3 0.2%, 4+ 0.1%; against their steps: even 93.0%, held longer 5.6%, shorter 1.4%,
  step unknown 0.0%; not seen on screen 0, vblanks missed by this thread 0, 150 status calls/s
```

(figures illustrative). "on screen" is what the user sees; "held longer" is a frame shown longer than its content
step (the visible hitch: the picture stands still while time goes on), "shorter" one shown shorter than its step (a
jump: two steps in one vblank). The goal is "even" near 100%: then motion is regular whatever the frame rate.

### The lock (`MKW_PRESENT_PACE=vblank`, off by default)

- `nvn_api_obj.c` `pace_vblank`: each frame targets the vblank one hold after the previous frame's target (the hold:
  one 60 Hz step = 1 vblank at 59.94 Hz, 2 at 119.88 Hz; the game's steps under content pacing); its slot (release
  time) is that vblank minus the slack S. A frame queued too late for it targets the first vblank it can make. The
  period is the display's (no drift), and the acquire gating (`avail` = slot + hold) follows the same grid, so the game
  is let go in a fixed phase to the vblank.
- `vk_backend.c` `vblank_check`, when the frame is ready on the present thread: its lateness against the release
  time is recorded; if it can no longer make its vblank (ready later than the vblank minus `MKW_PACE_MARGIN_MS`,
  default 1 ms, the flip thread's and VideoOut's own time: UNVERIFIED), or the FIFO's previous flip still holds that
  vblank, it goes at once and every later target moves on by the vblanks it lost (`gfx_pace_slip`), frames already
  queued included, so the next frame does not queue behind it.
- `MKW_PACE_SLACK_MS=auto` (default, starts at 6 ms) or N. Auto: each minute S = margin + the 95th percentile of the
  lateness, within 2..12 ms, moving at most 2 ms a minute. S costs S ms of latency on every frame the pacing held
  (the free grid's phase gave 0..16.7, 8.3 on average, varying); with S above the usual lateness, a frame a few ms
  late keeps its vblank. Where the game is not held by the pacing at all, its lateness follows S (the bounds stop it).
- Not under VRR (`gfx_vblank_vps` 0: no vblank grid) and not before the clock runs: the 60 Hz grid then, as before.
- Log: `nvn: presents locked to the display's vblanks ...` once, and each minute `present:   vblank lock: slack ...,
  lateness p50/p90/p95/p99, late at all, N presents could not make their vblank`, plus the next minute's slack.
- At 119.88 Hz the same lock applies with 8.34 ms vblanks and a hold of 2 (flip rate 1 keeps the FIFO from showing a
  frame for one vblank); the `display:` histogram then counts 120 Hz vblanks (2 = 16.7 ms).

### Two runs (60 Hz output; before tonight's TV, or as its run 1)

Upload the build first: `tools/ps5/build-mkwr.sh` (done) then `python3 tools/ps5/run-title.py` as usual. Same race
script and env as rd0 (`MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1` plus the play set).

1. **dv0, the truth about today's grid**: rd0's env unchanged. Look for `display: vblank clock on VideoOut handle N`
   (else `no VideoOut handle` / `did not move`: then the patch above), then the `display:` minute lines beside
   `present:`. Read: the 2-vblank share against 5.7% (the floor at 56.7 fps), and "held longer" / "shorter".
2. **dv1, the lock**: rd0's env plus `MKW_PRESENT_PACE=vblank` (slack auto). Look for `nvn: presents locked`, the
   `present:   vblank lock:` lines (slack settling, presents that could not make their vblank), and the `display:`
   lines against dv0: fewer 2-vblank frames and more "even" is the gain; `frametime:` mean fps should not drop.

On the 120 Hz TV the lock is `MKW_PS5_REFRESH=120 MKW_PRESENT_PACE=vblank` (section 4's run 2 with it); under VRR it
does nothing (content pacing there).

### dv0/dv1 (2026-11-12, VS race, 60 Hz output) and what they show (D-096)

- **The clock never started** in either: `display: the vblank count did not move once a vblank (handle 1309671680,
  394 then -1)`. The handle is RADV's (patch applied, PS5_Mesa `cc0d2bd7994`; 0x4e100000, which is why probing 0..63
  found nothing) and `sceVideoOutGetVblankStatus` answered it (394 vblanks ~ 6.6 s since VideoOut opened: word 0 is
  plausibly the count). The bug was ours: the start-up poll gave up after 4 ms, shorter than one 16.7 ms vblank, so
  it saw no move (the "-1" was printed for the second poll that never ran). Fixed: 40 ms.
- **dv1 ran the default pacing.** With no clock, `pace_vblank` returns 0 before touching anything and the 60 Hz grid
  runs, exactly as in dv0 (no `nvn: presents locked` line in dv1). So dv1 against dv0 is run-to-run spread, not the
  lock. Both are healthy: game steps nearly all 1 (`frame step host: 299-300 at 1 vsync, 0-1 at 2` in dv1's race
  windows), speed 0.996, host presents = frames (dv1 3593 presents in 60 s, 3596 vblanks).
- **dv0/dv1 against rd0**: D-095's default path is the same code as before (the slot, the period and the acquire
  gating are unchanged when `MKW_PRESENT_PACE` is unset; the new work is two stores and an atomic per present, and the
  vblank thread exited within 4 ms). The other change between rd0 and dv0 is the rebuilt RADV: both dv runs started
  with `pipeline-cache.bin was written by another device or driver; starting empty` (main file 0 MiB against rd0's
  15.4 MiB), and both took about half rd0's page faults (105-150 a 5 s window against rd0 207 and dr1 200; 27-40 ms
  against 41 ms). That a smaller pipeline set and fewer faults made the difference is UNVERIFIED; the windows are also
  not aligned (dv0's first was loading: 2.65 ms of pipeline build a frame). A third default run with the cache now
  warm (dv2) tells whether the gain stays.
- **"No own grid, let FIFO block"** was not run (dv1 was the grid). It is now `MKW_PRESENT_PACE=fifo`: no slot, no
  acquire sleep; RADV's swapchain (3 images; flip rate 0) blocks the present thread's acquire when two flips wait, and
  that holds the replay and then the game. It cannot drift and needs no slack, but it holds up to two frames queued
  (~33 ms more latency than the grid's at most one vblank), and its back-pressure reaches the game through the
  present drain (`vk_present_drain`, 3-6 ms a frame already), which may cost production. Not the default until a run
  shows it.

Runs: dv2 = rd0's env (default grid, display clock fixed: the first `display:` lines), dv3 = the same plus
`MKW_PRESENT_PACE=fifo`. If dv2's `display:` lines show the grid already near the floor (2-vblank share ~ 59.94 -
fps), the lock has nothing to add at 60 Hz; otherwise dv4 `MKW_PRESENT_PACE=vblank`.

### dv2-dv4 (D-097): the display lines never came, and dv4's lock was not a valid test

- The vblank thread put its first residual in `resid[0]` while counting two (`nres` 1 at start, `ires` 0), so
  `resid[1]`, never written, entered the minimum. A large negative garbage value wrapped the wake-up time ~2^63 ns
  ahead: the thread slept for good after its first vblank, so no `display:` line in dv2-dv4. The grid it had
  published carried the same garbage in its time: dv4's `MKW_PRESENT_PACE=vblank` placed its slots and judged "could
  not make their vblank" (4.0%) on a phase unrelated to the real vblanks. So dv4 does not show that the lock makes no
  difference; dv2/dv3 (grid, fifo) are unaffected (the clock only fed the missing display lines there).
- Fixed: the residuals start initialised (`nres` 1, `ires` 1), a sleep never exceeds 50 ms, an offset over one
  vblank restarts the baseline (logged), and the present thread's minute line reports `the vblank thread has not
  looped for N s` if it stops again.
- The grid stays the default (dv2/dv3 equal within noise; fifo no better).
- Run: **dv5** = dv2's env (default grid). Look for `display: N frames shown over M vblanks ...` each minute, and no
  `vblank thread has not looped`. Optional later: dv6 = dv4's env, the lock on a real phase.

