// Internal interface of the texture cache (vk_texture.c and vk_tex_*.c): the entry and slot records and the state the
// parts share. Everything else goes through vk.h.
#pragma once

#include <stdint.h>

#include "gfx.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "platform/platform.h"

typedef struct {
    uint64_t addr;
    nvn_texdesc d;
    uint8_t has_layout, layout[8], pad[7];
} TexKey;

typedef struct Tex {
    VkTexImage pub;               // first: vk_texture_get hands out &pub
    TexKey key;
    tex_t t;                      // the newest texture object seen with this key
    TexVkFormat f;
    VmaAllocation alloc;          // own memory; NULL when bound into pool memory
    VmaAllocation bound_to;       // the pool memory it is bound into
    uint32_t wgen;                // page generation of the last upload check
    uint32_t checked;             // submit_epoch of the last check from a draw binding
    uint32_t seen;                // submit_epoch of the last lookup of any kind (evict_idle: idle since then)
    uint32_t seen_until;          // MKW_TEX_LEASE: a slot of it may be bound without a lookup up to this submit_epoch
    int uploaded, released;
    uint32_t n_up;                // uploads of this entry (vk_texture_debug)
    int last_ch;                  // last vk_mem_changed result of make_fresh: 1 written, 0 clean, -1 not tracked
    uint64_t hash;                // MKW_TEX_HASH (PS5, D-054): XXH3 of the storage at the last upload, when hashed
    uint32_t hash_n;              // untracked checks since the last hash (MKW_TEX_HASH=n > 1)
    uint8_t hashed;
    uint8_t hash_same;            // MKW_TEX_HASH_MAX: hashes in a row that found the storage unchanged (saturates)
    uint64_t hash_t;              // plat_now_ns of the last hash (MKW_TEX_HASH_MS)
    uint8_t hash_exact;           // MKW_TEX_HASH_EXACT_KIB: hashed at every check (1 its storage changed after its first
                                  // upload, 2 linear storage, 3 that and changed); 0 the interval and backoff apply
    uint16_t hash_changes;        // hashes that found the storage changed since the first upload (saturates)
    uint8_t hash_now;             // D-094: taken back after a release: the next check hashes whatever the interval says
    uint64_t hash_edge;          // MKW_PS5_SWAP (D-064): hash of the storage's ends outside its whole 64 KiB units
    uint32_t cold_id;             // the platform's stamp of those units, write-protected since that hash (0: none)
    struct Tex *next_at;          // other entries at the same storage address
    uint8_t gpu_dirty;            // mirrored, and the GPU wrote the image after the last write-back to the storage
    uint32_t gpu_gen;             // page generation when the GPU write that set gpu_dirty was recorded
    uint64_t gpu_seq;             // order of that GPU write among all of them (gpu_writes)
    uint64_t gpu_fence;           // fence of the submission that made that write (0: not recorded in one)
    uint64_t wr_fence;            // any entry: newest submission recorded to write its image (render, copy, clear,
                                  // storage binding); ReadTexels waits for it instead of draining the replay queue
    uint8_t listed;               // in owned[]
    uint32_t wt_n;                // WriteTexels into the storage since the last upload
    struct Tex *rel_prev, *rel_next;   // while released: the list of released entries, oldest first
    uint64_t rel_bytes;           // while released: its own memory, counted in released_bytes
    uint64_t shash;               // XXH3 of the storage at the last upload (same_storage: no write watch)
    uint32_t shash_epoch;         // submit_epoch of the last hash check
    uint8_t sparse;               // a Vulkan sparse image whose tiles follow the game's MapVirtual (vk_sparse.c)
    uint64_t use;                 // MKW_GPU_GUARD: newest submission part that looked it up (vk_guard_note)
    uint8_t baked;                // MKW_TEX_BAKED (D-103): the last upload came from the bake (vk_texbake.c); 2: one whose
                                  // sample another RomFS texture shares (no MKW_TEX_BAKED_STATIC)
    uint64_t bake_sample;         // vk_texbake_sample of the storage at that upload (MKW_TEX_BAKED_STATIC, MKW_TEX_ROMFS_STATIC)
    uint8_t romfs;                // D-121: the storage at the last upload is a RomFS texture (tex-known.bin): sample checks
    void *upjob;                  // D-124: its first upload queued to the upload workers (MKW_TEX_UPJOB), not made yet
    uint32_t stale_since;         // MKW_TEX_STALE_CMP (D-109): submit_epoch of the first check that skipped a changed
    uint8_t stale_why;            // storage (0: none pending), and why it skipped (1 interval, 2 backoff, 4 baked, 8 cold)
} Tex;

// A slot keeps what vk_texture_by_id resolved for it, so a draw binding skips the key lookup and the address chain: the
// entry (ce), valid while the generation of its address (agen) is still cgen, the view and has_view handed out with it,
// and the submit_epoch of the last freshness check through the slot (cepoch). Hot fields first: a lookup that hits
// touches one or two cache lines.
typedef struct {
    struct Tex *ce;               // NULL: nothing cached (registered since, or never resolved)
    uint32_t cgen;                // agen of the slot's address when ce was resolved
    uint32_t cepoch;
    view_t cview;
    uint8_t chas_view, used, has_view;
    view_t v;
    tex_t t;
} TexSlot;
typedef struct { samp_par p; VkSampler s, sp; uint8_t used; } SampSlot;   // s: vk_sampler_for(&p) once looked up; sp:
                                                                           // its point-sampled form (vk_sampler_point_by_id_locked)

// vk_texture.c: the cache state, under tex_lock unless noted
#define AGEN_N 4096
extern PlatRMutex tex_lock;
extern PlatOnce tex_once;
extern volatile int32_t tex_ready;
extern nvn_hmap by_key, by_addr, samplers;
extern TexSlot *tslots;
extern int ntslots;
extern SampSlot *sslots;
extern int nsslots, nreleased;
extern uint64_t released_bytes;   // own memory of the released entries (vk_tex_evict.c sweep_released)
extern Tex *rel_head, *rel_tail;
extern uint64_t n_uploads, n_reuploads, ru_n, ru_bytes, ru_ns, ru_wt_n, ru_wt_bytes, ru_wt_ns;
extern int tex_alias;
extern uint64_t n_alias_copied, n_alias_upload, n_alias_uninit;
extern uint32_t submit_epoch, tex_gen, slots_gen, samp_gen, reg_serial;
extern PlatMutex owned_lock;
extern Tex **owned;
extern int nowned, cowned;
extern uint64_t max_owned, gpu_writes, n_checks;
extern uint32_t agen[AGEN_N];
extern uint64_t *sinfo, *schk;
// MKW_TEX_LEASE (vk_tex_slots.c): per slot id, a lease to bind the slot's entry without the texture lock up to an epoch.
extern int tex_lease_mode;                    // 0 off, 1 on, 2 on with MKW_TEX_BIND_CHECK (no hash pre-count)
extern uint64_t *slease, *slease_x;           // until epoch << 32 | agen; lease generation << 32 | time limit (ms)
extern uint32_t lgen[AGEN_N];                 // per address hash, like agen: bumped when a lease must end
extern _Thread_local int tex_lease_want;      // vk_texture_by_id_locked asks make_fresh_snap for a lease
extern _Thread_local uint32_t tex_lease_k, tex_lease_tms;   // its answer: submissions (0 none) and time limit (0 none)
void tex_lease_drop(uint64_t addr);           // tex_lock held: leases of slots at this address end
static inline int tex_lease_live(const struct Tex *e) {   // a lease covers this submission: the entry is in use
    return e->seen_until && (int32_t)(e->seen_until - submit_epoch) >= 0;
}
void tex_init(void *p);
void tex_upjob_cancel(Tex *e);   // D-124: tex_lock held, e going: its queued upload is dropped
void tex_storage_log(void);   // vk_texture.c: guest storage and images by encoding, one line (D-064)
uint32_t agen_idx(uint64_t addr);
void tex_gen_bump(uint64_t addr);
void make_key(const tex_t *t, TexKey *k);
int same_but_swizzle(const TexKey *a, const TexKey *b);
int tex_mirrored(const tex_t *t);
void log_limited(volatile int32_t *n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 sa, VkPipelineStageFlags2 dst,
             VkAccessFlags2 da);
#define ALL_RW VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT

// D-132 (MKW_SLOW_REC_MS): who holds tex_lock long. The outermost hold's start and taker (the function, and for
// vk_texture_lock its caller's address) are kept while plat_wait_track is set; holds over 1 ms are summed by taker and
// logged every 5 s (vk_tex_hold_log, from hash_log).
extern uint64_t tex_hold_t0;
extern const char *tex_hold_fn;
extern const void *tex_hold_ra;
// D-132: within a long hold, the longest timed part (an upload, an image made, the alpha decision, a write-back, a hash
// under the lock): tex_phase_end keeps the longest of the hold, logged with its taker
extern const char *tex_hold_phase;
extern uint64_t tex_hold_phase_ns;
static inline uint64_t tex_phase_begin(void) {
    return plat_wait_track && tex_lock.depth && tex_lock.owner == plat_thread_id() ? plat_now_ns() : 0;
}
static inline void tex_phase_end(const char *name, uint64_t t0) {
    if (!t0) return;
    uint64_t d = plat_now_ns() - t0;
    if (d > tex_hold_phase_ns) tex_hold_phase_ns = d, tex_hold_phase = name;
}
void tex_hold_note(uint64_t ns);   // tex_lock held
void vk_tex_hold_log(void);       // tex_lock held
static inline void lock_at(const char *fn, const void *ra) {
    if (!__atomic_load_n(&tex_ready, __ATOMIC_ACQUIRE)) plat_once(&tex_once, tex_init, NULL);
    plat_rmutex_lock(&tex_lock);
    if (plat_wait_track && tex_lock.depth == 1)
        tex_hold_t0 = plat_now_ns(), tex_hold_fn = fn, tex_hold_ra = ra, tex_hold_phase = NULL, tex_hold_phase_ns = 0;
}
static inline void unlock(void) {
    if (plat_wait_track && tex_lock.depth == 1 && tex_hold_t0) {
        uint64_t d = plat_now_ns() - tex_hold_t0;
        tex_hold_t0 = 0;
        if (d > 1000000) tex_hold_note(d);
    }
    plat_rmutex_unlock(&tex_lock);
}
#define lock() lock_at(__func__, NULL)

static inline uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }
static inline uint32_t mip(uint32_t v, unsigned lv) { return umax(v >> lv, 1); }

// vk_tex_image.c: images
Tex *create_tex(const tex_t *t, const TexKey *k, int defer_init);
Tex *create_tex_dry(const tex_t *t, const TexKey *k, int defer_init);   // D-122: without tex_lock (NULL: not this one)
extern _Thread_local Tex *tex_premade;   // D-122: an entry create_tex_dry made for entry_of to adopt (vk_tex_alias.c)
void vk_tex_alpha_warm(const tex_t *t);   // D-117: without tex_lock, before the entry of t is made
void init_image(Tex *e, VkCommandBuffer cb);
VkResult vma_image(VkCtx *c, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, VkImage *img,
                   VmaAllocation *alloc);   // in the texture pool when it fits

// vk_tex_evict.c: released entries, eviction and the owned list
void destroy_tex(Tex *e);
void destroy_idle(Tex *e);   // one the submission being recorded does not use (released or idle): freed sooner
VkResult evict_idle(VkCtx *c, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, VkImage *img,
                    VmaAllocation *alloc);
void own_add(Tex *e);
int owned_lower(uint64_t a);
void rel_append(Tex *e);
void rel_unlink(Tex *e);
void sweep_released(void);
// D-094: a released entry whose own image holds GPU-written content its storage does not (a render target with memory
// of its own, or a mirrored one rendered since its last write-back): destroying it loses that content.
int tex_unique_gpu(const Tex *e);
uint64_t rel_give_back(uint64_t want, int *n);   // released entries, those rebuilt exactly first
void lost_note_drop(const Tex *e);          // destroy_tex of such an entry: its key remembered
void lost_note_create(const TexKey *k);     // entry_of made an entry: counted when its key was dropped that way

// vk_mem_upload.c: MKW_STAGING_MAX_MIB in bytes (0: no limit): the most staging one piece of an upload asks for (D-064)
VkDeviceSize vk_staging_max(void);
#define ASTC_CHUNK_OUT (32ull << 20)   // vk_astc.c CHUNK_OUT: the RGBA8 one scratch chunk of the GPU decoder holds

// vk_tex_upload.c: uploads and the freshness checks
void make_fresh(Tex *e);
// make_fresh_snap's answer: 0 done; 1 it hashed with tex_lock dropped (MKW_TEX_HASH_UNLOCK, D-084) and an entry was
// destroyed or a slot registered meanwhile: e may be gone, the caller looks the slot up again (the hash then stays
// under the lock).
int make_fresh_snap(Tex *e);
// MKW_TEX_HASH_UNLOCK: bumped under tex_lock by destroy_tex and vk_texture_register; tex_hash_may_unlock: the calling
// thread may drop tex_lock around a storage hash (set by vk_texture_by_id_locked around its check).
extern uint64_t tex_unlock_mod;
extern _Thread_local int tex_hash_may_unlock;
void expand_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n);
void shrink_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n);
int storage_rewritten(const Tex *e, uint32_t since, uint32_t *now);
extern uint64_t trace_addr;
int tracing(uint64_t addr);

// vk_texbake.c: baked textures (MKW_TEX_BAKED, D-103)
int vk_texbake_on(void);
int vk_texbake_static(void);   // MKW_TEX_BAKED_STATIC: 0 off, 1 sample checks, 2 none
// 1: e's every level and layer uploaded from the bake (sets e->baked, e->bake_sample); 0: not in it, take the GPU path.
// hash: XXH3 of the storage when the caller has it, else NULL.
int vk_texbake_upload(Tex *e, uint32_t levels, uint32_t layers, const uint64_t *hash);
uint64_t vk_texbake_sample(const void *mem, uint64_t size);
void vk_texbake_count_sample(int same);
void vk_texbake_log(void);

// vk_tex_alias.c: aliases (MKW_TEX_ALIAS) and GPU writes into mirrored storage
enum { WB_SMALL = 64 << 10 };
// What goes back to its storage when the CPU waits for a fence (vk_texture_write_back_small): targets up to WB_SMALL
// bytes, and pitch (LINEAR, LINEAR_RENDER_TARGET) textures of any size: that layout is asked for so that the CPU reads
// the texels in place.
static inline int wb_at_fence(const nvn_texdesc *d, uint64_t size) { return size <= WB_SMALL || nvn_tex_is_linear(d); }
extern int small_pending;
Tex *entry_of(const tex_t *t);
Tex *entries_at(uint64_t addr);   // the first entry at that storage address; the rest by next_at

// vk_tex_texel.c: texel reads and writes
typedef struct { unsigned level, layer0; int nz, is3d, bw, bh, bpb; size_t wb, hb, row, img, x0, y0; } Region;
int region_of(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint64_t row, uint64_t img, Region *g);
int image_texels(Tex *e, const Region *g, const NVNcopyRegion *r, uint8_t *mem, int write);
int storage_texels(const tex_t *t, const Region *g, const NVNcopyRegion *r, uint8_t *mem, int write);
