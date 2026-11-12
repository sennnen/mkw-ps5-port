// MKW_GPU_PROFILE=1: where the GPU's time goes, by group, at the replay configuration that runs (MKW_REPLAY_PAR
// included, unlike MKW_PASS_TIMING, which makes the replay serial). Each render pass, dispatch, task/mesh draw as
// compute, copy or clear, ASTC decode and the present's scaling gets two GPU timestamps (ALL_COMMANDS: written when the
// work recorded before them is done), so an interval is the time from the end of the work before to the end of its
// own, the barriers in front of it included. Intervals do not overlap and their sum is the GPU's busy time in them;
// what is not in any (waits for the next part of a submission, the idle GPU) is left out, so the game's own frame GPU
// time (the "dynres:" line, game.c) minus the sum is that rest.
//
// Groups: a pass with no colour target is "shadow" when it is layered or square and 1024 or more, else "depth"; a pass
// with colour is "full" when its area is at least 3/4 of the largest coloured pass seen, "half" at 1/5 or more,
// "small" below; "compute" the game's dispatches, "mesh" a task/mesh draw's compute passes (MKW_MESH_COMPUTE; the draw
// that follows counts in its pass), "copy" copies and clears outside or inside passes, "astc" the decoder
// (vk_astc_record), "present" the scaling of the present (FSR or the blit, gfx_present.c). A line every 5 s:
// "gpu: ms a frame: ..." with each group's ms and count a frame.
//
// Cost when on: two timestamps an interval (~250 a race frame) and one query read per interval on the present
// thread; the slots are reset on the host after each read (hostQueryReset). Off, one branch per hook.
// A chunk recorded twice (MKW_REPLAY_PAR) leaves the first recording's intervals unwritten: they are dropped when their
// fence is done; an interval without a fence (ASTC, present) is dropped when it is still unwritten 240 presents later.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"

#define GP_PAIRS 8192   // intervals in flight (two query slots each)
#define GP_AGE 240      // presents an interval without a fence may stay unwritten

static const char *const gp_name[VK_GP_N] = {"shadow", "depth", "full", "half", "small", "compute",
                                             "mesh", "copy", "astc", "present"};

static int gp_state = -1;   // -1 not read, 0 off, 1 on
static VkQueryPool gp_pool;
static double gp_period;
static uint64_t gp_mask = ~0ull;
static PlatMutex gp_lock = PLAT_MUTEX_INIT;   // gp_next, the ring's head
static uint32_t gp_next;
static volatile uint8_t gp_busy[GP_PAIRS];
typedef struct { uint32_t pair; uint32_t cat; uint64_t fence, frame; } GpRec;
static GpRec gp_rec[GP_PAIRS];
static uint32_t gp_head, gp_tail;   // head under gp_lock; tail: the present thread
static uint64_t gp_frame;           // presents seen (present thread)
static volatile uint32_t gp_max_area, gp_max_wh;   // the largest coloured pass: area, w << 16 | h
static uint64_t gp_lost;            // no free pair (gp_lock)

// present thread
static struct { uint64_t ns, n; } gp_sum[VK_GP_N];
static uint64_t gp_t0, gp_frames0, gp_dropped;

int vk_gp_on(void) {
    if (gp_state >= 0) return gp_state;
    plat_mutex_lock(&gp_lock);
    if (gp_state < 0) {
        int on = 0;
        const char *e = cfg_get("MKW_GPU_PROFILE");
        if (e && *e && strcmp(e, "0")) {
            VkCtx *c = vk_ctx();
            VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
            vkGetPhysicalDeviceFeatures2(c->phys, &f2);
            VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * GP_PAIRS};
            if (!f12.hostQueryReset || c->props.limits.timestampPeriod <= 0)
                rt_log("gpu: MKW_GPU_PROFILE needs timestamps and hostQueryReset: off");
            else if (vkCreateQueryPool(c->device, &qi, NULL, &gp_pool) != VK_SUCCESS)
                rt_log("gpu: MKW_GPU_PROFILE: no timestamp query pool: off");
            else {
                vkResetQueryPool(c->device, gp_pool, 0, 2 * GP_PAIRS);
                gp_period = c->props.limits.timestampPeriod;
                uint32_t nf = 0;
                vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &nf, NULL);
                VkQueueFamilyProperties qf[16];
                if (nf > 16) nf = 16;
                vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &nf, qf);
                uint32_t bits = c->gfx_family < nf ? qf[c->gfx_family].timestampValidBits : 64;
                gp_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
                rt_log("gpu: MKW_GPU_PROFILE: GPU ms a frame by group every 5 s (timestamp period %.3f ns, %u valid bits)",
                       gp_period, bits);
                on = 1;
            }
        }
        __atomic_store_n(&gp_state, on, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&gp_lock);
    return gp_state;
}

uint32_t vk_gp_begin(VkCommandBuffer cb) {
    if (gp_state <= 0 && vk_gp_on() <= 0) return 0;
    plat_mutex_lock(&gp_lock);
    uint32_t pair = gp_next % GP_PAIRS;
    if (gp_busy[pair]) {
        gp_lost++;
        plat_mutex_unlock(&gp_lock);
        return 0;
    }
    gp_busy[pair] = 1, gp_next++;
    plat_mutex_unlock(&gp_lock);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_pool, 2 * pair);
    return pair + 1;
}

void vk_gp_end(VkCommandBuffer cb, uint32_t tok, int cat, uint64_t fence) {
    if (!tok) return;
    uint32_t pair = tok - 1;
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_pool, 2 * pair + 1);
    plat_mutex_lock(&gp_lock);
    // as many records as pairs: a pair is busy until its record is read, so the ring cannot overflow
    gp_rec[gp_head++ % GP_PAIRS] = (GpRec){pair, (uint32_t)cat, fence, __atomic_load_n(&gp_frame, __ATOMIC_RELAXED)};
    plat_mutex_unlock(&gp_lock);
}

int vk_gp_pass_cat(uint32_t w, uint32_t h, uint32_t layers, int ncolor) {
    uint64_t area = (uint64_t)w * h;
    if (!ncolor) return layers > 1 || (w == h && w >= 1024) ? VK_GP_SHADOW : VK_GP_DEPTH;
    uint32_t m = __atomic_load_n(&gp_max_area, __ATOMIC_RELAXED);
    if (area > m) __atomic_store_n(&gp_max_area, (uint32_t)(area > UINT32_MAX ? UINT32_MAX : area), __ATOMIC_RELAXED),
        __atomic_store_n(&gp_max_wh, w << 16 | (h & 0xffff), __ATOMIC_RELAXED), m = (uint32_t)area;
    return area * 4 >= (uint64_t)m * 3 ? VK_GP_FULL : area * 5 >= m ? VK_GP_HALF : VK_GP_SMALL;
}

// Present thread: the intervals whose GPU work is done, in order.
static void gp_poll(void) {
    VkDevice dev = vk_ctx()->device;
    uint64_t done = vk_sync_fence_done();
    plat_mutex_lock(&gp_lock);
    uint32_t head = gp_head;
    plat_mutex_unlock(&gp_lock);
    while (gp_tail != head) {
        GpRec r = gp_rec[gp_tail % GP_PAIRS];
        if (r.fence && r.fence > done) break;
        uint64_t v[4];
        VkResult res = vkGetQueryPoolResults(dev, gp_pool, 2 * r.pair, 2, sizeof v, v, 2 * sizeof v[0],
                                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        int ready = (res == VK_SUCCESS || res == VK_NOT_READY) && v[1] && v[3];
        if (!ready && !r.fence && gp_frame - r.frame < GP_AGE) break;   // not run yet
        if (ready) {
            uint64_t a = v[0] & gp_mask, b = v[2] & gp_mask;
            if (b >= a && r.cat < VK_GP_N) gp_sum[r.cat].ns += (uint64_t)((double)(b - a) * gp_period), gp_sum[r.cat].n++;
        } else gp_dropped++;
        vkResetQueryPool(dev, gp_pool, 2 * r.pair, 2);
        __atomic_store_n(&gp_busy[r.pair], 0, __ATOMIC_RELEASE);
        gp_tail++;
    }
}

void vk_gp_frame(void) {
    if (gp_state <= 0) return;
    __atomic_store_n(&gp_frame, gp_frame + 1, __ATOMIC_RELAXED);
    gp_poll();
    uint64_t now = plat_now_ns();
    if (!gp_t0) gp_t0 = now, gp_frames0 = gp_frame;
    if (now - gp_t0 < 5000000000ull) return;
    double f = (double)(gp_frame - gp_frames0);
    if (f < 1) f = 1;
    char buf[640];
    int k = 0;
    double all = 0;
    for (int i = 0; i < VK_GP_N; i++) {
        all += (double)gp_sum[i].ns;
        if (gp_sum[i].n)
            k += snprintf(buf + k, sizeof buf - (size_t)k, "%s%s %.2f (%.1f)", k ? ", " : "", gp_name[i],
                          (double)gp_sum[i].ns / 1e6 / f, (double)gp_sum[i].n / f);
        if (k >= (int)sizeof buf - 48) break;
    }
    plat_mutex_lock(&gp_lock);
    uint64_t lost = gp_lost;
    gp_lost = 0;
    plat_mutex_unlock(&gp_lock);
    uint32_t wh = __atomic_load_n(&gp_max_wh, __ATOMIC_RELAXED);
    rt_log("gpu: ms a frame (count a frame): %s; sum %.2f ms over %.0f frames (%.1f fps); full = passes of 3/4 of %ux%u "
           "or more; intervals dropped %llu, not recorded %llu", k ? buf : "none", all / 1e6 / f, f,
           f * 1e9 / (double)(now - gp_t0), wh >> 16, wh & 0xffff, (unsigned long long)gp_dropped,
           (unsigned long long)lost);
    memset(gp_sum, 0, sizeof gp_sum);
    gp_dropped = 0, gp_t0 = now, gp_frames0 = gp_frame;
}
