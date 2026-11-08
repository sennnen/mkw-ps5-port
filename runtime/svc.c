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

static void svc_get_info(CpuState *c) {
    /* w1 = type, x2 = handle, x3 = subtype -> w0 result, x1 value */
    uint32_t type = (uint32_t)c->x[1];
    switch (type) {
    case 33:
        /* Used by rtld as an alignment granule (value - 1 is a mask): the page size. 4 KiB is an
         * assumption (Switch page size; every module segment is 4 KiB aligned). Unverified for
         * Switch 2. */
        c->x[0] = R_SUCCESS;
        c->x[1] = 0x1000;
        return;
    default:
        rt_fatal("svcGetInfo type %u (handle 0x%llx, subtype %llu): not implemented; caller %s", type,
                 (unsigned long long)c->x[2], (unsigned long long)c->x[3], ft_describe(c->x[30]));
    }
}

void rt_svc(CpuState *c, uint32_t imm) {
    switch (imm) {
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
        rt_fatal("svc 0x%02x not implemented (x0 0x%llx x1 0x%llx x2 0x%llx); caller %s", imm,
                 (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                 ft_describe(c->x[30]));
    }
}
