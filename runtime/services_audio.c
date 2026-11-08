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

/* aud:u getter 2: the audio renderer manager. */
static void renderer_manager(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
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
