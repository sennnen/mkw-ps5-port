/* Native audio renderer (D-047). On the console, nn::audio's client code (in the SDK, which stays)
 * describes voices, mixes, effects, splitters and sinks in a parameter blob sent with
 * IAudioRenderer::RequestUpdate; the audio server and the DSP then decode the voices' wave buffers,
 * mix them through the submixes into the final mix and play it, and report each voice's progress
 * back in the output blob. Here that whole server side is host code: RequestUpdate copies the
 * parameters into the renderer's own state, and a host thread renders one 240-sample frame every
 * 5 ms (paced by the system audio output on the PS5, by the clock elsewhere) and writes the device
 * sink to the host output (and to a WAV file with MKW_AUDIO_WAV=<path>).
 *
 * Layouts are those of the game's SDK (19.3.3, revision word "REV?" = 0x3f764552), established from
 * the blobs the game sends (MKW_AUDIO_DUMP) and from the SDK's own client and DSP code in the dump
 * (docs/AUDIO.md lists every field and how sure we are). Not done: the I3DL2 reverb, delay,
 * limiter and compressor effects (passed through), depop, voice drop, circular-buffer sinks.
 *
 * Sample values are floats on the 16-bit scale throughout (a PCM16 sample keeps its value), which
 * is also the scale of the 32-bit integers the DSP exchanges with the game through aux buffers. */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"

#define FRAME 240           /* samples per audio frame at 48 kHz (the game's renderer) */
#define MAXCH 6             /* channels of a voice */
#define MIXCH 24            /* buffers of a mix */
#define MAXSTEP 16          /* pitch * rate / 48000 is clamped to this */
#define UNUSED_MIX 0x7fffffff

/* ---- parameter layouts (offsets in bytes; docs/AUDIO.md) ---- */
enum { IN_REV = 0, IN_BEHAVIOUR = 1, IN_POOLS = 2, IN_VOICES = 3, IN_VOICE_RES = 4, IN_EFFECTS = 5, IN_MIXES = 6, IN_SINKS = 7,
       IN_PERF = 8, IN_SPLITTER = 9, IN_TOTAL = 15 };
enum { POOL_SIZE = 0x20, RES_SIZE = 0x70, VOICE_SIZE = 0x188, WB_SIZE = 0x38, EFFECT_SIZE = 0xc0, MIX_SIZE = 0x930,
       SINK_SIZE = 0x140, SPLITTER_DEST_SIZE = 0xa8 };
enum { FMT_PCM8 = 1, FMT_PCM16 = 2, FMT_PCM24 = 3, FMT_PCM32 = 4, FMT_FLOAT = 5, FMT_ADPCM = 6 };
enum { EFFECT_BUFFER_MIX = 1, EFFECT_AUX = 2, EFFECT_DELAY = 3, EFFECT_REVERB = 4, EFFECT_I3DL2 = 5, EFFECT_BIQUAD = 6,
       EFFECT_LIMITER = 7, EFFECT_CAPTURE = 8, EFFECT_COMPRESSOR = 9 };

static uint32_t ld32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t ld64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static float ldf(const uint8_t *p) { float v; memcpy(&v, p, 4); return v; }
static void st32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void st64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* Guest memory the renderer reads or writes must be inside the reservation (D-020). */
static int guest_ok(uint64_t addr, uint64_t size) {
    uint64_t lo = rt_layout.code, hi = rt_layout.other + rt_layout.other_size;
    return addr >= lo && size <= hi - lo && addr <= hi - size;
}

typedef struct {
    uint64_t addr, size, ctx, ctx_size;
    uint32_t start, end, loop_first, loop_last;
    int32_t loop_count;
    uint8_t loop, eos;
} WaveBuf;

typedef struct { uint8_t on; float b[3], a[2]; } Biquad;

typedef struct {
    /* parameters, from the last update */
    uint8_t in_use, play_state, fmt;
    uint32_t channels, rate, decoding, splitter;
    int32_t mix;
    float pitch, volume, prev_volume;
    Biquad bq[2];
    int16_t coef[16];
    int32_t res[MAXCH];
    WaveBuf wb[4];
    /* DSP state */
    uint8_t valid[4], begun, stopped, paused;
    uint8_t ran_dry;   /* played to the end of its last queued buffer (an underrun if more arrive) */
    uint32_t wb_index, consumed, pos;
    int32_t loops;
    uint64_t played, frac;
    float hist[MAXCH][4], bqs[MAXCH][2][4];   /* resampler history (oldest first), biquad state */
    int16_t yn1, yn2;
    uint8_t ps;   /* ADPCM predictor/scale of the current frame */
} Voice;

typedef struct { float vol[MIXCH], prev[MIXCH]; uint8_t used; } ChannelRes;

typedef struct {
    uint8_t used;
    float volume, prev_volume;
    uint32_t buffers;
    int32_t dest_mix;
    uint32_t dest_splitter;
    float matrix[MIXCH][MIXCH];   /* [source buffer][destination buffer] */
    int depth;
    float buf[MIXCH][FRAME];
} Mix;

typedef struct { uint8_t data[EFFECT_SIZE]; } Effect;

typedef struct { uint32_t n; int32_t dest[64]; } SplitterInfo;
typedef struct { float vol[MIXCH], prev[MIXCH]; int32_t mix; uint8_t used; } SplitterDest;

typedef struct { uint8_t type, used; uint32_t ninputs; uint8_t input[6]; } Sink;

struct AudioRenderer {
    pthread_mutex_t lock;
    KEvent *frame;
    int started;
    uint32_t rate, samples, nmix_buffers, nmixes, nvoices, nsinks, neffects, nsplitters, nsplitter_dests;
    uint64_t frames;
    Voice *voices;
    ChannelRes *res;
    Mix *mixes;
    Effect *effects;
    SplitterInfo *splitters;
    SplitterDest *dests;
    Sink *sinks;
    int order[64], norder;        /* mixes, deepest first */
    float block[MAXCH][FRAME * MAXSTEP + 2];
    float vbuf[MAXCH][FRAME];
    /* statistics for the periodic log */
    uint32_t stat_voices, stat_underruns;
    uint64_t stat_ns;
    float stat_ch[MIXCH];         /* peak of each final-mix buffer */
};

/* MKW_AUDIO_DEBUG bits (diagnostics): 1 aux effects pass through instead of returning the game's
 * buffer, 2 PCM voices muted, 4 ADPCM voices muted. */
/* MKW_AUDIO_SOLO=<mix>: voices are mixed only into that mix (diagnostics). */
static int solo_mix(void) {
    static int solo = -2;
    if (solo == -2) solo = getenv("MKW_AUDIO_SOLO") ? atoi(getenv("MKW_AUDIO_SOLO")) : -1;
    return solo;
}

static int debug_bits(void) {
    static int bits = -1;
    if (bits < 0) bits = getenv("MKW_AUDIO_DEBUG") ? atoi(getenv("MKW_AUDIO_DEBUG")) : 0;
    return bits;
}

static int once(uint64_t *seen, unsigned bit) {
    if (bit >= 64 || (*seen >> bit & 1)) return 0;
    *seen |= 1ull << bit;
    return 1;
}

/* ---- RequestUpdate ---- */

static void voice_reset(Voice *v) {
    memset(v->valid, 0, sizeof v->valid);
    v->begun = 0;
    v->stopped = 1;
    v->paused = 0;
    v->ran_dry = 0;
    v->wb_index = 0;
    v->consumed = 0;
    v->pos = 0;
    v->loops = 0;
    v->played = 0;
    v->frac = 0;
    memset(v->hist, 0, sizeof v->hist);
    memset(v->bqs, 0, sizeof v->bqs);
    v->yn1 = v->yn2 = 0;
}

/* A stopped voice gives every queued wave buffer back (each counts as consumed) and starts over. */
static void voice_stop(Voice *v) {
    for (int i = 0; i < 4; i++)
        if (v->valid[i]) { v->valid[i] = 0; v->consumed++; v->wb_index = (v->wb_index + 1) & 3; }
    v->begun = 0;
    v->pos = 0;
    v->loops = 0;
    v->played = 0;
    v->frac = 0;
    memset(v->hist, 0, sizeof v->hist);
    v->stopped = 1;
    v->ran_dry = 0;
}

static void update_voice(AudioRenderer *r, Voice *v, const uint8_t *p) {
    v->in_use = p[0x09];
    if (!v->in_use) return;
    if (p[0x08]) {  /* new voice */
        voice_reset(v);
        v->prev_volume = ldf(p + 0x20);
    }
    v->play_state = p[0x0a];
    v->fmt = p[0x0b];
    v->rate = ld32(p + 0x0c);
    v->channels = ld32(p + 0x18);
    if (v->channels < 1) v->channels = 1;
    if (v->channels > MAXCH) v->channels = MAXCH;
    v->pitch = ldf(p + 0x1c);
    v->volume = ldf(p + 0x20);
    for (int i = 0; i < 2; i++) {
        const uint8_t *q = p + 0x24 + i * 0x18;
        v->bq[i].on = q[0];
        for (int k = 0; k < 3; k++) v->bq[i].b[k] = ldf(q + 4 + 4 * k);
        for (int k = 0; k < 2; k++) v->bq[i].a[k] = ldf(q + 16 + 4 * k);
    }
    uint64_t coef = ld64(p + 0x60), coef_size = ld64(p + 0x68);
    if (v->fmt == FMT_ADPCM && coef && coef_size >= 32 && guest_ok(coef, 32)) memcpy(v->coef, (const void *)(uintptr_t)coef, 32);
    v->mix = (int32_t)ld32(p + 0x70);
    v->splitter = ld32(p + 0x74);
    for (int i = 0; i < MAXCH; i++) v->res[i] = (int32_t)ld32(p + 0x158 + 4 * i);
    v->decoding = ld32(p + 0x174);
    if (p[0x08]) for (uint32_t c = 0; c < v->channels; c++) {
        int32_t id = v->res[c];
        if (id >= 0 && (uint32_t)id < r->nvoices) memcpy(r->res[id].prev, r->res[id].vol, sizeof r->res[id].prev);
    }
    /* Wave buffers: a slot whose "sent to server" flag is clear is new (the client sets the flag
     * on every slot after each update). */
    for (int i = 0; i < 4; i++) {
        const uint8_t *q = p + 0x78 + i * WB_SIZE;
        if (q[0x1a]) continue;
        WaveBuf *w = &v->wb[i];
        w->addr = ld64(q);
        w->size = ld64(q + 8);
        w->start = ld32(q + 0x10);
        w->end = ld32(q + 0x14);
        w->loop = q[0x18];
        w->eos = q[0x19];
        w->loop_count = (int32_t)ld32(q + 0x1c);
        w->ctx = ld64(q + 0x20);
        w->ctx_size = ld64(q + 0x28);
        w->loop_first = ld32(q + 0x30);
        w->loop_last = ld32(q + 0x34);
        v->valid[i] = w->addr != 0 && w->size != 0;
        /* A buffer arriving after the voice played its queue out: the game did not keep up. */
        if (v->valid[i] && v->ran_dry) { v->ran_dry = 0; r->stat_underruns++; }
    }
    /* Flush: the client gives up its queued buffers from its own head index. */
    uint32_t flush = p[0x171], head = ld32(p + 0x58) & 3;
    if (flush) {
        for (uint32_t i = 0; i < flush && i < 4; i++) {
            uint32_t k = (head + i) & 3;
            if (v->valid[k]) { v->valid[k] = 0; v->consumed++; }
        }
        v->wb_index = (head + flush) & 3;
        v->begun = 0;
        v->loops = 0;
    }
    switch (v->play_state) {
    case 0: v->stopped = 0; v->paused = 0; break;          /* start */
    case 1: if (!v->stopped) voice_stop(v); break;         /* stop */
    case 2: v->paused = 1; break;                          /* pause */
    }
}

static void update_mix(Mix *m, const uint8_t *p) {
    m->volume = ldf(p);
    m->buffers = ld32(p + 8);
    if (m->buffers > MIXCH) m->buffers = MIXCH;
    if (!m->used && p[0x0c]) m->prev_volume = m->volume;
    m->used = p[0x0c];
    for (int i = 0; i < MIXCH; i++)
        for (int j = 0; j < MIXCH; j++) m->matrix[i][j] = ldf(p + 0x24 + 4 * (i * MIXCH + j));
    m->dest_mix = (int32_t)ld32(p + 0x924);
    m->dest_splitter = ld32(p + 0x928);
}

/* Order the mixes so that each one is processed before every mix it feeds: by the longest path to
 * a mix with no destination, deepest first. */
static void order_mixes(AudioRenderer *r) {
    for (uint32_t i = 0; i < r->nmixes; i++) r->mixes[i].depth = 0;
    for (uint32_t pass = 0; pass < r->nmixes; pass++) {
        int changed = 0;
        for (uint32_t i = 0; i < r->nmixes; i++) {
            Mix *m = &r->mixes[i];
            if (!m->used) continue;
            int d = 0;
            if (m->dest_mix >= 0 && (uint32_t)m->dest_mix < r->nmixes && m->dest_mix != (int32_t)i)
                d = r->mixes[m->dest_mix].depth + 1;
            else if (m->dest_splitter < r->nsplitters) {
                SplitterInfo *s = &r->splitters[m->dest_splitter];
                for (uint32_t k = 0; k < s->n; k++) {
                    int32_t id = s->dest[k];
                    if (id < 0 || (uint32_t)id >= r->nsplitter_dests) continue;
                    int32_t to = r->dests[id].mix;
                    if (to >= 0 && (uint32_t)to < r->nmixes && to != (int32_t)i && r->mixes[to].depth + 1 > d) d = r->mixes[to].depth + 1;
                }
            }
            if (d != m->depth && d <= (int)r->nmixes) { m->depth = d; changed = 1; }
        }
        if (!changed) break;
    }
    r->norder = 0;
    for (int d = (int)r->nmixes; d >= 0; d--)
        for (uint32_t i = 0; i < r->nmixes && r->norder < 64; i++)
            if (r->mixes[i].used && r->mixes[i].depth == d) r->order[r->norder++] = (int)i;
}

static void update_splitters(AudioRenderer *r, const uint8_t *p, uint64_t size) {
    if (size < 0x20 || memcmp(p, "SNDH", 4)) return;
    uint32_t ninfo = ld32(p + 4), ndest = ld32(p + 8);
    uint64_t o = 0x20;
    for (uint32_t i = 0; i < ninfo && o + 0x10 <= size; i++) {
        if (memcmp(p + o, "SNDI", 4)) { rt_log("aud: splitter info %u: bad magic", i); return; }
        uint32_t id = ld32(p + o + 4), n = ld32(p + o + 12);
        if (o + 28 + 4ull * n > size) return;
        if (id < r->nsplitters) {
            SplitterInfo *s = &r->splitters[id];
            s->n = n < 64 ? n : 64;
            for (uint32_t k = 0; k < s->n; k++) s->dest[k] = (int32_t)ld32(p + o + 16 + 4 * k);
        }
        o += 28 + 4ull * n;
    }
    for (uint32_t i = 0; i < ndest && o + SPLITTER_DEST_SIZE <= size; i++, o += SPLITTER_DEST_SIZE) {
        const uint8_t *q = p + o;
        if (memcmp(q, "SNDD", 4)) { rt_log("aud: splitter destination %u: bad magic", i); return; }
        uint32_t id = ld32(q + 4);
        if (id >= r->nsplitter_dests) continue;
        SplitterDest *d = &r->dests[id];
        for (int k = 0; k < MIXCH; k++) d->vol[k] = ldf(q + 8 + 4 * k);
        d->mix = (int32_t)ld32(q + 0x68);
        int was_used = d->used;
        d->used = q[0x9c];
        if (q[0x9d] || !was_used) memcpy(d->prev, d->vol, sizeof d->prev);  /* reset the previous volumes */
    }
}

uint32_t audren_update(AudioRenderer *r, const uint8_t *in, uint64_t in_size, uint8_t *out, uint64_t out_size) {
    if (in_size < 0x40 || out_size < 0x40) return 0x6c1f;  /* audio module result: invalid size (ours) */
    uint32_t h[16];
    memcpy(h, in, sizeof h);
    uint64_t sum = 0x40ull + h[IN_BEHAVIOUR] + h[IN_POOLS] + h[IN_VOICES] + h[IN_VOICE_RES] + h[IN_EFFECTS] + h[IN_MIXES] +
                   h[IN_SINKS] + h[IN_PERF] + h[IN_SPLITTER];
    static uint64_t logged;
    if (sum > in_size && once(&logged, 0)) rt_log("aud: RequestUpdate input sections 0x%llx > buffer 0x%llx", (unsigned long long)sum,
                                                  (unsigned long long)in_size);
    uint32_t npools = h[IN_POOLS] / POOL_SIZE;
    uint32_t sz_pools = npools * 0x10, sz_voices = r->nvoices * 0x10, sz_effects = r->neffects * 0x90, sz_sinks = r->nsinks * 0x20,
             sz_perf = 0x10, sz_behaviour = 0xb0, sz_render = 0x10;
    uint32_t total = 0x40 + sz_pools + sz_voices + sz_effects + sz_sinks + sz_perf + sz_behaviour + sz_render;
    if (total != out_size && once(&logged, 1))
        rt_log("aud: RequestUpdate output 0x%llx bytes expected, layout gives 0x%x", (unsigned long long)out_size, total);
    if (total > out_size || sum > in_size) return 0x6c1f;

    pthread_mutex_lock(&r->lock);
    const uint8_t *p = in + 0x40 + h[IN_BEHAVIOUR];
    const uint8_t *pools = p;
    p += h[IN_POOLS];
    const uint8_t *res = p;
    for (uint32_t i = 0; i < h[IN_VOICE_RES] / RES_SIZE && i < r->nvoices; i++) {
        const uint8_t *q = res + i * RES_SIZE;
        uint32_t id = ld32(q);
        if (id >= r->nvoices) continue;
        ChannelRes *c = &r->res[id];
        for (int k = 0; k < MIXCH; k++) c->vol[k] = ldf(q + 4 + 4 * k);
        c->used = q[0x64];
    }
    p += h[IN_VOICE_RES];
    for (uint32_t i = 0; i < h[IN_VOICES] / VOICE_SIZE && i < r->nvoices; i++) update_voice(r, &r->voices[i], p + i * VOICE_SIZE);
    p += h[IN_VOICES];
    for (uint32_t i = 0; i < h[IN_EFFECTS] / EFFECT_SIZE && i < r->neffects; i++) {
        memcpy(r->effects[i].data, p + i * EFFECT_SIZE, EFFECT_SIZE);
        uint8_t t = p[i * EFFECT_SIZE];
        static uint64_t seen;
        if (t && once(&seen, t))
            rt_log("aud: effect type %u on mix %d%s", t, (int)ld32(p + i * EFFECT_SIZE + 4),
                   t == EFFECT_AUX || t == EFFECT_CAPTURE || t == EFFECT_BUFFER_MIX ? "" : " (passed through)");
    }
    p += h[IN_EFFECTS];
    update_splitters(r, p, h[IN_SPLITTER]);
    p += h[IN_SPLITTER];
    if (h[IN_MIXES] >= 0x20 && ld32(p) == 0xcafebabeu) {  /* only the mixes that changed, each naming itself */
        uint32_t n = ld32(p + 4);
        for (uint32_t i = 0; i < n && 0x20 + (i + 1) * (uint64_t)MIX_SIZE <= h[IN_MIXES]; i++) {
            const uint8_t *q = p + 0x20 + i * MIX_SIZE;
            uint32_t id = ld32(q + 0x10);
            if (id < r->nmixes) update_mix(&r->mixes[id], q);
        }
    } else {
        for (uint32_t i = 0; i < h[IN_MIXES] / MIX_SIZE && i < r->nmixes; i++) update_mix(&r->mixes[i], p + i * MIX_SIZE);
    }
    p += h[IN_MIXES];
    for (uint32_t i = 0; i < h[IN_SINKS] / SINK_SIZE && i < r->nsinks; i++) {
        const uint8_t *q = p + i * SINK_SIZE;
        Sink *s = &r->sinks[i];
        s->type = q[0];
        s->used = q[1];
        if (s->type == 1) {
            s->ninputs = ld32(q + 0x120);
            if (s->ninputs > 6) s->ninputs = 6;
            memcpy(s->input, q + 0x124, 6);
        }
        static uint64_t seen;
        if (s->used && once(&seen, s->type)) rt_log("aud: sink %u type %u (%s), %u inputs", i, s->type, s->type == 1 ? (const char *)q + 0x20 : "?", s->ninputs);
    }
    order_mixes(r);

    /* Output: pools, voices, effects, sinks, performance, behaviour, render info (the order the
     * SDK's RequestUpdateAudioRenderer reads them in). */
    memset(out, 0, total);
    st32(out + 0, h[IN_REV]);
    st32(out + 4, sz_behaviour);
    st32(out + 8, sz_pools);
    st32(out + 12, sz_voices);
    st32(out + 20, sz_effects);
    st32(out + 28, sz_sinks);
    st32(out + 32, sz_perf);
    st32(out + 40, sz_render);
    st32(out + 60, total);
    uint8_t *o = out + 0x40;
    for (uint32_t i = 0; i < npools; i++) {
        /* Memory pool states (Switch 1 values, UNVERIFIED): request attach 4 -> attached 5,
         * request detach 2 -> detached 3. */
        uint32_t st = ld32(pools + i * POOL_SIZE + 0x10);
        st32(o + i * 0x10, st == 4 ? 5 : st == 2 ? 3 : st);
    }
    o += sz_pools;
    for (uint32_t i = 0; i < r->nvoices; i++) {
        Voice *v = &r->voices[i];
        if (!v->in_use) continue;
        st64(o + i * 0x10, v->played);
        st32(o + i * 0x10 + 8, v->consumed);
    }
    o += sz_voices;
    for (uint32_t i = 0; i < r->neffects; i++) o[i * 0x90] = r->effects[i].data[2] ? 3 : 4;  /* enabled / disabled (UNVERIFIED values) */
    o += sz_effects + sz_sinks + sz_perf + sz_behaviour;
    st64(o, r->frames);
    pthread_mutex_unlock(&r->lock);
    return 0;
}

/* ---- rendering ---- */

/* The current wave buffer's playback range: the loop range once it has looped. */
static void wb_range(const Voice *v, const WaveBuf *w, uint32_t *start, uint32_t *end) {
    *start = w->start;
    *end = w->end;
    if (v->loops > 0 && w->loop_last > w->loop_first) { *start = w->loop_first; *end = w->loop_last; }
}

static void wb_begin(Voice *v, const WaveBuf *w) {
    uint32_t start, end;
    wb_range(v, w, &start, &end);
    v->pos = start;
    v->begun = 1;
    /* An ADPCM context with a wave buffer is the decoder state at its start (and at the loop start
     * when it loops); without one the previous buffer's state carries on (streams). */
    if (v->fmt == FMT_ADPCM && w->ctx && w->ctx_size >= 6 && guest_ok(w->ctx, 6)) {
        const uint8_t *c = (const uint8_t *)(uintptr_t)w->ctx;
        int16_t h1, h2;
        memcpy(&h1, c + 2, 2);
        memcpy(&h2, c + 4, 2);
        v->yn1 = h1;
        v->yn2 = h2;
    }
}

/* The current buffer reached its end: loop it, or give it back and go to the next one. */
static void wb_finish(Voice *v) {
    WaveBuf *w = &v->wb[v->wb_index];
    uint32_t start, end;
    if (w->loop && (w->loop_count < 0 || w->loop_count == 0 || v->loops < w->loop_count)) {
        v->loops++;
        wb_range(v, w, &start, &end);
        if (end > start) {
            wb_begin(v, w);
            if (v->decoding & 1) v->played = 0;   /* "played sample count reset when looping" (UNVERIFIED bit) */
            return;
        }
    }
    v->valid[v->wb_index] = 0;
    v->consumed++;
    v->wb_index = (v->wb_index + 1) & 3;
    v->begun = 0;
    v->loops = 0;
}

/* Decode n samples (all channels) of the current buffer from v->pos into out[c][at..]. Returns how
 * many were decoded (fewer if the buffer's memory is too short). */
static uint32_t decode(Voice *v, const WaveBuf *w, uint32_t n, float out[MAXCH][FRAME * MAXSTEP + 2], uint32_t at) {
    const uint8_t *base = (const uint8_t *)(uintptr_t)w->addr;
    uint32_t ch = v->channels, pos = v->pos;
    switch (v->fmt) {
    case FMT_PCM16: case FMT_PCM8: case FMT_FLOAT: case FMT_PCM32: {
        uint32_t bytes = v->fmt == FMT_PCM16 ? 2 : v->fmt == FMT_PCM8 ? 1 : 4;
        uint64_t avail = w->size / ((uint64_t)bytes * ch);
        if (pos >= avail) return 0;
        if (n > avail - pos) n = (uint32_t)(avail - pos);
        for (uint32_t c = 0; c < ch; c++) {
            float *d = out[c] + at;
            for (uint32_t i = 0; i < n; i++) {
                uint64_t k = ((uint64_t)(pos + i) * ch + c) * bytes;
                switch (v->fmt) {
                case FMT_PCM16: { int16_t s; memcpy(&s, base + k, 2); d[i] = s; break; }
                case FMT_PCM8: d[i] = (float)((int8_t)base[k] * 256); break;
                case FMT_FLOAT: { float s; memcpy(&s, base + k, 4); d[i] = s * 32768.0f; break; }
                default: { int32_t s; memcpy(&s, base + k, 4); d[i] = (float)s / 65536.0f; break; }
                }
            }
        }
        return n;
    }
    case FMT_ADPCM: {
        /* Nintendo DSP ADPCM, mono: 8-byte frames of 14 samples; the first byte holds the
         * coefficient pair index (high nibble) and the scale shift (low nibble). */
        uint64_t avail = w->size / 8 * 14;
        if (pos >= avail) return 0;
        if (n > avail - pos) n = (uint32_t)(avail - pos);
        float *d = out[0] + at;
        int yn1 = v->yn1, yn2 = v->yn2;
        int c1 = 0, c2 = 0, scale = 0;
        uint32_t frame = ~0u;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t s = pos + i, f = s / 14, k = s % 14;
            if (f != frame) {
                frame = f;
                uint8_t ps = base[(uint64_t)f * 8];
                c1 = v->coef[(ps >> 4) * 2];
                c2 = v->coef[(ps >> 4) * 2 + 1];
                scale = 1 << (ps & 15);
            }
            uint8_t b = base[(uint64_t)f * 8 + 1 + k / 2];
            int nib = k & 1 ? b & 15 : b >> 4;
            if (nib >= 8) nib -= 16;
            int y = ((nib * scale) * 2048 + 1024 + c1 * yn1 + c2 * yn2) >> 11;
            y = y < -32768 ? -32768 : y > 32767 ? 32767 : y;
            yn2 = yn1;
            yn1 = y;
            d[i] = (float)y;
        }
        v->yn1 = (int16_t)yn1;
        v->yn2 = (int16_t)yn2;
        return n;
    }
    default: {  /* PCM24 and unknown formats: the buffer is given back unplayed */
        static uint64_t seen;
        if (once(&seen, v->fmt)) rt_log("aud: sample format %u not decoded", v->fmt);
        return 0;
    }
    }
}

/* MKW_AUDIO_VOICES=<dir> (diagnostics): every voice's decoded source samples (channel 0, 16-bit, at
 * the voice's own rate) appended to <dir>/v<voice>-f<format>-<rate>.raw. */
static const char *voice_dump_dir(void) {
    static const char *dir;
    static int looked;
    if (!looked) { dir = getenv("MKW_AUDIO_VOICES"); looked = 1; }
    return dir;
}

static void voice_dump(AudioRenderer *r, Voice *v, uint32_t at, uint32_t n) {
    char path[512];
    snprintf(path, sizeof path, "%s/v%02d-f%u-%u.raw", voice_dump_dir(), (int)(v - r->voices), v->fmt, v->rate);
    FILE *f = fopen(path, "ab");
    if (!f) return;
    for (uint32_t i = 0; i < n; i++) {
        float x = r->block[0][at + i];
        int16_t s = (int16_t)(x < -32768.0f ? -32768 : x > 32767.0f ? 32767 : x);
        fwrite(&s, 2, 1, f);
    }
    fclose(f);
}

/* Pull n source samples of every channel from the voice's wave buffers into r->block[c][1..n]
 * (index 0 holds nothing; the resampler keeps its own history). Missing samples are silence. */
static void pull(AudioRenderer *r, Voice *v, uint32_t n) {
    uint32_t got = 0;
    for (int guard = 0; got < n && guard < 64; guard++) {
        if (!v->valid[v->wb_index]) break;
        WaveBuf *w = &v->wb[v->wb_index];
        if (!v->begun) wb_begin(v, w);
        uint32_t start, end;
        wb_range(v, w, &start, &end);
        if (v->pos >= end || !guest_ok(w->addr, w->size)) { wb_finish(v); continue; }
        uint32_t take = end - v->pos;
        if (take > n - got) take = n - got;
        uint32_t done = decode(v, w, take, r->block, 1 + got);
        if (done && voice_dump_dir()) voice_dump(r, v, 1 + got, done);
        v->pos += done;
        v->played += done;
        got += done;
        if (done < take || v->pos >= end) wb_finish(v);
    }
    if (got < n) {
        v->ran_dry = 1;
        for (uint32_t c = 0; c < v->channels; c++) memset(r->block[c] + 1 + got, 0, (n - got) * sizeof(float));
    }
}

/* Biquad as the SDK's DSP computes it (ApplyBiquadFilterFloat): the denominator coefficients are
 * added, y = b0 x + b1 x1 + b2 x2 + a1 y1 + a2 y2. */
static void biquad(const Biquad *q, float st[4], float *x, int n) {
    float x1 = st[0], x2 = st[1], y1 = st[2], y2 = st[3];
    for (int i = 0; i < n; i++) {
        float in = x[i];
        float y = q->b[0] * in + q->b[1] * x1 + q->b[2] * x2 + q->a[0] * y1 + q->a[1] * y2;
        x2 = x1; x1 = in; y2 = y1; y1 = y;
        x[i] = y;
    }
    st[0] = x1; st[1] = x2; st[2] = y1; st[3] = y2;
}

static void mix_ramp(float *dst, const float *src, float g0, float g1) {
    if (g0 == 0.0f && g1 == 0.0f) return;
    if (g0 == g1) { for (int i = 0; i < FRAME; i++) dst[i] += src[i] * g1; return; }
    float dg = (g1 - g0) / FRAME;
    for (int i = 0; i < FRAME; i++) dst[i] += src[i] * (g0 + dg * (float)i);
}

static void render_voice(AudioRenderer *r, Voice *v) {
    if (!v->in_use || v->stopped || v->paused) return;
    if (!v->valid[v->wb_index]) { v->prev_volume = v->volume; return; }
    r->stat_voices++;
    double ratio = (double)v->rate * (double)v->pitch / 48000.0;
    if (!(ratio > 0)) ratio = 0;
    if (ratio > MAXSTEP) ratio = MAXSTEP;
    uint64_t step = (uint64_t)(ratio * 4294967296.0);
    uint32_t n = (uint32_t)((v->frac + step * FRAME) >> 32);
    if (n > FRAME * MAXSTEP) n = FRAME * MAXSTEP;
    pull(r, v, n);
    /* Sample-rate conversion: a four-point cubic (Catmull-Rom) through the last four source samples,
     * evaluated between the middle two. At a ratio of exactly 1 it returns the samples themselves.
     * (The console's DSP uses windowed-sinc tables chosen by the voice's quality setting; UNVERIFIED
     * how close this is for large pitch ratios, where neither low-passes much.) */
    for (uint32_t c = 0; c < v->channels; c++) {
        float h0 = v->hist[c][0], h1 = v->hist[c][1], h2 = v->hist[c][2], h3 = v->hist[c][3];
        const float *b = r->block[c] + 1;
        uint64_t frac = v->frac;
        uint32_t k = 0;
        float *o = r->vbuf[c];
        if (step == 1ull << 32 && frac == 0 && n == FRAME) {
            o[0] = h1; o[1] = h2; o[2] = h3;
            memcpy(o + 3, b, (FRAME - 3) * sizeof(float));
            h0 = b[FRAME - 4]; h1 = b[FRAME - 3]; h2 = b[FRAME - 2]; h3 = b[FRAME - 1];
        } else {
            for (int i = 0; i < FRAME; i++) {
                float t = (float)(uint32_t)frac * (1.0f / 4294967296.0f);
                float c1 = 0.5f * (h2 - h0), c2 = h0 - 2.5f * h1 + 2.0f * h2 - 0.5f * h3, c3 = 0.5f * (h3 - h0) + 1.5f * (h1 - h2);
                o[i] = ((c3 * t + c2) * t + c1) * t + h1;
                frac += step;
                while (frac >= (1ull << 32)) {
                    h0 = h1; h1 = h2; h2 = h3;
                    h3 = k < n ? b[k] : 0.0f;
                    k++;
                    frac -= 1ull << 32;
                }
            }
        }
        v->hist[c][0] = h0; v->hist[c][1] = h1; v->hist[c][2] = h2; v->hist[c][3] = h3;
        if (c + 1 == v->channels) v->frac = frac;
        for (int q = 0; q < 2; q++) if (v->bq[q].on) biquad(&v->bq[q], v->bqs[c][q], o, FRAME);
    }
    /* Mix into the destinations, ramping from the previous frame's volumes. */
    int dbg = debug_bits();
    if ((dbg & 2 && v->fmt != FMT_ADPCM) || (dbg & 4 && v->fmt == FMT_ADPCM)) {
        v->prev_volume = v->volume;
        return;
    }
    if (v->splitter < r->nsplitters) {
        SplitterInfo *s = &r->splitters[v->splitter];
        for (uint32_t k = 0; k < s->n; k++) {
            int32_t id = s->dest[k];
            if (id < 0 || (uint32_t)id >= r->nsplitter_dests) continue;
            SplitterDest *d = &r->dests[id];
            if (!d->used || d->mix < 0 || (uint32_t)d->mix >= r->nmixes) continue;
            if (solo_mix() >= 0 && d->mix != solo_mix()) continue;
            Mix *m = &r->mixes[d->mix];
            const float *src = r->vbuf[k % v->channels];
            for (uint32_t j = 0; j < m->buffers; j++) mix_ramp(m->buf[j], src, v->prev_volume * d->prev[j], v->volume * d->vol[j]);
            memcpy(d->prev, d->vol, sizeof d->prev);
        }
    } else if (v->mix >= 0 && (uint32_t)v->mix < r->nmixes) {
        Mix *m = &r->mixes[v->mix];
        for (uint32_t c = 0; c < v->channels; c++) {
            int32_t id = v->res[c];
            if (id < 0 || (uint32_t)id >= r->nvoices) continue;
            ChannelRes *cr = &r->res[id];
            for (uint32_t j = 0; j < m->buffers; j++) mix_ramp(m->buf[j], r->vbuf[c], v->prev_volume * cr->prev[j], v->volume * cr->vol[j]);
            memcpy(cr->prev, cr->vol, sizeof cr->prev);
        }
    }
    v->prev_volume = v->volume;
}

/* Aux and capture rings (the SDK's WriteAuxBufferDsp / ReadAuxBufferDsp): an info block whose DSP
 * half at +0x40 holds the read offset, write offset, lost and accumulated sample counters (the CPU
 * half at +0 holds the game's), and a ring of countMax int32 samples. Each frame the channels are
 * written one after another (FRAME samples each) and the offset moves once by channels * FRAME. */
static void counter_add(uint8_t *info, int cpu_off, int dsp_off, uint32_t n) {
    uint32_t cpu = ld32(info + cpu_off), dsp = ld32(info + dsp_off);
    uint32_t next = dsp + n;
    if (next - cpu < dsp - cpu) next = cpu - 1;   /* saturates like SampleCounter::Add */
    st32(info + dsp_off, next);
}

static void aux_write(uint64_t info_addr, uint64_t ring_addr, uint32_t count_max, float (*bufs)[FRAME], const uint8_t *idx,
                      uint32_t nch, uint32_t nbufs) {
    if (!count_max || !guest_ok(info_addr, 0x80) || !guest_ok(ring_addr, (uint64_t)count_max * 4)) return;
    uint8_t *info = (uint8_t *)(uintptr_t)info_addr;
    int32_t *ring = (int32_t *)(uintptr_t)ring_addr;
    uint32_t wo = ld32(info + 0x44);
    if (wo >= count_max) return;
    uint32_t at = wo;
    for (uint32_t c = 0; c < nch; c++) {
        const float *src = idx[c] < nbufs ? bufs[idx[c]] : 0;
        for (int i = 0; i < FRAME; i++) {
            float x = src ? src[i] : 0.0f;
            ring[at] = (int32_t)lrintf(x < -2147483520.0f ? -2147483520.0f : x > 2147483520.0f ? 2147483520.0f : x);
            if (++at == count_max) at = 0;
        }
    }
    uint32_t n = nch * FRAME;
    uint32_t acc = ld32(info + 0x4c) - ld32(info + 0x0c);
    if (acc >= count_max) counter_add(info, 0x08, 0x48, n);  /* the game has not kept up: lost */
    st32(info + 0x44, (wo + n) % count_max);
    counter_add(info, 0x0c, 0x4c, n);
}

static void aux_read(uint64_t info_addr, uint64_t ring_addr, uint32_t count_max, float (*bufs)[FRAME], const uint8_t *idx,
                     uint32_t nch, uint32_t nbufs) {
    if (!count_max || !guest_ok(info_addr, 0x80) || !guest_ok(ring_addr, (uint64_t)count_max * 4)) return;
    uint8_t *info = (uint8_t *)(uintptr_t)info_addr;
    const int32_t *ring = (const int32_t *)(uintptr_t)ring_addr;
    uint32_t ro = ld32(info + 0x40);
    if (ro >= count_max) return;
    uint32_t at = ro;
    for (uint32_t c = 0; c < nch; c++) {
        float *dst = idx[c] < nbufs ? bufs[idx[c]] : 0;
        for (int i = 0; i < FRAME; i++) {
            if (dst) dst[i] = (float)ring[at];
            if (++at == count_max) at = 0;
        }
    }
    uint32_t n = nch * FRAME;
    uint32_t acc = ld32(info + 0x4c) - ld32(info + 0x0c);
    if (acc >= count_max) counter_add(info, 0x08, 0x48, n);
    st32(info + 0x40, (ro + n) % count_max);
    counter_add(info, 0x0c, 0x4c, n);
}

static void run_effects(AudioRenderer *r, int mix_id) {
    Mix *m = &r->mixes[mix_id];
    /* Effects of this mix by processing order. */
    int list[64], n = 0;
    for (uint32_t i = 0; i < r->neffects && n < 64; i++) {
        const uint8_t *e = r->effects[i].data;
        if (e[0] && (int32_t)ld32(e + 4) == mix_id) list[n++] = (int)i;
    }
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && (int32_t)ld32(r->effects[list[b]].data + 0x18) < (int32_t)ld32(r->effects[list[b - 1]].data + 0x18); b--) {
            int t = list[b]; list[b] = list[b - 1]; list[b - 1] = t;
        }
    for (int k = 0; k < n; k++) {
        const uint8_t *e = r->effects[list[k]].data;
        uint8_t type = e[0], enabled = e[2];
        const uint8_t *in = e + 0x20, *outi = e + 0x38;
        switch (type) {
        case EFFECT_AUX: case EFFECT_CAPTURE: {
            uint32_t nch = ld32(e + 0x50), count_max = ld32(e + 0x58);
            if (nch > MIXCH) nch = MIXCH;
            if (enabled) {
                aux_write(ld64(e + 0x60), ld64(e + 0x68), count_max, m->buf, in, nch, m->buffers);
                if (type == EFFECT_AUX && !(debug_bits() & 1)) aux_read(ld64(e + 0x70), ld64(e + 0x78), count_max, m->buf, outi, nch, m->buffers);
            } else if (type == EFFECT_AUX) {
                for (uint32_t c = 0; c < nch; c++)
                    if (in[c] != outi[c] && in[c] < m->buffers && outi[c] < m->buffers) memcpy(m->buf[outi[c]], m->buf[in[c]], sizeof m->buf[0]);
            }
            break;
        }
        case EFFECT_BUFFER_MIX:
            /* BufferMix (UNVERIFIED layout, not used by this game so far): input[24], output[24],
             * volume[24] at 0x50, count at 0xb0. */
            if (enabled) {
                uint32_t cnt = ld32(e + 0xb0);
                for (uint32_t c = 0; c < cnt && c < MIXCH; c++)
                    if (in[c] < m->buffers && outi[c] < m->buffers) mix_ramp(m->buf[outi[c]], m->buf[in[c]], ldf(e + 0x50 + 4 * c), ldf(e + 0x50 + 4 * c));
            }
            break;
        default:
            break;  /* reverb, delay, biquad, limiter, compressor: passed through (in place in this game) */
        }
    }
}

static void route_mix(AudioRenderer *r, int id) {
    Mix *m = &r->mixes[id];
    if (m->dest_mix >= 0 && (uint32_t)m->dest_mix < r->nmixes && m->dest_mix != id) {
        Mix *d = &r->mixes[m->dest_mix];
        for (uint32_t i = 0; i < m->buffers; i++)
            for (uint32_t j = 0; j < d->buffers; j++)
                mix_ramp(d->buf[j], m->buf[i], m->prev_volume * m->matrix[i][j], m->volume * m->matrix[i][j]);
    } else if (m->dest_splitter < r->nsplitters && m->buffers) {
        SplitterInfo *s = &r->splitters[m->dest_splitter];
        for (uint32_t k = 0; k < s->n; k++) {
            int32_t did = s->dest[k];
            if (did < 0 || (uint32_t)did >= r->nsplitter_dests) continue;
            SplitterDest *sd = &r->dests[did];
            if (!sd->used || sd->mix < 0 || (uint32_t)sd->mix >= r->nmixes || sd->mix == id) continue;
            Mix *d = &r->mixes[sd->mix];
            const float *src = m->buf[k % m->buffers];
            for (uint32_t j = 0; j < d->buffers; j++) mix_ramp(d->buf[j], src, m->prev_volume * sd->prev[j], m->volume * sd->vol[j]);
            memcpy(sd->prev, sd->vol, sizeof sd->prev);
        }
    }
    m->prev_volume = m->volume;
}

/* Render one frame and add the device sink, downmixed to stereo, to out (interleaved). */
static void render_frame(AudioRenderer *r, float *out) {
    for (uint32_t i = 0; i < r->nmixes; i++) if (r->mixes[i].used) memset(r->mixes[i].buf, 0, sizeof r->mixes[i].buf);
    for (uint32_t i = 0; i < r->nvoices; i++) render_voice(r, &r->voices[i]);
    for (int k = 0; k < r->norder; k++) {
        int id = r->order[k];
        run_effects(r, id);
        if (id != 0) route_mix(r, id);
    }
    Mix *f = &r->mixes[0];
    if (!f->used) return;
    if (debug_bits() & 8)
        for (uint32_t c = 0; c < f->buffers; c++)
            for (int i = 0; i < FRAME; i++) if (fabsf(f->buf[c][i]) > r->stat_ch[c]) r->stat_ch[c] = fabsf(f->buf[c][i]);
    float g0 = f->prev_volume, g1 = f->volume, dg = (g1 - g0) / FRAME;
    f->prev_volume = g1;
    for (uint32_t s = 0; s < r->nsinks; s++) {
        Sink *k = &r->sinks[s];
        if (!k->used || k->type != 1 || !k->ninputs) continue;
        const float *ch[6] = {0};
        for (uint32_t c = 0; c < k->ninputs; c++) ch[c] = k->input[c] < f->buffers ? f->buf[k->input[c]] : 0;
        for (int i = 0; i < FRAME; i++) {
            float g = g0 + dg * (float)i, l, rr;
            #define CH(n) (ch[n] ? ch[n][i] : 0.0f)
            if (k->ninputs >= 6) {
                /* 5.1 (FL, FR, FC, LFE, RL, RR) to stereo with the default down-mix coefficients
                 * (front 1, centre and rear 0.707, LFE 0.251; UNVERIFIED for Switch 2). */
                l = CH(0) + 0.707f * CH(2) + 0.251f * CH(3) + 0.707f * CH(4);
                rr = CH(1) + 0.707f * CH(2) + 0.251f * CH(3) + 0.707f * CH(5);
            } else if (k->ninputs >= 2) {
                l = CH(0);
                rr = CH(1);
            } else {
                l = rr = CH(0);
            }
            #undef CH
            out[2 * i] += l * g;
            out[2 * i + 1] += rr * g;
        }
    }
}

/* ---- the output thread ---- */

static AudioRenderer *renderers[4];
static int nrenderers;
static pthread_mutex_t list_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct { FILE *f; uint64_t bytes; } Wav;

static void wav_header(Wav *w) {
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    st32(h + 4, (uint32_t)(36 + w->bytes));
    memcpy(h + 8, "WAVEfmt ", 8);
    st32(h + 16, 16);
    h[20] = 1; h[21] = 0;       /* PCM */
    h[22] = 2; h[23] = 0;       /* stereo */
    st32(h + 24, 48000);
    st32(h + 28, 48000 * 4);
    h[32] = 4; h[33] = 0;
    h[34] = 16; h[35] = 0;
    memcpy(h + 36, "data", 4);
    st32(h + 40, (uint32_t)w->bytes);
    fseek(w->f, 0, SEEK_SET);
    fwrite(h, 1, 44, w->f);
    fseek(w->f, 0, SEEK_END);
}

/* Render one frame of every renderer into pcm (interleaved stereo, FRAME frames). */
static void render_all(int16_t *pcm, float *peak) {
    float mixbuf[FRAME * 2];
    memset(mixbuf, 0, sizeof mixbuf);
    pthread_mutex_lock(&list_lock);
    int n = nrenderers;
    pthread_mutex_unlock(&list_lock);
    for (int i = 0; i < n; i++) {
        AudioRenderer *r = renderers[i];
        pthread_mutex_lock(&r->lock);
        if (r->started) {
            uint64_t t0 = host_ticks_ns();
            render_frame(r, mixbuf);
            r->stat_ns += host_ticks_ns() - t0;
            r->frames++;
        }
        pthread_mutex_unlock(&r->lock);
        kevent_signal(r->frame);
    }
    for (int i = 0; i < FRAME * 2; i++) {
        float x = mixbuf[i];
        if (fabsf(x) > *peak) *peak = fabsf(x);
        pcm[i] = (int16_t)(x < -32768.0f ? -32768 : x > 32767.0f ? 32767 : lrintf(x));
    }
}

/* MKW_AUDIO_DEBUG bit 8: every voice in use, every 10 s. */
static void log_voices(AudioRenderer *r) {
    pthread_mutex_lock(&r->lock);
    for (uint32_t i = 0; i < r->nvoices; i++) {
        Voice *v = &r->voices[i];
        if (!v->in_use) continue;
        char dst[160];
        int n = 0;
        dst[0] = 0;
        if (v->splitter < r->nsplitters) {
            SplitterInfo *s = &r->splitters[v->splitter];
            for (uint32_t k = 0; k < s->n && n < 140; k++) {
                int32_t id = s->dest[k];
                if (id < 0 || (uint32_t)id >= r->nsplitter_dests) continue;
                SplitterDest *d = &r->dests[id];
                float mx = 0;
                for (int j = 0; j < MIXCH; j++) if (d->vol[j] > mx) mx = d->vol[j];
                n += snprintf(dst + n, sizeof dst - n, " ->mix%d %.2f%s", d->mix, mx, d->used ? "" : "(unused)");
            }
        } else n += snprintf(dst + n, sizeof dst - n, " ->mix%d", v->mix);
        WaveBuf *w = &v->wb[v->wb_index];
        rt_log("aud: voice %u fmt %u state %u%s%s vol %.3f pitch %.3f rate %u ch %u wb %u valid %u%u%u%u pos %u [%u,%u) loop %u/%d consumed %u played %llu%s",
               i, v->fmt, v->play_state, v->stopped ? " stopped" : "", v->paused ? " paused" : "", v->volume, v->pitch, v->rate, v->channels,
               v->wb_index, v->valid[0], v->valid[1], v->valid[2], v->valid[3], v->pos, w->start, w->end, w->loop, w->loop_count, v->consumed,
               (unsigned long long)v->played, dst);
    }
    char ch[200];
    int nc = 0;
    ch[0] = 0;
    for (uint32_t c = 0; c < r->mixes[0].buffers && nc < 180; c++) nc += snprintf(ch + nc, sizeof ch - nc, " %.0f", r->stat_ch[c]);
    rt_log("aud: final mix buffer peaks:%s", ch);
    memset(r->stat_ch, 0, sizeof r->stat_ch);
    for (uint32_t i = 0; i < r->nmixes; i++) {
        Mix *m = &r->mixes[i];
        if (m->used) rt_log("aud: mix %u volume %.3f buffers %u dest %d splitter %d depth %d", i, m->volume, m->buffers, m->dest_mix, (int)m->dest_splitter, m->depth);
    }
    pthread_mutex_unlock(&r->lock);
}

static void *audio_thread(void *arg) {
    (void)arg;
    host_thread_started();
    /* MKW_NO_AUDIO=1 (PS5: a file noaudio.txt next to the exefs, see boot.c): the system audio
     * output is not opened. The renderer still runs, paced by the clock, because the game waits on
     * its voices' progress. */
    int off = getenv("MKW_NO_AUDIO") && *getenv("MKW_NO_AUDIO") == '1';
    unsigned grain = off ? 0 : host_audio_open();   /* frames per host_audio_output call; 0: no device */
    rt_log("aud: mixer thread started, %s", grain ? "system audio output" : off ? "audio output off (MKW_NO_AUDIO / noaudio.txt), clock-paced"
                                                                                 : "no audio device (clock-paced)");
    Wav wav = {0};
    const char *path = getenv("MKW_AUDIO_WAV");
    if (path && *path) {
        wav.f = fopen(path, "wb");
        if (wav.f) wav_header(&wav);
        rt_log("aud: writing the mix to %s%s", path, wav.f ? "" : " (cannot open)");
    }
    enum { FIFO = 4096 };
    static int16_t fifo[FIFO * 2];
    unsigned fill = 0;
    uint64_t next = host_ticks_ns(), last_log = next, frames = 0, flushed = 0;
    float peak = 0;
    for (;;) {
        if (grain && grain <= FIFO - FRAME) {
            while (fill < grain) { render_all(fifo + 2 * fill, &peak); fill += FRAME; frames++; }
            host_audio_output(fifo);
            if (wav.f) { fwrite(fifo, 4, grain, wav.f); wav.bytes += grain * 4ull; }
            memmove(fifo, fifo + 2 * grain, (fill - grain) * 4ull);
            fill -= grain;
        } else {
            next += (uint64_t)FRAME * 1000000000ull / 48000;
            uint64_t now = host_ticks_ns();
            if (next > now) host_sleep_ns(next - now);
            else if (now - next > 100000000ull) next = now;   /* fell behind by > 100 ms: do not catch up */
            render_all(fifo, &peak);
            frames++;
            if (wav.f) { fwrite(fifo, 4, FRAME, wav.f); wav.bytes += FRAME * 4ull; }
        }
        if (wav.f && frames - flushed >= 200) { wav_header(&wav); fflush(wav.f); flushed = frames; }
        uint64_t now = host_ticks_ns();
        if (now - last_log >= 10000000000ull) {
            uint32_t voices = 0, underruns = 0;
            uint64_t ns = 0;
            pthread_mutex_lock(&list_lock);
            for (int i = 0; i < nrenderers; i++) {
                voices += renderers[i]->stat_voices; underruns += renderers[i]->stat_underruns; ns += renderers[i]->stat_ns;
                renderers[i]->stat_voices = renderers[i]->stat_underruns = 0;
                renderers[i]->stat_ns = 0;
            }
            pthread_mutex_unlock(&list_lock);
            rt_log("aud: %llu frames, %.1f voices per frame, %u voice underruns, peak %.0f, mixing %.2f%% of a core in the last 10 s",
                   (unsigned long long)frames, (double)voices / 2000.0, underruns, peak, (double)ns / 1e8);
            if (debug_bits() & 8) for (int i = 0; i < nrenderers; i++) log_voices(renderers[i]);
            peak = 0;
            last_log = now;
        }
    }
    return 0;
}

AudioRenderer *audren_open(const uint32_t *params, int nparams, KEvent *frame) {
    uint32_t p[11] = {48000, FRAME, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < nparams && i < 11; i++) p[i] = params[i];
    AudioRenderer *r = calloc(1, sizeof *r);
    pthread_mutex_init(&r->lock, 0);
    r->frame = frame;
    r->rate = p[0];
    r->samples = p[1];
    r->nmix_buffers = p[2];
    r->nmixes = p[3] + 1;
    if (r->nmixes > 64) r->nmixes = 64;
    r->nvoices = p[4];
    r->nsinks = p[5];
    r->neffects = p[6];
    r->nsplitters = p[9];
    r->nsplitter_dests = p[10];
    if (r->rate != 48000 || r->samples != FRAME)
        rt_log("aud: renderer at %u Hz / %u samples: only 48000 / %u is rendered right (output will be wrong)", r->rate, r->samples, FRAME);
    r->voices = calloc(r->nvoices ? r->nvoices : 1, sizeof *r->voices);
    for (uint32_t i = 0; i < r->nvoices; i++) voice_reset(&r->voices[i]);
    r->res = calloc(r->nvoices ? r->nvoices : 1, sizeof *r->res);
    r->mixes = calloc(r->nmixes, sizeof *r->mixes);
    r->effects = calloc(r->neffects ? r->neffects : 1, sizeof *r->effects);
    r->splitters = calloc(r->nsplitters ? r->nsplitters : 1, sizeof *r->splitters);
    r->dests = calloc(r->nsplitter_dests ? r->nsplitter_dests : 1, sizeof *r->dests);
    r->sinks = calloc(r->nsinks ? r->nsinks : 1, sizeof *r->sinks);
    for (uint32_t i = 0; i < r->nmixes; i++) r->mixes[i].dest_mix = UNUSED_MIX, r->mixes[i].dest_splitter = ~0u;
    pthread_mutex_lock(&list_lock);
    int first = nrenderers == 0;
    if (nrenderers < 4) renderers[nrenderers++] = r;
    else rt_log("aud: more than 4 renderers: this one is not played");
    pthread_mutex_unlock(&list_lock);
    if (first) {
        pthread_t t;
        pthread_create(&t, 0, audio_thread, 0);
        pthread_detach(t);
    }
    return r;
}

void audren_set_started(AudioRenderer *r, int started) {
    pthread_mutex_lock(&r->lock);
    r->started = started;
    pthread_mutex_unlock(&r->lock);
}

int audren_started(AudioRenderer *r) { return r->started; }
