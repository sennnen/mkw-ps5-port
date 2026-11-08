#include <stdlib.h>
/* Supervisor calls (SVC). Numbers and argument registers are the Switch 1 ones; those used so far
 * are confirmed by how rtld calls them (BINARY_MAP.md). Each implemented call is the smallest
 * native version that gives the game what Horizon would; everything else is fatal, naming the
 * call and its caller. */
#include <string.h>

#include "rt.h"

/* Horizon result codes: 0 success; module 1 (kernel) descriptions where needed. */
#define R_SUCCESS 0u
#define R_INVALID_ENUM ((1u) | (120u << 9))  /* kernel: invalid enum value */

static void svc_query_memory(CpuState *c) {
    /* x0 = MemoryInfo *out, x2 = address -> w0 result, w1 page info */
    MemRegion r;
    mem_query(c->x[2], &r);
    uint8_t *out = (uint8_t *)(uintptr_t)c->x[0];
    uint32_t zero = 0;
    memcpy(out + 0x00, &r.base, 8);
    memcpy(out + 0x08, &r.size, 8);
    memcpy(out + 0x10, &r.state, 4);
    memcpy(out + 0x14, &r.attr, 4);
    memcpy(out + 0x18, &r.perm, 4);
    memcpy(out + 0x1c, &zero, 4);  /* ipc refcount */
    memcpy(out + 0x20, &zero, 4);  /* device refcount */
    memcpy(out + 0x24, &zero, 4);
    c->x[0] = R_SUCCESS;
    c->x[1] = 0;
}

/* svcGetInfo. Type numbers are the Switch 1 ones (type 33 is confirmed by rtld's use of it as the
 * page size; the rest are assumed until the game's use confirms them). */
#define PROGRAM_ID 0x0400c3f00006e000ull   /* from main.npdm (BINARY_MAP.md) */
Npdm rt_npdm;
static void svc_get_info(CpuState *c) {
    uint32_t type = (uint32_t)c->x[1];
    uint64_t sub = c->x[3], v;
    switch (type) {
    case 0: v = rt_npdm.core_mask; break;          /* CoreMask (from the NPDM's ThreadInfo capability) */
    case 1: v = rt_npdm.priority_mask; break;      /* PriorityMask (same) */
    case 2: v = rt_layout.alias; break;            /* AliasRegionAddress */
    case 3: v = rt_layout.alias_size; break;       /* AliasRegionSize */
    case 4: v = rt_layout.heap; break;             /* HeapRegionAddress */
    case 5: v = rt_layout.heap_size; break;        /* HeapRegionSize */
    case 6: v = 9ull << 30; break;                 /* TotalMemorySize: 9 GiB for games (secondary source; unverified) */
    case 7: v = mem_used(); break;                 /* UsedMemorySize */
    case 8: v = 0; break;                          /* DebuggerAttached */
    case 21: v = 9ull << 30; break;                /* TotalNonSystemMemorySize (same assumption as 6) */
    case 22: v = mem_used(); break;                /* UsedNonSystemMemorySize */
    case 11: {                                     /* RandomEntropy, subtype 0..3 */
        if (sub > 3) goto bad;
        v = host_ticks_ns() * 0x9e3779b97f4a7c15ull ^ (sub * 0xd1b54a32d192ed03ull);
        break;
    }
    case 12: v = rt_layout.code; break;            /* AslrRegionAddress: the whole reservation */
    case 13: v = rt_layout.code_size + rt_layout.heap_size + rt_layout.alias_size + rt_layout.stack_size + rt_layout.other_size; break;
    case 14: v = rt_layout.stack; break;           /* StackRegionAddress */
    case 15: v = rt_layout.stack_size; break;      /* StackRegionSize */
    case 16: v = rt_npdm.system_resource_size; break; /* SystemResourceSizeTotal: main.npdm META+0x14 (64 MiB);
                                                       * nonzero enables the SDK's VammManager */
    case 17: v = 0; break;                         /* SystemResourceSizeUsed: none without a system resource */
    case 18: v = PROGRAM_ID; break;                /* ProgramId */
    case 20: {                                     /* UserExceptionContextAddress: a page of our own */
        static uint64_t ctx;
        if (!ctx) ctx = guest_alloc(0x1000);
        v = ctx;
        break;
    }
    /* 28: asked right after the alias region's address and size; in late Switch 1 firmware it is
     * AliasRegionExtraSize. We give no extra alias space (inference from context). */
    case 28: v = 0; break;
    /* 29/30: an address/size pair the SDK stores between the alias and ASLR regions in its
     * address-space table (sdk+0x14e5c0), where the Switch 1 SDK keeps the stack region. Answered
     * with our stack region: an assumption until the game's use of it confirms it (BINARY_MAP.md). */
    case 29: v = rt_layout.stack; break;
    case 30: v = rt_layout.stack_size; break;
    case 33: v = 0x1000; break;                    /* page size, as rtld uses it (assumption: 4 KiB) */
    default:
    bad:
        rt_fatal("svcGetInfo type %u (handle 0x%llx, subtype %llu): not implemented; caller %s", type,
                 (unsigned long long)c->x[2], (unsigned long long)sub, ft_describe(c->x[30]));
    }
    rt_vlog("svcGetInfo(%u, sub %llu) = 0x%llx", type, (unsigned long long)sub, (unsigned long long)v);
    c->x[0] = R_SUCCESS;
    c->x[1] = v;
}

uint64_t rt_stat_svcs, rt_stat_ipc, rt_stat_svc_by_number[256];

/* Who sleeps how often (for the boot watchdog's report). */
SleepStat rt_sleep_stats[16];
static void sleep_stat(uint64_t lr, int64_t ns) {
    for (int i = 0; i < 16; i++) {
        uint64_t cur = __atomic_load_n(&rt_sleep_stats[i].lr, __ATOMIC_RELAXED);
        if (cur == lr || (cur == 0 && __atomic_compare_exchange_n(&rt_sleep_stats[i].lr, &cur, lr, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) || cur == lr) {
            __atomic_add_fetch(&rt_sleep_stats[i].count, 1, __ATOMIC_RELAXED);
            rt_sleep_stats[i].last_ns = ns;
            return;
        }
    }
}

static void svc_dispatch(CpuState *c, uint32_t imm);

/* MKW_SVC_TRACE=all or a thread handle (hex): log every SVC of that thread with its arguments,
 * results and caller. */
void rt_svc(CpuState *c, uint32_t imm) {
    static long trace = -2;
    if (trace == -2) {
        const char *e = getenv("MKW_SVC_TRACE");
        trace = !e ? -1 : strcmp(e, "all") == 0 ? 0 : strtol(e, 0, 16);
    }
    GuestThread *t = thread_current();
    if (t) t->in_runtime++;  /* never preempted asynchronously inside the kernel (sched.c) */
    if (trace < 0 || !t || (trace && t->handle != (uint32_t)trace)) {
        uint64_t lr = c->x[30];
        svc_dispatch(c, imm);
        if (t) {
            uint32_t *h = t->hist[t->nhist++ & 7];
            h[0] = imm; h[1] = (uint32_t)c->x[0]; h[2] = (uint32_t)lr;
            t->in_runtime--;
        }
        return;
    }
    uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3], lr = c->x[30];
    svc_dispatch(c, imm);
    t->in_runtime--;
    rt_log("svc [0x%x] 0x%02x(%llx, %llx, %llx, %llx) -> %llx %llx from %s", t->handle, imm, (unsigned long long)a0,
           (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, (unsigned long long)c->x[0],
           (unsigned long long)c->x[1], module_symbolize(lr));
}

static void svc_dispatch(CpuState *c, uint32_t imm) {
    __atomic_add_fetch(&rt_stat_svcs, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rt_stat_svc_by_number[imm & 255], 1, __ATOMIC_RELAXED);
    sched_check(thread_current());
    if (kobj_svc(c, imm) || thread_svc(c, imm) || sync_svc(c, imm)) return;
    switch (imm) {
    case 0x01:  /* SetHeapSize(size) -> w0 result, x1 heap address */
        rt_log("svcSetHeapSize(0x%llx)", (unsigned long long)c->x[1]);
        c->x[1] = mem_heap_set(c->x[1]);
        host_watch_arm();
        c->x[0] = R_SUCCESS;
        return;
    case 0x02:  /* SetMemoryPermission(addr, size, perm) */
        mem_set_perm(c->x[0], c->x[1], (uint32_t)c->x[2]);
        c->x[0] = R_SUCCESS;
        return;
    case 0x03:  /* SetMemoryAttribute(addr, size, mask, value): recorded nowhere yet */
        c->x[0] = R_SUCCESS;
        return;
    case 0x06:
        svc_query_memory(c);
        return;
    case 0x2c: case 0x2d: {  /* MapPhysicalMemory / UnmapPhysicalMemory(addr x0, size x1): fresh zeroed
        * memory in the alias region (used by the SDK's VammManager). */
        uint64_t addr = c->x[0], size = c->x[1];
        if ((addr | size) & 0xfff) { c->x[0] = 0xca01; return; }  /* invalid size/alignment (Switch 1 code) */
        if (imm == 0x2c) {
            if (host_commit((void *)(uintptr_t)addr, size)) rt_fatal("svcMapPhysicalMemory: host commit failed");
            mem_set(addr, size, MS_NORMAL, MP_R | MP_W);
            memset((void *)(uintptr_t)addr, 0, size);  /* fresh memory */
        } else {
            /* Only the parts that are mapped: clear them, so a later map is fresh, and free them. */
            for (uint64_t a = addr; a < addr + size;) {
                MemRegion r;
                mem_query(a, &r);
                uint64_t end = r.base + r.size < addr + size ? r.base + r.size : addr + size;
                if (r.state == MS_NORMAL) memset((void *)(uintptr_t)a, 0, end - a);
                a = end;
            }
            mem_set(addr, size, MS_FREE, MP_NONE);
        }
        rt_vlog("svc%sPhysicalMemory(0x%llx, 0x%llx)", imm == 0x2c ? "Map" : "Unmap", (unsigned long long)addr, (unsigned long long)size);
        c->x[0] = R_SUCCESS;
        return;
    }
    case 0x04: case 0x05: {  /* MapMemory / UnmapMemory(dst x0, src x1, size x2): stack mirrors.
        * Horizon maps the same pages at dst and makes src inaccessible until the unmap, so nothing
        * can see both addresses at once: copying in at map time and back at unmap time is exact. */
        uint64_t dst = c->x[0], src = c->x[1], size = c->x[2];
        MemRegion r;
        mem_query(src, &r);
        if (imm == 0x04) {
            if (host_commit((void *)(uintptr_t)dst, size)) rt_fatal("svcMapMemory: host commit failed");
            memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, size);
            mem_set(dst, size, MS_STACK, MP_R | MP_W);
            mem_set(src, size, r.state, MP_NONE);
        } else {
            memcpy((void *)(uintptr_t)src, (const void *)(uintptr_t)dst, size);
            mem_set(dst, size, MS_FREE, MP_NONE);
            mem_set(src, size, r.state, MP_R | MP_W);
        }
        c->x[0] = R_SUCCESS;
        return;
    }
    case 0x0b: {  /* SleepThread(ns): 0, -1, -2 are yields */
        int64_t ns = (int64_t)c->x[0];
        sleep_stat(c->x[30], ns);
        GuestThread *self = thread_current();
        if (ns > 0) {
            sched_release(self);
            host_sleep_ns((uint64_t)ns);
            sched_acquire(self);
        } else {
            sched_yield_guest(self);
        }
        return;
    }
    case 0x0c: {  /* GetThreadPriority(handle x1) -> w0, w1 priority */
        GuestThread *t = thread_by_handle((uint32_t)c->x[1]);
        if (!t) rt_fatal("svcGetThreadPriority: unknown handle 0x%llx", (unsigned long long)c->x[1]);
        c->x[0] = R_SUCCESS;
        c->x[1] = (uint32_t)t->priority;
        return;
    }
    case 0x0d: {  /* SetThreadPriority(handle x0, priority w1) */
        GuestThread *t = thread_by_handle((uint32_t)c->x[0]);
        if (!t) rt_fatal("svcSetThreadPriority: unknown handle 0x%llx", (unsigned long long)c->x[0]);
        t->priority = (int)(uint32_t)c->x[1];
        c->x[0] = R_SUCCESS;
        return;
    }
    case 0x0e: {  /* GetThreadCoreMask(handle x2) -> w0, w1 core, x2 mask */
        GuestThread *t = thread_by_handle((uint32_t)c->x[2]);
        if (!t) rt_fatal("svcGetThreadCoreMask: unknown handle 0x%llx", (unsigned long long)c->x[2]);
        c->x[0] = R_SUCCESS;
        c->x[1] = (uint32_t)t->core;
        c->x[2] = t->core_mask;
        return;
    }
    case 0x0f: {  /* SetThreadCoreMask(handle x0, core w1, mask x2) */
        GuestThread *t = thread_by_handle((uint32_t)c->x[0]);
        if (!t) rt_fatal("svcSetThreadCoreMask: unknown handle 0x%llx", (unsigned long long)c->x[0]);
        int core = (int)(int32_t)c->x[1];
        if (core >= 0) t->core = core;  /* -1: keep, -2/-3: process default (keep) */
        if (c->x[2]) t->core_mask = c->x[2];
        rt_vlog("svcSetThreadCoreMask(thread 0x%x, ideal %d, mask 0x%llx)", t->handle, core, (unsigned long long)c->x[2]);
        c->x[0] = R_SUCCESS;
        return;
    }
    case 0x10: {  /* GetCurrentProcessorNumber -> w0 */
        GuestThread *t = thread_current();
        c->x[0] = t ? (uint32_t)(t->run_core >= 0 ? t->run_core : t->core) : 0;
        return;
    }
    case 0x25: {  /* GetThreadId(handle x1) -> w0, x1 id */
        GuestThread *t = thread_by_handle((uint32_t)c->x[1]);
        if (!t) rt_fatal("svcGetThreadId: unknown handle 0x%llx", (unsigned long long)c->x[1]);
        c->x[0] = R_SUCCESS;
        c->x[1] = t->id;
        return;
    }
    case 0x1f: {  /* ConnectToNamedPort(name x1) -> w0, w1 session handle */
        char name[16] = {0};
        memcpy(name, (const void *)(uintptr_t)c->x[1], 12);
        if (strcmp(name, "sm:") != 0) rt_fatal("svcConnectToNamedPort(\"%s\"): no such port", name);
        Session *se = service_sm_session();
        rt_log("svcConnectToNamedPort(\"%s\") = 0x%x", name, se->handle);
        c->x[0] = R_SUCCESS;
        c->x[1] = se->handle;
        return;
    }
    case 0x16:  /* CloseHandle(handle w0) */
        if (kobj_close((uint32_t)c->x[0])) session_close((uint32_t)c->x[0]);
        c->x[0] = R_SUCCESS;
        return;
    case 0x21: {  /* SendSyncRequest(handle w0): the request is in the thread's message buffer */
        Session *se = session_by_handle((uint32_t)c->x[0]);
        if (!se) rt_backtrace(c);
        if (!se) rt_fatal("svcSendSyncRequest: unknown handle 0x%llx", (unsigned long long)c->x[0]);
        uint32_t *msg = (uint32_t *)(uintptr_t)c->tpidrro_el0;
        __atomic_add_fetch(&rt_stat_ipc, 1, __ATOMIC_RELAXED);
        ipc_dispatch(c, se, msg);
        c->x[0] = R_SUCCESS;
        return;
    }
    case 0x26:  /* Break(reason, info, size) */
        rt_fatal("svcBreak(reason 0x%llx, info 0x%llx, size 0x%llx) from %s", (unsigned long long)c->x[0],
                 (unsigned long long)c->x[1], (unsigned long long)c->x[2], ft_describe(c->x[30]));
    case 0x27: {  /* OutputDebugString(str, len) */
        size_t n = (size_t)c->x[1];
        char buf[512];
        if (n > sizeof buf - 1) n = sizeof buf - 1;
        memcpy(buf, (const void *)(uintptr_t)c->x[0], n);
        buf[n] = 0;
        rt_log("guest: %s", buf);
        c->x[0] = R_SUCCESS;
        return;
    }
    case 0x29:
        svc_get_info(c);
        return;
    default:
        for (int i = 0; i < 8; i++) rt_log("  x%d = 0x%llx (%s)", i, (unsigned long long)c->x[i], module_symbolize(c->x[i]));
        rt_fatal("svc 0x%02x not implemented (x0 0x%llx x1 0x%llx x2 0x%llx); caller %s", imm,
                 (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                 ft_describe(c->x[30]));
    }
}
