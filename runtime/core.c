/* Runtime core: logging, fatal errors, traps from lifted code, system registers, thread entry. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"

void rt_log(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    host_log(buf);
}

_Noreturn void rt_fatal(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("FATAL: %s", buf);
    host_exit(1);
}

void rt_unimplemented(CpuState *c, uint64_t pc, uint32_t insn) {
    (void)c;
    rt_fatal("unimplemented instruction %08x at %s", insn, ft_describe(pc));
}
void rt_udf(CpuState *c, uint64_t pc, uint32_t imm) {
    rt_fatal("UDF #%u at %s (x30 %s)", imm, ft_describe(pc), ft_describe(c->x[30]));
}
void rt_brk(CpuState *c, uint32_t imm, uint64_t pc) {
    rt_fatal("BRK #%u at %s (x30 %s)", imm, ft_describe(pc), ft_describe(c->x[30]));
}

/* System registers beyond NZCV/FPCR/FPSR/TPIDR (handled inline by the lifter). Encodings are
 * op0:op1:CRn:CRm:op2 as the lifter passes them. The counter frequency is the Switch 1 value
 * (19.2 MHz); unverified for Switch 2. */
#define SYSREG(op0, op1, crn, crm, op2) (((op0) << 14) | ((op1) << 11) | ((crn) << 7) | ((crm) << 3) | (op2))
#define CNTFRQ_HZ 19200000ull
uint64_t rt_read_sysreg(CpuState *c, uint32_t enc) {
    switch (enc) {
    case SYSREG(3, 3, 14, 0, 0): return CNTFRQ_HZ;                                     /* CNTFRQ_EL0 */
    case SYSREG(3, 3, 14, 0, 1):                                                         /* CNTPCT_EL0 */
    case SYSREG(3, 3, 14, 0, 2): return (uint64_t)((unsigned __int128)host_ticks_ns() * CNTFRQ_HZ / 1000000000u); /* CNTVCT_EL0 (128-bit: no wrap after days of host uptime) */
    case SYSREG(3, 3, 0, 0, 7): return 4;                                                /* DCZID_EL0: 64-byte DC ZVA */
    default: rt_fatal("MRS of system register 0x%x not implemented (x30 %s)", enc, ft_describe(c->x[30]));
    }
}
void rt_write_sysreg(CpuState *c, uint32_t enc, uint64_t v) {
    rt_fatal("MSR of system register 0x%x (value 0x%llx) not implemented (x30 %s)", enc, (unsigned long long)v,
             ft_describe(c->x[30]));
}

void rt_thread_enter(CpuState *c) { rt_fpcr_apply(c->fpcr); }

/* A host fault while running guest code: say where, in guest terms. The guest registers in
 * CpuState are as of the last sync point (calls, SVCs), so the backtrace is approximate. */
void rt_crash(int sig, uint64_t fault_addr) {
    GuestThread *t = thread_current();
    MemRegion r;
    mem_query(fault_addr, &r);
    rt_log("CRASH: signal %d at address 0x%llx (%s; guest region state 0x%x perm %u), thread 0x%x", sig,
           (unsigned long long)fault_addr, module_symbolize(fault_addr), r.state, r.perm, t ? t->handle : 0);
    if (t && t->c) {
        rt_log("  last indirect target %s", module_symbolize(t->c->pc));
        for (int i = 0; i < 31; i += 4)
            rt_log("  x%-2d %016llx %016llx %016llx %016llx", i, (unsigned long long)t->c->x[i], (unsigned long long)t->c->x[i + 1],
                   (unsigned long long)(i + 2 < 31 ? t->c->x[i + 2] : t->c->sp), (unsigned long long)(i + 3 < 31 ? t->c->x[i + 3] : 0));
        rt_backtrace(t->c);
    }
}

void rt_watch_hit(uint64_t addr, const char *host_fn) {
    GuestThread *t = thread_current();
    rt_log("watch: write to 0x%llx by %s (thread 0x%x, lr %s)", (unsigned long long)addr, host_fn, t ? t->handle : 0,
           t && t->c ? module_symbolize(t->c->x[30]) : "?");
}
