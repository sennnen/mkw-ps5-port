/* liftcheck: re-runs the lifter test suite on the PS5. The lifted C from the Mac run is compiled
 * for the console (x86_64, PS5 toolchain and libc) and run from the same initial states; results
 * are compared with the golden native-ARM64 results recorded on the Mac. The guest layout of the
 * Mac run (snippet blobs, then the test buffer) is rebuilt at a new host address and reached
 * through rt_mem_offset, the same mechanism the game build uses. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "cpu.h"
#include "state_gen.h"

uintptr_t rt_mem_offset;
uint64_t rt_image_base;
static uint64_t g_end, g_stub;
static int g_bad;

void rt_call_indirect(CpuState *c, uint64_t target) { (void)c; if (target != g_stub) g_bad = 1; }
void rt_branch_indirect(CpuState *c, uint64_t target) { c->pc = target; if (target != g_end) g_bad = 1; }
void rt_svc(CpuState *c, uint32_t imm) { (void)c; (void)imm; g_bad = 1; }
void rt_brk(CpuState *c, uint32_t imm, uint64_t pc) { (void)c; (void)imm; (void)pc; g_bad = 1; }
void rt_unimplemented(CpuState *c, uint64_t pc, uint32_t insn) { (void)c; (void)pc; (void)insn; g_bad = 1; }
void rt_udf(CpuState *c, uint64_t pc, uint32_t imm) { (void)c; (void)pc; (void)imm; g_bad = 1; }
uint64_t rt_read_sysreg(CpuState *c, uint32_t enc) { (void)c; (void)enc; g_bad = 1; return 0; }
void rt_write_sysreg(CpuState *c, uint32_t enc, uint64_t v) { (void)c; (void)enc; (void)v; g_bad = 1; }

#include "cases.h"

__asm__(".section .rodata\n.p2align 4\n.global golden_data\ngolden_data:\n.incbin \"" GOLDEN_PATH "\"\n"
        ".global golden_data_end\ngolden_data_end:\n.text\n");
extern const uint8_t golden_data[], golden_data_end[];

int main(void) {
    /* x86 float control: Arm's default (FPCR = 0) is IEEE round-to-nearest without flush-to-zero.
     * MXCSR 0x1f80 is the same on x86 (all exceptions masked, RN, FTZ and DAZ off). */
    unsigned mxcsr = __builtin_ia32_stmxcsr();
    printf("liftcheck: MXCSR at entry 0x%04x (FTZ %u, DAZ %u, rounding %u); setting 0x1f80\n", mxcsr,
           (mxcsr >> 15) & 1, (mxcsr >> 6) & 1, (mxcsr >> 13) & 3);
    __builtin_ia32_ldmxcsr(0x1f80);
    const size_t ncases = sizeof(kCases) / sizeof(kCases[0]);
    GoldenHeader gh;
    memcpy(&gh, golden_data, sizeof gh);
    if (gh.magic != GOLDEN_MAGIC) { printf("liftcheck: bad golden data\n"); return 1; }
    const GoldenRecord *rec = (const GoldenRecord *)(golden_data + sizeof gh);
    printf("liftcheck: %zu cases, %llu vectors, guest region %llx+%llx\n", ncases,
           (unsigned long long)gh.nrecords, (unsigned long long)gh.region, (unsigned long long)gh.total);

    uint8_t *host = mmap(NULL, gh.total + MEM_SLOT, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (host == MAP_FAILED) { printf("liftcheck: mmap failed\n"); return 1; }
    uint64_t *case_off = calloc(ncases, sizeof *case_off);
    uint64_t off = 0;
    for (size_t i = 0; i < ncases; i++) {
        case_off[i] = off;
        memcpy(host + off, kCases[i].blob, kCases[i].blob_len);  /* literal pools are read as data */
        off += CASE_SLOT(kCases[i].blob_len);
    }
    if (off != gh.total) { printf("liftcheck: layout mismatch (%llu vs %llu)\n", (unsigned long long)off, (unsigned long long)gh.total); return 1; }
    rt_mem_offset = (uintptr_t)host - (uintptr_t)gh.region;
    uint8_t *mem = host + gh.total;
    uint64_t guest_mem = gh.region + gh.total;

    unsigned failed = 0, failed_cases = 0, last_failed_case = ~0u;
    for (uint64_t r = 0; r < gh.nrecords; r++) {
        const GoldenRecord *g = &rec[r];
        const Case *k = &kCases[g->ci];
        rt_image_base = gh.region + case_off[g->ci];
        g_end = rt_image_base + k->end;
        g_stub = rt_image_base + k->stub;
        TestState t;
        tg_state(g->ci * 1000 + g->vi, k->ov, k->nov, guest_mem, g_end, g_stub, &t, mem);
        CpuState cs;
        memset(&cs, 0, sizeof cs);
        memcpy(cs.x, t.x, sizeof t.x);
        cs.sp = t.sp;
        set_nzcv(&cs.f, (unsigned)(t.nzcv >> 28));
        memcpy(cs.vreg, t.q, sizeof t.q);
        cs.pc = g_end;
        g_bad = 0;
        k->lifted(&cs);
        const char *why = g_bad ? "unexpected transfer" : NULL;
        int reg = -1;
        for (int i = 0; i < 31 && !why; i++)
            if (i != 18 && i != 28 && cs.x[i] != g->x[i]) { why = "register"; reg = i; }
        if (!why && cs.sp != g->sp) why = "sp";
        if (!why && get_nzcv(&cs.f) != g->nzcv) why = "nzcv";
        if (!why && fnv1a(cs.vreg, sizeof cs.vreg) != g->q_hash) why = "vector registers";
        if (!why && fnv1a(mem, MEM_SIZE) != g->mem_hash) why = "memory";
        if (!why && cs.pc != g_end) why = "exit point";
        if (why) {
            failed++;
            if (last_failed_case != g->ci) {
                failed_cases++;
                last_failed_case = g->ci;
                if (reg >= 0)
                    printf("FAIL %s vector %u: x%d console %llx golden %llx\n", k->name, g->vi, reg,
                           (unsigned long long)cs.x[reg], (unsigned long long)g->x[reg]);
                else
                    printf("FAIL %s vector %u: %s\n", k->name, g->vi, why);
            }
        }
    }
    printf("liftcheck: %u cases failed, %u of %llu vectors failed\n", failed_cases, failed, (unsigned long long)gh.nrecords);
    printf("liftcheck: %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
