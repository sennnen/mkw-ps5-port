# runtime/audio

| File | What it is |
|---|---|
| `audren.c`, `audren.h` | Audio renderer behind the SDK's `nn::audio` client, with Switch 2's `SetVoiceDropParameter` |
| `audren_sf.c` | The client's service objects (`IAudioRendererManager`, `IAudioRenderer`, `IAudioDevice`) made by the host: `nn::audio::CreateAudioRendererManager(bool)`, replaced by name, returns an object whose virtual table is host functions (`HOST_FUNCTION`); no IPC. The ABI of `nn::sf` objects is in its header |
| `audio_mixer.c`, `audio_effects.*`, `audio_reverb.*` | Mixing and effects; output through SDL3 (stereo, or 5.1 on the PS5: `MKW_PS5_AUDIO_CHANNELS`); adaptive prefill and latency trim; `IAudioDevice` with Switch 2's commands 19/20. Diagnostics: an `audio: minute N` line with a device (underruns, overruns, trims, ring level, prefill, voices run dry, render lateness, lock wait), `MKW_TRACE=audio` (level every 5 s, voices run dry, pauses of voices that were playing) and `MKW_AUDIO_RAW=<path>` (output as float32, 2 or 6 channels) |
