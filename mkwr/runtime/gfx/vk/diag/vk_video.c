// MKW_VIDEO=<fps>[:<width>]: a video of what the player sees, cheap enough to leave on during play. Ours (D-079).
//
// Each present whose time falls on a new tick of the video clock (1/fps; a present at most per tick, the nearest)
// also blits the finished swapchain image down on the GPU (halving blits while the ratio is above two, then one to
// <width> x the picture's aspect: a box-like filter, no aliasing from 4K) and copies it into a slot of a small
// host-visible ring, in the same submission as the present (no wait). The slot is handed to the writer thread when
// that submission's fence has been waited for by a later present (frame N+2 with two fence slots). The writer (below
// normal priority, MKW_VIDEO_PRIO=lowest|below|normal) encodes it as JPEG (vk_jpeg.c, YCbCr 4:2:0) into a send queue
// (MKW_VIDEO_SENDBUF_MB, 16) that a sender thread (above normal, little CPU) hands to the socket (D-092). The ring full
// (the writer behind) or the queue full (the network behind) drops the frame, each counted, and the stream repeats the
// one before at that tick, so the video keeps real time and the game never waits.
//
//   MKW_VIDEO=30:1280          30 frames a second, 1280 wide (default width 1280)
//   MKW_VIDEO_FRAMES=a-b       presents a to b (counted from the first); or <Node>+<s0>-<s1>: s0 to s1 seconds after
//                              the sequence node first starts (needs MKW_SEQ_WATCH=1), e.g. ReadyRace+0-60
//   MKW_VIDEO_OUT=tcp:<ip>:<port>   stream to a listener (tools/ps5/record-video.sh: nc on the Mac); else a file path
//                              (default video.mkwv): kept in memory up to MKW_VIDEO_MEM_MB (default 160), written when
//                              the range ends (the console's storage takes ~1.5 MiB/s during play)
//   MKW_VIDEO_Q=80             JPEG quality;  MKW_VIDEO_RING=4 (2..8) ring slots
//   MKW_VIDEO_AUDIO=1          also the mixed audio (the PS5's stream, ps5_sdl.c), 48 kHz S16 stereo (5.1 folded down)
//
// The stream (little-endian; tools/ps5/video_demux.py turns it into an mp4): a header "MKWV", u32 version 1, width,
// height, fps, audio rate (0: none), audio channels, 0; then packets {u32 type, u32 bytes, u64 stamp, payload}:
// 1 a JPEG frame (stamp: its tick), 2 audio (stamp: index of its first sample), 3 audio start (stamp: ns from tick 0
// to sample 0, signed), 4 end (payload: the statistics line). Log: "video: ..." lines, with frames dropped.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "vk.h"
#include "vk_jpeg.h"
#include "vk_video.h"
#include "platform/platform.h"

#if !defined(_WIN32)
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#define VV_TCP 1
#endif

#define RING_MAX 8
#define CHAIN_MAX 6
enum { B_FREE, B_GPU, B_READY, B_ENC };
enum { PK_VIDEO = 1, PK_AUDIO = 2, PK_ASTART = 3, PK_END = 4 };

static PlatMutex g_cfg = PLAT_MUTEX_INIT;
static int g_on = -1;   // -1 not read yet, 0 off, 1 on

static struct {
    // settings
    int fps, width, q, ring, audio, prio, send_prio;
    uint64_t q_bytes;           // MKW_VIDEO_SENDBUF_MB
    uint64_t lo, hi;            // presents, or ns after the node started (by_node)
    int by_node;
    char node[48];
    char out[256];
    uint64_t mem_cap;
    // present thread
    int failed, started, finished;
    uint64_t t0, period;
    int64_t last_tick;
    VkFormat fmt;
    uint32_t sw, sh, w, h;      // source and video size
    int nimg;
    VkImage img[CHAIN_MAX];
    VmaAllocation img_alloc[CHAIN_MAX];
    uint32_t iw[CHAIN_MAX], ih[CHAIN_MAX];
    VkBuffer buf;
    VmaAllocation buf_alloc;
    uint8_t *ptr;
    VkDeviceSize slot_bytes;
    int bgra;
    uint64_t captured, dropped, presents_in;
    // shared (m)
    PlatMutex m;
    PlatCond c;
    int state[RING_MAX], fslot[RING_MAX];
    int64_t tick[RING_MAX];
    uint64_t ready_ns[RING_MAX];   // when the slot became READY (the writer's wake-up latency)
    int ending;
    uint64_t ending_ns;
    PlatThread *th, *sender;
} V;

static volatile uint64_t g_node_ns;   // when MKW_VIDEO_FRAMES's node first started

// ---- audio: a ring of grains from the audio thread (single producer, the writer the consumer)
#define A_SLOTS 512
#define A_GRAIN 256
typedef struct { int16_t pcm[2 * A_GRAIN]; uint32_t n; uint64_t stamp; } AGrain;
static AGrain *a_ring;
static volatile uint32_t a_head, a_tail;
static volatile int a_on;
static uint64_t a_samples, a_lost;     // producer's
static volatile uint64_t a_t0;         // when the first grain came (0 before)

static int parse_frames(const char *e) {
    if (!e || !*e) { V.lo = 0, V.hi = UINT64_MAX; return 1; }
    unsigned long long a, b;
    if (e[0] >= '0' && e[0] <= '9') {
        if (sscanf(e, "%llu-%llu", &a, &b) != 2 || b < a) return 0;
        V.lo = a, V.hi = b;
        return 1;
    }
    const char *plus = strchr(e, '+');
    double s0, s1;
    if (!plus || plus == e || (size_t)(plus - e) >= sizeof V.node || sscanf(plus + 1, "%lf-%lf", &s0, &s1) != 2 || s1 < s0 ||
        s0 < 0)
        return 0;
    memcpy(V.node, e, (size_t)(plus - e));
    V.node[plus - e] = 0;
    V.by_node = 1, V.lo = (uint64_t)(s0 * 1e9), V.hi = (uint64_t)(s1 * 1e9);
    return 1;
}

static int read_settings(void) {
    const char *e = cfg_get("MKW_VIDEO");
    if (!e || !*e || !strcmp(e, "0")) return 0;
    int fps = 0, width = 1280;
    if (sscanf(e, "%d:%d", &fps, &width) < 1 || fps < 1 || fps > 120 || width < 64 || width > 3840) {
        rt_log("video: MKW_VIDEO=%s: want <fps>[:<width>]; off", e);
        return 0;
    }
    V.fps = fps, V.width = width & ~1;
    if (!parse_frames(cfg_get("MKW_VIDEO_FRAMES"))) {
        rt_log("video: MKW_VIDEO_FRAMES=%s: want a-b or <Node>+<s0>-<s1>; off", cfg_get("MKW_VIDEO_FRAMES"));
        return 0;
    }
    const char *q = cfg_get("MKW_VIDEO_Q"), *r = cfg_get("MKW_VIDEO_RING"), *mb = cfg_get("MKW_VIDEO_MEM_MB"),
               *o = cfg_get("MKW_VIDEO_OUT"), *au = cfg_get("MKW_VIDEO_AUDIO");
    V.q = q ? atoi(q) : 80;
    V.ring = r ? atoi(r) : 4;
    if (V.ring < 2) V.ring = 2;
    if (V.ring > RING_MAX) V.ring = RING_MAX;
    V.mem_cap = (uint64_t)(mb ? atoi(mb) : 160) << 20;
    snprintf(V.out, sizeof V.out, "%s", o && *o ? o : "video.mkwv");
    V.audio = au && strcmp(au, "0") != 0;
    const char *pr = cfg_get("MKW_VIDEO_PRIO"), *sb = cfg_get("MKW_VIDEO_SENDBUF_MB");
    V.prio = !pr || !*pr || !strcmp(pr, "below") ? PLAT_PRIO_BELOW_NORMAL : !strcmp(pr, "lowest") ? PLAT_PRIO_LOWEST
                                                                                                  : PLAT_PRIO_NORMAL;
    V.send_prio = PLAT_PRIO_ABOVE_NORMAL;
    V.q_bytes = (uint64_t)(sb && atoi(sb) > 0 ? atoi(sb) : 16) << 20;
    V.period = 1000000000ull / (uint64_t)fps;
    V.last_tick = -1;
    plat_mutex_init(&V.m);
    plat_cond_init(&V.c);
    if (V.audio && !(a_ring = calloc(A_SLOTS, sizeof *a_ring))) V.audio = 0;
    rt_log("video: %d fps, %d wide, quality %d, ring %d, frames %s, to %s%s", fps, V.width, V.q, V.ring,
           cfg_get("MKW_VIDEO_FRAMES") ? cfg_get("MKW_VIDEO_FRAMES") : "all", V.out, V.audio ? ", with audio" : "");
    return 1;
}

static int enabled(void) {
    int s = __atomic_load_n(&g_on, __ATOMIC_ACQUIRE);
    if (s >= 0) return s;
    plat_mutex_lock(&g_cfg);
    if (g_on < 0) __atomic_store_n(&g_on, read_settings(), __ATOMIC_RELEASE);
    plat_mutex_unlock(&g_cfg);
    return g_on;
}

void vk_video_phase(const char *node) {
    if (enabled() <= 0 || !V.by_node || g_node_ns || strcmp(node, V.node)) return;
    __atomic_store_n(&g_node_ns, plat_now_ns(), __ATOMIC_RELEASE);
    rt_log("video: %s started: recording %.1f to %.1f s after it", node, V.lo / 1e9, V.hi / 1e9);
}

void vk_video_audio(const float *buf, int nch, unsigned frames) {
    if (!__atomic_load_n(&a_on, __ATOMIC_ACQUIRE) || (nch != 2 && nch != 6)) return;
    if (frames > A_GRAIN) frames = A_GRAIN;
    uint64_t stamp = a_samples;
    a_samples += frames;
    if (!a_t0) __atomic_store_n(&a_t0, plat_now_ns(), __ATOMIC_RELEASE);
    uint32_t head = a_head, tail = __atomic_load_n(&a_tail, __ATOMIC_ACQUIRE);
    if (head - tail >= A_SLOTS) { a_lost += frames; return; }
    AGrain *g = &a_ring[head % A_SLOTS];
    for (unsigned i = 0; i < frames; i++) {
        const float *x = buf + (size_t)nch * i;
        float l = x[0], r = x[1];
        if (nch == 6) l = 0.7071f * (x[0] + 0.7071f * x[2] + 0.7071f * x[4]), r = 0.7071f * (x[1] + 0.7071f * x[2] + 0.7071f * x[5]);
        l = l > 1 ? 1 : l < -1 ? -1 : l;
        r = r > 1 ? 1 : r < -1 ? -1 : r;
        g->pcm[2 * i] = (int16_t)(l * 32767.0f), g->pcm[2 * i + 1] = (int16_t)(r * 32767.0f);
    }
    g->n = frames, g->stamp = stamp;
    __atomic_store_n(&a_head, head + 1, __ATOMIC_RELEASE);
}

// ---- the sink: a TCP connection or memory written to a file at the end (sender thread only)
static int s_fd = -1, s_broken;
static volatile int s_up;   // the encoder may queue: connected (TCP) or always (file)
static uint64_t s_bytes, s_next_try;
static uint8_t **s_chunk;
static size_t s_nchunk, s_last_fill;
#define CHUNK (4u << 20)
static int s_tcp;
static uint32_t s_ip;
static int s_port;

static int sink_setup(void) {
    unsigned a, b, c, d, port;
    if (!strncmp(V.out, "tcp:", 4)) {
#ifdef VV_TCP
        if (sscanf(V.out + 4, "%u.%u.%u.%u:%u", &a, &b, &c, &d, &port) != 5 || a > 255 || b > 255 || c > 255 || d > 255 ||
            !port || port > 65535) {
            rt_log("video: MKW_VIDEO_OUT=%s: want tcp:<a.b.c.d>:<port>", V.out);
            return 0;
        }
        s_tcp = 1, s_ip = a << 24 | b << 16 | c << 8 | d, s_port = (int)port;
        return 1;
#else
        rt_log("video: no TCP on this platform");
        return 0;
#endif
    }
    s_up = 1;
    return 1;
}

#ifdef VV_TCP
static void tcp_connect(void) {
    uint64_t now = plat_now_ns();
    if (s_fd >= 0 || s_broken || now < s_next_try) return;
    s_next_try = now + 2000000000ull;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { rt_log("video: socket() failed"); s_broken = 1; return; }
    int one = 1, sz = 4 << 20, got = 0;
    socklen_t gl = sizeof got;
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    (void)one;
    for (; sz >= 64 << 10 && setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz) != 0; sz /= 2) {}
    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &got, &gl);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = (uint16_t)((s_port >> 8) | ((s_port & 0xff) << 8));
    uint8_t *ip = (uint8_t *)&sa.sin_addr;
    ip[0] = (uint8_t)(s_ip >> 24), ip[1] = (uint8_t)(s_ip >> 16), ip[2] = (uint8_t)(s_ip >> 8), ip[3] = (uint8_t)s_ip;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        static int said;
        if (said++ < 3) rt_log("video: connect to %s failed (retrying every 2 s)", V.out + 4);
        close(fd);
        return;
    }
    s_fd = fd;
    __atomic_store_n(&s_up, 1, __ATOMIC_RELEASE);
    rt_log("video: connected to %s (send buffer %d KB)", V.out + 4, got >> 10);
}
#endif

static void sink_write(const void *p, size_t n) {
    if (s_broken) return;
    if (s_tcp) {
#ifdef VV_TCP
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        const uint8_t *q = p;
        while (n && s_fd >= 0) {
            ssize_t k = send(s_fd, q, n, flags);
            if (k <= 0) {
                rt_log("video: the connection broke after %llu bytes: no more video", (unsigned long long)s_bytes);
                close(s_fd), s_fd = -1, s_broken = 1;
                __atomic_store_n(&s_up, 0, __ATOMIC_RELEASE);
                return;
            }
            q += k, n -= (size_t)k, s_bytes += (uint64_t)k;
        }
#endif
        return;
    }
    if (s_bytes + n > V.mem_cap) {
        rt_log("video: MKW_VIDEO_MEM_MB full (%llu MB): recording ends", (unsigned long long)(V.mem_cap >> 20));
        s_broken = 1;
        __atomic_store_n(&s_up, 0, __ATOMIC_RELEASE);
        plat_mutex_lock(&V.m);
        if (!V.ending) V.ending = 1, V.ending_ns = plat_now_ns();
        plat_mutex_unlock(&V.m);
        return;
    }
    const uint8_t *q = p;
    while (n) {
        if (!s_nchunk || s_last_fill == CHUNK) {
            uint8_t **nc = realloc(s_chunk, (s_nchunk + 1) * sizeof *nc);
            uint8_t *c = nc ? malloc(CHUNK) : NULL;
            if (!c) { rt_log("video: out of memory: recording ends"); s_broken = 1; if (nc) s_chunk = nc; return; }
            s_chunk = nc, s_chunk[s_nchunk++] = c, s_last_fill = 0;
        }
        size_t k = CHUNK - s_last_fill < n ? CHUNK - s_last_fill : n;
        memcpy(s_chunk[s_nchunk - 1] + s_last_fill, q, k);
        s_last_fill += k, q += k, n -= k, s_bytes += k;
    }
}

static void sink_close(void) {
    if (s_tcp) {
#ifdef VV_TCP
        if (s_fd >= 0) close(s_fd), s_fd = -1;
#endif
        return;
    }
    if (!s_nchunk) return;
    uint64_t t = plat_now_ns();
    FILE *f = fopen(V.out, "wb");
    size_t done = 0;
    for (size_t i = 0; i < s_nchunk; i++) {
        size_t n = i + 1 == s_nchunk ? s_last_fill : CHUNK;
        if (f) done += fwrite(s_chunk[i], 1, n, f);
        free(s_chunk[i]);
    }
    free(s_chunk), s_chunk = NULL, s_nchunk = 0;
    if (f) fclose(f);
    rt_log("video: %s: %llu of %llu bytes written in %.1f s", V.out, (unsigned long long)done, (unsigned long long)s_bytes,
           (plat_now_ns() - t) / 1e9);
}

// ---- the send queue (D-092): the writer puts whole packets in, the sender thread hands bytes to the sink. Before it
// the writer sent each frame itself: a send() that blocked (a socket buffer refilled a piece at a time by a thread at
// the lowest priority) held up the encoding, the ring stayed full and only ~1 frame in 22 got through (runs title1,
// fl1: ~0.2 MB/s). Now a slow network drops packets here, counted, and never holds the ring.
static uint8_t *q_buf;
static uint64_t q_cap;
static volatile uint64_t q_head, q_tail;   // bytes put (writer), bytes taken (sender)
static volatile int q_closed;
static PlatMutex q_m = PLAT_MUTEX_INIT;
static PlatCond q_c = PLAT_COND_INIT;
static uint64_t q_drop_frames, q_drop_samples, q_max;   // writer's
static volatile uint64_t snd_ns, snd_max_ns, snd_bytes;  // sender's (read by the writer's reports)

static void q_copy(const void *p, size_t n, uint64_t at) {
    size_t off = (size_t)(at % q_cap), k = q_cap - off < n ? (size_t)(q_cap - off) : n;
    memcpy(q_buf + off, p, k);
    if (k < n) memcpy(q_buf, (const uint8_t *)p + k, n - k);
}

static int packet(uint32_t type, const void *p, uint32_t n, uint64_t stamp) {   // 0: no room, dropped
    uint64_t head = q_head, used = head - __atomic_load_n(&q_tail, __ATOMIC_ACQUIRE);
    if (used + 16 + n > q_cap) return 0;
    uint8_t h[16];
    memcpy(h, &type, 4), memcpy(h + 4, &n, 4), memcpy(h + 8, &stamp, 8);   // little-endian hosts only
    q_copy(h, 16, head);
    if (n) q_copy(p, n, head + 16);
    if (used + 16 + n > q_max) q_max = used + 16 + n;
    __atomic_store_n(&q_head, head + 16 + n, __ATOMIC_RELEASE);
    plat_mutex_lock(&q_m);
    plat_cond_signal(&q_c);
    plat_mutex_unlock(&q_m);
    return 1;
}

static int q_raw(const void *p, uint32_t n) {   // the stream header
    uint64_t head = q_head;
    if (head - __atomic_load_n(&q_tail, __ATOMIC_ACQUIRE) + n > q_cap) return 0;
    q_copy(p, n, head);
    __atomic_store_n(&q_head, head + n, __ATOMIC_RELEASE);
    return 1;
}

static void sender_main(void *arg) {
    (void)arg;
    plat_thread_priority(V.send_prio);   // little CPU, mostly asleep in send(): it must run when the socket has room
    for (;;) {
#ifdef VV_TCP
        if (s_tcp) tcp_connect();
#endif
        uint64_t tail = q_tail, head = __atomic_load_n(&q_head, __ATOMIC_ACQUIRE);
        if (head == tail) {
            if (__atomic_load_n(&q_closed, __ATOMIC_ACQUIRE)) {
                if (__atomic_load_n(&q_head, __ATOMIC_ACQUIRE) == tail) break;
                continue;
            }
            plat_mutex_lock(&q_m);
            if (q_head == q_tail && !q_closed) plat_cond_wait_ns(&q_c, &q_m, 20000000ull);
            plat_mutex_unlock(&q_m);
            continue;
        }
        size_t off = (size_t)(tail % q_cap), n = (size_t)(head - tail);
        if (n > q_cap - off) n = (size_t)(q_cap - off);
        if (n > (1u << 20)) n = 1u << 20;
        uint64_t t = plat_now_ns();
        sink_write(q_buf + off, n);
        t = plat_now_ns() - t;
        snd_ns += t, snd_bytes += n;
        if (t > snd_max_ns) snd_max_ns = t;
        __atomic_store_n(&q_tail, tail + n, __ATOMIC_RELEASE);
    }
    sink_close();
}

// ---- the writer thread: encodes the ring's frames in tick order, queues them and the audio
static void writer_main(void *arg) {
    (void)arg;
    plat_thread_priority(V.prio);
    JpegEnc enc;
    jpeg_init(&enc, V.q);
    size_t cap = (size_t)V.w * V.h * 2 + 8192;
    uint8_t *jpg = malloc(cap);
    int header = 0, astart = 0;
    uint64_t enc_ns = 0, encoded = 0, unsent = 0, jbytes = 0, last_report = 0, lat_ns = 0, lat_max = 0, t_start = plat_now_ns();
    for (;;) {
        plat_mutex_lock(&V.m);
        int b = -1;
        for (;;) {
            for (int i = 0; i < V.ring; i++)
                if (V.state[i] == B_READY && (b < 0 || V.tick[i] < V.tick[b])) b = i;
            int busy = 0;
            for (int i = 0; i < V.ring; i++) busy |= V.state[i] == B_GPU;
            if (b >= 0 || (V.ending && (!busy || plat_now_ns() - V.ending_ns > 2000000000ull))) break;
            if (!plat_cond_wait_ns(&V.c, &V.m, 20000000ull) || a_head != a_tail) break;   // 20 ms: audio
        }
        uint64_t now = plat_now_ns(), lat = 0;
        if (b >= 0) V.state[b] = B_ENC, lat = now - V.ready_ns[b];
        int busy = 0;
        for (int i = 0; i < V.ring; i++) busy |= V.state[i] == B_GPU || V.state[i] == B_READY;
        int finish = b < 0 && V.ending && (!busy || now - V.ending_ns > 2000000000ull);
        plat_mutex_unlock(&V.m);

        int up = __atomic_load_n(&s_up, __ATOMIC_ACQUIRE);
        if (!header && up) {
            uint32_t hd[8] = {0x56574b4d /* "MKWV" */, 1, V.w, V.h, (uint32_t)V.fps, V.audio ? 48000u : 0u, 2, 0};
            header = q_raw(hd, sizeof hd);
        }
        if (b >= 0) {
            lat_ns += lat;
            if (lat > lat_max) lat_max = lat;
            if (header && up && jpg) {
                uint64_t t = plat_now_ns();
                vmaInvalidateAllocation(vk_ctx()->vma, V.buf_alloc, V.slot_bytes * (VkDeviceSize)b, V.slot_bytes);
                size_t n = jpeg_encode(&enc, V.ptr + V.slot_bytes * (VkDeviceSize)b, (int)V.w, (int)V.h, 4ull * V.w,
                                       V.bgra, jpg, cap);
                enc_ns += plat_now_ns() - t;
                plat_mutex_lock(&V.m);
                V.state[b] = B_FREE;
                int64_t tick = V.tick[b];
                plat_mutex_unlock(&V.m);
                if (n && packet(PK_VIDEO, jpg, (uint32_t)n, (uint64_t)tick)) encoded++, jbytes += n;
                else if (n) q_drop_frames++;
            } else {
                plat_mutex_lock(&V.m);
                V.state[b] = B_FREE;
                plat_mutex_unlock(&V.m);
                unsent++;
            }
        }
        if (V.audio) {   // whatever the audio thread has handed over
            if (!astart && a_t0 && header) astart = packet(PK_ASTART, NULL, 0, (uint64_t)(int64_t)(a_t0 - V.t0));
            uint32_t head = __atomic_load_n(&a_head, __ATOMIC_ACQUIRE);
            for (uint32_t t = a_tail; t != head; t++) {
                AGrain *g = &a_ring[t % A_SLOTS];
                if (!header || !packet(PK_AUDIO, g->pcm, g->n * 4, g->stamp)) q_drop_samples += g->n;
                __atomic_store_n(&a_tail, t + 1, __ATOMIC_RELEASE);
            }
        }
        uint64_t done = encoded + q_drop_frames + unsent;
        if (done && (done - last_report >= 900 || finish)) {
            last_report = done;
            double secs = (plat_now_ns() - t_start) / 1e9;
            rt_log("video: %llu frames queued (%.0f KB each, %.1f ms to encode, ready to encode %.1f ms mean %.1f max), "
                   "%llu dropped (ring full), %llu dropped (network behind), %llu unsent; network %.2f MB/s, send() "
                   "%.0f ms max, queue %.1f MB max",
                   (unsigned long long)encoded, encoded ? jbytes / 1024.0 / (double)encoded : 0.0,
                   encoded ? enc_ns / 1e6 / (double)encoded : 0.0, lat_ns / 1e6 / (double)(done ? done : 1), lat_max / 1e6,
                   (unsigned long long)__atomic_load_n(&V.dropped, __ATOMIC_RELAXED), (unsigned long long)q_drop_frames,
                   (unsigned long long)unsent, secs > 0 ? snd_bytes / 1048576.0 / secs : 0.0, snd_max_ns / 1e6,
                   q_max / 1048576.0);
        }
        if (finish) {
            char line[360];
            snprintf(line, sizeof line,
                     "video: end: %llu presents in range, %llu captured, %llu dropped (ring full), %llu sent (%.1f MB, "
                     "%.0f KB a frame, %.1f ms to encode), %llu dropped (network behind), %llu unsent, %llu audio samples "
                     "lost",
                     (unsigned long long)V.presents_in, (unsigned long long)V.captured,
                     (unsigned long long)__atomic_load_n(&V.dropped, __ATOMIC_RELAXED), (unsigned long long)encoded,
                     jbytes / 1048576.0, encoded ? jbytes / 1024.0 / (double)encoded : 0.0,
                     encoded ? enc_ns / 1e6 / (double)encoded : 0.0, (unsigned long long)q_drop_frames,
                     (unsigned long long)unsent, (unsigned long long)(a_lost + q_drop_samples));
            if (header)   // the end packet waits up to 2 s for room
                for (int i = 0; i < 100 && !packet(PK_END, line, (uint32_t)strlen(line), 0); i++) plat_wait_ns(20000000ull);
            rt_log("%s", line);
            __atomic_store_n(&q_closed, 1, __ATOMIC_RELEASE);
            plat_mutex_lock(&q_m);
            plat_cond_signal(&q_c);
            plat_mutex_unlock(&q_m);
            break;
        }
    }
    free(jpg);
}

// ---- present thread
static void end_capture(const char *why) {
    if (V.finished) return;
    V.finished = 1;
    __atomic_store_n(&a_on, 0, __ATOMIC_RELEASE);
    rt_log("video: recording ends (%s)", why);
    if (!V.th) return;
    plat_mutex_lock(&V.m);
    V.ending = 1, V.ending_ns = plat_now_ns();
    plat_cond_signal(&V.c);
    plat_mutex_unlock(&V.m);
}

static int make_resources(VkFormat fmt, uint32_t sw, uint32_t sh) {
    VkCtx *c = vk_ctx();
    V.fmt = fmt, V.sw = sw, V.sh = sh;
    V.bgra = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (!V.bgra && fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_R8G8B8A8_SRGB) {
        rt_log("video: swapchain format %d is not 8-bit RGBA or BGRA: off", (int)fmt);
        return 0;
    }
    V.w = (uint32_t)V.width < sw ? (uint32_t)V.width : sw & ~1u;
    V.h = (uint32_t)(((uint64_t)V.w * sh + sw) / sw) & ~1u;   // the picture's aspect, even
    uint32_t cw = sw, ch = sh;
    while (V.nimg < CHAIN_MAX - 1 && cw > 2 * V.w) cw /= 2, ch /= 2, V.iw[V.nimg] = cw, V.ih[V.nimg] = ch, V.nimg++;
    V.iw[V.nimg] = V.w, V.ih[V.nimg] = V.h, V.nimg++;
    for (int i = 0; i < V.nimg; i++) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                                .extent = {V.iw[i], V.ih[i], 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ci, &ai, &V.img[i], &V.img_alloc[i], NULL) != VK_SUCCESS) {
            rt_log("video: no %ux%u image: off", V.iw[i], V.ih[i]);
            return 0;
        }
    }
    V.slot_bytes = (VkDeviceSize)V.w * V.h * 4;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = V.slot_bytes * (VkDeviceSize)V.ring,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(c->vma, &bi, &ai, &V.buf, &V.buf_alloc, &info) != VK_SUCCESS || !info.pMappedData) {
        rt_log("video: no host-visible ring of %llu MB: off", (unsigned long long)(bi.size >> 20));
        return 0;
    }
    V.ptr = info.pMappedData;
    VkMemoryPropertyFlags mp = 0;
    vmaGetAllocationMemoryProperties(c->vma, V.buf_alloc, &mp);
    rt_log("video: %ux%u -> %ux%u in %d blits, ring %d x %.1f MB (%s)", sw, sh, V.w, V.h, V.nimg, V.ring,
           V.slot_bytes / 1048576.0, mp & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "host cached" : "NOT host cached: slow reads");
    if (!sink_setup()) return 0;
    q_cap = V.q_bytes;
    if (!(q_buf = malloc(q_cap))) { rt_log("video: no %llu MB send queue: off", (unsigned long long)(q_cap >> 20)); return 0; }
    V.sender = plat_thread_new(sender_main, NULL, "video send");
    V.th = V.sender ? plat_thread_new(writer_main, NULL, "video") : NULL;
    if (!V.th) { rt_log("video: no writer thread: off"); return 0; }
    return 1;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0,
                    VkAccessFlags2 a0, VkAccessFlags2 a1) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = s0, .srcAccessMask = a0,
                               .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = a1, .oldLayout = from,
                               .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

void vk_video_fence_done(unsigned slot) {
    if (g_on <= 0 || !V.buf) return;
    int any = 0;
    plat_mutex_lock(&V.m);
    for (int i = 0; i < V.ring; i++)
        if (V.state[i] == B_GPU && V.fslot[i] == (int)slot) V.state[i] = B_READY, V.ready_ns[i] = plat_now_ns(), any = 1;
    if (any) plat_cond_signal(&V.c);
    plat_mutex_unlock(&V.m);
}

void vk_video_record(VkCommandBuffer cb, VkImage img, VkFormat fmt, uint32_t w, uint32_t h, unsigned slot, uint64_t frame,
                     VkImageLayout *layout, VkPipelineStageFlags2 *stage, VkAccessFlags2 *write) {
    if (enabled() <= 0 || V.failed || V.finished) return;
    uint64_t now = plat_now_ns();
    if (V.by_node) {
        uint64_t n0 = __atomic_load_n(&g_node_ns, __ATOMIC_ACQUIRE);
        if (!n0 || now - n0 < V.lo) return;
        if (now - n0 > V.hi) { end_capture("the range's end"); return; }
    } else {
        if (frame < V.lo) return;
        if (frame > V.hi) { end_capture("the range's end"); return; }
    }
    if (!V.buf) {
        if (!make_resources(fmt, w, h)) { V.failed = 1; return; }
    } else if (fmt != V.fmt || w != V.sw || h != V.sh) {
        end_capture("the swapchain changed");
        return;
    }
    V.presents_in++;
    if (!V.started) {
        V.started = 1, V.t0 = now;
        if (V.audio) __atomic_store_n(&a_on, 1, __ATOMIC_RELEASE);
        rt_log("video: recording starts at present %llu", (unsigned long long)frame);
    }
    int64_t tick = (int64_t)((now - V.t0 + V.period / 2) / V.period);
    if (tick <= V.last_tick) return;
    V.last_tick = tick;
    int b = -1;
    plat_mutex_lock(&V.m);
    for (int i = 0; i < V.ring && b < 0; i++)
        if (V.state[i] == B_FREE) b = i;
    if (b >= 0) V.state[b] = B_GPU, V.fslot[b] = (int)slot, V.tick[b] = tick;
    plat_mutex_unlock(&V.m);
    if (b < 0) { __atomic_add_fetch(&V.dropped, 1, __ATOMIC_RELAXED); return; }
    V.captured++;

    if (*layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL || *write)
        barrier(cb, img, *layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *stage, *write, VK_ACCESS_2_TRANSFER_READ_BIT);
    *layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT, *write = 0;
    VkImage src = img;
    uint32_t sw = w, sh = h;
    for (int i = 0; i < V.nimg; i++) {
        barrier(cb, V.img[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                0, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int)sw, (int)sh, 1}},
                         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .dstOffsets = {{0, 0, 0}, {(int)V.iw[i], (int)V.ih[i], 1}}};
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.img[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r,
                       VK_FILTER_LINEAR);
        barrier(cb, V.img[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        src = V.img[i], sw = V.iw[i], sh = V.ih[i];
    }
    VkBufferImageCopy bc = {.bufferOffset = V.slot_bytes * (VkDeviceSize)b, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {V.w, V.h, 1}};
    vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.buf, 1, &bc);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
}
