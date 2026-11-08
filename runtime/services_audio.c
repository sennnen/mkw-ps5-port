/* Audio (D-023): the SDK's nn::audio client code stays (it builds the renderer's parameter blocks
 * on the CPU); the audio service under it is native here. Switch 2 has one hub service, aud:u,
 * that hands out the managers (nn::audio::CreateUserClientSessionByHipc). Interfaces are named
 * as their first requests identify them; unknown commands are fatal. The native renderer (voice
 * decoding and mixing to the host's audio output) comes later; until then output is silent. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

static void placeholder(CpuState *c, IpcCtx *x) { ipc_unimplemented(c, x); }

/* AudioRendererParameter as sent (seen: 48000 Hz, 240 samples, 72 mix buffers, 11 submixes,
 * 96 voices, 2 sinks, 16 effects): u32 words in that order, then more. */
typedef struct { uint32_t rate, samples, mix_buffers, submixes, voices, sinks, effects; } RendererParams;
static RendererParams params_from(const IpcCtx *x) {
    RendererParams p = {0};
    if (x->req.nargs >= 7) memcpy(&p, x->req.args, sizeof p);
    return p;
}

/* IAudioRenderer (Switch 1 command numbers): one renderer per open; its system event is signalled
 * once per audio frame (sample count / sample rate) by a host thread, as the console's audio
 * server does after each frame. */
#include <pthread.h>
#include <stdlib.h>
typedef struct { RendererParams p; KEvent *frame; int started; uint32_t time_limit, voice_drop; uint64_t work, work_size, frames; } Renderer;

static void *renderer_clock(void *arg) {
    Renderer *r = arg;
    uint64_t period = (uint64_t)r->p.samples * 1000000000ull / (r->p.rate ? r->p.rate : 48000);
    uint64_t next = host_ticks_ns();
    for (;;) {
        next += period;
        uint64_t now = host_ticks_ns();
        if (next > now) host_sleep_ns(next - now);
        kevent_signal(r->frame);
    }
    return 0;
}

/* RequestUpdate. Input (seen, revision "REV" 0x3f): a 0x40-byte header {revision, then the byte
 * sizes of behaviour, memory pools, voices, voice channel resources, effects, mixes, sinks,
 * performance, splitters, ..., total at +0x3c} followed by those sections. Output: the same kind of
 * header and the result sections. Sizes per entry (from the 0x2950-byte output the SDK expects for
 * 400 pools, 96 voices, 16 effects, 2 sinks): behaviour 0xb0, pool 0x10, voice 0x10, effect 0x90,
 * sink 0x20, performance 0x10, render info 0x10. Pool states are the Switch 1 ones (UNVERIFIED):
 * request-attach 4 -> attached 5, request-detach 2 -> detached 3.
 * Null renderer for now: nothing is mixed, voices report no progress. */
enum { IN_REV = 0, IN_BEHAVIOUR = 1, IN_POOLS = 2, IN_VOICES = 3, IN_VOICE_RES = 4, IN_EFFECTS = 5, IN_MIXES = 6, IN_SINKS = 7,
       IN_PERF = 8, IN_SPLITTER = 9, IN_TOTAL = 15 };

static uint32_t renderer_update(Renderer *r, const uint8_t *in, uint64_t in_size, uint8_t *out, uint64_t out_size) {
    if (in_size < 0x40 || out_size < 0x40) return 0x6c1f;  /* audio module result: invalid size (ours) */
    const uint32_t *ih = (const uint32_t *)in;
    uint32_t npools = ih[IN_POOLS] / 0x20, nvoices = r->p.voices, neffects = r->p.effects, nsinks = r->p.sinks;
    uint32_t sz_behaviour = 0xb0, sz_pools = npools * 0x10, sz_voices = nvoices * 0x10, sz_effects = neffects * 0x90,
             sz_sinks = nsinks * 0x20, sz_perf = 0x10, sz_render = 0x10;
    uint32_t total = 0x40 + sz_behaviour + sz_pools + sz_voices + sz_effects + sz_sinks + sz_perf + sz_render;
    static int logged;
    if (total != out_size && logged++ < 3)
        rt_log("aud: RequestUpdate output 0x%llx bytes expected, layout gives 0x%x", (unsigned long long)out_size, total);
    memset(out, 0, out_size);
    uint32_t *oh = (uint32_t *)out;
    oh[0] = ih[IN_REV];
    oh[1] = sz_behaviour;
    oh[2] = sz_pools;
    oh[3] = sz_voices;
    oh[5] = sz_effects;
    oh[7] = sz_sinks;
    oh[8] = sz_perf;
    oh[10] = sz_render;
    oh[15] = total;
    /* Memory pools: answer attach/detach requests. Input entries are 0x20 bytes, state at +16. */
    const uint8_t *ipool = in + 0x40 + ih[IN_BEHAVIOUR];
    uint8_t *opool = out + 0x40 + sz_behaviour;
    static uint32_t seen_states;
    for (uint32_t i = 0; i < npools && 0x40 + sz_behaviour + (i + 1) * 0x10 <= out_size; i++) {
        uint32_t st;
        memcpy(&st, ipool + i * 0x20 + 16, 4);
        if (st < 32 && !(seen_states & (1u << st))) { seen_states |= 1u << st; rt_log("aud: memory pool state %u seen", st); }
        uint32_t o = st == 4 ? 5 : st == 2 ? 3 : st;
        memcpy(opool + i * 0x10, &o, 4);
    }
    /* Render info: frames rendered so far. */
    uint64_t frames = ++r->frames;
    if (total <= out_size) memcpy(out + total - sz_render, &frames, 8);
    return 0;
}

static void renderer(CpuState *c, IpcCtx *x) {
    Renderer *r = x->state;
    switch (x->req.cmd) {
    case 0: ipc_out_u32(x, r->p.rate); return;         /* GetSampleRate */
    case 1: ipc_out_u32(x, r->p.samples); return;      /* GetSampleCount */
    case 2: ipc_out_u32(x, r->p.mix_buffers); return;  /* GetMixBufferCount */
    case 3: ipc_out_u32(x, r->started ? 0 : 1); return;  /* GetState: 0 started, 1 stopped (Switch 1 values) */
    case 5: r->started = 1; rt_log("aud: renderer started"); return;  /* Start */
    case 6: r->started = 0; return;                    /* Stop */
    case 7: x->copy[x->ncopy++] = kevent_readable_handle(r->frame); return;  /* QuerySystemEvent -> copy handle */
    case 8: r->time_limit = x->req.args[0]; return;      /* SetRenderingTimeLimit(u32 percent) */
    case 9: ipc_out_u32(x, r->time_limit ? r->time_limit : 100); return;  /* GetRenderingTimeLimit */
    case 12: r->voice_drop = x->req.args[0]; return;     /* SetVoiceDropParameter(f32) */
    case 13: ipc_out_u32(x, r->voice_drop ? r->voice_drop : 0x3f800000u); return;  /* GetVoiceDropParameter -> f32 (1.0 default, assumption) */
    case 4: {  /* RequestUpdate(A: input parameters; B: output, B: performance) */
        IpcBuffer in = ipc_in_buffer(x, 0), out = ipc_out_buffer(x, 0);
        x->result = renderer_update(r, (const uint8_t *)(uintptr_t)in.addr, in.size, (uint8_t *)(uintptr_t)out.addr, out.size);
        return;
    }
    default: ipc_unimplemented(c, x);
    }
}

/* IAudioDevice (Switch 1 command numbers; "Auto" variants take X/C buffers instead of A/B, which
 * ipc_in/out_buffer cover). One output: the TV, stereo, full volume. Device names are the Switch 1
 * ones (UNVERIFIED on Switch 2). Names are 0x100-byte records. */
static KEvent *device_event;
static void put_name(IpcBuffer b, int index, const char *name) {
    if ((uint64_t)(index + 1) * 0x100 > b.size) return;
    char *p = (char *)(uintptr_t)(b.addr + 0x100ull * (uint64_t)index);
    memset(p, 0, 0x100);
    snprintf(p, 0x100, "%s", name);
}
static void audio_device(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: case 6: case 14: {  /* ListAudioDeviceName(Auto) / ListAudioOutputDeviceName -> names, s32 count */
        IpcBuffer b = ipc_out_buffer(x, 0);
        put_name(b, 0, "AudioTvOutput");
        ipc_out_u32(x, b.size >= 0x100 ? 1 : 0);
        return;
    }
    case 1: case 7: return;  /* SetAudioDeviceOutputVolume(Auto)(name, f32): accepted */
    case 2: case 8: {        /* GetAudioDeviceOutputVolume(Auto)(name) -> f32 1.0 */
        float v = 1.0f;
        uint32_t w;
        memcpy(&w, &v, 4);
        ipc_out_u32(x, w);
        return;
    }
    case 3: case 10: case 13:  /* GetActiveAudioDeviceName(Auto) / GetActiveAudioOutputDeviceName -> name */
        put_name(ipc_out_buffer(x, 0), 0, "AudioTvOutput");
        return;
    case 4: case 11: case 12:  /* QueryAudioDeviceSystemEvent / Input / Output event -> copy handle (never fires) */
        if (!device_event) device_event = kevent_new("aud:DeviceEvent");
        x->copy[x->ncopy++] = kevent_readable_handle(device_event);
        return;
    case 5: ipc_out_u32(x, 2); return;  /* GetActiveChannelCount -> stereo */
    case 19: return;                    /* SetDeviceOutputVolumeAutoTuneModeEnabled(bool) (Switch 2): accepted */
    case 20: ipc_out_u32(x, 0); return; /* IsDeviceOutputVolumeAutoTuneModeEnabled (Switch 2) -> bool: off */
    default: ipc_unimplemented(c, x);
    }
}

/* aud:u getter 2: the audio renderer manager. */
static void renderer_manager(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: {  /* OpenAudioRenderer(AudioRendererParameter, u64 aruid, pid; copy: transfer memory, process) */
        Renderer *r = calloc(1, sizeof *r);
        r->p = params_from(x);
        if (x->req.num_copy >= 1 && kobj_transfer_memory(x->req.copy[0], &r->work, &r->work_size))
            rt_log("aud: OpenAudioRenderer without a transfer-memory handle");
        r->frame = kevent_new("aud:RendererFrame");
        pthread_t t;
        pthread_create(&t, 0, renderer_clock, r);
        pthread_detach(t);
        rt_log("aud: OpenAudioRenderer (%u Hz, %u samples, %u voices), work 0x%llx + 0x%llx", r->p.rate, r->p.samples,
               r->p.voices, (unsigned long long)r->work, (unsigned long long)r->work_size);
        ipc_return_object(x, "aud:IAudioRenderer", renderer, r);
        return;
    }
    case 1: {  /* GetWorkBufferSize(AudioRendererParameter) -> u64. The buffer is the console audio
                * server's work memory; the native renderer keeps its own state, so the size only has
                * to be one the game can afford. Estimate: mix buffers for two frames plus per-voice
                * and per-effect state, rounded up to 4 KiB (ours, not the console's formula). */
        RendererParams p = params_from(x);
        uint64_t size = (uint64_t)p.samples * p.mix_buffers * 4 * 2 + (uint64_t)p.voices * 0x400 +
                        (uint64_t)p.effects * 0x1000 + 0x10000;
        size = (size + 0xfff) & ~0xfffull;
        rt_log("aud: renderer %u Hz, %u samples, %u mix buffers, %u voices -> work buffer 0x%llx",
               p.rate, p.samples, p.mix_buffers, p.voices, (unsigned long long)size);
        ipc_out_u64(x, size);
        return;
    }
    case 2: case 4:  /* GetAudioDeviceService(WithRevisionInfo)(u32 revision "REV?" (seen 0x3f), u64 aruid) */
        if (x->req.nargs >= 1) rt_log("aud: audio device service, revision 0x%08x", x->req.args[0]);
        ipc_return_object(x, "aud:IAudioDevice", audio_device, 0);
        return;
    default: ipc_unimplemented(c, x);
    }
}

/* aud:u: getters with no input and one object out (seen: 2 from CreateAudioRendererManager). */
void aud_service(CpuState *c, IpcCtx *x) {
    if (x->req.nargs > 4 || x->req.num_x || x->req.num_a || x->req.num_b) ipc_unimplemented(c, x);
    char name[32];
    snprintf(name, sizeof name, "aud:u#%u", x->req.cmd);
    rt_log("aud: getter %u -> %s", x->req.cmd, name);
    if (x->req.cmd == 2) { ipc_return_object(x, "aud:IAudioRendererManager", renderer_manager, 0); return; }
    ipc_return_object(x, name, placeholder, 0);
}

/* hwopus: hardware Opus decoder service. Work-buffer sizes are for the console service's own memory;
 * the native decoder (to come, with a host Opus library) keeps its own state, so a fixed size the
 * game can afford is returned. Switch 1 command numbers plus 8 (Switch 2, same request shape). */
void hwopus_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 1: case 3: case 5: case 7: case 8:  /* GetWorkBufferSize* (sample rate, channels, ...) -> u32 */
        rt_log("hwopus: work buffer size query %u (rate %u, channels %u)", x->req.cmd,
               x->req.nargs ? x->req.args[0] : 0, x->req.nargs > 1 ? x->req.args[1] : 0);
        ipc_out_u32(x, 0x10000);
        return;
    default: ipc_unimplemented(c, x);
    }
}
