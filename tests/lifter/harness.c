/* Differential test harness (arm64 macOS host). Each case's snippet runs natively (copied into a
 * MAP_JIT page between a prologue that loads a register state and an epilogue that saves it) and
 * as lifted C, from identical states; registers, flags, vector registers, memory and the exit
 * point must match. run_tests.py generates cases.h (snippet blobs, offsets, overrides) and
 * lifted.c. With a file argument it also writes golden vectors for the PS5 re-run. */
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "cpu.h"
#include "state_gen.h"

typedef struct NativeState {
    uint64_t x[31];
    uint64_t sp;
    uint64_t nzcv;
    uint64_t host_sp;
    uint64_t pad[2];
    uint8_t q[32][16];
} NativeState;
_Static_assert(__builtin_offsetof(NativeState, sp) == 248, "layout");
_Static_assert(__builtin_offsetof(NativeState, nzcv) == 256, "layout");
_Static_assert(__builtin_offsetof(NativeState, host_sp) == 264, "layout");
_Static_assert(__builtin_offsetof(NativeState, q) == 288, "layout");

uintptr_t rt_mem_offset = 0;
uint64_t rt_image_base = 0;

static uint64_t g_end, g_stub;
static int g_bad;
static uint8_t *g_mem;

void rt_call_indirect(CpuState *c, uint64_t target) {
    (void)c;  /* the stub is a bare RET: control returns to x30, the next instruction */
    if (target != g_stub) { fprintf(stderr, "  call to unexpected %llx\n", (unsigned long long)target); g_bad = 1; }
}
void rt_branch_indirect(CpuState *c, uint64_t target) {
    c->pc = target;
    if (target != g_end) { fprintf(stderr, "  branch to unexpected %llx\n", (unsigned long long)target); g_bad = 1; }
}
void rt_svc(CpuState *c, uint32_t imm) { (void)c; fprintf(stderr, "  svc %u\n", imm); g_bad = 1; }
void rt_brk(CpuState *c, uint32_t imm, uint64_t pc) { (void)c; (void)pc; fprintf(stderr, "  brk %u\n", imm); g_bad = 1; }
void rt_unimplemented(CpuState *c, uint64_t pc, uint32_t insn) {
    (void)c;
    fprintf(stderr, "  unimplemented %08x at +%llx\n", insn, (unsigned long long)(pc - rt_image_base));
    g_bad = 1;
}
void rt_udf(CpuState *c, uint64_t pc, uint32_t imm) { (void)c; (void)pc; fprintf(stderr, "  udf %u\n", imm); g_bad = 1; }
uint64_t rt_read_sysreg(CpuState *c, uint32_t enc) { (void)c; fprintf(stderr, "  mrs %x\n", enc); g_bad = 1; return 0; }
void rt_write_sysreg(CpuState *c, uint32_t enc, uint64_t v) { (void)c; (void)v; fprintf(stderr, "  msr %x\n", enc); g_bad = 1; }

#include "cases.h"

int main(int argc, char **argv) {
    const size_t ncases = sizeof(kCases) / sizeof(kCases[0]);
    uint64_t total = 0;
    for (size_t i = 0; i < ncases; i++) total += CASE_SLOT(kCases[i].blob_len);
    /* One region: blobs (MAP_JIT, RX while running) then the RW test buffer, so the console re-run
     * can reproduce the whole guest layout with one offset. */
    uint8_t *jit = mmap(NULL, total + MEM_SLOT, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (jit == MAP_FAILED) { perror("mmap"); return 2; }
    munmap(jit + total, MEM_SLOT);
    g_mem = mmap(jit + total, MEM_SLOT, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (g_mem != jit + total) { perror("mmap test buffer"); return 2; }
    const char *only = getenv("CASE");
    FILE *golden = argc > 1 ? fopen(argv[1], "wb") : NULL;
    GoldenHeader gh = {GOLDEN_MAGIC, (uint64_t)(uintptr_t)jit, total, 0};
    if (golden) fwrite(&gh, sizeof gh, 1, golden);
    static uint8_t mem_init[MEM_SIZE], mem_native[MEM_SIZE];
    int failed_cases = 0, failed_vectors = 0, vectors = 0;
    size_t off = 0;
    for (size_t ci = 0; ci < ncases; ci++) {
        const Case *k = &kCases[ci];
        uint8_t *base = jit + off;
        off += CASE_SLOT(k->blob_len);
        if (only && strcmp(only, k->name)) continue;
        pthread_jit_write_protect_np(0);
        memcpy(base, k->blob, k->blob_len);
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(base, k->blob_len);
        rt_image_base = (uint64_t)(uintptr_t)base;
        g_end = rt_image_base + k->end;
        g_stub = rt_image_base + k->stub;
        void (*native)(NativeState *) = (void (*)(NativeState *))(void *)(base + k->entry);
        int case_failed = 0;
        for (uint32_t vi = 0; vi < k->nvectors; vi++) {
            TestState t;
            tg_state(ci * 1000 + vi, k->ov, k->nov, (uint64_t)(uintptr_t)g_mem, g_end, g_stub, &t, mem_init);
            NativeState ns; memset(&ns, 0, sizeof ns);
            CpuState cs; memset(&cs, 0, sizeof cs);
            memcpy(ns.x, t.x, sizeof t.x); memcpy(cs.x, t.x, sizeof t.x);
            ns.sp = cs.sp = t.sp;
            ns.nzcv = t.nzcv; set_nzcv(&cs.f, (unsigned)(t.nzcv >> 28));
            memcpy(ns.q, t.q, sizeof t.q); memcpy(cs.vreg, t.q, sizeof t.q);

            memcpy(g_mem, mem_init, MEM_SIZE);
            native(&ns);
            memcpy(mem_native, g_mem, MEM_SIZE);
            memcpy(g_mem, mem_init, MEM_SIZE);
            g_bad = 0;
            cs.pc = g_end;  /* falling off the end of the snippet reaches the epilogue */
            k->lifted(&cs);

            int bad = g_bad;
            char why[256] = "";
            for (int r = 0; r < 31 && !bad; r++) {
                if (r == 18 || r == 28) continue;  /* platform register; harness state pointer */
                if (ns.x[r] != cs.x[r]) { bad = 1; snprintf(why, sizeof why, "x%d native %llx lifted %llx", r, (unsigned long long)ns.x[r], (unsigned long long)cs.x[r]); }
            }
            if (!bad && ns.sp != cs.sp) { bad = 1; snprintf(why, sizeof why, "sp native %llx lifted %llx", (unsigned long long)ns.sp, (unsigned long long)cs.sp); }
            if (!bad && (ns.nzcv & 0xf0000000u) != get_nzcv(&cs.f)) { bad = 1; snprintf(why, sizeof why, "nzcv native %llx lifted %llx", (unsigned long long)(ns.nzcv & 0xf0000000u), (unsigned long long)get_nzcv(&cs.f)); }
            for (int r = 0; r < 32 && !bad; r++)
                if (memcmp(ns.q[r], cs.vreg[r], 16)) { bad = 1; snprintf(why, sizeof why, "q%d differs", r); }
            if (!bad) for (int i = 0; i < MEM_SIZE; i++) if (mem_native[i] != g_mem[i]) { bad = 1; snprintf(why, sizeof why, "memory differs at +%d (native %02x lifted %02x)", i, mem_native[i], g_mem[i]); break; }
            if (!bad && cs.pc != g_end) { bad = 1; snprintf(why, sizeof why, "lifted ended at %llx", (unsigned long long)cs.pc); }
            vectors++;
            if (bad) {
                failed_vectors++;
                if (!case_failed) fprintf(stderr, "FAIL %s vector %u: %s\n", k->name, vi, why);
                if (!case_failed && getenv("DUMP"))  /* DUMP=1 CASE=<name>: vector registers that differ or changed */
                    for (int r = 0; r < 32; r++)
                        if (memcmp(ns.q[r], cs.vreg[r], 16) || memcmp(t.q[r], ns.q[r], 16)) {
                            uint64_t i[2], n[2], l[2];
                            memcpy(i, t.q[r], 16); memcpy(n, ns.q[r], 16); memcpy(l, cs.vreg[r], 16);
                            fprintf(stderr, "  q%-2d in %016llx%016llx native %016llx%016llx lifted %016llx%016llx\n", r,
                                    (unsigned long long)i[1], (unsigned long long)i[0], (unsigned long long)n[1],
                                    (unsigned long long)n[0], (unsigned long long)l[1], (unsigned long long)l[0]);
                        }
                case_failed = 1;
            }
            if (golden) {
                GoldenRecord g = {(uint32_t)ci, vi, {0}, ns.sp, ns.nzcv & 0xf0000000u, fnv1a(ns.q, sizeof ns.q), fnv1a(mem_native, MEM_SIZE)};
                memcpy(g.x, ns.x, sizeof g.x);
                fwrite(&g, sizeof g, 1, golden);
                gh.nrecords++;
            }
        }
        if (case_failed) failed_cases++;
        else if (!getenv("QUIET")) printf("ok   %s (%u vectors)\n", k->name, k->nvectors);
    }
    if (golden) { fseek(golden, 0, SEEK_SET); fwrite(&gh, sizeof gh, 1, golden); fclose(golden); }
    printf("%zu cases, %d failed; %d vectors, %d failed\n", ncases, failed_cases, vectors, failed_vectors);
    return failed_cases ? 1 : 0;
}
