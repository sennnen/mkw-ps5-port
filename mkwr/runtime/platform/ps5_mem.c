// PS5 implementation of platform.h, virtual memory and the fault handler. Ours (D-054).
//
// A title gets ~420 MiB of flexible memory (anonymous mappings, libc) and ~12 GiB of direct memory, which must be
// mapped explicitly. So every range here is a sceKernelReserveVirtualRange reservation, and direct memory is mapped
// into it in 64 KiB units (the allocation granularity) the first time a unit is touched: by our code through the fault
// handler (as the earlier PS5 runtime's lazy heap did, D-050), by the kernel or the GPU through ps5_mem_touch first
// (the kernel answers EFAULT instead of faulting). A unit, once backed, stays backed: decommit zeroes it.
//
// Pages: the console's are 16 KiB, platform.h's 4 KiB. A byte per 4 KiB guest page (pstate, as on Linux) keeps the
// state the runtime asked for; each 16 KiB host page gets the most permissive state of its four, so a protection finer
// than a host page lets more through, never less (a write to a 4 KiB page made read-only next to a writable one is not
// caught). Only memory the GPU imports (ps5_mem_pin) is mapped for the GPU too: the console caps GPU-visible
// mappings, and RADV's own allocations take most of that budget.
//
// Write watch (ours, D-055): by page protection, see "the write watch" below; MKW_PS5_WRITE_WATCH=0 turns it off
// (plat_mem_written then says untracked). Not available: writes through the protection (plat_mem_poke fails: no read
// traps, GPU writes are copied back at the fence).
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifdef MKW_PS5_HOSTTEST   // tests/ps5_mem: this file built for the Mac over a model of the console's memory calls
#include "ps5_hosttest.h"
#else
#include <pthread_np.h>
#include <ps5platform/heap.h>
#include <ps5platform/kernel.h>
// The faulting access, as the console's (FreeBSD, x86-64) signal context gives it.
#define UC_ERR(u) ((long)(u)->uc_mcontext.mc_err)
#define UC_PC(u) ((uintptr_t)(u)->uc_mcontext.mc_rip)
#define UC_SP(u) ((uint64_t)(u)->uc_mcontext.mc_rsp)
#define UC_FP(u) ((uint64_t)(u)->uc_mcontext.mc_rbp)
#endif

#define XXH_INLINE_ALL
#include <xxhash.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#include "platform.h"
#include "ps5_int.h"

#define PG 4096ull
#define HPG 0x4000ull                 // a host page
#define UNIT 0x10000ull               // direct memory's granularity
#define CHUNK 0x200000ull             // what one fault backs at most: the 2 MiB block around it
#ifndef PS_LIMIT   // the host test (tests/ps5_mem) moves the guest's ranges where the Mac and its sanitizers allow them
#define PS_LIMIT (1ull << 39)
#endif
#define VA_LIMIT (1ull << 47)
#define GIB_SHIFT 30
#define UNITS_PER_GIB (1u << (GIB_SHIFT - 16))
#define HPS_PER_GIB (1u << (GIB_SHIFT - 14))
enum { PS_FREE, PS_RESERVED, PS_NONE, PS_READ, PS_RW };
#define GPU_RW (PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE)

// ---- the unit maps: for each GiB of the address space that holds a reservation of ours, two bits per 64 KiB unit,
// allowed (may be backed on a touch) and backed. A GiB's map is made when a reservation covers it, outside the handler.
typedef struct {
    uint8_t allowed[UNITS_PER_GIB / 8];
    uint8_t backed[UNITS_PER_GIB / 8];
    uint8_t pinned[UNITS_PER_GIB / 8];  // imported by the GPU (ps5_mem_pin): never given back
    uint8_t watched[UNITS_PER_GIB / 8]; // in a watched reservation, write watch on (D-055)
    uint8_t zseen[UNITS_PER_GIB / 8];   // all zeroes at the reclaimer's last pass (MKW_PS5_ZERO_RECLAIM)
    uint8_t ro[UNITS_PER_GIB / 8];      // MKW_PS5_SWAP: write-protected by us (ps5_mem_cold_begin); back_lock
    uint8_t cold[UNITS_PER_GIB / 8];    // and unchanged since its stamp was given (ps5_mem_cold_commit): may be paged out
    uint8_t swapped[UNITS_PER_GIB / 8]; // not backed: its content is in the swap file, slot phys[]
    uint8_t recent[UNITS_PER_GIB / 8];  // paged in since the last pass: left alone for one pass
    uint8_t loading[UNITS_PER_GIB / 8]; // paged out, and a thread is reading it back with no lock held (page_in)
    uint8_t nopack[UNITS_PER_GIB / 8];  // MKW_PS5_CRAM: cold, but it did not pack small enough; until it is opened
    uint8_t mine[UNITS_PER_GIB / 8];    // MKW_PS5_CRAM: made cold by the reclaimer (idle memory), not by the texture cache
    struct GibIdle *idle;               // MKW_PS5_CRAM: what the reclaimer knows of each unit (made at a pass); back_lock
    uint32_t stamp[UNITS_PER_GIB];      // of a cold unit: the commit that made it so
    uint32_t phys[UNITS_PER_GIB];       // the backing's direct memory offset >> 16, for giving it back
    uint8_t hprot[HPS_PER_GIB];         // per host page, the protection we last gave it (the protection cache below)
    uint8_t tracked;                    // a guest reservation (below PS_LIMIT, pstate applies)
} GibMap;
// MKW_PS5_CRAM (D-077): per unit, the low half of its content's hash at the reclaimer's last pass, the passes in a row
// that found it unchanged (ticks of at least 5 s; for a write-protected unit, the ticks since it was last paged in),
// and how often it came back after it was packed: each time doubles the quiet time it needs before it is packed again.
typedef struct GibIdle {
    uint32_t hash[UNITS_PER_GIB];
    uint8_t same[UNITS_PER_GIB];
    uint8_t heat[UNITS_PER_GIB];
} GibIdle;
static GibMap *gib[VA_LIMIT >> GIB_SHIFT];
static uint8_t *pstate;                // PS_LIMIT / PG bytes, itself lazily backed
static PlatMutex vm_lock = PLAT_MUTEX_INIT;   // reservations, commits and protections
static volatile int32_t back_lock;     // backing: a spin lock, taken in the fault handler too
static int64_t dmem_end;
static volatile int64_t backed_bytes;
static uint64_t released_bytes;    // back_lock

static GibMap *gm(uint64_t a) { return a < VA_LIMIT ? gib[a >> GIB_SHIFT] : NULL; }
// A byte of a map read without back_lock (a hint, looked at again under the lock): the maps change under the lock only.
static uint8_t map_hint(const uint8_t *m, uint64_t i) { return __atomic_load_n(&m[i], __ATOMIC_RELAXED); }
static int unit_bit(const uint8_t *m, uint64_t a) { uint64_t u = (a >> 16) & (UNITS_PER_GIB - 1); return m[u >> 3] >> (u & 7) & 1; }
static void unit_set(uint8_t *m, uint64_t a) { uint64_t u = (a >> 16) & (UNITS_PER_GIB - 1); m[u >> 3] |= (uint8_t)(1u << (u & 7)); }
static void unit_clear(uint8_t *m, uint64_t a) { uint64_t u = (a >> 16) & (UNITS_PER_GIB - 1); m[u >> 3] &= (uint8_t)~(1u << (u & 7)); }
static uint32_t *unit_phys(uint64_t a) { return &gm(a)->phys[(a >> 16) & (UNITS_PER_GIB - 1)]; }
static int is_allowed(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->allowed, a); }
static int is_backed(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->backed, a); }
// GPU access only where the GPU imports memory (ps5_mem_pin): the console refuses CPU+GPU mappings past a budget
// (sceKernelMapDirectMemory ENOMEM at ~3 GiB of ours with RADV's own allocations; run 13, 2026-11-10).
static int gpu_of(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->pinned, a) ? GPU_RW : 0; }

// ---- cold memory and the swap file (ours, D-064; MKW_PS5_SWAP=1, off by default). The PS5 GPU samples no ASTC, so
// every texture is held twice: the game's storage (guest memory we back) and the BC image made from it, both out of
// the one 12 GiB direct pool. After an upload the storage is only read again by the texture hash (MKW_TEX_HASH), by
// an upload after an eviction, and by the game if it ever does. So the texture cache (vk_tex_upload.c) names it:
//   ps5_mem_cold_begin   the 64 KiB units wholly inside the storage lose CPU write access (the ro bit; host_prot),
//                        before the storage is hashed. A write from then on faults: cold_fault opens the units
//                        around it again (ro and cold cleared) and the write retries. The kernel does not fault:
//                        ps5_mem_touch opens what it is about to fill, as for the write watch.
//   ps5_mem_cold_commit  after the hash matched what the image holds: units still write-protected become cold under
//                        a stamp (units that all carry one stamp already keep it: two textures over one storage).
//   ps5_mem_cold_check   every unit inside still carries that stamp (cold, or paged out): nothing wrote to them since
//                        the hash, so only the ends outside whole units need hashing.
// Under memory pressure (the zero reclaimer's pass) cold units are written to the swap file in runs of up to 1 MiB and
// their direct memory is released; the unit is then unbacked like any lazy unit, and the first touch (the fault
// handler, ps5_mem_touch for the kernel, ps5_mem_pin for the GPU) backs it again with its content read from the file
// through the clearing window, before it is mapped, still write-protected and cold. Content is never lost or changed,
// whoever reads it, so this is sound for any memory; the stamps only let the texture cache skip its hash.
// Every bit, the slots and the protection that goes with them change under back_lock.
#define SWAP_SLOTS_MAX (1u << 17)     // 8 GiB of 64 KiB slots
#define SWAP_RUN 16u                  // units one pwrite carries, back_lock held: 1 MiB
// The swap is a set of files of one batch each (D-068): slot s is unit s % swap_batch of file s / swap_batch. A write
// goes to a file that holds nothing, so no thread reads a file while it is written (a read waited behind the write:
// 266 ms a 64 KiB read in run sw1, 3 ms in sw0 where the lock kept the two apart; taken to be the file's lock in the
// kernel, UNVERIFIED). Files are opened when first written and stay open.
#define SWAP_FILES_MAX 512u
static int swap_fds[SWAP_FILES_MAX];             // -1 not opened yet, -2 cannot be opened
static uint16_t swap_live[SWAP_FILES_MAX];       // slots in use in each file
static uint32_t swap_files, swap_file_next;      // files in all; where the search for an empty one starts
static char swap_base[300];                      // the files are <swap_base>.NNN
static int swap_oflags;                          // O_DIRECT or 0 (MKW_PS5_SWAP_DIRECT, or what the probe found faster)
static uint64_t swap_write_piece;                // MKW_PS5_SWAP_WRITE_KB: bytes a write call carries (0: the batch)
static volatile int swap_on;          // the swap is set up (ps5_mem_reclaim_start)
static uint64_t swap_map[SWAP_SLOTS_MAX / 64];   // a bit per slot in use
static uint32_t swap_cap, swap_used;             // slots allowed, in use
#define PIN_WINDOWS 4
static uint64_t pin_win;                         // PIN_WINDOWS reservations of a unit each: where page_in reads into
static volatile int32_t pin_busy[PIN_WINDOWS];
static volatile int64_t swap_rfaults, swap_wfaults;   // faults on paged-out units: reads, writes
static uint64_t swap_in_max_ns, swap_out_max_ns, swap_in_calls;
static uint64_t swap_pass_bytes = 128ull << 20;  // MKW_PS5_SWAP_PASS_MIB: the most one pass pages out
static uint64_t swap_below_mib = 1024;           // MKW_PS5_SWAP_BELOW_MIB: paging only while less direct memory is free in all
#define SWAP_BATCH_MAX 1024u                     // units: 64 MiB
// swap_batch (above slot_alloc): MKW_PS5_SWAP_BATCH_MIB (16) in units: what a file holds and a write carries
static uint8_t *swap_buf;                        // the batch's copy, backed at the start: what is written, no lock held
static struct { uint64_t a; uint32_t stamp; } swap_item[SWAP_BATCH_MAX];   // the batch's units (the pass's thread)
static volatile int32_t swap_busy;               // a pass is running (the reclaim thread, or an emergency's)
static uint64_t swap_cur;                        // unit index where the next pass's scan starts
static uint64_t swap_out_calls, swap_skipped;    // writes made; units written whose page-out was cancelled (written to since)
static uint32_t cold_seq;             // the last stamp given
static volatile int64_t cold_units, swapped_units, ro_units;
static uint64_t swap_out_bytes, swap_in_bytes, swap_out_ns, swap_in_ns, cold_opens, swap_errors, swap_full;
static int is_ro(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->ro, a); }
static int is_swapped(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->swapped, a); }
static uint32_t *unit_stamp(uint64_t a) { return &gm(a)->stamp[(a >> 16) & (UNITS_PER_GIB - 1)]; }

static uint32_t swap_batch;   // units a file holds, and a write carries (below)
static int slot_fd(uint32_t slot) { return swap_fds[slot / swap_batch]; }
static uint64_t slot_off(uint32_t slot) { return (uint64_t)(slot % swap_batch) * UNIT; }

// ---- the packed store (ours, D-077; MKW_PS5_CRAM, on by default on the console since runs cr3, gq4-gq7): the swap with memory in place of the files.
// The console's storage took ~1.5 MiB/s under load (runs sw1, sw2: a Grand Prix survived, at 0.42-0.65x); the same
// units packed with zstd and kept in direct memory come back in a fraction of a millisecond. Everything above and
// below stays as the swap has it (the cold units, their stamps, the faults, page_in's windows): only where a unit's
// content goes differs. A unit is stored when it packs into CRAM_MAX_SLOTS 4 KiB slots (48 KiB) or fewer, in a row
// inside one 64 KiB chunk of the store; a unit that does not is marked (nopack) and left alone until it is written.
// Measured on the dump's files in 64 KiB units (LZ4 level 1, which zstd level 1 betters a little): textures 0.52 of
// their size (a third of the units under 0.2, another third hardly at all), models 0.51.
// The chunks are direct memory of the store's own, mapped into one reservation; CRAM_SPARE empty ones are kept backed
// so that packing can start with nothing free in the pool (each unit packed frees 64 KiB for the next chunk).
// phys[] of a paged-out unit is its first slot. Everything here is called with back_lock held, the loads apart:
// page_in loads a unit whose `loading` bit keeps its slots in place.
#define CRAM_SLOT 4096u
#define CRAM_CHUNK_SLOTS 16u
#define CRAM_MAX_SLOTS 12u
#define CRAM_SPARE 16u
#define CRAM_NOPHYS 0xffffffffu
typedef struct { uint32_t csize, check; } CramHdr;   // before the packed bytes: their count, the unit's hash (low half)
static volatile int cram_on;
static uint8_t *cram_base;
// The search for room is bounded (it runs under back_lock, and a 2 GiB store has 32768 chunks): the chunk filled
// last, then CRAM_SCAN chunks from a cursor that moves on when they had none, then an empty chunk (a short list: at
// most CRAM_SPARE are kept), then a new one at the lowest free place (cram_hole).
#define CRAM_SCAN 128u
#define CRAM_ELIST (2 * CRAM_SPARE)
static uint32_t cram_chunks, cram_hi, cram_backed, cram_empty, cram_scan, cram_last = 0xffffffffu, cram_hole;
static uint32_t cram_elist[CRAM_ELIST], cram_nelist;   // empty chunks (an entry may be in use again: looked at when taken)
static uint16_t *cram_bits;                       // per chunk: its slots in use
static uint32_t *cram_phys;                       // per chunk: its direct memory offset >> 16, CRAM_NOPHYS not backed
static uint64_t cram_units, cram_bytes, cram_slots;   // units stored, their packed bytes with headers, slots in use
static uint64_t cram_bad;                         // loads that did not give the unit back (the store damaged)
static volatile int64_t cram_nopack_units, cram_mine_units;
static ZSTD_DCtx *cram_dctx[PIN_WINDOWS + 1];     // one per page_in window, the last for loads under back_lock
static ZSTD_CCtx *cram_cctx;                      // the pass's
static int cram_level = 1;

static void cram_elist_push(uint32_t c) {
    if (cram_nelist < CRAM_ELIST) cram_elist[cram_nelist++] = c;
}

static int cram_chunk_back(uint32_t c) {
    int64_t phys = 0;
    if (sceKernelAllocateDirectMemory(0, dmem_end, UNIT, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys)) return 0;
    void *want = cram_base + (uint64_t)c * UNIT, *at = want;
    if (sceKernelMapDirectMemory(&at, UNIT, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE, PS5_KERNEL_MAP_FIXED, phys,
                                 UNIT) || at != want) {
        sceKernelReleaseDirectMemory(phys, UNIT);
        return 0;
    }
    cram_phys[c] = (uint32_t)(phys >> 16), cram_bits[c] = 0;
    cram_backed++, cram_empty++;
    if (c >= cram_hi) cram_hi = c + 1;
    while (cram_hole < cram_chunks && cram_phys[cram_hole] != CRAM_NOPHYS) cram_hole++;
    cram_elist_push(c);
    return 1;
}

static int cram_chunk_drop(uint32_t c) {   // an empty chunk's memory back to the pool; 0: kept (empty)
    void *want = cram_base + (uint64_t)c * UNIT, *at = want;
    if (sceKernelReserveVirtualRange(&at, UNIT, PS5_KERNEL_MAP_FIXED, UNIT) || at != want) return 0;
    sceKernelReleaseDirectMemory((int64_t)cram_phys[c] << 16, UNIT);
    cram_phys[c] = CRAM_NOPHYS;
    cram_backed--, cram_empty--;
    if (c < cram_hole) cram_hole = c;
    while (cram_hi && cram_phys[cram_hi - 1] == CRAM_NOPHYS) cram_hi--;
    return 1;
}

// Where k slots in a row are free in chunk x, a chunk in use; -1 none.
static int cram_fit(uint32_t x, uint32_t mask, uint32_t k) {
    if (x >= cram_hi || cram_phys[x] == CRAM_NOPHYS || !cram_bits[x]) return -1;
    for (uint32_t q = 0; q + k <= CRAM_CHUNK_SLOTS; q++)
        if (!((cram_bits[x] >> q) & mask)) return (int)q;
    return -1;
}

// k slots in a row in one chunk: the first slot, -1 none (the store is full, or the pool gave no chunk). back_lock.
static int64_t cram_alloc(uint32_t k) {
    if (!k || k > CRAM_MAX_SLOTS) return -1;
    const uint32_t mask = (1u << k) - 1;
    int64_t c = -1;
    int p = cram_fit(cram_last, mask, k);
    if (p >= 0) c = cram_last;
    for (uint32_t i = 0, n = cram_hi < CRAM_SCAN ? cram_hi : CRAM_SCAN; c < 0 && i < n; i++) {
        uint32_t x = (cram_scan + i) % cram_hi;
        if ((p = cram_fit(x, mask, k)) >= 0) c = x, cram_scan = x;
    }
    if (c < 0 && cram_hi) cram_scan = (cram_scan + CRAM_SCAN) % cram_hi;   // none there: the next search looks on
    while (c < 0 && cram_nelist) {
        uint32_t x = cram_elist[--cram_nelist];
        if (x < cram_hi && cram_phys[x] != CRAM_NOPHYS && !cram_bits[x]) c = x, p = 0;
    }
    if (c < 0) {
        uint32_t x = cram_hole;
        if (x >= cram_chunks || !cram_chunk_back(x)) return -1;
        c = x, p = 0;
    }
    if (!cram_bits[c]) cram_empty--;
    cram_bits[c] |= (uint16_t)(mask << p);
    cram_slots += k;
    cram_last = (uint32_t)c;
    return c * CRAM_CHUNK_SLOTS + p;
}

static uint32_t cram_slots_of(uint32_t csize) { return (csize + (uint32_t)sizeof(CramHdr) + CRAM_SLOT - 1) / CRAM_SLOT; }

static void cram_free(uint32_t slot) {
    uint32_t c = slot / CRAM_CHUNK_SLOTS, p = slot % CRAM_CHUNK_SLOTS;
    if (c >= cram_chunks || cram_phys[c] == CRAM_NOPHYS) return;
    const CramHdr *h = (const CramHdr *)(cram_base + (uint64_t)slot * CRAM_SLOT);
    uint32_t k = cram_slots_of(h->csize);
    if (!k || k > CRAM_MAX_SLOTS || p + k > CRAM_CHUNK_SLOTS) return;   // not a header of ours: nothing is freed
    cram_bits[c] &= (uint16_t)~(((1u << k) - 1) << p);
    cram_slots -= k, cram_units--, cram_bytes -= h->csize + sizeof *h;
    if (!cram_bits[c] && (++cram_empty <= CRAM_SPARE || !cram_chunk_drop(c))) cram_elist_push(c);
}

// The unit stored at slot, unpacked into dst (64 KiB): 1 when it is the unit that was packed. No lock needed while
// the slots cannot be freed (back_lock, or the unit's `loading` bit); d is the caller's own context.
static int cram_load(uint32_t slot, void *dst, ZSTD_DCtx *d) {
    const CramHdr *h = (const CramHdr *)(cram_base + (uint64_t)slot * CRAM_SLOT);
    if (!d || slot / CRAM_CHUNK_SLOTS >= cram_chunks || !h->csize || cram_slots_of(h->csize) > CRAM_MAX_SLOTS) return 0;
    size_t n = ZSTD_decompressDCtx(d, dst, UNIT, h + 1, h->csize);
    return !ZSTD_isError(n) && n == UNIT && (uint32_t)XXH3_64bits(dst, UNIT) == h->check;
}

// k slots in a row in one file, -1: none. First a file that holds nothing (no reader can be in it), from the one
// after the last used; else, when every file holds something, the first run of k free slots in any (a reader of that
// file may then wait behind the write). back_lock held.
static int slot_alloc(uint32_t k) {
    if (!k || k > swap_batch) return -1;
    int first = -1;
    for (uint32_t i = 0; i < swap_files && first < 0; i++) {
        uint32_t f = (swap_file_next + i) % swap_files;
        if (!swap_live[f] && swap_fds[f] != -2) first = (int)(f * swap_batch), swap_file_next = (f + 1) % swap_files;
    }
    for (uint32_t f = 0; f < swap_files && first < 0; f++) {
        if (swap_fds[f] == -2) continue;
        for (uint32_t i = f * swap_batch, run = 0; i < (f + 1) * swap_batch; i++) {
            if (swap_map[i >> 6] >> (i & 63) & 1) { run = 0; continue; }
            if (++run == k) { first = (int)(i + 1 - k); break; }
        }
    }
    if (first < 0) return -1;
    for (uint32_t j = (uint32_t)first; j < (uint32_t)first + k; j++) swap_map[j >> 6] |= 1ull << (j & 63);
    swap_used += k, swap_live[(uint32_t)first / swap_batch] += (uint16_t)k;
    return first;
}

static void slot_free(uint32_t i) {
    if (__atomic_load_n(&cram_on, __ATOMIC_RELAXED)) {
        cram_free(i);
        return;
    }
    if (i >= swap_cap || !(swap_map[i >> 6] >> (i & 63) & 1)) return;
    swap_map[i >> 6] &= ~(1ull << (i & 63));
    swap_used--, swap_live[i / swap_batch]--;
}

// The paged-out units of [va, va + n) read from the file into dst + (unit - va): the clearing window before the map
// (zero_phys), or the units themselves when there is no window. back_lock held; runs in the fault handler: system
// calls and the maps only.
static void swap_fill(uint64_t dst, uint64_t va, uint64_t n) {
    if (__atomic_load_n(&cram_on, __ATOMIC_RELAXED)) {   // D-077: unpacked from the store
        for (uint64_t u = va; u < va + n; u += UNIT) {
            if (!is_swapped(u)) continue;
            void *p = (void *)(uintptr_t)(dst + (u - va));
            uint64_t t0 = plat_now_ns();
            if (!cram_load(*unit_phys(u), p, cram_dctx[PIN_WINDOWS])) {
                char line[160];
                snprintf(line, sizeof line, "platform: cram: unit %#llx did not unpack from slot %u: zeroes instead",
                         (unsigned long long)u, *unit_phys(u));
                ps5_log(line);
                memset(p, 0, UNIT);
                swap_errors++, cram_bad++;
            }
            swap_in_ns += plat_now_ns() - t0;
        }
        return;
    }
    if (!swap_batch) return;
    for (uint64_t u = va; u < va + n;) {
        if (!is_swapped(u)) { u += UNIT; continue; }
        uint32_t slot = *unit_phys(u);
        uint64_t v = u + UNIT, done = 0, t0 = plat_now_ns();
        while (v < va + n && is_swapped(v) && *unit_phys(v) == slot + (uint32_t)((v - u) >> 16) &&
               *unit_phys(v) / swap_batch == slot / swap_batch)
            v += UNIT;
        char *p = (char *)(uintptr_t)(dst + (u - va));
        while (done < v - u) {
            ssize_t k = pread(slot_fd(slot), p + done, (size_t)(v - u - done), (off_t)(slot_off(slot) + done));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) {   // the content is lost: said every time, the game will not survive it for long
                char line[160];
                snprintf(line, sizeof line, "platform: swap: reading %#llx+%#llx back failed (%zd, errno %d): zeroes instead",
                         (unsigned long long)u, (unsigned long long)(v - u), k, errno);
                ps5_log(line);
                swap_errors++;
                break;
            }
            done += (uint64_t)k;
        }
        swap_in_ns += plat_now_ns() - t0;
        u = v;
    }
}

static int maps_for(uint64_t a, uint64_t n, int tracked) {   // vm_lock held
    for (uint64_t g = a >> GIB_SHIFT; g <= (a + n - 1) >> GIB_SHIFT; g++) {
        if (g >= VA_LIMIT >> GIB_SHIFT) return 0;
        if (!gib[g] && !(gib[g] = calloc(1, sizeof(GibMap)))) return 0;
        if (tracked) gib[g]->tracked = 1;
    }
    return 1;
}

static void allow(uint64_t a, uint64_t n) {   // vm_lock held; units covering [a, a + n)
    for (uint64_t u = a & ~(UNIT - 1); u < a + n; u += UNIT) unit_set(gm(u)->allowed, u);
}

// ---- the protection cache: the protection each host page has (what we last set: the kernel's CPU and GPU bits), so a
// sceKernelMprotect that would change nothing is not made (each costs ~60 us on this console whatever its size or
// effect; platprobe 2026-11-11). A byte per host page in its GiB's map: 0 unknown (the call is made), else HP_KNOWN |
// the protection. Set wherever a mapping or a protection is made, under back_lock where the protection's call is
// (plat_mem_protect's untracked branch: vm_lock, as its call). Never allocates or faults: the maps are calloc'd.
#define HP_KNOWN 0x80
static volatile int64_t mp_n_made, mp_n_skipped, mp_n_set, mp_n_kept;   // calls made and saved; host pages changed, kept
static uint8_t *hp_at(uint64_t h) { return &gm(h)->hprot[(h >> 14) & (HPS_PER_GIB - 1)]; }
static void hp_set(uint64_t lo, uint64_t hi, int p) {   // host pages [lo, hi) have p now (p < 0: unknown)
    for (uint64_t h = lo; h < hi; h += HPG) __atomic_store_n(hp_at(h), (uint8_t)(p < 0 ? 0 : p | HP_KNOWN), __ATOMIC_RELAXED);
}
static void hp_protect(uint64_t lo, uint64_t hi, int p) {
    hp_set(lo, hi, sceKernelMprotect((void *)(uintptr_t)lo, hi - lo, p) ? -1 : p);
}

// ---- the write watch (ours, D-055). A watched reservation (plat_mem_reserve watch=1) keeps a dirty bit per 4 KiB page
// and an armed bit per 16 KiB host page. An armed host page has no CPU write access (host_prot): its first write
// faults, and the handler marks its read-write 4 KiB pages dirty, disarms it and gives the write access back.
// plat_mem_written lists the dirty pages; a reset clears those and arms their host pages again. A commit is not a
// write: committed pages start armed and clean. The kernel answers EFAULT instead of faulting, so ps5_mem_touch
// disarms the pages a read is about to fill (marked dirty) and holds them open for KHOLD_MS, during which resets
// leave them dirty and open. Every change of an armed bit, with the protection that goes with it, is made under
// back_lock, so the handler and a reset never interleave: a write is never lost; a spurious dirty page only costs an
// upload. The bitmaps live in one lazy reservation above PS_LIMIT; the parts for a watched range are backed when it is
// reserved, so the handler never faults on them.
#define KHOLD_MS 2000u
static uint64_t *ww_dirty;   // a bit per 4 KiB page below PS_LIMIT
static uint64_t *ww_armed;   // a bit per host page
static uint32_t *ww_hold;    // per 64 KiB unit: open for the kernel until this ms time (0: not)
static int ww_on = -1;       // MKW_PS5_WRITE_WATCH, read at the first watched reservation
static volatile int64_t ww_n_faults, ww_n_kernel, ww_n_reported, ww_n_rearmed, ww_n_mprotects, ww_n_held;

static int is_watched(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->watched, a); }
static int is_armed(uint64_t h) {
    uint64_t j = h / HPG;
    return (int)(__atomic_load_n(&ww_armed[j >> 6], __ATOMIC_RELAXED) >> (j & 63) & 1);
}
static uint32_t ms_now(void) { uint32_t t = (uint32_t)(plat_now_ns() / 1000000u); return t ? t : 1; }
// A system call costs ~22 us on the console (getpid, clock_gettime; platprobe 2026-11-11), so the clock is read only
// while a hold may still be open: ww_hold_last is the latest hold's end (back_lock), 0 once it has passed.
static uint32_t ww_hold_last;
static uint32_t hold_now(void) {   // back_lock held: the time, or 0 when no hold can be open
    if (!ww_hold_last) return 0;
    uint32_t now = ms_now();
    if ((int32_t)(ww_hold_last - now) <= 0) ww_hold_last = 0;
    return ww_hold_last ? now : 0;
}
static int held(uint64_t h, uint32_t now) {   // now from hold_now
    if (!now) return 0;
    uint32_t t = __atomic_load_n(&ww_hold[h / UNIT], __ATOMIC_RELAXED);
    return t && (int32_t)(t - now) > 0;
}

// The CPU protection the 4 KiB pages of the host page at h ask for: the most permissive (untracked ranges: read-write).
static int page_prot(uint64_t h) {
    GibMap *g = gm(h);
    if (!g || !g->tracked || h >= PS_LIMIT) return PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;
    int best = 0;
    for (uint64_t p = h; p < h + HPG; p += PG) {
        int s = pstate[p / PG];
        int v = s == PS_RW ? 2 : s == PS_READ ? 1 : 0;
        if (v > best) best = v;
    }
    return best == 2 ? PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE : best == 1 ? PS5_KERNEL_PROT_CPU_READ : 0;
}

// The CPU protection of the host page at h: page_prot without write access while it is armed.
static int host_prot(uint64_t h) {
    int p = page_prot(h);
    if ((p & PS5_KERNEL_PROT_CPU_WRITE) && is_watched(h) && is_armed(h)) p &= ~PS5_KERNEL_PROT_CPU_WRITE;
    if ((p & PS5_KERNEL_PROT_CPU_WRITE) && is_ro(h)) p &= ~PS5_KERNEL_PROT_CPU_WRITE;   // D-064: a cold unit's write faults
    return p;
}

// The backed host pages over [a, a + n) take the CPU protection cpu (host_prot where cpu < 0) with their GPU access:
// one mprotect per run of pages wanting one protection, made only where a page's cached protection differs (a run
// spans the pages between that have it already). The number of calls. back_lock held wherever a watched page may be
// in the range.
static int prot_run(uint64_t a, uint64_t n, int cpu) {
    uint64_t end = (a + n + HPG - 1) & ~(HPG - 1), rlo = 0, rhi = 0, rset = 0;   // the run: [rlo, rset) to change
    int64_t calls = 0, runs = 0, set = 0, kept = 0;   // runs: the calls made without the cache
    int rp = -1, last = -1;
    for (uint64_t h = a & ~(HPG - 1); h < end; h += HPG) {
        if (!is_backed(h)) {
            last = -1;
            h = (h | (UNIT - 1)) + 1 - HPG;
            continue;
        }
        int p = (cpu < 0 ? host_prot(h) : cpu) | gpu_of(h);
        if (p != last) runs++, last = p;
        int have = __atomic_load_n(hp_at(h), __ATOMIC_RELAXED) == (p | HP_KNOWN);
        have ? kept++ : set++;
        if (rset && rhi == h && rp == p) {
            rhi += HPG;
            if (!have) rset = rhi;
        } else if (!have) {
            if (rset) hp_protect(rlo, rset, rp), calls++;
            rlo = h, rhi = rset = h + HPG, rp = p;
        }
    }
    if (rset) hp_protect(rlo, rset, rp), calls++;
    if (calls) __atomic_add_fetch(&mp_n_made, calls, __ATOMIC_RELAXED);
    if (runs > calls) __atomic_add_fetch(&mp_n_skipped, runs - calls, __ATOMIC_RELAXED);
    if (set) __atomic_add_fetch(&mp_n_set, set, __ATOMIC_RELAXED);
    if (kept) __atomic_add_fetch(&mp_n_kept, kept, __ATOMIC_RELAXED);
    return (int)calls;
}

// Host pages over [a, a + n) that are backed take their protection; the number of mprotect calls.
static int apply_prot(uint64_t a, uint64_t n) { return prot_run(a, n, -1); }

// The cache's counters every ~10 s (vm_lock held, from a caller's thread; the clock is the TSC).
static void mp_log(void) {
    static uint64_t next;
    static int64_t last[4];
    uint64_t now = plat_now_ns();
    if (now < next) return;
    int first = !next;
    next = now + 10000000000ull;
    int64_t c[4] = {mp_n_made, mp_n_skipped, mp_n_set, mp_n_kept};
    if (!first && (c[0] != last[0] || c[1] != last[1])) {
        char line[300];
        snprintf(line, sizeof line, "platform: mprotect, last 10 s: %lld calls made, %lld skipped (protection cache: "
                 "%lld host pages changed, %lld had it already); since the start %lld made, %lld skipped",
                 (long long)(c[0] - last[0]), (long long)(c[1] - last[1]), (long long)(c[2] - last[2]),
                 (long long)(c[3] - last[3]), (long long)c[0], (long long)c[1]);
        ps5_log(line);
    }
    memcpy(last, c, sizeof c);
}

// A thread holding back_lock must not be stopped by an interruption (ps5.c, plat_intr_stop): the interrupting thread
// could fault on an armed page and spin on the lock forever. The futex stand-in's flag makes the interruption skip it.
extern _Thread_local volatile int ps5_in_futex;
static _Thread_local int back_saved;
// The owner's thread id: a fault on the thread that holds back_lock must not wait for it (it would spin forever,
// run 28's hang); the handler sends such a fault straight to the crash report.
static volatile int32_t back_owner;
// D-090: the reclaimer's passes against everyone else. perf-s1's worst frames (62-440 ms, a submission's chunks up to
// 387 ms) sat inside one 2.5 s pass that released 487 MiB of zero units one at a time (protect, reserve, release: three
// VM calls under back_lock per unit) while the replay's and the game's threads faulted on memory it held or wanted. A
// waiter here spun, then sched_yield'ed (~25 us a call with kstuff) and caught the lock only if it was free at that
// instant: the pass let go of it for a few hundred ns between units, so a waiter could miss it for the whole pass; and
// the reclaimer ran at the default priority, below the replay threads and the game's high-priority threads
// (MKW_REPLAY_PRIO, kernel.c), so once preempted while holding the lock it waited for a core those waiters held
// (yielding, they keep their core from lower priorities). So now: a waiter is counted (back_waiters) and a pass gives
// the lock up between steps until nobody waits (pass_step); a waiter that has yielded 64 times sleeps 20 us at a time
// (MKW_PS5_BACK_NAP, 1), which frees its core for a holder of lower priority; the reclaimer runs above the others
// (MKW_PS5_RECLAIM_PRIO) and paces itself (MKW_PS5_PASS_DUTY). The waits are counted (the "mem stalls" line).
static volatile int32_t back_waiters;           // threads waiting for back_lock now, a pass's own thread not counted
static _Thread_local int in_pass;               // this thread runs a pass: 1 paced, 2 urgent (a caller waits for it)
static _Thread_local uint64_t back_t0;          // a pass's thread: when it took back_lock
static int back_nap = 1;                        // MKW_PS5_BACK_NAP
static volatile uint64_t st_wait_n, st_wait_ns, st_wait_max;   // other threads' waits for back_lock when it was taken
static volatile uint64_t st_hold_ns;            // back_lock held by passes
static volatile uint64_t st_fault_n, st_fault_ns, st_fault_max;   // faults in the handler, all kinds
static volatile uint64_t st_rfault_n, st_rfault_ns;               // of them on units a pass held read-only
static void st_max(volatile uint64_t *m, uint64_t v) {
    uint64_t o = __atomic_load_n(m, __ATOMIC_RELAXED);
    while (v > o && !__atomic_compare_exchange_n(m, &o, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
static void nap_ns(uint64_t ns) {   // a real sleep (plat_sleep_ns ends in a yield loop that holds the core)
    struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    nanosleep(&ts, NULL);
}
static void lock_back(void) {
    int s = ps5_in_futex;
    ps5_in_futex = 1;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    // Spin briefly, then yield, then nap: pure spinning can starve the holder when more threads spin than there are
    // CPUs or the spinners outrank it (runs 28 and 30 hung with every thread spinning here).
    if (__atomic_exchange_n(&back_lock, 1, __ATOMIC_ACQUIRE)) {
        int other = !in_pass;
        uint64_t t0 = plat_now_ns();
        if (other) __atomic_add_fetch(&back_waiters, 1, __ATOMIC_RELAXED);
        for (uint32_t i = 0; __atomic_load_n(&back_lock, __ATOMIC_RELAXED) || __atomic_exchange_n(&back_lock, 1, __ATOMIC_ACQUIRE); i++)
            if (i < 256) plat_pause();
            else if (i < 256 + 64 || !back_nap) sched_yield();
            else nap_ns(20000);
        if (other) {
            __atomic_sub_fetch(&back_waiters, 1, __ATOMIC_RELAXED);
            uint64_t dt = plat_now_ns() - t0;
            __atomic_add_fetch(&st_wait_n, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&st_wait_ns, dt, __ATOMIC_RELAXED);
            st_max(&st_wait_max, dt);
        }
    }
    if (in_pass) back_t0 = plat_now_ns();
    __atomic_store_n(&back_owner, (int32_t)pthread_getthreadid_np(), __ATOMIC_RELAXED);
    back_saved = s;
}
static void unlock_back(void) {
    int s = back_saved;
    if (in_pass) __atomic_add_fetch(&st_hold_ns, plat_now_ns() - back_t0, __ATOMIC_RELAXED);
    __atomic_store_n(&back_owner, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&back_lock, 0, __ATOMIC_RELEASE);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    ps5_in_futex = s;
}

// The read-write 4 KiB pages of the host page at h are written (as far as we know).
static void ww_mark(uint64_t h) {
    uint64_t i = h / PG, m = 0;
    for (uint64_t k = 0; k < HPG / PG; k++)
        if (pstate[i + k] == PS_RW) m |= 1ull << ((i + k) & 63);
    if (m) __atomic_or_fetch(&ww_dirty[i >> 6], m, __ATOMIC_RELAXED);
}
static void ww_disarm(uint64_t h) {
    uint64_t j = h / HPG;
    __atomic_and_fetch(&ww_armed[j >> 6], ~(1ull << (j & 63)), __ATOMIC_RELAXED);
}

// Arms the watched host pages over [a, a + n) (back_lock held; the caller applies the protection). A unit held open
// for the kernel stays open: its read-write pages count as written instead.
static void ww_arm(uint64_t a, uint64_t n) {
    uint64_t end = (a + n + HPG - 1) & ~(HPG - 1);
    uint32_t now = 0;
    int asked = 0;
    for (uint64_t h = a & ~(HPG - 1); h < end;) {
        uint64_t ue = (h | (UNIT - 1)) + 1, e = ue < end ? ue : end;
        if (is_watched(h)) {
            if (!asked) now = hold_now(), asked = 1;
            if (held(h, now)) {
                for (uint64_t x = h; x < e; x += HPG)
                    if (!is_armed(x)) ww_mark(x);
            } else {   // a unit's 4 host pages share one word
                uint64_t j0 = h / HPG, j1 = e / HPG;
                __atomic_or_fetch(&ww_armed[j0 >> 6], ((1ull << (j1 - j0)) - 1) << (j0 & 63), __ATOMIC_RELAXED);
            }
        }
        h = ue;
    }
}

// The 4 KiB pages of [a, a + n) are not written (decommitted).
static void ww_clear(uint64_t a, uint64_t n) {
    uint64_t end = (a + n + PG - 1) & ~(PG - 1);
    for (uint64_t p = a & ~(PG - 1); p < end;) {
        uint64_t ue = (p | (UNIT - 1)) + 1, e = ue < end ? ue : end;
        if (is_watched(p)) {   // a unit's 16 pages share one word
            uint64_t i0 = p / PG, i1 = e / PG;
            __atomic_and_fetch(&ww_dirty[i0 >> 6], ~(((1ull << (i1 - i0)) - 1) << (i0 & 63)), __ATOMIC_RELAXED);
        }
        p = ue;
    }
}

// Disarms the watched, backed, armed host pages over [a, a + n) that ask for write access, their read-write pages
// marked dirty; with apply, they get the write access now. back_lock held. The number disarmed.
static int ww_open_locked(uint64_t a, uint64_t n, int apply) {
    uint64_t lo = a & ~(HPG - 1), hi = (a + n + HPG - 1) & ~(HPG - 1), rlo = 0, rhi = 0;
    int k = 0;
    for (uint64_t h = lo; h < hi; h += HPG) {
        if (!is_watched(h)) {
            h = (h | (UNIT - 1)) + 1 - HPG;
            continue;
        }
        if (!is_backed(h) || !is_armed(h) || !(page_prot(h) & PS5_KERNEL_PROT_CPU_WRITE)) continue;
        ww_mark(h);
        ww_disarm(h);
        if (!k++) rlo = h;
        rhi = h + HPG;
    }
    if (k && apply) apply_prot(rlo, rhi - rlo);
    return k;
}

// Fresh direct memory is cleared before it is mapped where the guest can reach it (ours). Mapped at its place first
// and cleared there, a thread that reached the range after the map wrote without faulting and the clear then wiped
// its write: a fault backs the whole 2 MiB block around it and the clear takes long (a soft fault per 16 KiB page),
// so the end of the block stayed exposed longest (runs 20, 23, 39: a resource header zeroed at +0x1f2000 of a 2 MiB
// block, nn::util::RelocationTable::Relocate on NULL). So the memory is cleared through a window of its own, a 2 MiB
// reservation mapped over each piece in turn and reserved again, and only then mapped at its place: a thread reaching
// it before then faults and waits for back_lock. MKW_PS5_ZERO_WINDOW=0 clears in place (the old way). back_lock held.
static volatile uint64_t zero_win;   // 0: no window, clear in place
// MKW_PS5_FAULT_KB (default 2048, ours): what one fault backs, a power of two from 64 KiB; smaller wastes less direct
// memory on scattered touches (Knockout Tour ran the 12 GiB pool dry at ~5.7 GiB backed, run 70), at more faults.
static volatile uint64_t fault_chunk = CHUNK;
static volatile uint64_t reclaim_addr;   // the unit the zero reclaimer holds read-only now (back_lock held), 0 none
static volatile uint64_t reclaim_end;    // its end: a run of units while they are paged out (swap_pass)
// MKW_PS5_HOLE_FILL (ours, D-064; default 1, "0" off): once the reclaimer has given units back, guest memory is backed
// one 64 KiB unit at a time instead of one allocation per run. A direct allocation is one contiguous physical range,
// so a fresh run of up to 2 MiB skips the 64 KiB holes the reclaimer left (2.3 GiB given back over a Grand Prix cup,
// gpc3; only a unit touched again on its own went into one) and takes contiguous memory instead, until no block of
// its size is left: by then nothing the GPU asks for fits either ("largest free block 1 MiB" while the game still
// ran on single units, gpc3; 48 MiB when an 89 MB staging buffer was refused, gpc2). A unit takes the lowest free
// address (UNVERIFIED: the kernel's search order, taken to be upward from the search start), so holes fill first and
// what is free stays in large blocks. Costs four system calls a unit instead of a run (~3 ms for 2 MiB).
static volatile int hole_fill = 1, holes_exist;
static uint64_t zero_win_bytes, zero_place_bytes;   // back_lock
static int zero_phys(int64_t phys, uint64_t n, uint64_t va) {   // va: where it will be mapped (its paged-out units filled)
    uint64_t w = __atomic_load_n(&zero_win, __ATOMIC_RELAXED);
    if (!w) return 0;
    for (uint64_t off = 0; off < n; off += CHUNK) {
        uint64_t k = n - off < CHUNK ? n - off : CHUNK;
        void *at = (void *)(uintptr_t)w;
        int r = sceKernelMapDirectMemory(&at, k, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE, PS5_KERNEL_MAP_FIXED,
                                         phys + (int64_t)off, UNIT);
        static int said;
        if (r || at != (void *)(uintptr_t)w) {   // refused (some physical ranges are, see back): cleared in place
            if (!r) sceKernelMunmap(at, k);
            if (said++ < 4) {
                char line[160];
                snprintf(line, sizeof line, "platform: clearing window map of %#llx+%#llx: %#x at %p (cleared in place)",
                         (unsigned long long)(phys + (int64_t)off), (unsigned long long)k, r, at);
                ps5_log(line);
            }
            return 0;
        }
        memset(at, 0, k);
        if (va && __atomic_load_n(&swap_on, __ATOMIC_RELAXED)) swap_fill(w, va + off, k);   // D-064
        void *again = at;
        if (sceKernelReserveVirtualRange(&again, k, PS5_KERNEL_MAP_FIXED, UNIT) || again != at) {
            // The window may still map this memory: never used again (its address range is lost, nothing else).
            __atomic_store_n(&zero_win, 0, __ATOMIC_RELAXED);
            if (said++ < 4) ps5_log("platform: the clearing window could not be reserved again: clearing in place from now");
            return 0;
        }
    }
    zero_win_bytes += n;
    return 1;
}

// MKW_PS5_CRAM: a packed unit came back (a fault, the kernel or the GPU touched it). It needs twice the quiet time
// before it is packed again, and counts against the reclaimer's next quota when the reclaimer chose it. back_lock held.
static volatile int64_t cram_mine_back;
static void came_back(GibMap *g, uint64_t u) {
    GibIdle *ix = __atomic_load_n(&g->idle, __ATOMIC_ACQUIRE);
    uint64_t i = (u >> 16) & (UNITS_PER_GIB - 1);
    if (ix) {
        if (ix->heat[i] < 255) ix->heat[i]++;
        ix->same[i] = 0;
    }
    if (unit_bit(g->mine, u)) __atomic_add_fetch(&cram_mine_back, 1, __ATOMIC_RELAXED);
}

// Backs the allowed, unbacked units of [a, a + n) (64 KiB aligned): one direct allocation per run. 0 when direct
// memory ran out. Safe in the fault handler: no allocation, no lock but back_lock, no touch of lazy memory except
// pstate, which is backed wherever a page is committed.
// A paged-out unit read back without back_lock held (D-068; run sw1 read under it, and a 64 KiB read that waited
// behind a write of the same file stalled every thread that faulted: 0.65x with samples at 0.00x). Entered and left
// with back_lock held. The unit is marked loading and gets its direct memory; then, with no lock held, that memory
// is mapped into one of PIN_WINDOWS private windows, the content is read into it and the window is reserved again;
// with the lock again the memory is mapped at the unit, without write access if the unit is write-protected. Only the
// thread that touched the unit waits for the disk; another thread that touches the same unit meanwhile comes here,
// finds it loading and yields until it is done. release() and the pager leave a loading unit alone (they wait or skip
// it), so the slot read is the unit's until the lock is taken again. The thread counts as in a futex throughout
// (back_saved), so it is not interrupted between the two holds. Signal-safe: system calls and the maps.
// 1: done, or to be looked at again; 0: no direct memory; -1: not possible this way (no window, a map was refused,
// the read failed): the caller's way, under the lock.
static int page_in(uint64_t u) {
    GibMap *g = gm(u);
    const int cram = __atomic_load_n(&cram_on, __ATOMIC_RELAXED);
    if (!pin_win || (!swap_batch && !cram)) return -1;
    int s0 = back_saved;
    if (unit_bit(g->loading, u)) {
        back_saved = 1;
        unlock_back();
        sched_yield();
        lock_back();
        back_saved = s0;
        return 1;
    }
    uint32_t slot = *unit_phys(u);
    int fd = cram ? -1 : slot_fd(slot);
    int64_t phys = 0;
    if (sceKernelAllocateDirectMemory(0, dmem_end, UNIT, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys)) return 0;
    unit_set(g->loading, u);
    back_saved = 1;
    unlock_back();
    int w = -1, ok = -1;
    while (w < 0) {
        for (int i = 0; i < PIN_WINDOWS && w < 0; i++)
            if (!__atomic_exchange_n(&pin_busy[i], 1, __ATOMIC_ACQUIRE)) w = i;
        if (w < 0) sched_yield();
    }
    uint64_t t0 = plat_now_ns(), done = 0;
    void *win = (void *)(uintptr_t)(pin_win + (uint64_t)w * UNIT), *at = win;
    int rm = sceKernelMapDirectMemory(&at, UNIT, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE, PS5_KERNEL_MAP_FIXED,
                                      phys, UNIT);
    if (!rm && at == win) {
        if (cram) done = cram_load(slot, win, cram_dctx[w]) ? UNIT : 0;   // D-077: its slots stay while it is `loading`
        while (!cram && done < UNIT) {
            ssize_t k = pread(fd, (char *)win + done, (size_t)(UNIT - done), (off_t)(slot_off(slot) + done));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            done += (uint64_t)k;
        }
        ok = done == UNIT;
        void *again = win;   // a window that cannot be reserved again keeps its view of this memory: never used again
        if (!sceKernelReserveVirtualRange(&again, UNIT, PS5_KERNEL_MAP_FIXED, UNIT) && again == win)
            __atomic_store_n(&pin_busy[w], 0, __ATOMIC_RELEASE);
    } else {
        if (!rm) sceKernelMunmap(at, UNIT);
        __atomic_store_n(&pin_busy[w], 0, __ATOMIC_RELEASE);
    }
    uint64_t dt = plat_now_ns() - t0;
    lock_back();
    back_saved = s0;
    swap_in_ns += dt, swap_in_calls++;
    if (dt > swap_in_max_ns) swap_in_max_ns = dt;
    int mine = unit_bit(g->loading, u) && unit_bit(g->swapped, u) && *unit_phys(u) == slot;
    unit_clear(g->loading, u);
    if (!mine) {   // not expected (nothing else touches a loading unit): its state is someone else's now
        sceKernelReleaseDirectMemory(phys, UNIT);
        return 1;
    }
    int cw = unit_bit(g->ro, u) ? 0 : PS5_KERNEL_PROT_CPU_WRITE;
    void *pl = (void *)(uintptr_t)u;
    if (ok <= 0 || sceKernelMapDirectMemory(&pl, UNIT, PS5_KERNEL_PROT_CPU_READ | cw | gpu_of(u), PS5_KERNEL_MAP_FIXED, phys,
                                            UNIT)) {
        sceKernelReleaseDirectMemory(phys, UNIT);
        return -1;
    }
    slot_free(slot);
    unit_clear(g->swapped, u), unit_set(g->recent, u), unit_set(g->backed, u);
    *unit_phys(u) = (uint32_t)(phys >> 16);
    came_back(g, u);
    __atomic_sub_fetch(&swapped_units, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&backed_bytes, (int64_t)UNIT, __ATOMIC_RELAXED);
    swap_in_bytes += UNIT;
    hp_set(u, u + UNIT, PS5_KERNEL_PROT_CPU_READ | cw | gpu_of(u));   // as mapped
    apply_prot(u, UNIT);
    return 1;
}

// skip_paged (D-067): paged-out units are left out: a fault backs the block around it, but a paged-out unit comes back
// only when it is touched itself (the handler asks for that unit alone).
static int back_ex(uint64_t a, uint64_t n, int skip_paged) {
    int ok = 1;
    lock_back();
    for (uint64_t u = a; u < a + n && ok;) {
        if (!is_allowed(u) || is_backed(u) || (skip_paged && is_swapped(u))) {
            u += UNIT;
            continue;
        }
        int one = 0;   // a paged-out unit that page_in could not bring back: on its own, read under the lock below
        if (is_swapped(u)) {
            int r = page_in(u);   // the lock is given up meanwhile: u is looked at again
            if (r > 0) continue;
            if (!r) {
                ok = 0;
                break;
            }
            if (!is_swapped(u) || is_backed(u)) continue;
            one = 1;
        }
        uint64_t v = one ? u + UNIT : u;
        while (!one && v < a + n && is_allowed(v) && !is_backed(v) && gpu_of(v) == gpu_of(u) && !is_swapped(v)) v += UNIT;
        if (v - u > UNIT && u < PS_LIMIT && n <= CHUNK && __atomic_load_n(&holes_exist, __ATOMIC_RELAXED) &&
            __atomic_load_n(&hole_fill, __ATOMIC_RELAXED))
            v = u + UNIT;   // MKW_PS5_HOLE_FILL: a unit at a time, into the holes the reclaimer left (a fault's
                            // block only: a large touch, a pool import or a file read, would hold the lock too long)
        // D-064: a run with write-protected units (paged out cold) is mapped without write access, so no write slips
        // in before apply_prot; the pages that are to be writable get it there (a fault meanwhile waits: access_ok).
        int cw0 = PS5_KERNEL_PROT_CPU_WRITE, cw = cw0, paged = 0;
        if (__atomic_load_n(&swap_on, __ATOMIC_RELAXED))
            for (uint64_t w = u; w < v; w += UNIT) {
                if (is_ro(w)) cw0 = 0;
                if (is_swapped(w)) paged = 1;
            }
        int64_t phys = 0;
        void *at = (void *)(uintptr_t)u;
        // A map can be refused (ENOMEM) for some physical ranges while others still map (run 15: 4.3 GiB free):
        // the next tries search above the refused range, keeping it allocated meanwhile so it is not found again.
        int ra = 0, rm = 0, tries = 0, zeroed = 0;
        int64_t from = 0, refused[4];
        int nref = 0;
        for (; tries < 4; tries++) {
            ra = sceKernelAllocateDirectMemory(from, dmem_end, v - u, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
            if (ra) break;
            zeroed = zero_phys(phys, v - u, u);   // before the map: nothing reaches it uncleared
            cw = zeroed ? cw0 : PS5_KERNEL_PROT_CPU_WRITE;   // not cleared: cleared (and filled) in place below
            rm = sceKernelMapDirectMemory(&at, v - u, PS5_KERNEL_PROT_CPU_READ | cw | gpu_of(u),
                                          PS5_KERNEL_MAP_FIXED, phys, UNIT);
            if (!rm) break;
            refused[nref++] = phys;
            from = phys + (int64_t)(v - u);
            at = (void *)(uintptr_t)u;
        }
        static int said;
        if ((ra || rm || nref) && said++ < 12) {
            char line[240];
            int k = snprintf(line, sizeof line, "platform: backing %#llx+%#llx: allocate %#x, map %#x after %d tries; refused at",
                             (unsigned long long)u, (unsigned long long)(v - u), ra, rm, tries);
            for (int i = 0; i < nref; i++) k += snprintf(line + k, sizeof line - (size_t)k, " %#llx", (unsigned long long)refused[i]);
            ps5_log(line);
        }
        for (int i = 0; i < nref; i++) sceKernelReleaseDirectMemory(refused[i], v - u);
        if ((ra || rm) && v - u > UNIT) {   // refused as one piece: one unit at a time
            v = u + UNIT;
            at = (void *)(uintptr_t)u;
            ra = sceKernelAllocateDirectMemory(0, dmem_end, UNIT, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
            zeroed = ra ? 0 : zero_phys(phys, UNIT, u);
            cw = zeroed && is_ro(u) ? 0 : PS5_KERNEL_PROT_CPU_WRITE;
            rm = ra ? 0 : sceKernelMapDirectMemory(&at, UNIT, PS5_KERNEL_PROT_CPU_READ | cw | gpu_of(u),
                                                   PS5_KERNEL_MAP_FIXED, phys, UNIT);
            if (!ra && rm) sceKernelReleaseDirectMemory(phys, UNIT);
            if (said < 14) {
                char line[120];
                snprintf(line, sizeof line, "platform: one unit at %#llx instead: allocate %#x, map %#x", (unsigned long long)u, ra, rm);
                ps5_log(line);
                said++;
            }
        }
        if (ra || rm) {
            ok = 0;
            break;
        }
        if (!zeroed) {
            memset(at, 0, v - u), zero_place_bytes += v - u;
            if (paged) {   // no window: filled where another thread can already read it (zeroes for a moment)
                static int said_place;
                if (!said_place++) ps5_log("platform: swap: no clearing window, paged-out memory filled in place");
                swap_fill(u, u, v - u);
            }
        }
        for (uint64_t w = u; w < v; w += UNIT) {
            GibMap *g = gm(w);
            if (paged && unit_bit(g->swapped, w)) {   // its slot (phys[] until now) is free again
                slot_free(*unit_phys(w));
                unit_clear(g->swapped, w), unit_set(g->recent, w);
                came_back(g, w);
                __atomic_sub_fetch(&swapped_units, 1, __ATOMIC_RELAXED);
                swap_in_bytes += UNIT;
            }
            unit_set(g->backed, w), *unit_phys(w) = (uint32_t)((phys + (int64_t)(w - u)) >> 16);
        }
        __atomic_add_fetch(&backed_bytes, (int64_t)(v - u), __ATOMIC_RELAXED);
        hp_set(u, v, PS5_KERNEL_PROT_CPU_READ | cw | gpu_of(u));   // as mapped
        apply_prot(u, v - u);
        u = v;
    }
    unlock_back();
    int64_t now = __atomic_load_n(&backed_bytes, __ATOMIC_RELAXED);
    static int64_t said_at;
    static volatile uint64_t fail_said_ns;   // a thread waiting for memory (back_starved) fails many times a second
    uint64_t tn = ok ? 0 : plat_now_ns(), tl = __atomic_load_n(&fail_said_ns, __ATOMIC_RELAXED);
    int say_fail = !ok && (!tl || tn - tl > 1000000000ull);
    if (say_fail) __atomic_store_n(&fail_said_ns, tn, __ATOMIC_RELAXED);
    if (say_fail || now >> 29 != said_at >> 29) {   // at the failure (once a second), and every 512 MiB backed
        said_at = now;
        int64_t st = 0;
        size_t avail = 0, flex = 0;
        sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
        sceKernelAvailableFlexibleMemorySize(&flex);
        char line[280];
        snprintf(line, sizeof line, "platform: %s%lld MiB backed by us, %llu MiB given back so far; direct memory: largest free "
                 "block %zu MiB; flexible free %zu MiB; cleared %llu MiB through the window, %llu MiB in place",
                 ok ? "" : "out of direct memory: ", (long long)(now >> 20), (unsigned long long)(released_bytes >> 20),
                 avail >> 20, flex >> 20, (unsigned long long)(zero_win_bytes >> 20), (unsigned long long)(zero_place_bytes >> 20));
        ps5_log(line);
    }
    return ok;
}

static int back(uint64_t a, uint64_t n) { return back_ex(a, n, 0); }

// ---- the direct pool run dry (ours, D-070). play1 (2026-11-11) and gpe0 ended the same way: a guest thread touched
// fresh heap memory in a Grand Prix with nothing left in the pool, the fault's block was not backed, and the fault
// went on to the hooks, whose own table (memory.c's trapped[], lazy memory too) faulted in turn: "access violation
// reading 0x868b07c8e0" in thaw_fault, an address the game never used.
// Now the fault first asks for the one unit it touched (a block is 32 of them, and back_ex stops at the first it
// cannot back), then waits for memory up to MKW_PS5_OOM_WAIT_MS (3000): the reclaimer is told to run a pass at once
// and plat_mem_short() reads 2, at which the texture cache gives back released and idle textures every present
// (vk_texture_pressure). A fault still not backed after that is reported as out of memory, not passed to the hooks.
static volatile int32_t starving;         // threads waiting in back_starved
static volatile int32_t short_flag;       // 1: the pool's free memory is under SHORT_MIB (the reclaimer's census)
static volatile int32_t reclaim_now;      // 1: a pass is wanted now, whatever is free (reclaim_main)
static volatile uint64_t starved_n, starved_ns, starved_lost;
static uint32_t oom_wait_ms = 3000;
#define SHORT_MIB 256u

int plat_mem_short(void) {
    return __atomic_load_n(&starving, __ATOMIC_RELAXED) ? 2 : __atomic_load_n(&short_flag, __ATOMIC_RELAXED);
}

// The fault handler: a's unit could not be backed. 1 when it is backed now. Signal-safe: atomics, system calls.
static int back_starved(uint64_t a) {
    uint64_t u = a & ~(UNIT - 1);
    if (is_backed(a) || back_ex(u, UNIT, 1)) return 1;   // the block failed at another of its units
    uint64_t t0 = plat_now_ns(), waited = 0;
    __atomic_add_fetch(&starving, 1, __ATOMIC_RELAXED);
    int ok = 0;
    while (!ok && waited < (uint64_t)oom_wait_ms * 1000000ull) {
        __atomic_store_n(&reclaim_now, 1, __ATOMIC_RELAXED);
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
        ok = is_backed(a) || back_ex(u, UNIT, 1);
        waited = plat_now_ns() - t0;
    }
    __atomic_sub_fetch(&starving, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&starved_n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&starved_ns, waited, __ATOMIC_RELAXED);
    if (!ok) __atomic_add_fetch(&starved_lost, 1, __ATOMIC_RELAXED);
    char line[200];
    snprintf(line, sizeof line, "platform: out of direct memory at %#llx: the fault %s after %.0f ms (%llu such waits so far, "
             "%llu not served; MKW_PS5_OOM_WAIT_MS)", (unsigned long long)a, ok ? "was backed" : "was NOT backed",
             waited / 1e6, (unsigned long long)starved_n, (unsigned long long)starved_lost);
    ps5_log(line);
    return ok;
}

// ---- a pass's steps (D-090). Called by a pass between two steps, back_lock not held: first the lock to whoever waits
// for it (MKW_PS5_PASS_FAIR, 1: until nobody waits, at most 2 ms: a spin of 20 us, then naps of 50 us, which free the
// core for a waiter of lower priority), then the pacing: after MKW_PS5_PASS_SLICE_US (2000) of work the pass sleeps so
// that it works MKW_PS5_PASS_DUTY percent (50; 100: never sleeps) of its time. Not paced while a thread of the game
// waits for memory (back_starved) or a caller waits for the pass (plat_mem_emergency).
static int pass_fair = 1;
static uint32_t pass_slice_us = 2000, pass_duty = 50;
static _Thread_local uint64_t slice_t0;
static volatile uint64_t st_yield_n, st_yield_ns, st_nap_ns, st_pass_ns, st_passes;
static void pass_begin(int urgent) {
    in_pass = urgent ? 2 : 1;
    slice_t0 = plat_now_ns();
}
static void pass_step(void) {
    if (!in_pass) return;
    if (pass_fair && __atomic_load_n(&back_waiters, __ATOMIC_RELAXED)) {
        uint64_t t0 = plat_now_ns(), t = t0;
        while (__atomic_load_n(&back_waiters, __ATOMIC_RELAXED) && (t = plat_now_ns()) - t0 < 2000000ull) {
            if (t - t0 < 20000) plat_pause();
            else nap_ns(50000);
        }
        __atomic_add_fetch(&st_yield_n, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&st_yield_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
    }
    if (in_pass != 1 || pass_duty >= 100 || __atomic_load_n(&starving, __ATOMIC_RELAXED)) return;
    uint64_t t = plat_now_ns(), w = t - slice_t0;
    if (w < (uint64_t)pass_slice_us * 1000u) return;
    uint64_t nap = w * (100u - pass_duty) / (pass_duty ? pass_duty : 1);
    if (nap > 100000000ull) nap = 100000000ull;
    nap_ns(nap);
    uint64_t t2 = plat_now_ns();
    __atomic_add_fetch(&st_nap_ns, t2 - t, __ATOMIC_RELAXED);
    slice_t0 = t2;
}

// ---- cold units (D-064, see the top). back_lock held for all of these.
// The unit is no longer write-protected or cold; with drop, what it holds in the swap file is forgotten too (the
// memory is decommitted: its next touch backs zeroes). 1 when its protection must be applied again.
static int cold_forget(uint64_t u, int drop) {
    GibMap *g = gm(u);
    if (!g) return 0;
    int was = 0;
    if (unit_bit(g->ro, u)) unit_clear(g->ro, u), __atomic_sub_fetch(&ro_units, 1, __ATOMIC_RELAXED), was = 1;
    if (unit_bit(g->cold, u)) unit_clear(g->cold, u), __atomic_sub_fetch(&cold_units, 1, __ATOMIC_RELAXED);
    if (unit_bit(g->nopack, u)) unit_clear(g->nopack, u), __atomic_sub_fetch(&cram_nopack_units, 1, __ATOMIC_RELAXED);
    if (unit_bit(g->mine, u)) unit_clear(g->mine, u), __atomic_sub_fetch(&cram_mine_units, 1, __ATOMIC_RELAXED);
    unit_clear(g->recent, u);
    if (drop && unit_bit(g->swapped, u)) {
        slot_free(*unit_phys(u));
        unit_clear(g->swapped, u);
        __atomic_sub_fetch(&swapped_units, 1, __ATOMIC_RELAXED);
    }
    return was;
}

// Units [lo, hi) open for writing again: a write reached them (or the kernel or the GPU is about to write).
static void cold_open_locked(uint64_t lo, uint64_t hi) {
    int any = 0;
    for (uint64_t u = lo; u < hi; u += UNIT) any |= cold_forget(u, 0);
    if (any) apply_prot(lo, hi - lo), cold_opens++;
}

// [a, a + n) is about to be written without a fault (the kernel, the GPU): its write-protected units open first.
static void cold_open(uint64_t a, uint64_t n) {
    if (!n || a >= PS_LIMIT || !__atomic_load_n(&swap_on, __ATOMIC_RELAXED)) return;
    uint64_t lo = a & ~(UNIT - 1), hi = (a + n + UNIT - 1) & ~(UNIT - 1), u = lo;
    while (u < hi && !is_ro(u)) u += UNIT;
    if (u == hi) return;
    lock_back();
    cold_open_locked(lo, hi);
    unlock_back();
}

// A write fault on a write-protected unit whose pages ask for write access: the run of such units around it, up to
// 2 MiB each way, opens (a texture rewritten in place faults once per run, not once per unit) and the write retries.
// Signal-safe as ww_fault.
static int cold_fault(uint64_t a) {
    if (a >= PS_LIMIT || !is_ro(a) || !is_backed(a)) return 0;
    uint64_t h = a & ~(HPG - 1), u = a & ~(UNIT - 1);
    if (!(page_prot(h) & PS5_KERNEL_PROT_CPU_WRITE)) return 0;   // read-only for the game too: the fault hook's
    lock_back();
    uint64_t lo = u, hi = u + UNIT;
    while (lo >= UNIT && u - lo < CHUNK && is_ro(lo - UNIT) && is_backed(lo - UNIT)) lo -= UNIT;
    while (hi - u < CHUNK && is_ro(hi) && is_backed(hi)) hi += UNIT;
    hp_set(h, h + HPG, -1);   // it faulted: whatever the cache says, the call is made
    cold_open_locked(lo, hi);
    if (!is_ro(u)) apply_prot(h, HPG);   // opened by another thread in between: the faulting page all the same
    unlock_back();
    return 1;
}

// Gives back the backing of the units wholly inside [a, a + n) (64 KiB aligned) that are backed and not pinned: the
// mapping becomes a reservation again (a fixed reservation over it) and the direct memory is released, so a later
// touch backs the unit afresh with zeroes. vm_lock held; the pages are already reserved in pstate.
static void release(uint64_t a, uint64_t n) {
    lock_back();
    if (__atomic_load_n(&swap_on, __ATOMIC_RELAXED))   // D-064: decommitted memory is neither cold nor paged out
        for (uint64_t u = a; u < a + n; u += UNIT) {
            while (gm(u) && unit_bit(gm(u)->loading, u)) {   // D-068: being read back with no lock held: after it
                unlock_back();
                sched_yield();
                lock_back();
            }
            cold_forget(u, 1);
        }
    for (uint64_t u = a; u < a + n;) {
        GibMap *g = gm(u);
        if (!g || !unit_bit(g->backed, u) || unit_bit(g->pinned, u)) {
            u += UNIT;
            continue;
        }
        uint64_t v = u + UNIT;   // a run whose direct memory is contiguous too
        while (v < a + n && gm(v) && unit_bit(gm(v)->backed, v) && !unit_bit(gm(v)->pinned, v) &&
               *unit_phys(v) == *unit_phys(u) + (uint32_t)((v - u) >> 16))
            v += UNIT;
        void *at = (void *)(uintptr_t)u;
        if (sceKernelReserveVirtualRange(&at, v - u, PS5_KERNEL_MAP_FIXED, UNIT) || at != (void *)(uintptr_t)u) {
            static int said;
            if (!said++) ps5_log("platform: a decommitted range could not be given back (kept, zeroed)");
            memset((void *)(uintptr_t)u, 0, v - u);
        } else {
            sceKernelReleaseDirectMemory((int64_t)*unit_phys(u) << 16, v - u);
            for (uint64_t w = u; w < v; w += UNIT) unit_clear(gm(w)->backed, w);
            hp_set(u, v, -1);   // a reservation: back() sets the mapping's
            __atomic_sub_fetch(&backed_bytes, (int64_t)(v - u), __ATOMIC_RELAXED);
            released_bytes += v - u;
        }
        u = v;
    }
    unlock_back();
}

static void touch(const void *p, size_t n);

// The GPU will use [p, p + n) (a Vulkan import): backed now and never given back while the process runs.
void ps5_mem_pin(const void *p, size_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p, lo = a & ~(UNIT - 1), hi = (a + n + UNIT - 1) & ~(UNIT - 1);
    plat_mutex_lock(&vm_lock);
    for (uint64_t u = lo; u < hi; u += UNIT)
        if (gm(u)) unit_set(gm(u)->pinned, u);
    lock_back();
    if (__atomic_load_n(&swap_on, __ATOMIC_RELAXED))   // D-064: the GPU writes past the CPU protection: never cold
        for (uint64_t u = lo; u < hi; u += UNIT) cold_forget(u, 0);
    apply_prot(lo, hi - lo);   // what was backed already gains GPU access
    unlock_back();
    plat_mutex_unlock(&vm_lock);
    touch(p, n);   // the rest is backed with it; GPU writes do not go through the CPU protection: no disarming
}

static void touch(const void *p, size_t n) {   // lazy units of [p, p + n) backed now
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!n || a >= VA_LIMIT) return;
    uint64_t lo = a & ~(UNIT - 1), hi = (a + n + UNIT - 1) & ~(UNIT - 1);
    for (uint64_t u = lo; u < hi; u += UNIT)
        if (is_allowed(u) && !is_backed(u)) {
            back(u, hi - u);
            break;
        }
}

// The kernel is about to write into [p, p + n): backed, and its watched pages disarmed (counted as written) and held
// open for KHOLD_MS, so a reset in between does not make the kernel's write fail (D-055).
void ps5_mem_touch(const void *p, size_t n) {
    touch(p, n);
    uint64_t a = (uint64_t)(uintptr_t)p;
    cold_open(a, n);   // D-064: the kernel answers EFAULT on a write-protected unit instead of faulting
    if (!n || a >= PS_LIMIT || ww_on <= 0) return;
    uint64_t lo = a & ~(UNIT - 1), hi = (a + n + UNIT - 1) & ~(UNIT - 1), u = lo;
    while (u < hi && !is_watched(u)) u += UNIT;
    if (u == hi) return;
    uint32_t until = ms_now() + KHOLD_MS;
    if (!until) until = 1;
    lock_back();
    for (; u < hi; u += UNIT)
        if (is_watched(u)) __atomic_store_n(&ww_hold[u / UNIT], until, __ATOMIC_RELAXED);
    if (!ww_hold_last || (int32_t)(until - ww_hold_last) > 0) ww_hold_last = until;
    int k = ww_open_locked(a, n, 1);
    unlock_back();
    if (k) __atomic_add_fetch(&ww_n_kernel, k, __ATOMIC_RELAXED);
}

int64_t ps5_mem_backed(void) { return __atomic_load_n(&backed_bytes, __ATOMIC_RELAXED); }

// ---- cold memory: what the texture cache calls (D-064, see the top; vk_tex_upload.c). All three do nothing and
// answer 0 unless MKW_PS5_SWAP is on.
static int cram_tex = 1;   // MKW_PS5_CRAM_TEX=0: the packed store leaves the texture cache's calls off (idle memory only)
int ps5_mem_swap_on(void) {
    return __atomic_load_n(&swap_on, __ATOMIC_RELAXED) && (cram_tex || !__atomic_load_n(&cram_on, __ATOMIC_RELAXED));
}

static int cold_span(const void *p, size_t n, uint64_t *lo, uint64_t *hi) {   // the whole units inside [p, p + n)
    uint64_t a = (uint64_t)(uintptr_t)p;
    *lo = (a + UNIT - 1) & ~(UNIT - 1), *hi = (a + n) & ~(UNIT - 1);
    return __atomic_load_n(&swap_on, __ATOMIC_RELAXED) && a + n <= PS_LIMIT && *lo < *hi;
}

// The whole units inside [p, p + n) lose write access (backed guest units that are neither GPU memory nor watched; a
// unit that is not backed yet stays as it is, and the commit then gives no stamp). Before the caller reads them.
void ps5_mem_cold_begin(const void *p, size_t n) {
    uint64_t lo, hi;
    if (!cold_span(p, n, &lo, &hi)) return;
    uint64_t u = lo;
    while (u < hi && is_ro(u)) u += UNIT;
    if (u == hi) return;   // all of it already (the usual case at a texture's later checks)
    lock_back();
    int any = 0;
    for (u = lo; u < hi; u += UNIT) {
        GibMap *g = gm(u);
        if (!g || !g->tracked || unit_bit(g->ro, u) || !unit_bit(g->backed, u) || unit_bit(g->pinned, u) ||
            unit_bit(g->watched, u))
            continue;
        unit_set(g->ro, u);
        __atomic_add_fetch(&ro_units, 1, __ATOMIC_RELAXED);
        any = 1;
    }
    if (any) apply_prot(lo, hi - lo);
    unlock_back();
}

// After the caller found the content to be what it holds: the stamp under which the whole units inside [p, p + n) are
// cold from now on, 0 when one of them is not write-protected (written or opened since the begin, or never backed).
// Units that all carry one stamp already keep it (another texture over the same storage holds it).
uint32_t ps5_mem_cold_commit(const void *p, size_t n) {
    uint64_t lo, hi;
    if (!cold_span(p, n, &lo, &hi)) return 0;
    lock_back();
    uint32_t id = 0, common = 0;
    int all = 1, same = 1;
    for (uint64_t u = lo; u < hi && all; u += UNIT) {
        GibMap *g = gm(u);
        if (!g || !unit_bit(g->ro, u)) { all = 0; break; }
        uint32_t st = unit_bit(g->cold, u) ? *unit_stamp(u) : 0;
        if (u == lo) common = st;
        else if (st != common) same = 0;
    }
    if (all && same && common) id = common;
    else if (all) {
        if (!++cold_seq) cold_seq = 1;
        id = cold_seq;
        for (uint64_t u = lo; u < hi; u += UNIT) {
            GibMap *g = gm(u);
            if (!unit_bit(g->cold, u)) unit_set(g->cold, u), __atomic_add_fetch(&cold_units, 1, __ATOMIC_RELAXED);
            *unit_stamp(u) = id;
        }
    }
    unlock_back();
    return id;
}

// 1 when every whole unit inside [p, p + n) is still cold under that stamp (2: and some of it is paged out): no write
// reached them since the commit. Reads the maps without the lock: a write that opens a unit right after the answer
// is a write after the check, seen at the next one.
int ps5_mem_cold_check(const void *p, size_t n, uint32_t stamp) {
    uint64_t lo, hi;
    if (!stamp || !cold_span(p, n, &lo, &hi)) return 0;
    int out = 0;
    for (uint64_t u = lo; u < hi; u += UNIT) {
        GibMap *g = gm(u);
        if (!g || !unit_bit(g->cold, u) || *unit_stamp(u) != stamp) return 0;
        out |= unit_bit(g->swapped, u);
    }
    return 1 + out;
}

// A reservation at *addr exactly (fixed), or for untracked memory anywhere from 2^39 up (the guest's ranges lie below
// it). Hints are passed without the fixed flag and the answer checked, as vmprobe2 measured them (hints below 1 TiB are
// honoured); a range placed elsewhere is given back.
static uint64_t untracked_next = PS_LIMIT;   // vm_lock held

static int reserve(uint64_t *addr, uint64_t n, int fixed) {
    if (!dmem_end) dmem_end = sceKernelGetDirectMemorySize();
    for (int tries = 0; tries < 64; tries++) {
        uint64_t want = fixed ? *addr : untracked_next;
        void *p = (void *)(uintptr_t)want;
        if (sceKernelReserveVirtualRange(&p, n, 0, UNIT)) {
            if (fixed) return 0;
            untracked_next += (n + (1ull << GIB_SHIFT) - 1) & ~((1ull << GIB_SHIFT) - 1);
            continue;
        }
        uint64_t got = (uint64_t)(uintptr_t)p;
        if (fixed ? got == want : got >= PS_LIMIT && got + n <= VA_LIMIT) {
            if (!fixed && got + n > untracked_next) untracked_next = (got + n + UNIT - 1) & ~(UNIT - 1);
            *addr = got;
            return 1;
        }
        sceKernelMunmap(p, n);
        if (fixed) return 0;
        untracked_next += 1ull << GIB_SHIFT;
    }
    return 0;
}

static int pstate_init(void) {   // vm_lock held
    if (pstate) return 1;
    uint64_t at = 0;
    if (!reserve(&at, PS_LIMIT / PG, 0)) return 0;
    if (!maps_for(at, PS_LIMIT / PG, 0)) return 0;
    allow(at, PS_LIMIT / PG);
    pstate = (uint8_t *)(uintptr_t)at;
    return 1;
}

static void ps_set(uint64_t addr, uint64_t n, uint8_t v) {
    if (addr < PS_LIMIT) memset(pstate + addr / PG, v, (size_t)((n + PG - 1) / PG));   // faults pstate in: our code
}

// The write watch's bitmaps (vm_lock held): one lazy reservation, dirty bits, armed bits, hold times.
#define WW_DIRTY_BYTES (PS_LIMIT / PG / 8)
#define WW_ARMED_BYTES (PS_LIMIT / HPG / 8)
#define WW_HOLD_BYTES (PS_LIMIT / UNIT * 4)
static int ww_init(void) {
    if (ww_on < 0) {
        const char *e = getenv("MKW_PS5_WRITE_WATCH");
        // Off by default: a write fault costs ~170 us on this console (a signal ~120 us, an mprotect ~60 us; every
        // system call ~22 us), more than hashing textures (MKW_TEX_HASH). MKW_PS5_WRITE_WATCH=1 turns it on.
        ww_on = e && e[0] == '1';
        ps5_log(ww_on ? "platform: write watch on: page protection over the watched ranges (MKW_PS5_WRITE_WATCH=1)"
                      : "platform: write watch off (MKW_PS5_WRITE_WATCH=1 turns it on): written memory is not tracked");
    }
    if (!ww_on || ww_dirty) return ww_on;
    uint64_t at = 0, n = WW_DIRTY_BYTES + WW_ARMED_BYTES + WW_HOLD_BYTES;
    if (!reserve(&at, n, 0) || !maps_for(at, n, 0)) return ww_on = 0;
    allow(at, n);
    ww_armed = (uint64_t *)(uintptr_t)(at + WW_DIRTY_BYTES);
    ww_hold = (uint32_t *)(uintptr_t)(at + WW_DIRTY_BYTES + WW_ARMED_BYTES);
    ww_dirty = (uint64_t *)(uintptr_t)at;
    return 1;
}

static int back_part(const void *base, uint64_t from, uint64_t to) {   // bytes [from, to) of a bitmap backed now
    uint64_t a = (uint64_t)(uintptr_t)base;
    uint64_t lo = (a + from) & ~(UNIT - 1), hi = (a + to + UNIT - 1) & ~(UNIT - 1);
    return back(lo, hi - lo);
}

// The range becomes watched (vm_lock held): its parts of the bitmaps backed, so the handler never faults on them.
static void ww_watch(uint64_t addr, uint64_t n) {
    if (!ww_init()) return;
    uint64_t end = addr + n;
    if (!back_part(ww_dirty, addr / PG / 8, (end / PG + 7) / 8) || !back_part(ww_armed, addr / HPG / 8, (end / HPG + 7) / 8) ||
        !back_part(ww_hold, addr / UNIT * 4, (end + UNIT - 1) / UNIT * 4)) {
        ps5_log("platform: write watch: no memory for its bitmaps; the range is not tracked");
        return;
    }
    for (uint64_t u = addr & ~(UNIT - 1); u < end; u += UNIT) unit_set(gm(u)->watched, u);
}

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    plat_mutex_lock(&vm_lock);
    static int zero_said;   // the first guest reservation: env.txt is read by now (ps5_mem_init ran before it)
    if (!zero_said++) {
        const char *e = getenv("MKW_PS5_ZERO_WINDOW");
        if (e && !strcmp(e, "0")) __atomic_store_n(&zero_win, 0, __ATOMIC_RELAXED);
        const char *f = getenv("MKW_PS5_FAULT_KB");
        uint64_t kb = f && *f ? (uint64_t)atoll(f) : 2048;
        uint64_t fc = UNIT;
        while (fc < CHUNK && fc < kb << 10) fc <<= 1;
        __atomic_store_n(&fault_chunk, fc, __ATOMIC_RELAXED);
        char line[160];
        snprintf(line, sizeof line, "platform: fresh direct memory cleared %s (MKW_PS5_ZERO_WINDOW)",
                 __atomic_load_n(&zero_win, __ATOMIC_RELAXED) ? "through a window before it is mapped" : "in place after the map");
        ps5_log(line);
    }
    uint64_t at = addr;
    // Hints a reservation does not take exactly are refused: the address is the guest's (no MAP_FIXED over our own
    // mappings either: the fixed flag on a range already taken fails, which is what platform.h asks).
    int ok = addr + n <= PS_LIMIT && pstate_init() && maps_for(addr, n, 1) && reserve(&at, n, 1);
    if (ok) ps_set(addr, n, PS_RESERVED);
    if (ok && watch) ww_watch(addr, n);
    plat_mutex_unlock(&vm_lock);
    return ok;
}

// Untracked memory anywhere (not below PS_LIMIT, where the guest's ranges go): read-write, backed on first touch.
static void *alloc_lazy(size_t n, int now) {
    n = (n + UNIT - 1) & ~(UNIT - 1);
    plat_mutex_lock(&vm_lock);
    uint64_t at = 0;
    int ok = reserve(&at, n, 0) && maps_for(at, n, 0);
    if (ok) allow(at, n);
    plat_mutex_unlock(&vm_lock);
    if (!ok) return NULL;
    if (now && !back(at, n)) return NULL;
    return (void *)(uintptr_t)at;
}

void *plat_mem_alloc(size_t n) { return alloc_lazy(n, 0); }

// ---- stacks: the lowest unit stays unbacked (an overflow faults), the top 1 MiB is backed at once (the kernel writes
// into stack buffers without faulting), the rest on touch. Freed stacks are kept for reuse by size: their direct
// memory has no record to be given back by.
#define STACK_TOP_NOW (1ull << 20)
#define STACK_FREE_MAX 256
static struct { void *p; size_t size; uint64_t after_ns; } stack_free[STACK_FREE_MAX];
static int nstack_free;
static PlatMutex stack_lock = PLAT_MUTEX_INIT;

void *ps5_stack_alloc(size_t size) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&stack_lock);
    for (int i = 0; i < nstack_free; i++)
        if (stack_free[i].size == size && stack_free[i].after_ns <= now) {
            void *p = stack_free[i].p;
            stack_free[i] = stack_free[--nstack_free];
            plat_mutex_unlock(&stack_lock);
            return p;
        }
    plat_mutex_unlock(&stack_lock);
    size = (size + UNIT - 1) & ~(UNIT - 1);
    if (size < 2 * UNIT) size = 2 * UNIT;
    plat_mutex_lock(&vm_lock);
    uint64_t at = 0;
    int ok = reserve(&at, size, 0) && maps_for(at, size, 0);
    if (ok) allow(at + UNIT, size - UNIT);
    plat_mutex_unlock(&vm_lock);
    if (!ok) return NULL;
    uint64_t top = size - UNIT < STACK_TOP_NOW ? size - UNIT : STACK_TOP_NOW;
    if (!back(at + size - top, top)) return NULL;
    return (void *)(uintptr_t)at;
}

void *ps5_stack_alloc_now(size_t size) { return alloc_lazy(size, 1); }

static void stack_keep(void *p, size_t size, uint64_t after_ns) {
    plat_mutex_lock(&stack_lock);
    if (nstack_free < STACK_FREE_MAX) stack_free[nstack_free++] = (__typeof__(stack_free[0])){p, size, after_ns};
    plat_mutex_unlock(&stack_lock);
}

void ps5_stack_free(void *p, size_t size) { if (p) stack_keep(p, size, 0); }

// A thread giving its own stack back: reused only after a second, when the thread is surely off it.
void ps5_stack_free_later(void *p, size_t size) { if (p) stack_keep(p, size, plat_now_ns() + 1000000000ull); }

// ---- commit, decommit, protect (tracked ranges); protect also works on plat_mem_alloc memory.
int plat_mem_commit(uint64_t addr, size_t n) {
    if (addr + n > PS_LIMIT || !pstate) return 0;
    plat_mutex_lock(&vm_lock);
    ps_set(addr, n, PS_RW);
    allow(addr, n);
    lock_back();
    ww_arm(addr, n);   // a commit is not a write
    apply_prot(addr, n);
    unlock_back();
    mp_log();
    plat_mutex_unlock(&vm_lock);
    return 1;
}

int plat_mem_decommit(uint64_t addr, uint64_t n) {
    if (addr + n > PS_LIMIT || !pstate) return 0;
    plat_mutex_lock(&vm_lock);
    ps_set(addr, n, PS_RESERVED);
    ww_clear(addr, n);   // decommitted pages are not written
    // Whole units go back to the system; the partial ones at the ends (and pinned ones) are zeroed where backed, in
    // runs: made writable for the clear, then their pages take their states again.
    uint64_t ulo = (addr + UNIT - 1) & ~(UNIT - 1), uhi = (addr + n) & ~(UNIT - 1);
    if (n && __atomic_load_n(&swap_on, __ATOMIC_RELAXED)) {
        // D-064: the units only partly inside (the ends) are zeroed below where backed: paged in first, so the rest of
        // their content stays, and open again (their content changes); release() forgets the whole ones.
        uint64_t e0 = addr & ~(UNIT - 1), e1 = (addr + n - 1) & ~(UNIT - 1);
        for (int i = 0; i < 2; i++) {
            uint64_t u = i ? e1 : e0;
            if ((i && e1 == e0) || (u >= addr && u + UNIT <= addr + n)) continue;
            // Paged in and opened under one hold: a pass between the two could pack it again (D-077), and the clear
            // below, which only reaches backed pages, would then miss it.
            for (int tries = 0;; tries++) {
                if (is_swapped(u)) back(u, UNIT);
                lock_back();
                if (!is_swapped(u) || tries == 8) break;
                unlock_back();
            }
            if (cold_forget(u, 0)) apply_prot(u, UNIT);
            unlock_back();
        }
    }
    if (ulo < uhi) release(ulo, uhi - ulo);
    uint64_t lo = addr & ~(HPG - 1), hi = (addr + n + HPG - 1) & ~(HPG - 1);
    lock_back();
    for (uint64_t h = lo; h < hi;) {
        if (!is_backed(h)) {
            h += HPG;
            continue;
        }
        uint64_t e = h + HPG;
        while (e < hi && is_backed(e)) e += HPG;
        ww_open_locked(h, e - h, 0);   // read-write neighbours are writable during the clear: written, as far as we know
        prot_run(h, e - h, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE);
        uint64_t a = h > addr ? h : addr, b = e < addr + n ? e : addr + n;
        memset((void *)(uintptr_t)a, 0, b - a);
        apply_prot(h, e - h);
        h = e;
    }
    unlock_back();
    plat_mutex_unlock(&vm_lock);
    return 1;
}

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    if (!n) return 1;
    GibMap *g = gm(addr);
    if (!g) return 0;
    plat_mutex_lock(&vm_lock);
    int ok = 1;
    if (g->tracked && addr + n <= PS_LIMIT) {
        ps_set(addr, n, (uint8_t)(PS_NONE + prot));
        lock_back();
        if (prot == PLAT_PROT_RW) ww_arm(addr, n);   // pages made writable start unwritten (a thaw: the write retries)
        apply_prot(addr, n);
        // No access asked for (an access watch, D-093): every backed host page wholly inside must have taken it, or a
        // watch would silently let reads through (a failed sceKernelMprotect leaves the cache unknown).
        if (prot == PLAT_PROT_NONE)
            for (uint64_t h = (addr + HPG - 1) & ~(HPG - 1); h + HPG <= addr + n; h += HPG)
                if (is_backed(h) && __atomic_load_n(hp_at(h), __ATOMIC_RELAXED) != ((host_prot(h) | gpu_of(h)) | HP_KNOWN)) {
                    static volatile int32_t said;
                    if (plat_inc32(&said) <= 4) {
                        char line[160];
                        snprintf(line, sizeof line, "platform: no-access protection of %#llx not taken (protection %#x)",
                                 (unsigned long long)h, host_prot(h) | gpu_of(h));
                        ps5_log(line);
                    }
                    ok = 0;
                    break;
                }
        unlock_back();
    } else {
        // plat_mem_alloc memory: backed now, then the host pages wholly inside the range take the protection (the
        // partial ones stay read-write: more access, never less).
        plat_mutex_unlock(&vm_lock);
        touch((void *)(uintptr_t)addr, n);
        plat_mutex_lock(&vm_lock);
        uint64_t lo = (addr + HPG - 1) & ~(HPG - 1), hi = (addr + n) & ~(HPG - 1);
        int p = prot == PLAT_PROT_RW ? PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE
              : prot == PLAT_PROT_READ ? PS5_KERNEL_PROT_CPU_READ : 0;
        if (prot == PLAT_PROT_RW) lo = addr & ~(HPG - 1), hi = (addr + n + HPG - 1) & ~(HPG - 1);
        // Backed pages only (touch failing: out of memory): a later backing maps read-write and apply_prot keeps it.
        if (lo < hi) prot_run(lo, hi - lo, p);
    }
    mp_log();
    plat_mutex_unlock(&vm_lock);
    return ok;
}

int plat_mem_replace_anon(uint64_t addr, uint64_t n) { (void)addr, (void)n; return 0; }   // placed maps: Linux only

int plat_mem_poke(uint64_t addr, const void *src, size_t n) { (void)addr, (void)src, (void)n; return 0; }

int plat_mem_peek(void *dst, uint64_t addr, size_t n) { return plat_mem_read(addr, dst, n); }

// An access watch (MKW_EARLY_READ, D-093): a host page whose four 4 KiB pages are all made inaccessible faults on any
// CPU access and the fault reaches the hook (fault_handler_in: not lazy, not allowed by host_prot, not a write-watch or
// cold-unit write); a pinned page keeps its GPU access (prot_run adds gpu_of). Only a whole host page can be watched:
// one of four pages made inaccessible leaves the host page as permissive as its neighbours. MKW_PS5_WATCH=0: none.
uint64_t plat_mem_watch_page(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MKW_PS5_WATCH");
        on = !e || atoi(e) != 0;
    }
    return on ? HPG : 0;
}

int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    if (!pstate || addr >= PS_LIMIT || !gm(addr) || !gm(addr)->tracked) {
        *end = limit;
        return PLAT_MEM_FREE;
    }
    uint64_t lim = limit < PS_LIMIT ? limit : PS_LIMIT, i = addr / PG;
    uint8_t v = pstate[i];
    while ((i + 1) * PG < lim && pstate[i + 1] == v) i++;
    *end = (i + 1) * PG < lim ? (i + 1) * PG : lim;
    return v == PS_FREE ? PLAT_MEM_FREE : v == PS_RESERVED ? PLAT_MEM_RESERVED : v - PS_NONE;
}

// The reported pages start over (back_lock taken): dirty bits cleared, then their host pages armed, one mprotect per
// run of host pages (pages is in address order). Pages held open for the kernel stay dirty and open.
static void ww_rearm(const uint64_t *pages, uint64_t k) {
    int64_t rearmed = 0, calls = 0, kept = 0;
    uint64_t rlo = 0, rhi = 0;
    lock_back();
    uint32_t now = hold_now();
    for (uint64_t x = 0; x < k; x++) {
        uint64_t p = pages[x], h = p & ~(HPG - 1), i = p / PG, j = h / HPG;
        if (held(h, now)) {
            kept++;
            continue;
        }
        __atomic_and_fetch(&ww_dirty[i >> 6], ~(1ull << (i & 63)), __ATOMIC_RELAXED);
        if (is_armed(h)) continue;   // armed already: an earlier page of it, or never opened
        __atomic_or_fetch(&ww_armed[j >> 6], 1ull << (j & 63), __ATOMIC_RELAXED);
        rearmed++;
        if (rhi == h) {
            rhi += HPG;
            continue;
        }
        if (rhi) calls += apply_prot(rlo, rhi - rlo);
        rlo = h, rhi = h + HPG;
    }
    if (rhi) calls += apply_prot(rlo, rhi - rlo);
    unlock_back();
    __atomic_add_fetch(&ww_n_rearmed, rearmed, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ww_n_mprotects, calls, __ATOMIC_RELAXED);
    if (kept) __atomic_add_fetch(&ww_n_held, kept, __ATOMIC_RELAXED);
}

static void ww_log(void) {   // vm_lock held: the counters every ~10 s, from a caller's thread
    static uint64_t next;
    static int64_t last[6];
    static unsigned calls;
    if (next && ++calls & 255) return;   // the clock costs a system call: looked at every 256 queries
    uint64_t now = plat_now_ns();
    if (now < next) return;
    int first = !next;
    next = now + 10000000000ull;
    int64_t c[6] = {ww_n_faults, ww_n_kernel, ww_n_reported, ww_n_rearmed, ww_n_mprotects, ww_n_held};
    if (!first) {
        char line[300];
        snprintf(line, sizeof line, "platform: write watch, last 10 s: %lld write faults, %lld host pages opened for the kernel, "
                 "%lld pages reported, %lld host pages re-armed in %lld mprotects, %lld reported pages kept open (kernel hold)",
                 (long long)(c[0] - last[0]), (long long)(c[1] - last[1]), (long long)(c[2] - last[2]),
                 (long long)(c[3] - last[3]), (long long)(c[4] - last[4]), (long long)(c[5] - last[5]));
        ps5_log(line);
    }
    memcpy(last, c, sizeof c);
}

// Written: a write faulted on the page's armed host page (or the kernel was about to write it) since its last reset.
// Up to 16 KiB host-page granularity: the other read-write 4 KiB pages of a written host page are reported with it.
uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset) {
    if (!max || !n) return 0;
    if (addr + n > PS_LIMIT || addr + n < addr || !is_watched(addr) || !is_watched(addr + n - 1)) return UINT64_MAX;
    plat_mutex_lock(&vm_lock);
    uint64_t got = 0;
    for (uint64_t i = addr / PG, end = (addr + n + PG - 1) / PG; i < end && got < max;) {
        uint64_t w = __atomic_load_n(&ww_dirty[i >> 6], __ATOMIC_RELAXED) >> (i & 63);
        if (!w) {
            i = (i | 63) + 1;
            continue;
        }
        i += (uint64_t)__builtin_ctzll(w);
        if (i >= end) break;
        pages[got++] = i * PG;
        i++;
    }
    if (got) __atomic_add_fetch(&ww_n_reported, (int64_t)got, __ATOMIC_RELAXED);
    if (reset && got) ww_rearm(pages, got);
    ww_log();
    mp_log();
    plat_mutex_unlock(&vm_lock);
    return got;
}

uint64_t plat_mem_populated(uint64_t addr, uint64_t n, uint64_t (*runs)[2], uint64_t max) {
    (void)addr, (void)runs;
    return !max || !n ? 0 : UINT64_MAX;
}

// ---- the fault handler (linux_mem.c's order): a first touch of lazy memory is backed and retried; then the write
// watch hook, the fault hook, the crash hook.
static int (*fault_hook)(uint64_t addr);
static int (*watch_fn)(uint64_t addr, uint64_t rip);
static void (*crash_fn)(const PlatCrash *c);

void plat_mem_watch_hook(int (*fn)(uint64_t addr, uint64_t rip)) { watch_fn = fn; }

_Thread_local int plat_fault_write;
_Thread_local uint64_t plat_fault_pc, plat_fault_ret;

// A write fault on an armed host page of a watched range whose pages ask for write access: its read-write pages are
// marked dirty, it is disarmed and writable again, and the write retries. Signal-safe: atomics and back_lock only. A
// host page found disarmed was opened by another thread in between (access_ok catches most of those); if the same
// write faults on it twice, its protection is set again once, then the fault goes on to the hooks.
static _Thread_local uint64_t ww_again;   // ww_fault: the address of a fault on a disarmed page
static int ww_fault(uint64_t a) {
    if (a >= PS_LIMIT || !is_watched(a) || !is_backed(a)) return 0;
    uint64_t h = a & ~(HPG - 1);
    if (!(page_prot(h) & PS5_KERNEL_PROT_CPU_WRITE)) return 0;   // read-only (a frozen region): the fault hook's
    int ours = 1;
    lock_back();
    if (is_armed(h)) {
        ww_mark(h);
        ww_disarm(h);
        hp_set(h, h + HPG, -1);   // it faulted: whatever the cache says, the call is made
        apply_prot(h, HPG);
        __atomic_add_fetch(&ww_n_faults, 1, __ATOMIC_RELAXED);
        ww_again = 0;
    } else if (ww_again != a) {
        ww_again = a;
        ww_mark(h);
        hp_set(h, h + HPG, -1);
        apply_prot(h, HPG);
    } else {
        ww_again = 0;
        ours = 0;
    }
    unlock_back();
    return ours;
}

static _Thread_local uint64_t seen;   // fault_handler: a second fault at the same address is a fault of its own

// Thread-locals are emulated (malloc on a thread's first access): every one the fault handler uses is touched here,
// on each thread before a handler can run (ps5.c, ps5_thread_register). D-055.
void ps5_mem_tls_touch(void) {
    volatile uint64_t sink = 0;
    sink += (uint64_t)plat_fault_write + plat_fault_pc + plat_fault_ret + seen + ww_again + (uint64_t)back_saved +
            (uint64_t)ps5_in_futex + (uint64_t)in_pass + back_t0;
    (void)sink;
}

// The access is allowed by the host page's protection now: another thread backed or opened it in between.
static int access_ok(uint64_t a, int write) {
    if (!is_backed(a)) return 0;
    int p = host_prot(a & ~(HPG - 1));
    return write ? (p & PS5_KERNEL_PROT_CPU_WRITE) != 0 : (p & PS5_KERNEL_PROT_CPU_READ) != 0;
}

static void fault_handler_in(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = uc;
    uint64_t a = (uint64_t)(uintptr_t)si->si_addr;
    long err = UC_ERR(u);
    int write = (err & 2) != 0;
    uintptr_t rip = UC_PC(u);
    int own_lock = __atomic_load_n(&back_owner, __ATOMIC_RELAXED) == (int32_t)pthread_getthreadid_np(), oom = 0;
    if (own_lock) ps5_log("platform: a fault while this thread holds the backing lock: reported, not retried");
    if ((sig == SIGSEGV || sig == SIGBUS) && !own_lock) {
        uint64_t ru = __atomic_load_n(&reclaim_addr, __ATOMIC_ACQUIRE), re = __atomic_load_n(&reclaim_end, __ATOMIC_ACQUIRE);
        if (ru && a >= ru && a < re) {   // the reclaimer has it read-only for a moment: wait, then retry
            uint64_t t0 = plat_now_ns();
            lock_back();
            unlock_back();
            __atomic_add_fetch(&st_rfault_n, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&st_rfault_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
            return;
        }
        if (is_allowed(a) && !is_backed(a)) {
            uint64_t fc = __atomic_load_n(&fault_chunk, __ATOMIC_RELAXED), lo = a & ~(fc - 1);
            // D-067: a paged-out unit is read back alone (one 64 KiB read); the block around a fresh unit leaves
            // its paged-out units where they are.
            int paged = is_swapped(a);
            if (paged) __atomic_add_fetch(write ? &swap_wfaults : &swap_rfaults, 1, __ATOMIC_RELAXED);
            if (paged ? back(a & ~(UNIT - 1), UNIT) : back_ex(lo, fc, 1) || back_starved(a)) {
                if (write) ww_fault(a);   // a first write to an armed page: opened now, not at a second fault
                if (write) cold_fault(a);   // D-064: paged in still write-protected: opened now too
                return;
            }
            if (!paged && !is_backed(a)) oom = 1;   // D-070: no memory for it; the hooks cannot help
        }
        if (access_ok(a, write) && seen != a) {
            seen = a;
            // D-064: the thread that backs or opens it holds back_lock until the protection is applied (a run paged
            // in is mapped without write access first): wait for it, so the retry does not fault again.
            if (__atomic_load_n(&swap_on, __ATOMIC_RELAXED)) lock_back(), unlock_back();
            return;
        }
        seen = 0;
        if (write && cold_fault(a)) return;   // a write to a cold unit (D-064)
        if (write && ww_fault(a)) return;   // the write watch (D-055)
    }
    if (!oom && sig == SIGSEGV && watch_fn && write && watch_fn(a, (uint64_t)rip)) return;
    plat_fault_write = write, plat_fault_pc = (uint64_t)rip;
    plat_fault_ret = *(const uint64_t *)(uintptr_t)UC_SP(u);
    if (!oom && (sig == SIGSEGV || sig == SIGBUS) && fault_hook && fault_hook(a)) return;
    Dl_info at = {0}, self = {0};
    int in_module = dladdr((void *)rip, &at) != 0, ours = 0;
    if (in_module && dladdr((void *)plat_crash_hook, &self)) ours = at.dli_fbase == self.dli_fbase;
    if (crash_fn && (!in_module || ours)) {
        PlatCrash c = {oom ? "out of memory (the PS5's direct memory is used up; no page for this access)"
                       : sig == SIGSEGV ? "access violation" : sig == SIGBUS ? "bus error"
                       : sig == SIGILL ? "illegal instruction" : "arithmetic exception",
                       (uint32_t)sig, rip, in_module ? rip - (uintptr_t)at.dli_fbase : rip, -1, 0,
                       !in_module ? "no module" : "mkw", 0};
        uintptr_t sp = (uintptr_t)UC_SP(u);
        if (!in_module && sp && !(sp & 7) && plat_mem_readable(sp, 8)) c.ret = *(const uintptr_t *)sp;
        if (sig == SIGSEGV || sig == SIGBUS) c.access = (err & 16) ? 8 : write ? 1 : 0, c.addr = a;
        crash_fn(&c);
    } else {
        char line[512];
        uint64_t sp = UC_SP(u), bp = UC_FP(u), r[6] = {0};
        for (int i = 0; i < 6 && bp > sp && bp < sp + (1u << 20) && !(bp & 7); i++) {
            r[i] = ((const uint64_t *)(uintptr_t)bp)[1];
            bp = ((const uint64_t *)(uintptr_t)bp)[0];
        }
        snprintf(line, sizeof line,
                 "[host] fatal signal %d at %#lx (%s+%#lx, %s) addr %#llx err %#lx; frames %#llx %#llx %#llx %#llx %#llx %#llx",
                 sig, (unsigned long)rip, at.dli_fname ? at.dli_fname : "?", (unsigned long)(rip - (uintptr_t)at.dli_fbase),
                 at.dli_sname ? at.dli_sname : "?", (unsigned long long)a, (unsigned long)err, (unsigned long long)r[0],
                 (unsigned long long)r[1], (unsigned long long)r[2], (unsigned long long)r[3], (unsigned long long)r[4],
                 (unsigned long long)r[5]);
        ps5_log(line);
    }
    ps5_log_flush();   // the process ends on return: the queued log first (D-099)
    signal(sig, SIG_DFL);
}

// errno kept: the handler's system calls (backing, protections) must not change what the interrupted code reads after
// a failed call of its own (an EINTR retry loop, a timed wait's ETIMEDOUT).
// D-090: every fault's time in the handler (backing, unpacking, opening, waiting for the reclaimer), for the "mem
// stalls" line.
static void fault_handler(int sig, siginfo_t *si, void *uc) {
    int saved = errno;
    uint64_t t0 = plat_now_ns();
    fault_handler_in(sig, si, uc);
    uint64_t dt = plat_now_ns() - t0;
    __atomic_add_fetch(&st_fault_n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&st_fault_ns, dt, __ATOMIC_RELAXED);
    st_max(&st_fault_max, dt);
    errno = saved;
}

static void fault_install(void) {
    static int done;
    if (done) return;
    done = 1;
    alt_stack();
    struct sigaction sa = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

void ps5_mem_init(void) {   // early in main: lazy memory works before any hook is set
    ps5_mem_tls_touch();     // the main thread's handler thread-locals, before the handler exists
    plat_mutex_lock(&vm_lock);
    uint64_t w = 0;
    if (reserve(&w, CHUNK, 0)) __atomic_store_n(&zero_win, w, __ATOMIC_RELAXED);   // zero_phys's window (no lazy units)
    plat_mutex_unlock(&vm_lock);
    fault_install();
}

void plat_mem_lazy_hook(int (*fn)(uint64_t addr)) { (void)fn; }   // the fault handler commits units itself (above)

void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_hook = fn;
    fault_install();
}

void plat_crash_hook(void (*fn)(const PlatCrash *c)) {
    crash_fn = fn;
    fault_install();
}

_Noreturn void plat_reexec(void) {
    ps5_log("platform: a re-run was asked for (an address range was taken); the console cannot re-run a title");
    plat_exit(70);
}

// Readable: committed (or untracked and backed) and not inaccessible; other memory through the kernel's answer.
int plat_mem_readable(uint64_t addr, uint64_t n) {
    uint64_t end = addr + (n ? n : 1);
    for (uint64_t a = addr & ~(HPG - 1); a < end; a += HPG) {
        GibMap *g = gm(a);
        if (g && (unit_bit(g->allowed, a) || unit_bit(g->backed, a))) {
            if ((!is_backed(a) && !is_swapped(a)) || !(host_prot(a) & PS5_KERNEL_PROT_CPU_READ)) return 0;   // paged out: a read pages it in
            continue;
        }
        void *s = NULL, *e = NULL;
        uint32_t prot = 0;
        if (sceKernelQueryMemoryProtection((void *)(uintptr_t)a, &s, &e, &prot) || !(prot & PS5_KERNEL_PROT_CPU_READ))
            return 0;
    }
    return 1;
}

int plat_mem_read(uint64_t addr, void *out, size_t n) {
    if (!plat_mem_readable(addr, n)) return 0;
    memcpy(out, (const void *)(uintptr_t)addr, n);
    return 1;
}

void *plat_aligned_alloc(size_t size, size_t align) {
    void *p = NULL;
    return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, size) ? NULL : p;
}

void plat_aligned_free(void *p) { free(p); }

// MKW_PS5_MAP_PROBE=1 (ours, diagnostics): with each stats line, how many more bytes the process could map (views of
// one 2 MiB block until refused, at most 12 GiB, then unmapped) and the direct memory still free, to tell the 32 GiB
// mapping limit from the 12 GiB direct pool when an allocation fails (runs 67, 69). Costs ~0.1-0.3 s each time.
void ps5_mem_probe_log(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("MKW_PS5_MAP_PROBE"); on = e && atoi(e) > 0; }
    if (!on) return;
    static int64_t blk = -1;
    if (blk < 0 && sceKernelAllocateDirectMemory(0, dmem_end, CHUNK, CHUNK, PS5_KERNEL_DIRECT_TYPE_CPU, &blk)) blk = -2;
    if (blk < 0) return;
    const uint64_t span = 12ull << 30;
    void *base = NULL;
    base = (void *)(uintptr_t)0x7000000000ull;   // a hint clear of the guest, the heap and the driver (heap.h)
    if (sceKernelReserveVirtualRange(&base, span, 0, CHUNK)) { ps5_log("platform: map probe: no 12 GiB reservation"); return; }
    uint64_t n = 0;
    int rm = 0;
    for (; (n + 1) * CHUNK <= span; n++) {
        void *at = (char *)base + n * CHUNK;
        rm = sceKernelMapDirectMemory(&at, CHUNK, PS5_KERNEL_PROT_CPU_READ, PS5_KERNEL_MAP_FIXED, blk, CHUNK);
        if (rm) break;
    }
    sceKernelMunmap(base, span);
    int64_t st = 0;
    size_t avail = 0;
    sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
    char line[200];
    snprintf(line, sizeof line, "platform: map probe: %llu MiB more could be mapped%s; direct memory largest free block %zu MiB",
             (unsigned long long)(n * CHUNK >> 20), rm ? "" : " (or more: the probe stops at 12 GiB)", avail >> 20);
    ps5_log(line);
}

// MKW_PS5_ZERO_SCAN=1 (ours, diagnostics): with each stats line, how much of the guest memory we back is in 64 KiB
// units that hold only zeroes and are not pinned for the GPU: what giving back zero units could save (long sessions
// ran the direct pool dry, run 94). Reads every backed unit under back_lock, one at a time; costs ~0.5 s a scan.
void ps5_mem_zero_census_log(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("MKW_PS5_ZERO_SCAN"); on = e && atoi(e) > 0; }
    if (!on) return;
    uint64_t backed = 0, zero = 0, pinned = 0, unreadable = 0, heap_zero = 0;
    uint64_t t0 = plat_now_ns();
    for (uint64_t g = 0; g < (PS_LIMIT >> GIB_SHIFT); g++) {
        GibMap *m = gib[g];
        if (!m) continue;
        for (uint64_t u = 0; u < UNITS_PER_GIB; u++) {
            if (!(m->backed[u >> 3] >> (u & 7) & 1)) continue;
            uint64_t a = (g << GIB_SHIFT) | (u << 16);
            if (m->pinned[u >> 3] >> (u & 7) & 1) { pinned += UNIT; continue; }
            lock_back();
            int ok = unit_bit(m->backed, a), readable = 1;
            for (uint64_t h = a; h < a + UNIT && ok; h += HPG) {
                uint8_t p = __atomic_load_n(hp_at(h), __ATOMIC_RELAXED);
                if (!(p & HP_KNOWN) || !(p & PS5_KERNEL_PROT_CPU_READ)) readable = 0;
            }
            int z = 0;
            if (ok && readable) {
                const volatile uint64_t *w = (const volatile uint64_t *)(uintptr_t)a;
                uint64_t acc = 0;
                for (int i = 0; i < (int)(UNIT / 8); i += 8)
                    acc |= w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7];
                z = acc == 0;
            }
            unlock_back();
            if (!ok) continue;
            backed += UNIT;
            if (!readable) unreadable += UNIT;
            if (z) {
                zero += UNIT;
                if (a >= 0x270000000ull && a < 0x470000000ull) heap_zero += UNIT;   // the game's heap (8 GiB at 0x270000000)
            }
        }
    }
    char line[220];
    snprintf(line, sizeof line, "platform: zero scan: %llu MiB backed (%llu pinned), %llu MiB all-zero units (%llu in the "
             "heap), %llu MiB unreadable, %.0f ms", (unsigned long long)(backed >> 20), (unsigned long long)(pinned >> 20),
             (unsigned long long)(zero >> 20), (unsigned long long)(heap_zero >> 20), (unsigned long long)(unreadable >> 20),
             (plat_now_ns() - t0) / 1e6);
    ps5_log(line);
}

// MKW_PS5_ZERO_RECLAIM=<seconds> (ours, D-061; default 10, only while less than MKW_PS5_ZERO_RECLAIM_MIB=1024 of
// direct memory is free): give back guest memory the game left all zeroes. The game's 8 GiB heap
// is backed wherever it was ever touched (a fault backs the 2 MiB around it), never given back while the game reuses it
// internally, so long sessions ran the 12 GiB direct pool dry (run 94); ~0.5 GiB of backed 64 KiB units hold only
// zeroes at any time (MKW_PS5_ZERO_SCAN, run h2). Every <seconds>, a unit that was all zeroes at two passes in a row,
// not pinned for the GPU, not watched and read-write is made read-only under back_lock, checked again and, still
// zero, released (a reservation again); otherwise its protection comes back. A thread touching it meanwhile waits in
// the fault handler for back_lock and retries: the unit is then either as before or unbacked, and the next touch backs
// fresh zeroes, which is what it held. Kernel writes into it get EFAULT once and retry (plat_file_pread).
static int unit_zero(uint64_t a) {
    const volatile uint64_t *w = (const volatile uint64_t *)(uintptr_t)a;
    for (int i = 0; i < (int)(UNIT / 8); i += 8)   // most units that are not zero say so in their first words
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return 0;
    return 1;
}

static uint64_t reclaimed_total;

// Free direct memory in all (ours, D-064): sceKernelAvailableDirectMemorySize answers the largest free block of a
// range, so the range is split around each answer until nothing is left or 512 questions were asked (~11 ms; *more
// then says the total is a lower bound). What the stats called "free" was the largest block alone: a pool in pieces
// looked empty. Asking about a part of the pool is UNVERIFIED on the console: if refused, the total is the first block.
static void dmem_census(uint64_t *total, uint32_t *blocks, int *more) {
    struct { int64_t lo, hi; } st[600];
    int n = 0, asked = 0;
    *total = 0, *blocks = 0;
    st[n].lo = 0, st[n++].hi = dmem_end;
    while (n && asked < 512) {
        int64_t lo = st[--n].lo, hi = st[n].hi, at = 0;
        size_t sz = 0;
        if (in_pass && !(++asked & 31)) pass_step();   // D-090: ~0.7 ms of calls at a time
        else if (!in_pass) asked++;
        if (hi - lo < (int64_t)UNIT || sceKernelAvailableDirectMemorySize(lo, hi, UNIT, &at, &sz) || !sz) continue;
        *total += sz, (*blocks)++;
        if (at > lo) st[n].lo = lo, st[n++].hi = at;
        if (at + (int64_t)sz < hi) st[n].lo = at + (int64_t)sz, st[n++].hi = hi;
    }
    *more = n != 0;
}

// ---- paging cold units out (D-064). A unit goes when it is cold, write-protected at the host too, backed, readable,
// not GPU memory and was not paged in since the last pass. Runs of up to SWAP_RUN units of one GiB map: one pwrite,
// one reservation over them, their direct memory released. A thread that touches the run meanwhile waits in the fault
// handler (reclaim_addr, reclaim_end) and then finds it unbacked: its fault pages it in again.
static int swap_candidate(const GibMap *m, uint64_t a) {
    if (!unit_bit(m->cold, a) || !unit_bit(m->ro, a) || !unit_bit(m->backed, a) || unit_bit(m->pinned, a) ||
        unit_bit(m->watched, a) || unit_bit(m->swapped, a) || unit_bit(m->recent, a) || unit_bit(m->nopack, a))
        return 0;
    for (uint64_t h = a; h < a + UNIT; h += HPG) {
        uint8_t p = __atomic_load_n(hp_at(h), __ATOMIC_RELAXED);
        if (!(p & HP_KNOWN) || !(p & PS5_KERNEL_PROT_CPU_READ) || (p & PS5_KERNEL_PROT_CPU_WRITE)) return 0;
    }
    return 1;
}

// One pass (D-067: no file I/O under back_lock; run sw0 held it through every pwrite, ~64 ms a call at best, and every
// thread that faulted meanwhile spun on it: 0.61x). Three steps a batch:
//   1. gather: candidates are copied into swap_buf, up to SWAP_RUN units a lock hold (they cannot change while it is
//      held: write-protected, and every protection change takes the lock), with the stamp each carries;
//   2. write: the batch in one pwrite from swap_buf into slots in a row, no lock held;
//   3. commit: a unit that is still cold under the same stamp was not written to since its copy (a write opens it,
//      and a later commit gives a new stamp): its mapping becomes a reservation and its direct memory is released,
//      runs of neighbours together. Any other unit's page-out is cancelled and its slot freed.
// The scan starts where the last pass stopped. One pass at a time: an emergency (another thread) finds it busy and
// leaves.
static uint64_t cram_pass(uint64_t want);
static uint64_t swap_pass(uint64_t want) {
    if (__atomic_load_n(&cram_on, __ATOMIC_RELAXED)) return cram_pass(want);
    if (!__atomic_load_n(&swap_on, __ATOMIC_RELAXED) || !want || !swap_buf) return 0;
    if (__atomic_exchange_n(&swap_busy, 1, __ATOMIC_ACQUIRE)) return 0;
    const uint64_t N = PS_LIMIT >> 16;   // units below PS_LIMIT
    uint64_t out = 0, p = 0, start = swap_cur % N;
    int full = 0;
    while (p < N && out < want && !full) {
        uint32_t n = 0, cap = swap_batch;
        if ((want - out) >> 16 < cap) cap = (uint32_t)((want - out) >> 16) ? (uint32_t)((want - out) >> 16) : 1;
        while (p < N && n < cap) {   // 1. gather
            uint64_t idx = (start + p) % N, g = idx >> (GIB_SHIFT - 16), u = idx & (UNITS_PER_GIB - 1);
            GibMap *m = gib[g];
            if (!m || !m->tracked) { p += UNITS_PER_GIB - u; continue; }
            if (!m->cold[u >> 3]) { p += 8 - (u & 7); continue; }   // no cold unit among these eight
            if (!(m->cold[u >> 3] >> (u & 7) & 1) || !(m->backed[u >> 3] >> (u & 7) & 1)) { p++; continue; }
            uint64_t a = idx << 16;
            uint32_t k = 0, skip = 0;
            lock_back();
            while (n < cap && k < SWAP_RUN && u + k < UNITS_PER_GIB) {
                uint64_t x = a + ((uint64_t)k << 16);
                if (unit_bit(m->recent, x)) {   // paged in since the last pass: once more around
                    unit_clear(m->recent, x), skip = 1;
                    break;
                }
                if (!swap_candidate(m, x)) { skip = 1; break; }
                memcpy(swap_buf + (uint64_t)n * UNIT, (const void *)(uintptr_t)x, UNIT);
                swap_item[n].a = x, swap_item[n].stamp = *unit_stamp(x);
                n++, k++;
            }
            unlock_back();
            pass_step();
            p += k + skip;
        }
        if (!n) break;
        int slot = -1, fd = -1;
        uint32_t k = n;
        while (fd < 0) {   // slots in a row in one file, and the file open (the pass's thread alone opens files)
            lock_back();
            for (slot = -1; k && (slot = slot_alloc(k)) < 0;) k /= 2;   // the rest of the batch waits for a later pass
            unlock_back();
            if (slot < 0) break;
            uint32_t f = (uint32_t)slot / swap_batch;
            fd = __atomic_load_n(&swap_fds[f], __ATOMIC_RELAXED);
            if (fd == -1) {
                char path[340];
                snprintf(path, sizeof path, "%s.%03u", swap_base, f);
                fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC | swap_oflags, 0644);
                if (fd < 0) {
                    static int said;
                    if (said++ < 4) {
                        char line[400];
                        snprintf(line, sizeof line, "platform: swap: %s could not be opened (errno %d)", path, errno);
                        ps5_log(line);
                    }
                }
                __atomic_store_n(&swap_fds[f], fd < 0 ? -2 : fd, __ATOMIC_RELEASE);
            }
            if (fd < 0) {   // this file is out: its slots back, another one
                lock_back();
                for (uint32_t i = 0; i < k; i++) slot_free((uint32_t)slot + i);
                unlock_back();
                fd = -1;
            }
        }
        if (slot < 0) {
            full = 1, swap_full++;
            break;
        }
        uint64_t t0 = plat_now_ns(), done = 0, bytes = (uint64_t)k * UNIT;   // 2. write
        while (done < bytes) {
            uint64_t piece = bytes - done;
            if (swap_write_piece && piece > swap_write_piece) piece = swap_write_piece;
            ssize_t w = pwrite(fd, swap_buf + done, (size_t)piece, (off_t)(slot_off((uint32_t)slot) + done));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            done += (uint64_t)w;
        }
        uint64_t dt = plat_now_ns() - t0;
        if (dt > swap_out_max_ns) swap_out_max_ns = dt;
        if (done != bytes) {
            static int said;
            if (said++ < 4) {
                char line[160];
                snprintf(line, sizeof line, "platform: swap: writing %llu KiB failed (errno %d): kept in memory",
                         (unsigned long long)(bytes >> 10), errno);
                ps5_log(line);
            }
            lock_back();
            for (uint32_t i = 0; i < k; i++) slot_free((uint32_t)slot + i);
            if (++swap_errors > 16) full = 1;   // the files do not take writes: no more this pass
            unlock_back();
            continue;
        }
        for (uint32_t i = 0; i < k;) {   // 3. commit
            uint64_t a = swap_item[i].a;
            GibMap *m = gm(a);
            uint32_t j = i;
            lock_back();
            if (!i) swap_out_ns += dt, swap_out_calls++;
            while (j < k && j - i < SWAP_RUN && swap_item[j].a == a + ((uint64_t)(j - i) << 16) &&
                   swap_item[j].a >> GIB_SHIFT == a >> GIB_SHIFT && swap_candidate(m, swap_item[j].a) &&
                   *unit_stamp(swap_item[j].a) == swap_item[j].stamp)
                j++;
            if (j == i) {   // written to, opened, pinned or decommitted since its copy: it stays
                slot_free((uint32_t)slot + i), swap_skipped++;
                unlock_back();
                i++;
                continue;
            }
            uint64_t e = a + ((uint64_t)(j - i) << 16);
            __atomic_store_n(&reclaim_end, e, __ATOMIC_RELEASE);
            __atomic_store_n(&reclaim_addr, a, __ATOMIC_RELEASE);
            void *at = (void *)(uintptr_t)a;
            if (sceKernelReserveVirtualRange(&at, e - a, PS5_KERNEL_MAP_FIXED, UNIT) || at != (void *)(uintptr_t)a) {
                // As release(): the mapping may be gone or not; left backed in the maps. Not seen on the console.
                static int said;
                if (!said++) ps5_log("platform: swap: a run written out could not be reserved again (left backed)");
                for (uint32_t x = i; x < j; x++) slot_free((uint32_t)slot + x);
            } else {
                for (uint64_t w = a; w < e;) {   // direct memory in contiguous pieces
                    uint64_t x = w + UNIT;
                    while (x < e && *unit_phys(x) == *unit_phys(w) + (uint32_t)((x - w) >> 16)) x += UNIT;
                    sceKernelReleaseDirectMemory((int64_t)*unit_phys(w) << 16, x - w);
                    w = x;
                }
                for (uint64_t w = a; w < e; w += UNIT) {
                    unit_clear(m->backed, w), unit_set(m->swapped, w);
                    *unit_phys(w) = (uint32_t)slot + i + (uint32_t)((w - a) >> 16);
                }
                hp_set(a, e, -1);
                __atomic_sub_fetch(&backed_bytes, (int64_t)(e - a), __ATOMIC_RELAXED);
                __atomic_add_fetch(&swapped_units, (int64_t)((e - a) >> 16), __ATOMIC_RELAXED);
                released_bytes += e - a, swap_out_bytes += e - a, out += e - a;
            }
            __atomic_store_n(&reclaim_addr, 0, __ATOMIC_RELEASE);
            unlock_back();
            pass_step();
            i = j;
        }
    }
    swap_cur = (start + p) % N;
    __atomic_store_n(&swap_busy, 0, __ATOMIC_RELEASE);
    return out;
}

// ---- the packed store's pass (D-077): swap_pass with the store in place of the file. Up to SWAP_RUN candidates are
// copied under one lock hold (a write-protected unit cannot change while it is held), packed with no lock held, and
// committed one by one: a unit that is still cold under the stamp it was copied with was not written since, so its
// packed copy goes into the store, its mapping becomes a reservation and its direct memory is released. A unit that
// does not pack into CRAM_MAX_SLOTS slots is marked and stays as it is. want: unit bytes to release at most.
static uint8_t *cram_gather, *cram_stage;   // SWAP_RUN units; SWAP_RUN packed units of cram_stage1 bytes each
static size_t cram_stage1;
static uint64_t cram_pack_ns, cram_packed_units, cram_kept_units, cram_cancelled, cram_full;   // the pass's thread
static uint64_t cram_mine_out;   // units the reclaimer chose that were packed (back_lock)
static uint32_t cram_idle_ticks = 6;   // MKW_PS5_CRAM_IDLE_S / 10: quiet ticks before an idle unit is chosen (0: never)
static uint64_t cram_tick_ns = 5000000000ull;   // a tick: passes at least this far apart (MKW_PS5_CRAM_TICK_MS: tests)

// Quiet long enough to be packed (again): at once the first time, then idle_ticks << heat ticks since it came back,
// never after five returns. back_lock held.
static int cram_quiet(const GibMap *m, uint64_t a) {
    const GibIdle *ix = m->idle;
    uint64_t i = (a >> 16) & (UNITS_PER_GIB - 1);
    if (!ix || !ix->heat[i]) return 1;
    if (ix->heat[i] > 5) return 0;
    uint32_t need = (cram_idle_ticks ? cram_idle_ticks : 6) << (ix->heat[i] - 1);
    return ix->same[i] >= (need > 255 ? 255 : need);
}

static uint64_t cram_pass(uint64_t want) {
    if (!want || !cram_gather) return 0;
    if (__atomic_exchange_n(&swap_busy, 1, __ATOMIC_ACQUIRE)) return 0;
    const uint64_t N = PS_LIMIT >> 16;
    uint64_t out = 0, p = 0, start = swap_cur % N;
    int full = 0;
    while (p < N && out < want && !full) {
        uint32_t n = 0;
        struct { uint64_t a; uint32_t stamp, csize; } it[SWAP_RUN];
        while (p < N && !n) {   // 1. gather a run
            uint64_t idx = (start + p) % N, g = idx >> (GIB_SHIFT - 16), u = idx & (UNITS_PER_GIB - 1);
            GibMap *m = gib[g];
            if (!m || !m->tracked) { p += UNITS_PER_GIB - u; continue; }
            uint8_t cb = map_hint(m->cold, u >> 3);
            if (!cb) { p += 8 - (u & 7); continue; }
            if (!(cb >> (u & 7) & 1) || !(map_hint(m->backed, u >> 3) >> (u & 7) & 1)) { p++; continue; }
            uint64_t a = idx << 16;
            uint32_t k = 0, skip = 0;
            lock_back();
            while (k < SWAP_RUN && u + k < UNITS_PER_GIB && out + ((uint64_t)k << 16) < want) {
                uint64_t x = a + ((uint64_t)k << 16);
                if (unit_bit(m->recent, x)) {   // came back since the last pass: once more around
                    unit_clear(m->recent, x), skip = 1;
                    break;
                }
                if (!swap_candidate(m, x) || !cram_quiet(m, x)) { skip = 1; break; }
                memcpy(cram_gather + (uint64_t)k * UNIT, (const void *)(uintptr_t)x, UNIT);
                it[k].a = x, it[k].stamp = *unit_stamp(x);
                k++;
            }
            unlock_back();
            pass_step();
            n = k;
            p += k + skip;
        }
        if (!n) break;
        uint64_t t0 = plat_now_ns();   // 2. pack, no lock held
        for (uint32_t i = 0; i < n; i++) {
            uint8_t *dst = cram_stage + (size_t)i * cram_stage1;
            const uint8_t *src = cram_gather + (uint64_t)i * UNIT;
            size_t c = ZSTD_compressCCtx(cram_cctx, dst + sizeof(CramHdr), cram_stage1 - sizeof(CramHdr), src, UNIT, cram_level);
            if (ZSTD_isError(c) || cram_slots_of((uint32_t)c) > CRAM_MAX_SLOTS) c = 0;
            it[i].csize = (uint32_t)c;
            if (c) *(CramHdr *)(void *)dst = (CramHdr){(uint32_t)c, (uint32_t)XXH3_64bits(src, UNIT)};
        }
        cram_pack_ns += plat_now_ns() - t0;
        for (uint32_t i = 0; i < n && !full; i++) {   // 3. commit
            uint64_t a = it[i].a;
            GibMap *m = gm(a);
            lock_back();
            if (!swap_candidate(m, a) || *unit_stamp(a) != it[i].stamp) {   // written, opened, pinned or decommitted since
                cram_cancelled++;
                unlock_back();
                pass_step();
                continue;
            }
            if (!it[i].csize) {   // not worth its slots: left as it is until a write opens it
                unit_set(m->nopack, a);
                __atomic_add_fetch(&cram_nopack_units, 1, __ATOMIC_RELAXED);
                cram_kept_units++;
                unlock_back();
                continue;
            }
            int64_t slot = cram_alloc(cram_slots_of(it[i].csize));
            if (slot < 0) {
                full = 1, cram_full++;
                unlock_back();
                break;
            }
            memcpy(cram_base + (uint64_t)slot * CRAM_SLOT, cram_stage + (size_t)i * cram_stage1, it[i].csize + sizeof(CramHdr));
            cram_units++, cram_bytes += it[i].csize + sizeof(CramHdr);
            __atomic_store_n(&reclaim_end, a + UNIT, __ATOMIC_RELEASE);
            __atomic_store_n(&reclaim_addr, a, __ATOMIC_RELEASE);
            void *at = (void *)(uintptr_t)a;
            if (sceKernelReserveVirtualRange(&at, UNIT, PS5_KERNEL_MAP_FIXED, UNIT) || at != (void *)(uintptr_t)a) {
                static int said;   // as release(): left backed in the maps
                if (!said++) ps5_log("platform: cram: a packed unit could not be reserved again (left backed)");
                cram_free((uint32_t)slot);
            } else {
                sceKernelReleaseDirectMemory((int64_t)*unit_phys(a) << 16, UNIT);
                unit_clear(m->backed, a), unit_set(m->swapped, a);
                *unit_phys(a) = (uint32_t)slot;
                hp_set(a, a + UNIT, -1);
                __atomic_sub_fetch(&backed_bytes, (int64_t)UNIT, __ATOMIC_RELAXED);
                __atomic_add_fetch(&swapped_units, 1, __ATOMIC_RELAXED);
                released_bytes += UNIT, swap_out_bytes += UNIT, out += UNIT;
                cram_packed_units++;
                if (unit_bit(m->mine, a)) cram_mine_out++;
            }
            __atomic_store_n(&reclaim_addr, 0, __ATOMIC_RELEASE);
            unlock_back();
            pass_step();
        }
    }
    swap_cur = (start + p) % N;
    __atomic_store_n(&swap_busy, 0, __ATOMIC_RELEASE);
    return out;
}

// The swap's line, when something changed since the last one (the reclaim thread, every period).
static void cram_log(void);
static void swap_log(void) {
    static uint64_t last_out, last_in, last_opens;
    static int64_t last_cold;
    if (!__atomic_load_n(&swap_on, __ATOMIC_RELAXED)) return;
    if (__atomic_load_n(&cram_on, __ATOMIC_RELAXED)) {
        cram_log();
        return;
    }
    lock_back();
    uint64_t o = swap_out_bytes, i = swap_in_bytes, op = cold_opens, on = swap_out_ns, in = swap_in_ns, er = swap_errors;
    uint64_t calls = swap_out_calls, skipped = swap_skipped, rcalls = swap_in_calls, omax = swap_out_max_ns, imax = swap_in_max_ns;
    uint32_t used = swap_used;
    unlock_back();
    int64_t cold_now = __atomic_load_n(&cold_units, __ATOMIC_RELAXED) >> 8;   // in 16 MiB steps
    if (o == last_out && i == last_in && op == last_opens && cold_now == last_cold) return;
    last_out = o, last_in = i, last_opens = op, last_cold = cold_now;
    char line[300];
    snprintf(line, sizeof line, "platform: swap: %lld MiB paged out now; out %llu MiB in %.0f ms of %llu writes (longest "
             "%.0f ms); back %llu MiB in %.0f ms of %llu reads (longest %.0f ms), %lld read and %lld write faults",
             (long long)(__atomic_load_n(&swapped_units, __ATOMIC_RELAXED) >> 4), (unsigned long long)(o >> 20), on / 1e6,
             (unsigned long long)calls, omax / 1e6, (unsigned long long)(i >> 20), in / 1e6, (unsigned long long)rcalls,
             imax / 1e6, (long long)__atomic_load_n(&swap_rfaults, __ATOMIC_RELAXED),
             (long long)__atomic_load_n(&swap_wfaults, __ATOMIC_RELAXED));
    ps5_log(line);
    snprintf(line, sizeof line, "platform: swap, more: %lld MiB cold, %lld MiB write-protected, %llu write opens, %llu MiB "
             "written but kept (written to meanwhile), %u MiB of slots in use, %llu errors",
             (long long)(__atomic_load_n(&cold_units, __ATOMIC_RELAXED) >> 4),
             (long long)(__atomic_load_n(&ro_units, __ATOMIC_RELAXED) >> 4), (unsigned long long)op,
             (unsigned long long)(skipped >> 4), used >> 4, (unsigned long long)er);
    ps5_log(line);
}

// How fast <base>.probe takes 8 MiB in 1 MiB writes and gives it back, opened with oflags: MiB/s, 0 when it cannot be
// made or written. At most ~2 s each way. Buffered, the read comes from the cache.
static void swap_probe(const char *base, int oflags, double *wr, double *rd) {
    char path[340];
    snprintf(path, sizeof path, "%s.probe", base);
    *wr = *rd = 0;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC | oflags, 0644);
    if (fd < 0) return;
    const uint64_t piece = 1ull << 20, n = (uint64_t)swap_batch * UNIT < (8ull << 20) ? (uint64_t)swap_batch * UNIT : 8ull << 20;
    uint64_t x = 0x9E3779B97F4A7C15ull, *q = (uint64_t *)(void *)swap_buf;
    for (uint64_t i = 0; i < n / 8; i++) x ^= x << 13, x ^= x >> 7, x ^= x << 17, q[i] = x;   // not zeroes
    uint64_t t0 = plat_now_ns(), done = 0, got = 0;
    while (done < n && plat_now_ns() - t0 < 2000000000ull) {
        ssize_t k = pwrite(fd, swap_buf + done, (size_t)(n - done < piece ? n - done : piece), (off_t)done);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        done += (uint64_t)k;
    }
    uint64_t t1 = plat_now_ns();
    while (got < done && plat_now_ns() - t1 < 2000000000ull) {
        ssize_t k = pread(fd, swap_buf + got, (size_t)(done - got < piece ? done - got : piece), (off_t)got);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (uint64_t)k;
    }
    uint64_t t2 = plat_now_ns();
    if (done && t1 > t0) *wr = done / 1048576.0 / ((t1 - t0) / 1e9);
    if (got && t2 > t1) *rd = got / 1048576.0 / ((t2 - t1) / 1e9);
    close(fd);
    unlink(path);
}

// MKW_PS5_SWAP=1 (D-064, off by default): the swap set up. Its files are <base>.000, .001, ... of one batch each,
// made when first written, anew at each start (what an earlier run left is deleted).
//   MKW_PS5_SWAP_FILE       the base. Without it the first that can be written of /data/mkw/swap.bin (refused to a
//                           folder title in runs sw0 and sw1: errno 2), /temp0/swap.bin (UNVERIFIED that a title has
//                           one) and swap.bin beside the game's writable files (/app0/game on a folder title); when
//                           more than one can, the one the probe writes fastest.
//   MKW_PS5_SWAP_DIRECT     1: the files opened O_DIRECT (unbuffered), 0: not. Without it both are probed (8 MiB
//                           written and read back, a line each) and the faster writer is taken.
//   MKW_PS5_SWAP_BATCH_MIB  what one file holds and one pass's write carries (16, at most 64).
//   MKW_PS5_SWAP_WRITE_KB   the most one write call carries (0: the batch in one call).
//   MKW_PS5_SWAP_MIB        the most the swap holds (3072, at most 8192 and 512 files).
//   MKW_PS5_SWAP_BELOW_MIB  paging only while less direct memory than this is free in all (1024; dmem_census).
//   MKW_PS5_SWAP_PASS_MIB   the most one pass (every reclaim period) writes (128).
static int cram_start(void);
static void swap_start(void) {
    const char *e = getenv("MKW_PS5_SWAP"), *f = getenv("MKW_PS5_SWAP_FILE"), *c = getenv("MKW_PS5_SWAP_MIB"),
               *q = getenv("MKW_PS5_SWAP_PASS_MIB"), *bl = getenv("MKW_PS5_SWAP_BELOW_MIB"),
               *bt = getenv("MKW_PS5_SWAP_BATCH_MIB"), *dr = getenv("MKW_PS5_SWAP_DIRECT"),
               *wk = getenv("MKW_PS5_SWAP_WRITE_KB");
    if (cram_start()) return;   // D-077: the packed store takes the swap's place
    if (!e || atoi(e) <= 0) return;
    if (!__atomic_load_n(&zero_win, __ATOMIC_RELAXED)) {
        ps5_log("platform: swap: no clearing window to page memory in through: off");
        return;
    }
    uint64_t mib = c && *c ? (uint64_t)atoll(c) : 3072;
    if (mib > (uint64_t)SWAP_SLOTS_MAX >> 4) mib = (uint64_t)SWAP_SLOTS_MAX >> 4;
    if (q && *q && atoll(q) > 0) swap_pass_bytes = (uint64_t)atoll(q) << 20;
    if (bl && *bl && atoll(bl) > 0) swap_below_mib = (uint64_t)atoll(bl);
    uint32_t batch = bt && *bt && atoll(bt) > 0 ? (uint32_t)(atoll(bt) > 64 ? 64 : atoll(bt)) << 4 : 256;
    if (wk && *wk && atoll(wk) > 0) swap_write_piece = (((uint64_t)atoll(wk) << 10) + UNIT - 1) & ~(UNIT - 1);
    swap_buf = alloc_lazy((size_t)batch * UNIT, 1);   // backed now: a pass runs when memory is short
    if (!swap_buf) {
        ps5_log("platform: swap: no memory for the batch buffer: off");
        return;
    }
    swap_batch = batch;
    char cand[3][300], line[460];
    int nc = 0, modes[2] = {0, O_DIRECT}, nm = 2, best_c = -1, best_m = 0;
    if (dr && *dr) modes[0] = atoi(dr) > 0 ? O_DIRECT : 0, nm = 1;
    if (f && *f) snprintf(cand[nc++], sizeof cand[0], "%s", f);
    else {
        char exe[256];
        mkdir("/data/mkw", 0777);
        snprintf(cand[nc++], sizeof cand[0], "/data/mkw/swap.bin");
        snprintf(cand[nc++], sizeof cand[0], "/temp0/swap.bin");
        if (plat_exe_path(exe, sizeof exe)) {
            char *slash = strrchr(exe, '/');
            if (slash) *slash = 0;
            snprintf(cand[nc], sizeof cand[0], "%s/swap.bin", exe);
            unlink(cand[nc++]);   // the one file of the first swap (up to 3 GiB left by runs sw0 and sw1)
        }
    }
    double best = 0;
    for (int ci = 0; ci < nc; ci++)
        for (int m = 0; m < nm; m++) {
            double wr, rd;
            swap_probe(cand[ci], modes[m], &wr, &rd);
            snprintf(line, sizeof line, "platform: swap: probe %s%s: %.1f MiB/s written, %.1f MiB/s read back", cand[ci],
                     modes[m] ? " (O_DIRECT)" : "", wr, rd);
            ps5_log(line);
            if (wr > best) best = wr, best_c = ci, best_m = modes[m];
        }
    if (best_c < 0) {
        ps5_log("platform: swap: no place takes its files: off");
        return;
    }
    snprintf(swap_base, sizeof swap_base, "%s", cand[best_c]);
    swap_oflags = best_m;
    uint32_t files = (uint32_t)(mib << 4) / batch;
    if (files > SWAP_FILES_MAX) files = SWAP_FILES_MAX;
    if (files < 2) files = 2;
    for (uint32_t i = 0; i < SWAP_FILES_MAX; i++) {
        char path[340];
        snprintf(path, sizeof path, "%s.%03u", swap_base, i);
        unlink(path);   // an earlier run's
        swap_fds[i] = -1;
    }
    plat_mutex_lock(&vm_lock);
    uint64_t w = 0;
    if (reserve(&w, (uint64_t)PIN_WINDOWS * UNIT, 0)) pin_win = w;   // page_in's windows (no lazy units)
    plat_mutex_unlock(&vm_lock);
    if (!pin_win) ps5_log("platform: swap: no windows for reading back without the lock: read under it");
    swap_files = files, swap_cap = files * batch;
    __atomic_store_n(&swap_on, 1, __ATOMIC_RELEASE);
    snprintf(line, sizeof line, "platform: swap on (MKW_PS5_SWAP): cold texture storage is paged out to %s.NNN%s while less "
             "than %llu MiB of direct memory is free: %u files of %u MiB, %llu MiB a pass", swap_base,
             swap_oflags ? " (O_DIRECT)" : "", (unsigned long long)swap_below_mib, files, batch >> 4,
             (unsigned long long)(swap_pass_bytes >> 20));
    ps5_log(line);
}

static uint64_t reclaim_below_mib = 1024;   // MKW_PS5_ZERO_RECLAIM_MIB: zero units are given back only below this much free memory
// D-090: what "free" is for the marks. MKW_PS5_RECLAIM_GATE=total (default): every free block added up (dmem_census);
// "largest": the largest free block, as before. perf-s1 ran a pass every 10 s for its last 20 minutes (largest block
// 896 MiB < 1024) with 1.5-1.7 GiB free in all, and its 2.5 s pass gave back 487 MiB at 1.5 GiB free.
static int gate_largest;
// D-090: packing ahead. Between MKW_PS5_SWAP_BELOW_MIB (1536, where the passes pack what is missing, up to
// MKW_PS5_SWAP_PASS_MIB a pass) and MKW_PS5_CRAM_HIGH_MIB (2048) of free memory the store packs at a steady
// MKW_PS5_CRAM_RATE_MIB a second (4; 0 off), in a step every 2 s on the reclaimer's thread, so memory is packed before
// it is short instead of in bursts once it is; the passes choose idle memory for it at the same rate.
static uint64_t cram_high_mib = 2048, cram_rate_mib = 4;
static unsigned reclaim_period_s = 10;
// D-090: MKW_PS5_ZERO_RUN (16): neighbouring zero units given back together (one protection, one reservation, a release
// per contiguous piece of direct memory); 1: a unit at a time.
static uint32_t zero_run = 16;
static volatile uint64_t last_free_total;   // bytes, at the last census of a pass or a step
static uint64_t zero_bytes;                 // given back by zero_flush (back_lock)

static volatile int32_t pass_busy;         // one pass at a time (the reclaimer's thread, plat_mem_emergency's callers)
static volatile uint64_t pass_end_ns;     // when the last one ended

// The unit's four host pages are read-write for the CPU and nothing else (as far as we last set them).
static int unit_rw(uint64_t a) {
    for (uint64_t h = a; h < a + UNIT; h += HPG) {
        uint8_t p = __atomic_load_n(hp_at(h), __ATOMIC_RELAXED);
        if (!(p & HP_KNOWN) || (p & 0x7f) != (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE)) return 0;
    }
    return 1;
}

// D-090: the run of units [lo, lo + n units) of one GiB map, each all zeroes at this pass and the last, given back
// under one hold of back_lock: write-protected in one call, checked again, and each part still all zeroes reserved in
// one call with its direct memory released in contiguous pieces; a part written before the protection took hold gets
// its write access back. The run stops at the first unit that is no longer backed, read-write, unpinned and unwatched
// (the rest waits for the next pass). A thread touching the run meanwhile waits in the fault handler (reclaim_addr).
static void zero_flush(GibMap *m, uint64_t lo, uint32_t n, uint64_t *freed, uint64_t *kept) {
    if (!n) return;
    lock_back();
    uint32_t k = 0;
    while (k < n) {
        uint64_t a = lo + ((uint64_t)k << 16);
        if (!unit_bit(m->backed, a) || unit_bit(m->pinned, a) || unit_bit(m->watched, a) || !unit_rw(a)) break;
        k++;
    }
    uint64_t e = lo + ((uint64_t)k << 16);
    if (k) {
        __atomic_store_n(&reclaim_end, e, __ATOMIC_RELEASE);
        __atomic_store_n(&reclaim_addr, lo, __ATOMIC_RELEASE);
        if (!sceKernelMprotect((void *)(uintptr_t)lo, e - lo, PS5_KERNEL_PROT_CPU_READ)) {
            for (uint64_t a = lo; a < e;) {
                int z = unit_zero(a), done = 0;
                uint64_t b = a + UNIT;
                while (b < e && unit_zero(b) == z) b += UNIT;
                void *at = (void *)(uintptr_t)a;
                if (z && !sceKernelReserveVirtualRange(&at, b - a, PS5_KERNEL_MAP_FIXED, UNIT) && at == (void *)(uintptr_t)a) {
                    for (uint64_t w = a; w < b;) {   // direct memory in contiguous pieces
                        uint64_t x = w + UNIT;
                        while (x < b && *unit_phys(x) == *unit_phys(w) + (uint32_t)((x - w) >> 16)) x += UNIT;
                        sceKernelReleaseDirectMemory((int64_t)*unit_phys(w) << 16, x - w);
                        w = x;
                    }
                    for (uint64_t w = a; w < b; w += UNIT) unit_clear(m->backed, w);
                    hp_set(a, b, -1);
                    __atomic_sub_fetch(&backed_bytes, (int64_t)(b - a), __ATOMIC_RELAXED);
                    released_bytes += b - a, zero_bytes += b - a;
                    done = 1;
                }
                if (!done)   // written in between, or the reservation was refused: read-write again
                    sceKernelMprotect((void *)(uintptr_t)a, b - a, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE);
                *(done ? freed : kept) += b - a;
                a = b;
            }
        } else {
            *kept += e - lo;
        }
        __atomic_store_n(&reclaim_addr, 0, __ATOMIC_RELEASE);
    }
    unlock_back();
    for (uint64_t a = lo; a < e; a += UNIT) unit_clear(m->zseen, a);
    pass_step();
}

// MKW_PS5_CRAM (D-077): idle memory. The pass reads every backed read-write unit anyway (the zero check), so it
// also keeps a hash of each: a unit whose hash did not change over cram_idle_ticks ticks (60 s) is made cold by the
// reclaimer itself, as the texture cache makes a texture's storage cold (write-protected, a stamp), and the packing
// pass takes it from there. The hash only chooses: the unit is copied while it is write-protected and any write
// since cancels its packing, so a hash that missed a change costs nothing but a unit packed early. What no hash
// tells is whether the unit is read: a unit that comes back needs twice as long the next time (came_back), and the
// memory chosen in a pass (the quota) halves when more than a quarter of what the last pass packed came back within
// the period and doubles when under a sixteenth did, between 4 MiB and MKW_PS5_SWAP_PASS_MIB.
static uint64_t cram_quota = 32ull << 20, cram_chosen_bytes, cram_hashed_bytes;
static uint32_t cram_last_back, cram_last_out;   // of the last period: chosen units that came back, that were packed

// force (D-063, D-070): an allocation just failed or a fault waits for memory: the pass runs whatever is free; 2: a
// caller waits for it (plat_mem_emergency): not paced, no hashing.
// What a pass does (D-090, the marks against the free memory in all unless MKW_PS5_RECLAIM_GATE=largest):
//   zero units given back      below MKW_PS5_ZERO_RECLAIM_MIB (1024), or forced
//   packing what is missing    below MKW_PS5_SWAP_BELOW_MIB (1536; MKW_PS5_CRAM / MKW_PS5_SWAP), or forced (64 MiB)
//   hashing (idle memory)      below twice MKW_PS5_ZERO_RECLAIM_MIB or MKW_PS5_CRAM_HIGH_MIB, whichever is higher;
//                              idle memory chosen for the packing at the deficit, or at the steady rate below the high mark
static void reclaim_pass(int force) {
    int64_t st = 0;
    size_t avail = 0;
    sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
    const int cram = __atomic_load_n(&cram_on, __ATOMIC_RELAXED);
    uint64_t hi_mark = 2 * reclaim_below_mib;
    if (cram && cram_rate_mib && cram_high_mib > hi_mark) hi_mark = cram_high_mib;
    if (!force && (uint64_t)avail >> 20 >= hi_mark) {   // the largest block alone is above every mark
        __atomic_store_n(&short_flag, 0, __ATOMIC_RELAXED);
        return;
    }
    while (__atomic_exchange_n(&pass_busy, 1, __ATOMIC_ACQUIRE)) plat_sleep_ms(1);
    int prev_in = in_pass;
    pass_begin(force == 2);
    uint64_t t0 = plat_now_ns(), hold0 = __atomic_load_n(&st_hold_ns, __ATOMIC_RELAXED);
    uint64_t nap0 = __atomic_load_n(&st_nap_ns, __ATOMIC_RELAXED), yn0 = __atomic_load_n(&st_yield_n, __ATOMIC_RELAXED);
    uint64_t total = avail;
    uint32_t blocks = 0;
    int more = 0;
    if (!gate_largest) dmem_census(&total, &blocks, &more);
    __atomic_store_n(&last_free_total, total, __ATOMIC_RELAXED);
    const uint64_t free_mib = total >> 20, below = swap_below_mib << 20;
    const int zero = force || free_mib < reclaim_below_mib;
    uint64_t want = !__atomic_load_n(&swap_on, __ATOMIC_RELAXED) ? 0 : force ? 64ull << 20 : total < below ? below - total : 0;
    const int steady = cram && cram_rate_mib && free_mib < cram_high_mib;
    const int hash = cram && cram_idle_ticks && force != 2 && free_mib < hi_mark;
    if (!zero && !want && !hash) {
        __atomic_store_n(&short_flag, free_mib < SHORT_MIB, __ATOMIC_RELAXED);
        in_pass = prev_in;
        __atomic_store_n(&pass_busy, 0, __ATOMIC_RELEASE);
        return;
    }
    uint64_t freed = 0, kept = 0, paged = 0;
    static uint64_t tick_ns, choose_from, out_before;   // the pass's (pass_busy)
    uint64_t choose_left = 0, chosen_last = 0;
    int tick = 0;
    if (cram) {
        if (!tick_ns || t0 - tick_ns >= cram_tick_ns) tick = 1, tick_ns = t0;
        if (tick) {   // the quota follows what came back of the last period's packing
            uint32_t back = (uint32_t)__atomic_exchange_n(&cram_mine_back, 0, __ATOMIC_RELAXED);
            uint32_t outp = (uint32_t)(cram_mine_out - out_before);
            out_before = cram_mine_out;
            if (outp && back * 4 > outp) cram_quota = cram_quota / 2 > (4ull << 20) ? cram_quota / 2 : 4ull << 20;
            else if (outp && back * 16 < outp) cram_quota = cram_quota * 2 < swap_pass_bytes ? cram_quota * 2 : swap_pass_bytes;
            cram_last_back = back, cram_last_out = outp;
        }
        if (hash) {   // a packed unit frees a part of itself: twice what is missing
            uint64_t cw = want * 2, sw = steady ? (cram_rate_mib << 20) * reclaim_period_s : 0;
            if (cw < sw) cw = sw;
            choose_left = cw < cram_quota ? cw : cram_quota;
        }
    }
    const int choosing = choose_left != 0;
    for (uint64_t g = 0; (zero || hash) && g < (PS_LIMIT >> GIB_SHIFT); g++) {
        GibMap *m = gib[g];
        if (!m) continue;
        GibIdle *ix = m->idle;
        if (cram && !ix && m->tracked && (ix = calloc(1, sizeof *ix))) __atomic_store_n(&m->idle, ix, __ATOMIC_RELEASE);
        uint64_t run_lo = 0;
        uint32_t run_n = 0;
        for (uint64_t u = 0; u < UNITS_PER_GIB; u++) {
            uint8_t bit = (uint8_t)(1u << (u & 7));
            if (!(map_hint(m->backed, u >> 3) & bit) || (map_hint(m->pinned, u >> 3) & bit) || (m->watched[u >> 3] & bit)) {
                m->zseen[u >> 3] &= (uint8_t)~bit;
                continue;
            }
            uint64_t a = (g << GIB_SHIFT) | (u << 16);
            if (cram && ix && (map_hint(m->ro, u >> 3) & bit)) {   // write-protected: unchanged for another tick
                if (tick && hash) {
                    lock_back();
                    if (unit_bit(m->ro, a) && ix->same[u] < 255) ix->same[u]++;
                    unlock_back();
                    pass_step();
                }
                m->zseen[u >> 3] &= (uint8_t)~bit;
                continue;
            }
            if (!unit_rw(a)) { m->zseen[u >> 3] &= (uint8_t)~bit; continue; }
            lock_back();   // the unit stays backed, mapped and readable while it is read
            int ok = unit_bit(m->backed, a) && !unit_bit(m->pinned, a) && unit_rw(a);
            int z = ok && unit_zero(a);
            if (ok && !z && hash && ix) {
                uint32_t h = (uint32_t)XXH3_64bits((const void *)(uintptr_t)a, UNIT), heat = ix->heat[u];
                if (ix->hash[u] != h) ix->hash[u] = h, ix->same[u] = 0;
                else if (tick && ix->same[u] < 255) ix->same[u]++;
                cram_hashed_bytes += UNIT;
                uint32_t need = cram_idle_ticks << (heat > 5 ? 5 : heat);
                if (choose_left && a >= choose_from && heat <= 5 && m->tracked && ix->same[u] >= (need > 255 ? 255 : need)) {
                    unit_set(m->ro, a), __atomic_add_fetch(&ro_units, 1, __ATOMIC_RELAXED);
                    unit_set(m->cold, a), __atomic_add_fetch(&cold_units, 1, __ATOMIC_RELAXED);
                    unit_set(m->mine, a), __atomic_add_fetch(&cram_mine_units, 1, __ATOMIC_RELAXED);
                    if (!++cold_seq) cold_seq = 1;
                    *unit_stamp(a) = cold_seq;
                    apply_prot(a, UNIT);
                    choose_left = choose_left > UNIT ? choose_left - UNIT : 0;
                    cram_chosen_bytes += UNIT, chosen_last = a + UNIT;
                }
            }
            unlock_back();
            pass_step();
            if (!z || !zero) { m->zseen[u >> 3] &= (uint8_t)~bit; continue; }
            if (!(m->zseen[u >> 3] & bit)) { m->zseen[u >> 3] |= bit; continue; }   // zero twice in a row first
            if (run_n && (a != run_lo + ((uint64_t)run_n << 16) || run_n >= zero_run)) {
                zero_flush(m, run_lo, run_n, &freed, &kept);
                run_n = 0;
            }
            if (!run_n) run_lo = a;
            run_n++;
        }
        zero_flush(m, run_lo, run_n, &freed, &kept);
    }
    if (choosing) choose_from = choose_left ? 0 : chosen_last;   // the quota ran out: the next pass goes on from there
    reclaimed_total += freed;
    // D-064, D-067: then cold units to the swap file or the store, as much as is missing and at most
    // MKW_PS5_SWAP_PASS_MIB; forced: 64 MiB whatever is free. The packed store (D-077) takes twice the units: each frees a
    // part of itself.
    if (want) {
        want = want > freed ? want - freed : 0;
        if (cram) want *= 2;
        if (want) paged = swap_pass(want < swap_pass_bytes ? want : swap_pass_bytes);
        reclaimed_total += paged;
    }
    if (freed || paged) __atomic_store_n(&holes_exist, 1, __ATOMIC_RELAXED);   // MKW_PS5_HOLE_FILL: back() fills them
    uint64_t wall = plat_now_ns() - t0;
    __atomic_add_fetch(&st_passes, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&st_pass_ns, wall, __ATOMIC_RELAXED);
    if (zero || want) {   // a pass that only hashed says nothing
        char line[400];
        snprintf(line, sizeof line, "platform: zero reclaim: %llu MiB given back this pass (%llu MiB in all), %llu MiB changed "
                 "meanwhile, %lld MiB backed now (free %s%llu MiB, largest block %zu MiB before), %.0f ms (%.0f holding the "
                 "lock, %.0f paced, %llu times it waited for other threads); %llu MiB %s",
                 (unsigned long long)(freed >> 20), (unsigned long long)(reclaimed_total >> 20),
                 (unsigned long long)(kept >> 20), (long long)(__atomic_load_n(&backed_bytes, __ATOMIC_RELAXED) >> 20),
                 gate_largest ? "largest " : more ? ">" : "", (unsigned long long)free_mib, avail >> 20, wall / 1e6,
                 (__atomic_load_n(&st_hold_ns, __ATOMIC_RELAXED) - hold0) / 1e6,
                 (__atomic_load_n(&st_nap_ns, __ATOMIC_RELAXED) - nap0) / 1e6,
                 (unsigned long long)(__atomic_load_n(&st_yield_n, __ATOMIC_RELAXED) - yn0), (unsigned long long)(paged >> 20),
                 cram ? "packed (MKW_PS5_CRAM)" : "paged out (MKW_PS5_SWAP)");
        ps5_log(line);
        if (freed || paged || gate_largest) dmem_census(&total, &blocks, &more);
        __atomic_store_n(&last_free_total, total, __ATOMIC_RELAXED);
        snprintf(line, sizeof line, "platform: direct memory free now: %s%llu MiB in %u blocks%s (hole filling %s; MKW_PS5_HOLE_FILL)",
                 more ? "at least " : "", (unsigned long long)(total >> 20), blocks, more ? " and more, smaller ones" : "",
                 __atomic_load_n(&hole_fill, __ATOMIC_RELAXED) ? "on" : "off");
        ps5_log(line);
        __atomic_store_n(&pass_end_ns, plat_now_ns(), __ATOMIC_RELAXED);
    }
    // D-070: under SHORT_MIB the texture cache gives its released textures back (plat_mem_short, vk_texture_pressure).
    __atomic_store_n(&short_flag, (total >> 20) < SHORT_MIB, __ATOMIC_RELAXED);
    in_pass = prev_in;
    __atomic_store_n(&pass_busy, 0, __ATOMIC_RELEASE);
}

// D-090: packing ahead, a step every 2 s from the reclaimer's thread (MKW_PS5_CRAM_RATE_MIB, MKW_PS5_CRAM_HIGH_MIB).
static uint64_t steady_bytes;
static void steady_step(uint64_t dt_ns) {
    if (!__atomic_load_n(&cram_on, __ATOMIC_RELAXED) || !cram_rate_mib || !cram_gather) return;
    int64_t st = 0;
    size_t avail = 0;
    sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
    if ((uint64_t)avail >> 20 >= cram_high_mib) return;   // the largest block alone is above the mark
    if (__atomic_exchange_n(&pass_busy, 1, __ATOMIC_ACQUIRE)) return;
    int prev_in = in_pass;
    pass_begin(0);
    uint64_t total = avail;
    uint32_t blocks = 0;
    int more = 0;
    if (!gate_largest) dmem_census(&total, &blocks, &more);
    __atomic_store_n(&last_free_total, total, __ATOMIC_RELAXED);
    if (total >> 20 < cram_high_mib) {
        uint64_t got = cram_pass((cram_rate_mib << 20) * dt_ns / 1000000000ull * 2);   // unit bytes: a packed unit frees a part
        __atomic_add_fetch(&steady_bytes, got, __ATOMIC_RELAXED), reclaimed_total += got;
        if (got) __atomic_store_n(&holes_exist, 1, __ATOMIC_RELAXED);
    }
    in_pass = prev_in;
    __atomic_store_n(&pass_busy, 0, __ATOMIC_RELEASE);
}

// MKW_PS5_CRAM=1 (D-077; on by default on the console, ps5_sys.c ps5_defaults; "0" off): the packed store set up; 1 when it is on (the swap files are then not used).
//   MKW_PS5_CRAM_MIB        the most the store holds, packed (2048; 64 to 8192)
//   MKW_PS5_CRAM_LEVEL      zstd's level (1; negative levels are faster and pack less)
//   MKW_PS5_CRAM_IDLE_S     seconds a unit must stay unchanged before the reclaimer chooses it (60; 0: only what the
//                           texture cache names, the storage of uploaded textures)
//   MKW_PS5_CRAM_TEX        0: the texture cache does not make texture storage cold (idle memory is still packed)
//   MKW_PS5_SWAP_BELOW_MIB  packing only while less direct memory than this is free in all (1536)
//   MKW_PS5_SWAP_PASS_MIB   the most one pass packs, in unit bytes (128)
static int cram_start(void) {
    const char *e = getenv("MKW_PS5_CRAM"), *c = getenv("MKW_PS5_CRAM_MIB"), *lv = getenv("MKW_PS5_CRAM_LEVEL"),
               *id = getenv("MKW_PS5_CRAM_IDLE_S"), *q = getenv("MKW_PS5_SWAP_PASS_MIB"), *bl = getenv("MKW_PS5_SWAP_BELOW_MIB");
    if (!e || atoi(e) <= 0) return 0;
    if (!__atomic_load_n(&zero_win, __ATOMIC_RELAXED)) {
        ps5_log("platform: cram: no clearing window to bring memory back through: off");
        return 0;
    }
    uint64_t mib = c && *c ? (uint64_t)atoll(c) : 2048;
    mib = mib < 64 ? 64 : mib > 8192 ? 8192 : mib;
    if (lv && *lv) cram_level = atoi(lv) < -7 ? -7 : atoi(lv) > 9 ? 9 : atoi(lv);
    if (id && *id) cram_idle_ticks = (uint32_t)((atoll(id) < 0 ? 0 : atoll(id) > 2400 ? 2400 : atoll(id)) + 9) / 10;
    if (q && *q && atoll(q) > 0) swap_pass_bytes = (uint64_t)atoll(q) << 20;
    // 1536 by default with the store (1024 for the swap file): runs gq4-gq7 packed only ~0.5 GiB at a time and race 4
    // still ran short of large free blocks (a 33 MB malloc refused); packing earlier keeps more of the pool free.
    swap_below_mib = bl && *bl && atoll(bl) > 0 ? (uint64_t)atoll(bl) : 1536;
    const char *tx = getenv("MKW_PS5_CRAM_TEX");
    if (tx && !strcmp(tx, "0")) cram_tex = 0;
    const char *tk = getenv("MKW_PS5_CRAM_TICK_MS");   // the host test's short ticks
    if (tk && atoll(tk) > 0) cram_tick_ns = (uint64_t)atoll(tk) * 1000000ull;
    // Its tables, buffers and zstd's contexts in one piece of direct memory, backed now: the fault handler unpacks
    // with them, and a pass runs when nothing is free.
    const uint32_t chunks = (uint32_t)(mib << 4);
    const size_t al = 64, dsz = (ZSTD_estimateDCtxSize() + al - 1) & ~(al - 1);
    const size_t csz = (ZSTD_estimateCCtxSize_usingCParams(ZSTD_getCParams(cram_level, UNIT, 0)) * 3 / 2 + al - 1) & ~(al - 1);
    const size_t stage1 = (ZSTD_compressBound(UNIT) + sizeof(CramHdr) + al - 1) & ~(al - 1);
    const size_t tables = ((size_t)chunks * (sizeof *cram_bits + sizeof *cram_phys) + al - 1) & ~(al - 1);
    const size_t need = tables + (size_t)SWAP_RUN * UNIT + (size_t)SWAP_RUN * stage1 + (PIN_WINDOWS + 1) * dsz + csz;
    uint8_t *mem = alloc_lazy(need, 1), *at = mem;
    if (!mem) {
        ps5_log("platform: cram: no memory for its tables and buffers: off");
        return 0;
    }
    cram_phys = (uint32_t *)(void *)at, at += (size_t)chunks * sizeof *cram_phys;
    cram_bits = (uint16_t *)(void *)at, at = mem + tables;
    memset(cram_phys, 0xff, (size_t)chunks * sizeof *cram_phys);
    cram_gather = at, at += (size_t)SWAP_RUN * UNIT;
    cram_stage = at, at += (size_t)SWAP_RUN * stage1;
    cram_stage1 = stage1;
    int ok = 1;
    for (int i = 0; i <= PIN_WINDOWS; i++, at += dsz) ok &= (cram_dctx[i] = ZSTD_initStaticDCtx(at, dsz)) != NULL;
    ok &= (cram_cctx = ZSTD_initStaticCCtx(at, csz)) != NULL;
    plat_mutex_lock(&vm_lock);
    uint64_t base = 0, w = 0;
    if (reserve(&base, (uint64_t)chunks * UNIT, 0)) cram_base = (uint8_t *)(uintptr_t)base;   // no lazy units: backed by chunk
    if (reserve(&w, (uint64_t)PIN_WINDOWS * UNIT, 0)) pin_win = w;   // page_in's windows
    plat_mutex_unlock(&vm_lock);
    if (ok && cram_base) {   // a unit packed and unpacked before anything depends on it
        for (size_t i = 0; i < UNIT; i++) cram_gather[i] = (uint8_t)(i * 7 >> 3);
        size_t k = ZSTD_compressCCtx(cram_cctx, cram_stage, stage1, cram_gather, UNIT, cram_level);
        ok = !ZSTD_isError(k) && ZSTD_decompressDCtx(cram_dctx[0], cram_gather + UNIT, UNIT, cram_stage, k) == UNIT &&
             !memcmp(cram_gather, cram_gather + UNIT, UNIT);
    }
    if (!ok || !cram_base || !pin_win) {
        ps5_log("platform: cram: its store, windows or zstd contexts could not be set up: off");
        return 0;
    }
    cram_chunks = chunks;
    lock_back();
    for (uint32_t i = 0; i < CRAM_SPARE; i++) cram_chunk_back(i);
    unlock_back();
    __atomic_store_n(&cram_on, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&swap_on, 1, __ATOMIC_RELEASE);
    char line[300];
    snprintf(line, sizeof line, "platform: cram on (MKW_PS5_CRAM): cold guest memory is packed (zstd level %d) into a store of "
             "up to %llu MiB while less than %llu MiB of direct memory is free, %llu MiB of units a pass at most; idle "
             "memory after %u s unchanged%s; %zu KiB of tables and buffers", cram_level, (unsigned long long)mib,
             (unsigned long long)swap_below_mib, (unsigned long long)(swap_pass_bytes >> 20), cram_idle_ticks * 10,
             cram_idle_ticks ? "" : " (off: texture storage only)", need >> 10);
    ps5_log(line);
    return 1;
}

// The packed store's lines, when something changed since the last ones (the reclaim thread, every period).
static void cram_log(void) {
    static uint64_t last_out, last_in, last_kept;
    lock_back();
    uint64_t o = swap_out_bytes, i = swap_in_bytes, in = swap_in_ns, rcalls = swap_in_calls, imax = swap_in_max_ns;
    uint64_t units = cram_units, bytes = cram_bytes, op = cold_opens, bad = cram_bad;
    uint32_t backed = cram_backed;
    unlock_back();
    if (o == last_out && i == last_in && cram_kept_units == last_kept) return;
    last_out = o, last_in = i, last_kept = cram_kept_units;
    char line[300];
    snprintf(line, sizeof line, "platform: cram: %llu MiB of guest memory packed into %llu MiB now (store %u MiB); packed "
             "%llu MiB in %.0f ms so far, %llu MiB did not pack, %llu units cancelled by a write; back %llu MiB in %.0f ms "
             "of %llu loads (longest %.2f ms), %lld read and %lld write faults",
             (unsigned long long)(units >> 4), (unsigned long long)(bytes >> 20), backed >> 4, (unsigned long long)(o >> 20),
             cram_pack_ns / 1e6, (unsigned long long)(cram_kept_units >> 4), (unsigned long long)cram_cancelled,
             (unsigned long long)(i >> 20), in / 1e6, (unsigned long long)rcalls, imax / 1e6,
             (long long)__atomic_load_n(&swap_rfaults, __ATOMIC_RELAXED),
             (long long)__atomic_load_n(&swap_wfaults, __ATOMIC_RELAXED));
    ps5_log(line);
    snprintf(line, sizeof line, "platform: cram, more: %lld MiB cold (%lld chosen as idle, %lld that do not pack), %llu MiB "
             "chosen so far of %llu hashed, quota %llu MiB a pass (last period: %u units packed, %u back), %llu write "
             "opens, %llu stops for a full store, %llu bad loads",
             (long long)(__atomic_load_n(&cold_units, __ATOMIC_RELAXED) >> 4),
             (long long)(__atomic_load_n(&cram_mine_units, __ATOMIC_RELAXED) >> 4),
             (long long)(__atomic_load_n(&cram_nopack_units, __ATOMIC_RELAXED) >> 4),
             (unsigned long long)(cram_chosen_bytes >> 20), (unsigned long long)(cram_hashed_bytes >> 20),
             (unsigned long long)(cram_quota >> 20), cram_last_out, cram_last_back, (unsigned long long)op,
             (unsigned long long)cram_full, (unsigned long long)bad);
    ps5_log(line);
}

// ---- the memory line (ours, D-077; MKW_PS5_MEM_LINE=<seconds>, default 30, "0" off): where the 12 GiB direct pool
// is, in one line, so that a run's log tells what grew. From the reclaimer's thread, whatever is free:
//   free       every free block added up (dmem_census), and the largest
//   guest      the guest memory we back, by the regions the runtime named (ps5_mem_region: the game's heap, the alias
//              region its virtual-address heaps map, its stacks), the rest as "other" (modules, the kernel region);
//              GPU: the part imported by the GPU (ps5_mem_pin), which is never given back
//   packed     MKW_PS5_CRAM / MKW_PS5_SWAP: guest memory that is not backed now, and what the store holds for it
//   lazy       our own lazy memory above the guest (page states, hook tables, thread stacks)
//   title heap malloc (ps5platform/heap.h), GPU driver: RADV's live buffers (radv_ps5_allocated_bytes: VMA's blocks,
//              RADV's own descriptor, command and shader memory, the swapchain)
//   other      what is left of the pool: libraries, the kernel's share, anything not counted above
#define MEM_REGIONS 6
static struct { char name[12]; uint64_t lo, hi; } mem_region[MEM_REGIONS];
static int mem_regions;

void ps5_mem_region(const char *name, uint64_t base, uint64_t size) {
    if (mem_regions == MEM_REGIONS || !size) return;
    snprintf(mem_region[mem_regions].name, sizeof mem_region[0].name, "%s", name);
    mem_region[mem_regions].lo = base, mem_region[mem_regions].hi = base + size;
    mem_regions++;
}

// PS5_Mesa, radv_ps5_bo.c: the bytes of the driver's live buffers. Weak: a driver without it reads 0.
extern uint64_t radv_ps5_allocated_bytes __attribute__((weak));

static void mem_line(void) {
    uint64_t total = 0, reg[MEM_REGIONS + 1] = {0}, guest = 0, pinned = 0, lazy = 0;
    uint32_t blocks = 0;
    int more = 0;
    int64_t st = 0;
    size_t avail = 0;
    dmem_census(&total, &blocks, &more);
    sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
    for (uint64_t g = 0; g < (VA_LIMIT >> GIB_SHIFT); g++) {   // read without the lock: a count, a unit either way
        const GibMap *m = gib[g];
        if (!m) continue;
        for (uint32_t b = 0; b < UNITS_PER_GIB / 8; b++) {
            uint8_t v = map_hint(m->backed, b);
            if (!v) continue;
            uint64_t n = (uint64_t)__builtin_popcount(v), a = (g << GIB_SHIFT) | ((uint64_t)b << 19);
            if (g >= (PS_LIMIT >> GIB_SHIFT)) { lazy += n; continue; }
            guest += n, pinned += (uint64_t)__builtin_popcount(v & map_hint(m->pinned, b));
            int r = 0;
            while (r < mem_regions && (a < mem_region[r].lo || a >= mem_region[r].hi)) r++;
            reg[r] += n;
        }
    }
    struct ps5_heap_stats hs = {0};
    ps5_heap_stats(&hs);
    static uint64_t last_in, last_ns;
    lock_back();
    uint64_t store = __atomic_load_n(&cram_on, __ATOMIC_RELAXED) ? (uint64_t)cram_backed * UNIT : 0;
    uint64_t packed_to = __atomic_load_n(&cram_on, __ATOMIC_RELAXED) ? cram_bytes : (uint64_t)swap_used * UNIT;
    uint64_t in = swap_in_bytes;
    unlock_back();
    uint64_t now = plat_now_ns();
    double ins = last_ns && now > last_ns ? (double)((in - last_in) / UNIT) * 1e9 / (double)(now - last_ns) : 0;
    last_in = in, last_ns = now;
    uint64_t out = (uint64_t)__atomic_load_n(&swapped_units, __ATOMIC_RELAXED) * UNIT;
    uint64_t driver = &radv_ps5_allocated_bytes ? __atomic_load_n(&radv_ps5_allocated_bytes, __ATOMIC_RELAXED) : 0;
    uint64_t counted = total + (guest + lazy) * UNIT + store + hs.mapped_bytes + driver;
    char line[480];
    int k = snprintf(line, sizeof line, "platform: mem: pool %lld MiB, free %s%llu (largest %zu); guest %llu (",
                     (long long)(dmem_end >> 20), more ? ">" : "", (unsigned long long)(total >> 20), avail >> 20,
                     (unsigned long long)(guest >> 4));
    for (int r = 0; r <= mem_regions; r++)
        k += snprintf(line + k, sizeof line - (size_t)k, "%s %llu, ", r < mem_regions ? mem_region[r].name : "other",
                      (unsigned long long)(reg[r] >> 4));
    k += snprintf(line + k, sizeof line - (size_t)k, "GPU %llu); packed %llu into %llu (ratio %.2f, store %llu, %.1f page-ins/s); "
                  "lazy %llu; title heap %zu; GPU driver %llu; other %lld", (unsigned long long)(pinned >> 4),
                  (unsigned long long)(out >> 20), (unsigned long long)(packed_to >> 20),
                  out ? (double)packed_to / (double)out : 0.0, (unsigned long long)(store >> 20), ins,
                  (unsigned long long)(lazy >> 4),
                  hs.mapped_bytes >> 20, (unsigned long long)(driver >> 20),
                  ((long long)dmem_end - (long long)counted) / (1 << 20));
    ps5_log(line);
}

// D-090: every 5 s, when memory work or a wait happened: what the passes cost the other threads.
//   waits      other threads' waits for back_lock that found it taken: count, ms in all, the longest
//   faults     the fault handler's time (backing, unpacking, opening cold units, waiting), and the faults on units a pass
//              held read-only at that moment
//   passes     passes and steps, their wall time, back_lock held by them, paced (asleep), given up to waiting threads
static void stall_line(void) {
    static uint64_t last[11], last_ns;
    uint64_t now = plat_now_ns();
    volatile uint64_t *const src[11] = {&st_wait_n, &st_wait_ns, &st_fault_n, &st_fault_ns, &st_rfault_n, &st_rfault_ns,
                                        &st_hold_ns, &st_nap_ns, &st_yield_n, &st_yield_ns, &st_pass_ns};
    uint64_t c[11];
    for (int i = 0; i < 11; i++) c[i] = __atomic_load_n(src[i], __ATOMIC_RELAXED);
    uint64_t wmax = __atomic_exchange_n(&st_wait_max, 0, __ATOMIC_RELAXED);
    uint64_t fmax = __atomic_exchange_n(&st_fault_max, 0, __ATOMIC_RELAXED);
    if (last_ns && (c[0] != last[0] || c[6] != last[6] || c[4] != last[4] || c[3] - last[3] > 50000000ull)) {
        double s = (now - last_ns) / 1e9;
        char line[480];
        snprintf(line, sizeof line, "platform: mem stalls in %.1f s: back_lock waits %llu, %.1f ms (longest %.2f); faults %llu, "
                 "%.1f ms (longest %.2f), %llu on units a pass held, %.1f ms; passes %.0f ms, back_lock held %.1f ms, paced "
                 "%.0f ms, gave way %llu times (%.1f ms); free %llu MiB at the last census, %llu MiB packed ahead so far",
                 s, (unsigned long long)(c[0] - last[0]), (c[1] - last[1]) / 1e6, wmax / 1e6,
                 (unsigned long long)(c[2] - last[2]), (c[3] - last[3]) / 1e6, fmax / 1e6,
                 (unsigned long long)(c[4] - last[4]), (c[5] - last[5]) / 1e6, (c[10] - last[10]) / 1e6,
                 (c[6] - last[6]) / 1e6, (c[7] - last[7]) / 1e6, (unsigned long long)(c[8] - last[8]),
                 (c[9] - last[9]) / 1e6, (unsigned long long)(__atomic_load_n(&last_free_total, __ATOMIC_RELAXED) >> 20),
                 (unsigned long long)(__atomic_load_n(&steady_bytes, __ATOMIC_RELAXED) >> 20));
        ps5_log(line);
    }
    memcpy(last, c, sizeof c);
    last_ns = now;
}

// Every `period` seconds, and at once when a pass is asked for (reclaim_now: plat_mem_relief, a fault waiting for
// memory), looked at every 20 ms. The memory line every MKW_PS5_MEM_LINE seconds beside it, the packing step every 2 s,
// the stall line every 5 s. D-090: the thread runs at MKW_PS5_RECLAIM_PRIO (above: the replay threads' level; normal,
// highest, below) so that it is not preempted holding back_lock by the threads that wait for it, and paces its work.
static volatile int32_t reclaim_thread_on;
static unsigned mem_line_s = 30;
static int reclaim_prio = PLAT_PRIO_ABOVE_NORMAL;
static void reclaim_main(void *arg) {
    unsigned period = (unsigned)(uintptr_t)arg;
    plat_thread_priority(reclaim_prio);
    in_pass = 1;   // the thread's own work (the census, the lines) is paced too, and its waits are not the others'
    uint64_t t = plat_now_ns(), next = t + (uint64_t)period * 1000000000ull, line_at = t + 10000000000ull;
    uint64_t steady_at = t + 2000000000ull, stall_at = t + 5000000000ull;
    for (;;) {
        nap_ns(20000000ull);
        t = plat_now_ns();
        if (mem_line_s && t >= line_at) {
            slice_t0 = plat_now_ns();
            mem_line();
            line_at = t + (uint64_t)mem_line_s * 1000000000ull;
        }
        if (t >= stall_at) {
            stall_line();
            stall_at = t + 5000000000ull;
        }
        int now = __atomic_exchange_n(&reclaim_now, 0, __ATOMIC_RELAXED);
        if (now || (period && t >= next)) {
            reclaim_pass(now);
            swap_log();
            next = plat_now_ns() + (uint64_t)period * 1000000000ull;
        } else if (period && t >= steady_at) {
            uint64_t sw = swap_out_bytes;
            steady_step(t - steady_at + 2000000000ull);
            if (swap_out_bytes != sw) swap_log();
            steady_at = plat_now_ns() + 2000000000ull;
        }
    }
}

// Default on (every 10 s, below 1 GiB of free direct memory): a reserve for long sessions (D-061); "0" off.
static uint64_t env_u64(const char *name, uint64_t def) {
    const char *e = getenv(name);
    return e && *e ? (uint64_t)atoll(e) : def;
}
void ps5_mem_reclaim_start(void) {
    const char *e = getenv("MKW_PS5_ZERO_RECLAIM"), *b = getenv("MKW_PS5_ZERO_RECLAIM_MIB");
    unsigned period = e && *e ? (unsigned)atoi(e) : 10;
    if (b && *b) reclaim_below_mib = (uint64_t)atoll(b);
    const char *hf = getenv("MKW_PS5_HOLE_FILL");
    if (hf && !strcmp(hf, "0")) __atomic_store_n(&hole_fill, 0, __ATOMIC_RELAXED);
    // D-090: the passes against the other threads (see lock_back, pass_step, reclaim_pass, steady_step).
    back_nap = (int)env_u64("MKW_PS5_BACK_NAP", 1);
    pass_fair = (int)env_u64("MKW_PS5_PASS_FAIR", 1);
    pass_slice_us = (uint32_t)env_u64("MKW_PS5_PASS_SLICE_US", 1000);
    pass_duty = (uint32_t)env_u64("MKW_PS5_PASS_DUTY", 50);
    if (pass_duty < 5) pass_duty = 5;
    zero_run = (uint32_t)env_u64("MKW_PS5_ZERO_RUN", 16);
    if (zero_run < 1) zero_run = 1;
    if (zero_run > 512) zero_run = 512;
    cram_high_mib = env_u64("MKW_PS5_CRAM_HIGH_MIB", 2048);
    cram_rate_mib = env_u64("MKW_PS5_CRAM_RATE_MIB", 4);
    const char *gt = getenv("MKW_PS5_RECLAIM_GATE");
    gate_largest = gt && !strcmp(gt, "largest");
    const char *pr = getenv("MKW_PS5_RECLAIM_PRIO");
    if (pr && *pr)
        reclaim_prio = !strcmp(pr, "normal") ? PLAT_PRIO_NORMAL : !strcmp(pr, "highest") ? PLAT_PRIO_HIGHEST
                     : !strcmp(pr, "below") ? PLAT_PRIO_BELOW_NORMAL : PLAT_PRIO_ABOVE_NORMAL;
    swap_start();
    if (!period && swap_on) period = 10;   // the swap's passes are the reclaimer's
    reclaim_period_s = period ? period : 10;
    const char *ow = getenv("MKW_PS5_OOM_WAIT_MS");
    if (ow && *ow) oom_wait_ms = (uint32_t)atoi(ow);
    const char *ml = getenv("MKW_PS5_MEM_LINE");
    if (ml && *ml) mem_line_s = (unsigned)atoi(ml);
    if (!dmem_end) dmem_end = sceKernelGetDirectMemorySize();
    char line[320];
    snprintf(line, sizeof line, "platform: reclaimer at priority %d (MKW_PS5_RECLAIM_PRIO), paced %u%% in %u us slices "
             "(MKW_PS5_PASS_DUTY, _SLICE_US), gives way to waiters %s (MKW_PS5_PASS_FAIR), zero runs of %u units, marks on "
             "the %s free memory; packing ahead %llu MiB/s below %llu MiB free (MKW_PS5_CRAM_RATE_MIB, _HIGH_MIB)",
             reclaim_prio, pass_duty, pass_slice_us, pass_fair ? "on" : "off", zero_run, gate_largest ? "largest block of"
             : "total", (unsigned long long)cram_rate_mib, (unsigned long long)cram_high_mib);
    ps5_log(line);
    // The thread also writes the memory line: it runs with the reclaimer off too (period 0: no passes of its own).
    if ((period || mem_line_s) && plat_thread_spawn(reclaim_main, (void *)(uintptr_t)period, "ps5 reclaim", 0))
        __atomic_store_n(&reclaim_thread_on, period != 0, __ATOMIC_RELAXED);
}

// An allocation failed (vk_mem_upload.c): a reclaim pass now, whatever the free memory (D-063). 1 when it gave some back.
int plat_mem_emergency(void) {
    int64_t st = 0;
    size_t avail = 0;
    sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
    if (avail >> 20 >= 512) return 0;   // the shortage is the GPU budget's, not the direct pool's: nothing to gain here
    uint64_t before = reclaimed_total;
    reclaim_pass(2);   // run regardless of the free memory; D-090: the caller waits: not paced, no hashing
    return reclaimed_total > before;
}

// The same asked of the reclaimer's thread, without waiting (D-070): vk_mem_relieve ran plat_mem_emergency on the
// thread that needed a GPU image, and under 512 MiB free every such pass stopped the replay for 410-746 ms (run gpe0:
// 10 of the 32 logged). At most one pass every 5 s this way: a unit goes only when two passes in a row found it zero.
void plat_mem_relief(void) {
    if (!__atomic_load_n(&reclaim_thread_on, __ATOMIC_RELAXED)) return;
    if (plat_now_ns() - __atomic_load_n(&pass_end_ns, __ATOMIC_RELAXED) < 5000000000ull) return;
    int64_t st = 0;
    size_t avail = 0;
    sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
    if (avail >> 20 >= 512) return;
    __atomic_store_n(&reclaim_now, 1, __ATOMIC_RELAXED);
}
