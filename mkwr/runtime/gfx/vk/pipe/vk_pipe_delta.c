// The pipeline cache saved in pieces (ours, PS5 port; MKW_PIPE_DELTA=1, the PS5's default).
//
// vk_pipeline_save writes the whole VkPipelineCache: vkGetPipelineCacheData copies every object under the driver's
// cache lock into one buffer of the cache's size, and the file is written whole. With new pipelines in every 20 s
// window of play that ran every 20 s, and on the PS5 each one stopped the game for 0.3-1.9 s once memory was short
// (play1, 2026-11-11: 18 of the worst frames of a Grand Prix sat on a save; runs h4 and gpe0 the same; run 95, with
// memory to spare, did not).
//
// Here what is new goes to a small cache of its own, the delta: a pipeline is first asked for from the main cache with
// VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT (a hit costs what it did; nothing new to save), and only
// when the driver has to compile is it created with the delta cache, which then holds just the new objects. A save
// swaps the delta for an empty one, merges it into the main cache (references, no copies) and, once no creation runs
// with it any more, appends its data (kilobytes to a few MiB) to <cache>.delta as one record. All of it runs on the
// autosave thread; a creation never waits for it beyond the merge's lock (under a millisecond). The next start merges the file's records into the
// main cache; once the file passes MKW_PIPE_DELTA_COMPACT_MIB (32) the main file is written whole once, at that
// start, while the game loads, and the delta file starts again.
//
// RADV (the PS5's driver) answers the flag from the cache lookup alone and does not hash it into the pipeline's key
// (radv_graphics_pipeline_compile, radv_compute_pipeline_compile; read 2026-11-11). The feature bit
// (pipelineCreationCacheControl) is not asked for at device creation, so this stays off elsewhere. If no creation at
// all is answered from a main cache that was loaded with data, the mode turns itself off (delta_check).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "vk_pipe_internal.h"
#include "platform/platform.h"

#define REC_MAGIC 0x52444350u   // "PCDR"
typedef struct { uint32_t magic, size; uint64_t hash; } RecHdr;

typedef struct Delta {
    VkPipelineCache cache;
    volatile int32_t users;   // creations running with this cache
    volatile int32_t made;    // creations that ran with it (compiled, or could not be answered from the main cache)
    uint64_t swapped_ns;      // when it was swapped out
    struct Delta *next;       // the retired list (save_lock)
} Delta;

static struct {
    volatile int on;                   // creations ask the main cache first and compile into the delta
    int failed;                        // turned off by delta_check: what the deltas hold goes to the main cache
    Delta *volatile cur;
    Delta *retired;                    // save_lock: swapped out, to be written once no creation runs with it
    volatile int32_t n_retired;
    char path[PLAT_PATH_MAX * 2 + 8];
    volatile int64_t hits, misses;
    uint64_t loaded;                   // bytes of the main cache file at start
    uint64_t file_bytes;               // the delta file now
    uint32_t file_recs;
    int compact;                       // the main file is to be written whole (the delta file passed its limit)
    uint64_t saves, saved_bytes;
} D;

static uint64_t fnv64(const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static Delta *delta_new(void) {
    Delta *d = calloc(1, sizeof *d);
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (d && vkCreatePipelineCache(P.device, &ci, NULL, &d->cache) != VK_SUCCESS) free(d), d = NULL;
    return d;
}

int pipe_delta_on(void) { return D.on; }

// After cache_load (P.lock held, no pipeline made yet): the delta file's records go into the main cache.
void pipe_delta_init(uint64_t main_file_bytes) {
    const char *e = cfg_get("MKW_PIPE_DELTA");
    if (!e || !*e || !strcmp(e, "0") || !P.cache || !P.cache_path[0]) return;
    snprintf(D.path, sizeof D.path, "%s.delta", P.cache_path);
    D.loaded = main_file_bytes;
    uint64_t size = 0, t0 = plat_now_ns();
    uint8_t *file = plat_file_read(D.path, &size);
    uint64_t at = 0, bad = 0;
    while (file && at + sizeof(RecHdr) <= size) {
        RecHdr h;
        memcpy(&h, file + at, sizeof h);
        if (h.magic != REC_MAGIC || h.size > size - at - sizeof h || fnv64(file + at + sizeof h, h.size) != h.hash) {
            bad = size - at;   // a torn append: what follows is dropped (the file is cut there below)
            break;
        }
        VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = h.size,
                                        .pInitialData = file + at + sizeof h};
        VkPipelineCache part = VK_NULL_HANDLE;
        if (vkCreatePipelineCache(P.device, &ci, NULL, &part) == VK_SUCCESS) {
            vkMergePipelineCaches(P.device, P.cache, 1, &part);
            vkDestroyPipelineCache(P.device, part, NULL);
            D.file_recs++;
        }
        at += sizeof h + h.size;
    }
    if (file && at < size && !bad) bad = size - at;
    D.file_bytes = at;
    if (bad) {   // keep the whole records only
        FILE *f = fopen(D.path, "wb");
        if (f) {
            if (at) fwrite(file, 1, (size_t)at, f);
            fclose(f);
        }
    }
    free(file);
    const char *lim = cfg_get("MKW_PIPE_DELTA_COMPACT_MIB");
    uint64_t compact_at = (lim && *lim ? (uint64_t)atoll(lim) : 32) << 20;
    D.compact = D.file_bytes >= compact_at;
    D.cur = delta_new();
    D.on = D.cur != NULL;
    rt_log("vk_pipeline: cache saved in pieces (MKW_PIPE_DELTA): %s; %u records, %.1f MiB merged in %.0f ms%s%s; main file "
           "%.1f MiB", D.on ? "on" : "no delta cache: off", D.file_recs, D.file_bytes / 1048576.0,
           (plat_now_ns() - t0) / 1e6, bad ? ", a torn record dropped" : "",
           D.compact ? "; the main file is written whole at this start" : "", main_file_bytes / 1048576.0);
}

void pipe_delta_counts(int64_t *hits, int64_t *misses) {
    *hits = __atomic_load_n(&D.hits, __ATOMIC_RELAXED), *misses = __atomic_load_n(&D.misses, __ATOMIC_RELAXED);
}

// The shipped seed (pipeline-cache.seed.bin, tools/ps5/harvest-pipelines.sh): the console's main cache and its pieces
// as records of this file's format. Every record's header must name this device and driver (vendor, device, cache
// UUID: the UUID is RADV's build id, the Mesa revision for our builds, D-102); one that does not and the seed is not
// used at all. Records after a torn one are dropped. Caller holds P.lock (cache_load).
uint64_t pipe_records_load(const char *path, VkPipelineCache *out, const VkPhysicalDeviceProperties *props, uint32_t *n,
                           char *why, size_t cap) {
    *out = VK_NULL_HANDLE, *n = 0, why[0] = 0;
    uint64_t size = 0, at = 0, merged = 0;
    uint8_t *file = plat_file_read(path, &size);
    if (!file) {
        snprintf(why, cap, "cannot be read");
        return 0;
    }
    for (uint64_t a = 0; a + sizeof(RecHdr) <= size;) {   // check every header first: all or nothing
        RecHdr h;
        memcpy(&h, file + a, sizeof h);
        if (h.magic != REC_MAGIC || h.size > size - a - sizeof h || fnv64(file + a + sizeof h, h.size) != h.hash) break;
        VkPipelineCacheHeaderVersionOne c;
        if (h.size < sizeof c) break;
        memcpy(&c, file + a + sizeof h, sizeof c);
        if (c.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || c.vendorID != props->vendorID ||
            c.deviceID != props->deviceID || memcmp(c.pipelineCacheUUID, props->pipelineCacheUUID, VK_UUID_SIZE)) {
            char u[2][33];
            for (int i = 0; i < 16; i++)
                snprintf(u[0] + 2 * i, 3, "%02x", c.pipelineCacheUUID[i]), snprintf(u[1] + 2 * i, 3, "%02x", props->pipelineCacheUUID[i]);
            snprintf(why, cap, "was made by another driver or device (record %u: cache UUID %s, vendor %#x device %#x; this "
                     "driver %s, %#x %#x)", *n, u[0], c.vendorID, c.deviceID, u[1], props->vendorID, props->deviceID);
            free(file);
            return 0;
        }
        a += sizeof h + h.size;
        ++*n;
    }
    if (!*n) {
        snprintf(why, cap, "holds no whole record");
        free(file);
        return 0;
    }
    for (uint32_t i = 0; i < *n; i++) {
        RecHdr h;
        memcpy(&h, file + at, sizeof h);
        VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = h.size,
                                        .pInitialData = file + at + sizeof h};
        if (!*out) {
            if (vkCreatePipelineCache(P.device, &ci, NULL, out) != VK_SUCCESS) *out = VK_NULL_HANDLE;
            else merged += h.size;
        } else {
            VkPipelineCache part = VK_NULL_HANDLE;
            if (vkCreatePipelineCache(P.device, &ci, NULL, &part) == VK_SUCCESS) {
                vkMergePipelineCaches(P.device, *out, 1, &part);
                vkDestroyPipelineCache(P.device, part, NULL);
                merged += h.size;
            }
        }
        at += sizeof h + h.size;
    }
    free(file);
    if (!*out) snprintf(why, cap, "was refused by the driver");
    return *out ? merged : 0;
}

static Delta *delta_enter(void) {
    for (;;) {
        Delta *d = __atomic_load_n(&D.cur, __ATOMIC_ACQUIRE);
        if (!d) return NULL;
        __atomic_add_fetch(&d->users, 1, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&D.cur, __ATOMIC_ACQUIRE) == d) return d;
        __atomic_sub_fetch(&d->users, 1, __ATOMIC_RELEASE);   // swapped out meanwhile: its cache is not touched
    }
}

// No creation answered from a main cache that came with data: the driver does not answer the flag from its cache
// here, and every pipeline would be compiled again at each start. Off; the whole-cache save takes over.
static void delta_check(void) {
    static volatile int32_t checked;
    int64_t h = __atomic_load_n(&D.hits, __ATOMIC_RELAXED), m = __atomic_load_n(&D.misses, __ATOMIC_RELAXED);
    if (__atomic_load_n(&checked, __ATOMIC_RELAXED) || h + m < 256 || plat_xchg32(&checked, 1)) return;
    if (h || D.loaded + D.file_bytes < (1u << 20)) return;
    D.failed = 1;
    D.on = 0;
    rt_log("vk_pipeline: cache saved in pieces: none of the first 256 creations came from the %.1f MiB loaded; turned "
           "off, the cache is saved whole (MKW_PIPE_DELTA=0)", (D.loaded + D.file_bytes) / 1048576.0);
}

VkResult pipe_create_graphics(const VkGraphicsPipelineCreateInfo *pi, VkPipeline *out) {
    if (!D.on) return vkCreateGraphicsPipelines(P.device, P.cache, 1, pi, NULL, out);
    VkGraphicsPipelineCreateInfo q = *pi;
    q.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    VkResult r = vkCreateGraphicsPipelines(P.device, P.cache, 1, &q, NULL, out);
    if (r == VK_SUCCESS) {
        __atomic_add_fetch(&D.hits, 1, __ATOMIC_RELAXED);
        return r;
    }
    *out = VK_NULL_HANDLE;
    Delta *d = delta_enter();
    r = vkCreateGraphicsPipelines(P.device, d ? d->cache : P.cache, 1, pi, NULL, out);
    if (d) {
        __atomic_add_fetch(&d->made, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&d->users, 1, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&D.misses, 1, __ATOMIC_RELAXED);
    delta_check();
    return r;
}

VkResult pipe_create_compute(const VkComputePipelineCreateInfo *ci, VkPipeline *out) {
    if (!D.on) return vkCreateComputePipelines(P.device, P.cache, 1, ci, NULL, out);
    VkComputePipelineCreateInfo q = *ci;
    q.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    VkResult r = vkCreateComputePipelines(P.device, P.cache, 1, &q, NULL, out);
    if (r == VK_SUCCESS) {
        __atomic_add_fetch(&D.hits, 1, __ATOMIC_RELAXED);
        return r;
    }
    *out = VK_NULL_HANDLE;
    Delta *d = delta_enter();
    r = vkCreateComputePipelines(P.device, d ? d->cache : P.cache, 1, ci, NULL, out);
    if (d) {
        __atomic_add_fetch(&d->made, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&d->users, 1, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&D.misses, 1, __ATOMIC_RELAXED);
    delta_check();
    return r;
}

// One swapped-out delta to the file: its data as a record, its objects into the main cache (again: what its last
// creations added after the swap), then the delta goes. save_lock held, on the saving thread only.
static void delta_write(Delta *d) {
    uint64_t t0 = plat_now_ns();
    size_t size = 0;
    uint8_t *data = NULL;
    int got = 0, wrote = 0;
    if (vkGetPipelineCacheData(P.device, d->cache, &size, NULL) == VK_SUCCESS && size &&
        (data = malloc(size + sizeof(RecHdr))) &&
        vkGetPipelineCacheData(P.device, d->cache, &size, data + sizeof(RecHdr)) == VK_SUCCESS && size > 64) {
        RecHdr h = {REC_MAGIC, (uint32_t)size, fnv64(data + sizeof h, size)};
        memcpy(data, &h, sizeof h);
        got = 1;
    }
    uint64_t t1 = plat_now_ns();
    if (got) {
        FILE *f = fopen(D.path, "ab");   // one write, no flush to the disk: a torn record is dropped at the next start
        if (f) {
            wrote = fwrite(data, 1, size + sizeof(RecHdr), f) == size + sizeof(RecHdr);
            wrote = !fclose(f) && wrote;
        }
        if (!wrote) rt_log("vk_pipeline: cannot append to %s", D.path);
    }
    free(data);
    uint64_t t2 = plat_now_ns();
    vkMergePipelineCaches(P.device, P.cache, 1, &d->cache);
    vkDestroyPipelineCache(P.device, d->cache, NULL);
    d->cache = VK_NULL_HANDLE;   // the record itself stays: a thread may still be reading its users count
    if (wrote) D.file_bytes += size + sizeof(RecHdr), D.file_recs++, D.saves++, D.saved_bytes += size;
    rt_log("vk_pipeline: cache piece %llu: %d new creations, %.1f KiB %s; on the saving thread: data %.1f ms, file %.1f ms, "
           "merge %.1f ms; written %.0f ms after the swap (its last build ended); %lld creations from the cache, %lld "
           "compiled so far; delta file %.1f MiB in %u records", (unsigned long long)D.saves,
           (int)__atomic_load_n(&d->made, __ATOMIC_RELAXED), size / 1024.0, wrote ? "appended" : "not written",
           (t1 - t0) / 1e6, (t2 - t1) / 1e6, (plat_now_ns() - t2) / 1e6, (t0 - d->swapped_ns) / 1e6,
           (long long)__atomic_load_n(&D.hits, __ATOMIC_RELAXED), (long long)__atomic_load_n(&D.misses, __ATOMIC_RELAXED),
           D.file_bytes / 1048576.0, D.file_recs);
}

// The swapped-out deltas whose last creation has ended are written; the others wait for a later call (nothing here
// sleeps, but with wait, at shutdown: up to 2 s for each). save_lock held. Returns how many were written.
static int retired_flush(int wait) {
    int n = 0;
    for (Delta **pp = &D.retired; *pp;) {
        Delta *d = *pp;
        for (int i = 0; wait && i < 400 && __atomic_load_n(&d->users, __ATOMIC_ACQUIRE); i++) plat_sleep_ms(5);
        if (__atomic_load_n(&d->users, __ATOMIC_ACQUIRE)) {
            pp = &d->next;
            continue;
        }
        *pp = d->next;
        __atomic_sub_fetch(&D.n_retired, 1, __ATOMIC_RELAXED);
        if (D.failed) {   // the mode turned itself off: its objects to the main cache, no record
            vkMergePipelineCaches(P.device, P.cache, 1, &d->cache);
            vkDestroyPipelineCache(P.device, d->cache, NULL);
            d->cache = VK_NULL_HANDLE;
        } else {
            delta_write(d), n++;
        }
    }
    return n;
}

static void retire(Delta *d) {
    d->swapped_ns = plat_now_ns();
    d->next = D.retired, D.retired = d;
    __atomic_add_fetch(&D.n_retired, 1, __ATOMIC_RELAXED);
}

// The main file was written whole: the delta file starts again. save_lock held.
void pipe_delta_compacted(void) {
    if (!D.path[0]) return;
    FILE *f = fopen(D.path, "wb");
    if (f) fclose(f);
    D.file_bytes = 0, D.file_recs = 0, D.compact = 0;
}

// 1 once: the main file is to be written whole now (tried once a start, whether or not the write works).
int pipe_delta_compact_due(void) {
    if (!D.on || !D.compact) return 0;
    D.compact = 0;
    return 1;
}

// A save (save_lock held, vk_pipeline.c; the autosave thread or an exit path, never the replay): the delta with new
// creations is swapped for an empty one and merged into the main cache at once (references: later lookups find its
// objects), and written when no creation runs with it any more: now, or at a later pipe_delta_tick. Nothing waits for
// a running build (run sh1: the first version slept up to 512 ms here for them, and what a build added after the
// data was taken was lost to the file). Returns how many pieces were written.
int pipe_delta_save(int last) {
    if (!D.on) {
        Delta *d = D.failed ? __atomic_exchange_n(&D.cur, NULL, __ATOMIC_ACQ_REL) : NULL;
        if (d) retire(d);
        return D.failed ? retired_flush(last) : 0;
    }
    Delta *d = __atomic_load_n(&D.cur, __ATOMIC_ACQUIRE);
    if (d && __atomic_load_n(&d->made, __ATOMIC_RELAXED)) {
        Delta *n = last ? NULL : delta_new();
        if (n || last) {   // no memory for a new one: this delta goes on
            __atomic_store_n(&D.cur, n, __ATOMIC_RELEASE);   // last: creations go to the main cache from here on
            vkMergePipelineCaches(P.device, P.cache, 1, &d->cache);
            retire(d);
        }
    }
    return retired_flush(last);
}

// Every 500 ms from the autosave thread: 1 when a swapped-out delta is still to be written (then the caller takes the
// save lock and calls pipe_delta_save_pending).
int pipe_delta_pending(void) { return __atomic_load_n(&D.n_retired, __ATOMIC_RELAXED) != 0; }
int pipe_delta_save_pending(void) { return retired_flush(0); }

// Before the device goes (vk_pipeline_shutdown, after its last save): every delta cache.
void pipe_delta_shutdown(void) {
    Delta *d = __atomic_exchange_n(&D.cur, NULL, __ATOMIC_ACQ_REL);
    if (d) retire(d);
    for (d = D.retired; d; d = d->next)
        if (d->cache) vkDestroyPipelineCache(P.device, d->cache, NULL), d->cache = VK_NULL_HANDLE;
    D.retired = NULL, D.n_retired = 0;
    D.on = 0;
}
