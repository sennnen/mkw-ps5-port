// MKW_TEX_AT_SUBMIT=<KiB> (ours, D-109; PS5 default 1024, elsewhere 0): the storage of textures the CPU rewrites in
// place (D-078's set, hashed at every check), taken as the submit finds it. NVN's GPU samples a texture when it runs the
// submission, right after the submit; the replay reads the storage when it records the submission, later. The game
// rewrites such storage for its next frame right after a submit (D-093's detector, lr0: the same changes under
// MKW_SUBMIT_CATCHUP=prev as without it), so the recording could upload the next frame's content: a surface showing
// two contents in turn while they change (moving), the same when still.
// Here, at each submit (vk_be_submit, the game's thread, before the submission is queued), every texture of the set of
// at most <KiB> is hashed; one whose hash changed since the last submit is copied, the copy stamped with the submit's
// number. Where the replay checks that texture for a submission (vk_tex_upload.c refresh), it takes the newest copy
// stamped at or before that submission and uploads from it when its hash differs from the image's: the content the
// submit saw, never an earlier or a later one. Until a texture has a copy (its first submit after it joined the set)
// the replay reads guest memory as before. Larger textures (the 8 MiB R8 one of a race: hashing it at every submit costs
// ~0.65 ms of the game's thread) stay with the record-time read. Copies older than the newest one at or before the
// replayed submits are freed at the next submit. One line every 3 600 submits: textures, MiB hashed and copied, ms.
// Only textures seen changing lately are taken (st4: the whole set, 1-2.5 MiB, cost 0.08-0.23 ms a submit for almost no
// copies in a race): a texture is "hot" for HOT_SUBMITS after a change (the replay's check found new content, or the
// capture did); a cold one is not hashed at the submit and has no copy, so the replay reads guest memory as before, and
// a change it finds there makes it hot again (vk_tex_at_submit_heat).
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "platform/platform.h"

#define ITEMS 512   // open addressing by storage address (at most half used)
#define IDLE_SUBMITS 3600   // an item no check asked for in this many submits leaves the set (storage freed or reused)
#define HOT_SUBMITS 1800    // taken at the submit for this long after a change (~6 s at ~5 submits a frame)

typedef struct Snap { struct Snap *older; uint64_t no, hash; uint8_t bytes[]; } Snap;
typedef struct { uint64_t addr, size, last_hash, asked_no, hot_until; Snap *snaps; } Item;

static Item items[ITEMS];
static int nitems;
static PlatMutex as_lock = PLAT_MUTEX_INIT;
static int kib = -1;
static uint64_t st_subs, st_hashed, st_copied, st_copies, st_ns, st_dropped, st_hits;

int vk_tex_at_submit_kib(void) {
    if (kib < 0) {
        const char *e = cfg_get("MKW_TEX_AT_SUBMIT");
#ifdef __PROSPERO__
        kib = e && *e ? atoi(e) : 1024;
#else
        kib = e && *e ? atoi(e) : 0;
#endif
        if (kib < 0) kib = 0;
        if (kib) rt_log("vk: textures the CPU rewrites, of up to %d KiB, are taken as the submit finds them (MKW_TEX_AT_SUBMIT)", kib);
    }
    return kib;
}

static Item *slot_of(uint64_t addr, int make) {   // as_lock held
    uint32_t k = (uint32_t)((addr >> 6) * 0x9E3779B97F4A7C15ull >> 54) & (ITEMS - 1);
    for (int i = 0; i < ITEMS; i++, k = (k + 1) & (ITEMS - 1)) {
        if (items[k].addr == addr) return &items[k];
        if (!items[k].addr) {
            if (!make || nitems >= ITEMS / 2) return NULL;
            nitems++;
            items[k].addr = addr;
            return &items[k];
        }
    }
    return NULL;
}

static void free_snaps(Snap *s) {
    while (s) {
        Snap *o = s->older;
        free(s);
        s = o;
    }
}

// The replay (tex_lock held): storage joins the set, or is asked for again (idempotent).
void vk_tex_at_submit_add(uint64_t storage, uint64_t size) {
    if (!storage || !size || vk_tex_at_submit_kib() <= 0 || size > (uint64_t)kib << 10) return;
    plat_mutex_lock(&as_lock);
    Item *it = slot_of(storage, 1);
    if (it) {
        if (it->size != size) free_snaps(it->snaps), it->snaps = NULL, it->size = size, it->last_hash = 0;
        it->asked_no = __atomic_load_n(&vk_replay_submit, __ATOMIC_RELAXED);
    }
    plat_mutex_unlock(&as_lock);
}

// The game's thread, at a submit (its number no), before the submission is queued.
void vk_tex_at_submit_take(uint64_t no) {
    if (vk_tex_at_submit_kib() <= 0 || !nitems) return;
    uint64_t t0 = kern_now_ns(), replayed = gfx_replayed_submits();
    plat_mutex_lock(&as_lock);
    for (int k = 0; k < ITEMS; k++) {
        Item *it = &items[k];
        if (!it->addr || !it->size) continue;
        // Freed copies: those older than the newest one at or before the replayed submits (no recording needs them).
        for (Snap *s = it->snaps; s; s = s->older)
            if (s->no <= replayed) {
                free_snaps(s->older), s->older = NULL;
                break;
            }
        if (no - it->asked_no > IDLE_SUBMITS && it->asked_no < replayed) {   // no check asked for it lately
            free_snaps(it->snaps), it->snaps = NULL, it->size = 0, st_dropped++;
            continue;   // (the slot stays taken: open addressing keeps no holes; a later add reuses it)
        }
        if (no > it->hot_until) {   // cold: no copies; dropped once no recording can be using one
            if (it->snaps && it->asked_no < replayed) free_snaps(it->snaps), it->snaps = NULL, it->last_hash = 0;
            continue;
        }
        if (!plat_mem_readable(it->addr, it->size)) continue;
        uint64_t h = vk_texpre_hash((const void *)(uintptr_t)it->addr, it->size);
        st_hashed += it->size;
        if (it->snaps && h == it->last_hash) continue;
        Snap *s = malloc(sizeof *s + it->size);
        if (!s) continue;
        memcpy(s->bytes, (const void *)(uintptr_t)it->addr, it->size);
        // (a write between the hash and the copy: the copy holds newer bytes than its hash; hashed again from the copy)
        s->hash = vk_texpre_hash(s->bytes, it->size), s->no = no, s->older = it->snaps;
        if (it->snaps) it->hot_until = no + HOT_SUBMITS;   // a change seen here (not the first copy)
        it->snaps = s, it->last_hash = s->hash;
        st_copied += it->size, st_copies++;
    }
    plat_mutex_unlock(&as_lock);
    st_ns += kern_now_ns() - t0;
    if (++st_subs >= 3600) {
        double n = (double)st_subs;
        rt_log("vk: textures taken at the submit, per submit: %d in the set, %.1f KiB hashed, %.1f KiB copied (%.2f copies), "
               "%.3f ms; %.1f uploads from a copy; %llu left the set (MKW_TEX_AT_SUBMIT, hot only)", nitems, st_hashed / n / 1024.0,
               st_copied / n / 1024.0, st_copies / n, st_ns / n / 1e6, st_hits / n, (unsigned long long)st_dropped);
        st_subs = st_hashed = st_copied = st_copies = st_ns = st_hits = st_dropped = 0;
    }
}

// The replay (tex_lock held), recording submission no: the copy the submit saw, its hash in *hash; NULL when there is
// none (not in the set, no copy at or before no: the caller reads guest memory). The bytes stay valid until the next
// submit after no is replayed.
const uint8_t *vk_tex_at_submit_get(uint64_t storage, uint64_t size, uint64_t no, uint64_t *hash) {
    if (vk_tex_at_submit_kib() <= 0 || !no) return NULL;
    const uint8_t *b = NULL;
    plat_mutex_lock(&as_lock);
    Item *it = slot_of(storage, 0);
    if (it && it->size == size) {
        it->asked_no = no;
        for (Snap *s = it->snaps; s; s = s->older)
            if (s->no <= no) {
                b = s->bytes, *hash = s->hash;
                break;
            }
    }
    plat_mutex_unlock(&as_lock);
    return b;
}

void vk_tex_at_submit_hit(void) { __atomic_fetch_add(&st_hits, 1, __ATOMIC_RELAXED); }

// The replay found new content in storage of the set (or it joined the set by changing): taken at the submits from now on.
void vk_tex_at_submit_heat(uint64_t storage, uint64_t size) {
    if (vk_tex_at_submit_kib() <= 0 || !storage || size > (uint64_t)kib << 10) return;
    vk_tex_at_submit_add(storage, size);
    plat_mutex_lock(&as_lock);
    Item *it = slot_of(storage, 0);
    if (it) it->hot_until = __atomic_load_n(&vk_replay_submit, __ATOMIC_RELAXED) + HOT_SUBMITS;
    plat_mutex_unlock(&as_lock);
}
