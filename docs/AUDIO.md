# Audio

How the game's sound reaches the host (D-047), and every structure the native renderer relies on.
Code: `runtime/services_audio.c` (the IPC), `runtime/audio_renderer.c` (the renderer and its
thread), `host_audio_open` / `host_audio_output` in `platform/`.

## What the game uses

From logged runs to the title screen (Mac, 2026-11-09/10):

- One audio renderer, opened through `aud:u` getter 2 (the renderer manager):
  48,000 Hz, 240 samples per frame (5 ms), 72 mix buffers, 11 submixes, 96 voices, 2 sinks,
  16 effects, 0 performance frames, flags 1, 96 splitters, 384 splitter destinations, revision
  word `REV?` (0x3f764552). No `audout`, no `audin`.
- Voices: all mono, all 48,000 Hz. Format 6 (DSP ADPCM) for sound effects and for streams (music:
  blocks of 14,336 samples = 8,192 bytes, one wave buffer per block, each with its own decoder
  context); format 2 (PCM16) for four voices that the game feeds with 512-sample buffers all the
  time. Pitch between 0.71 and 3.70 on effects, exactly 1 on streams. The second biquad filter is
  on for about a third of the effect voices, always as a one-pole low-pass (b0 + a1 = 1, the other
  coefficients 0). Wave buffers loop either never or for ever (loop count -1), and their loop
  range always equals their start and end. No voice goes to a mix directly, none has more than
  one channel, no wave buffer is flushed and none is marked end-of-stream (4,116 voice records of
  278 dumped updates).
- Routing: every voice goes through a splitter (never directly to a mix). Effects voices send to
  three submixes (1, 2, 4) with different volumes; stream voices go to submix 3, which feeds the
  final mix (0) directly. Submixes 1, 2 and 4 leave through splitters as well; submix 5 has no
  destination and only feeds a capture effect.
- Mixes have 6 buffers each. Splitter destinations only give buffers 0 and 1 (left, right) a
  volume: the audio device service tells the game the output is stereo (`GetActiveChannelCount`
  -> 2). The final mix still carries sound in buffers 4 and 5 (rear; peaks at 6 to 18% of the
  front ones while effects play, none while only music plays) and next to nothing in 2 and 3, so
  the six-channel sink is folded down to stereo here (below).
- Effects: aux (type 2) on submixes 2 and 4 (the game takes the mix out, processes it on the CPU
  and gives it back), I3DL2 reverb (type 5) on submix 2, capture (type 8) on submix 5.
- One device sink (`MainAudioOut`, 6 inputs = final-mix buffers 0-5).
- `hwopus`: only a work-buffer size query so far (48,000 Hz, 1 channel). Opening a decoder is not
  implemented and is fatal when the game does it.

## How it flows

```
game (nn::audio client code in the SDK, unchanged)
  -> IAudioRenderer::RequestUpdate(input blob) ----------> audren_update: copies the parameters
  <- output blob: pool states, played samples,             into the renderer's own state (lock)
     consumed wave buffers, effect states, frame count
                                                           mixer thread (host thread, 48 kHz):
  <- system event after every frame <--------------------- render_frame every 5 ms:
                                                             voices: decode -> resample -> biquads
                                                             -> splitter destinations / mix
                                                             mixes, deepest first: effects, then
                                                             into their destinations
                                                             final mix -> device sink -> stereo
                                                           -> host_audio_output (PS5: sceAudioOut,
                                                              256-frame grains, which pace it)
                                                           -> MKW_AUDIO_WAV file
```

The mixer thread is the only thing that renders; game threads only copy parameters in and state
out. Without an output device (the Mac, `MKW_NO_AUDIO=1` / `game/noaudio.txt`, or a failed open)
the thread paces itself by the clock, so voices still advance and the game's sound code still gets
its events and its "buffer consumed" feedback.

Cost on the Mac at -O1: 1 to 3.5% of one core with 2 to 28 voices playing (the 10-second `aud:`
log line reports it, with the voices per frame, the output peak and the voice underruns: a voice
that played its queue out and then got more buffers, i.e. the game's sound thread came too late).

The console's own DSP code is in the game's SDK (`nn::audio::dsp::CommandListProcessor` and about
150 more symbols: the data sources, the resampler, biquads, mix ramps, depop, every effect, the
6-to-2 down-mix, a true-peak limiter). It is the reference for making any part exact.

## Structures

Offsets in bytes, little-endian. Confidence: **heard** = the field is used for sound that came out
right (see "Evidence" below); **read** = present in the blobs with plausible values and used, but
its effect was not isolated; **assumed** = from Switch 1 knowledge (REFERENCES.md) or from reading
the SDK's code, not exercised by this game so far. Everything here is from the game's own SDK
(19.3.3) as it runs on our runtime; nothing was checked against a real Switch 2: UNVERIFIED in that
sense throughout.

### OpenAudioRenderer parameters (raw data words)

| Word | Meaning | Seen | Confidence |
|---|---|---|---|
| 0 | sample rate | 48000 | heard |
| 1 | samples per frame | 240 | heard |
| 2 | mix buffers | 72 | read |
| 3 | submixes | 11 | read |
| 4 | voices | 96 | heard (section sizes) |
| 5 | sinks | 2 | read |
| 6 | effects | 16 | read |
| 7 | performance frames | 0 | read |
| 8 | flags | 1 | read |
| 9 | splitters | 96 | heard |
| 10 | splitter destinations | 384 | heard |
| 12 | revision | `REV?` | read |

Only 48,000 Hz / 240 samples is rendered right (anything else is logged).

### RequestUpdate input

Header, 0x40 bytes of u32: [0] revision, [1] behaviour size, [2] memory pools, [3] voices,
[4] voice channel resources, [5] effects, [6] mixes, [7] sinks, [8] performance, [9] splitters,
[15] total. The sections follow in this order: behaviour, memory pools, voice channel resources,
voices, effects, splitters, mixes, sinks, performance (heard: every section is found by these
sizes).

| Section | Entry size | Fields used |
|---|---|---|
| Behaviour | 0x10 in all | none |
| Memory pool | 0x20 | +0x10 u32 state request (read; values assumed: 4 attach, 2 detach) |
| Voice channel resource | 0x70 | +0 u32 id; +4 f32 mix volumes[24]; +0x64 u8 in use (assumed: this game routes through splitters, so these volumes are never used) |
| Voice | 0x188 | below |
| Effect | 0xc0 | below |
| Splitter | variable | below |
| Mix | 0x20 header + 0x930 per changed mix | below |
| Sink | 0x140 | +0 u8 type (1 = device); +1 u8 in use; +0x20 device name; +0x120 u32 input count; +0x124 u8 inputs[6] (final-mix buffer of each channel) (heard). Six inputs are folded to stereo as L = FL + 0.707 FC + 0.251 LFE + 0.707 RL, the same for R (the Switch 1 default coefficients, assumed; the bytes after the inputs, where Switch 1 has the game's own down-mix switch and coefficients, are zero) |
| Performance | 0x10 | none |

Voice (0x188):

| Offset | Field | Confidence |
|---|---|---|
| 0x00 | u32 id; 0x04 u32 node id | read |
| 0x08 | u8 is new (the voice's state is reset) | heard |
| 0x09 | u8 in use | heard |
| 0x0a | u8 play state: 0 play, 1 stop, 2 pause | heard (play, stop); assumed (pause) |
| 0x0b | u8 sample format: 1 PCM8, 2 PCM16, 3 PCM24, 4 PCM32, 5 float, 6 ADPCM | heard (2, 6); assumed (others) |
| 0x0c | u32 sample rate | read (always 48000) |
| 0x10 | s32 priority; 0x14 s32 sorting order | not used |
| 0x18 | u32 channel count | read (always 1) |
| 0x1c | f32 pitch | heard |
| 0x20 | f32 volume | heard |
| 0x24 | two biquad filters, 0x18 each: u8 enable, f32 b0 b1 b2, f32 a1 a2; `y = b0 x + b1 x1 + b2 x2 + a1 y1 + a2 y2` (the feedback terms are added) | read: in use, and only this sign gives the game's one-pole low-passes a gain of exactly 1 |
| 0x54 | u32 wave buffer count; 0x58 u32 wave buffer head index | read |
| 0x60 | u64 address, 0x68 u64 size of the format's extra data: ADPCM coefficients, s16[16] | heard |
| 0x70 | s32 destination mix (0x7fffffff = none); 0x74 u32 splitter | heard (splitter); assumed (mix) |
| 0x78 | four wave buffers, 0x38 each | below |
| 0x158 | s32 voice channel resource ids[6] | assumed |
| 0x171 | u8 number of wave buffers to flush | read |
| 0x174 | u32 decoding behaviour flags (bit 0 assumed: played count restarts at a loop) | assumed |

Wave buffer (0x38):

| Offset | Field | Confidence |
|---|---|---|
| 0x00 | u64 address; 0x08 u64 size in bytes | heard |
| 0x10 | u32 start sample; 0x14 u32 end sample (exclusive) | heard |
| 0x18 | u8 loops; 0x19 u8 end of stream | heard (loops) |
| 0x1a | u8 already sent to the server (0 = this slot is new) | heard |
| 0x1c | s32 loop count (0 or negative: for ever) | read (only -1 seen) |
| 0x20 | u64 address, 0x28 u64 size of the ADPCM context: u16 predictor/scale, s16 history[2] | heard |
| 0x30 | u32 loop start; 0x34 u32 loop end (a loop of part of the buffer, when end > start) | read (always equal to start and end) |

DSP ADPCM (heard): mono, 8-byte frames of 14 samples; byte 0 = coefficient pair (high nibble) and
shift (low nibble); `y = (nibble << shift << 11 + 1024 + c1 * y1 + c2 * y2) >> 11`, saturated.

Effect (0xc0): +0 u8 type (1 buffer mixer, 2 aux, 3 delay, 4 reverb, 5 I3DL2 reverb, 6 biquad,
7 limiter, 8 capture, 9 compressor); +1 u8 is new; +2 u8 enabled; +4 s32 mix; +0x18 s32 processing
order; +0x20 u8 inputs[24]; +0x38 u8 outputs[24] (mix buffer indices). Aux and capture: +0x50 u32
channel count; +0x58 u32 ring size in samples; +0x60 u64 send info; +0x68 u64 send ring; +0x70 u64
return info; +0x78 u64 return ring. (Types and aux fields: heard for aux; read for capture and
I3DL2; the buffer mixer layout is assumed.)

Aux rings (in the game's memory): an info block with the game's half at +0 and the renderer's at
+0x40, each {u32 read offset, u32 write offset, u32 lost samples, u32 total samples}; the ring
holds s32 samples on the 16-bit scale. Each frame the renderer writes the effect's channels one
after another (240 samples each) to the send ring and reads the same amount back from the return
ring into the output buffers. (Heard: submixes 2 and 4 pass through the game's own processing and
come back as sound.)

Splitters: header `SNDH` {u32 info count, u32 destination count} padded to 0x20; then per changed
splitter `SNDI` {u32 id, u32 sample rate, u32 n, s32 destination ids[n], 12 bytes}; then per
changed destination `SNDD` (0xa8) {u32 id, f32 mix volumes[24] at +8, s32 destination mix at +0x68,
u8 in use at +0x9c, u8 "reset previous volumes" at +0x9d} (heard).

Mixes: header {u32 0xcafebabe, u32 count} padded to 0x20, then only the mixes that changed, 0x930
each: +0 f32 volume; +4 u32 sample rate; +8 u32 buffer count; +0xc u8 in use; +0x10 s32 mix id;
+0x24 f32 mix volumes[24][24] (source buffer, destination buffer); +0x924 s32 destination mix
(0x7fffffff = none); +0x928 u32 destination splitter (heard: ids, volume, destinations; read: the
matrix, which is the identity in every mix seen). Without the magic, one entry per mix in id order
(assumed: older revisions).

### RequestUpdate output

Header as in the input: [0] revision, [1] behaviour size (0xb0), [2] memory pools, [3] voices,
[5] effects, [7] sinks, [8] performance, [10] render info, [15] total. Sections in this order:

| Section | Entry | Contents |
|---|---|---|
| Memory pools | 0x10 | u32 state: 5 attached (after request 4), 3 detached (after request 2) (assumed values; the game goes on, so it accepts them) |
| Voices | 0x10 | u64 played sample count; u32 consumed wave buffers (both since the voice was new) (heard: streams keep feeding blocks) |
| Effects | 0x90 | u8 state: 3 in use, 4 removable (assumed) |
| Sinks | 0x20 | zero |
| Performance | 0x10 | zero |
| Behaviour | 0xb0 | zero (no errors reported) |
| Render info | 0x10 | u64 rendered frame count |

The total (0x2950 for 400 pools, 96 voices, 16 effects, 2 sinks) is the size the SDK passes.

## Rendering rules

- Sample values are floats on the 16-bit scale end to end; the output is clipped to 16 bits once.
- A voice's volume and each destination volume ramp linearly over a frame from the previous
  frame's value (no clicks at volume changes; UNVERIFIED that the console ramps the same way).
- Sample-rate conversion (pitch x rate / 48000, at most 16): four-point cubic. The console's DSP
  uses windowed-sinc tables: UNVERIFIED how close this sounds at large ratios.
- A stopped voice gives every queued wave buffer back (each counts as consumed) and starts over.
- Not rendered: I3DL2 reverb, reverb, delay, limiter, compressor, biquad effect (all pass
  through; of these the game has only the I3DL2 reverb so far, on a submix that gets a few percent
  of each effect voice); depop; voice drop; circular-buffer sinks; more than stereo out.

## Evidence (Mac, no draws, 2026-11-10)

Nobody has listened to the output on speakers yet; it was judged from the recorded WAVs
(`MKW_AUDIO_WAV`, kept outside the repository) with small analysis tools:

- **A 105-second run** (the renderer opens 13 s in, so the WAV has 92 s): 25 s of silence (no
  voice has a volume yet), 25 s of pitched material at a lower level while the game loads
  (spectrogram: single notes with harmonics and vibrato, then a sustained chord), a 3-second loud
  cue with gliding formant-like lines (a voice shout, by its shape), a fade to half a second of
  silence, then continuous music from two ADPCM stream voices until the end, changing character
  after scripted A presses. Which screen each belongs to is UNVERIFIED (no picture in these runs).
- **It is music, not noise**: spectral flatness (geometric over arithmetic mean of the power
  spectrum, 94 Hz to 12 kHz, per second) is 0.002 to 0.12 wherever there is sound; white noise
  gives 0.56. The spectrogram shows horizontal partials and vertical note onsets.
- **It plays at the right speed**: in the music section, the strongest spectral peaks (200 to
  2,000 Hz, 16,384-sample windows) lie within 10 cents of an equal-tempered semitone 45% of the
  time, clustered at +5 to +10 cents (a white-noise control gives the uniform 20%). A wrong rate
  such as 44.1 for 48 kHz would move the cluster by 47 cents. (32 for 48 kHz would not show: that
  is 702 cents.)
- **No decoder or mixer seams**: the energy of the second difference, taken by sample position
  modulo 240 (the frame) on the mix and modulo 14,336 (the stream block) on a stream voice's
  decoded samples, has no outlier (largest / median at most 1.15 and 3.0 respectively; a click
  at every boundary would stand out by orders of magnitude).
- **Feedback works**: the two music voices consumed 109 blocks each by the end (one every
  0.3 s), the four PCM voices 7,759 buffers each; voice underruns only in two 10-second windows
  (8 each: start-up and the heaviest loading, with three heavy jobs sharing the Mac).
- **Levels are the data's**: the music's decoded source samples peak at 3,296 (-20 dBFS) and the
  mix reproduces that (voice, submix and final-mix volumes are 1.0). UNVERIFIED that a Switch 2
  is that quiet. During the title music every effect voice has volume 0 (the game's choice;
  UNVERIFIED against a console).

## Switches

| Variable | Effect |
|---|---|
| `MKW_AUDIO_WAV=<file>` | the mixed output as a 48 kHz 16-bit stereo WAV (header rewritten every second) |
| `MKW_NO_AUDIO=1`, or `noaudio.txt` next to the exefs (PS5: `game/noaudio.txt`) | the system audio output is not opened; the renderer keeps running, paced by the clock |
| `MKW_AUDIO_DEBUG=<bits>` | 1 aux effects pass through; 2 PCM voices muted; 4 ADPCM voices muted; 8 every voice and mix in the log every 10 s |
| `MKW_AUDIO_SOLO=<mix>` | voices are mixed only into that mix |
| `MKW_AUDIO_DUMP=<dir>` | RequestUpdate input blobs (the first 40, every 200th, and those that change mixes or splitters) |
| `MKW_AUDIO_VOICES=<dir>` | every voice's decoded source samples as raw 16-bit files (slow) |

Captured audio is game data: keep WAV files and dumps outside the repository.
