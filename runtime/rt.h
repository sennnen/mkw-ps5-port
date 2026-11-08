/* Native runtime: the parts of Horizon this game needs, implemented as host code.
 * Guest addresses are host addresses (DECISIONS D-020): the runtime reserves one range, places
 * the modules and every later allocation inside it, and answers the game's memory queries from
 * its own map. Anything not implemented fails loudly (rt_fatal) with what was asked for. */
#ifndef MKW_RT_H
#define MKW_RT_H

#include <stddef.h>
#include <stdint.h>

#include "cpu.h"

/* ---- logging ---- */
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
_Noreturn void rt_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- host platform (platform/host_posix.c, platform/ps5/...) ---- */
void host_log(const char *line);
_Noreturn void host_exit(int code);
void *host_reserve(size_t size);                 /* address range, no access */
int host_commit(void *addr, size_t size);        /* make [addr, addr+size) readable and writable */
uint64_t host_ticks_ns(void);                    /* monotonic nanoseconds */
void *host_read_file(const char *path, size_t *size);

/* ---- guest memory map (Horizon MemoryState / MemoryPermission values; Switch 1 numbering,
 * which rtld's checks confirm for Code = 3: BINARY_MAP.md) ---- */
enum { MS_FREE = 0x00, MS_CODE = 0x03, MS_CODEDATA = 0x04, MS_NORMAL = 0x05, MS_STACK = 0x0b,
       MS_THREADLOCAL = 0x0c, MS_INACCESSIBLE = 0x10 };
enum { MP_NONE = 0, MP_R = 1, MP_W = 2, MP_X = 4 };
typedef struct MemRegion { uint64_t base, size; uint32_t state, attr, perm; } MemRegion;

void mem_init(uint64_t base, uint64_t size);     /* the reservation guest memory comes from */
/* Horizon-style regions carved from the reservation (sizes in rt_layout, memory.c). */
typedef struct Layout { uint64_t code, code_size, heap, heap_size, alias, alias_size, stack, stack_size, other, other_size; } Layout;
extern Layout rt_layout;
uint64_t mem_heap_set(uint64_t size);
uint64_t mem_used(void);            /* svcSetHeapSize: commit or shrink the heap */
uint64_t mem_alloc(uint64_t size, uint64_t align, uint32_t state, uint32_t perm);
void mem_set(uint64_t base, uint64_t size, uint32_t state, uint32_t perm);
void mem_query(uint64_t addr, MemRegion *out);
int mem_set_perm(uint64_t base, uint64_t size, uint32_t perm);
void mem_dump(void);

/* ---- modules ---- */
typedef struct Module {
    char name[32];
    uint64_t base, size;           /* placed image, page aligned */
    uint64_t text_size, ro_off, ro_size, data_off, data_size, bss_size;
} Module;
uint64_t nso_image_size(const void *file, size_t len);
int nso_load(const void *file, size_t len, uint64_t base, const char *name, Module *out);
uint64_t module_export(const Module *m, const char *symbol);   /* 0 if not exported */

/* ---- function tables ---- */
typedef void (*GuestFn)(CpuState *);
void ft_register(const char *module, uint64_t base, const RtFunction *table, size_t n);
void ft_module(const char *module, uint64_t base, uint64_t size);  /* address range, for messages */
void ft_override(uint64_t addr, GuestFn fn, const char *name);
GuestFn ft_lookup(uint64_t addr);
const char *ft_describe(uint64_t addr);  /* "module+offset" for messages */

/* ---- threads ---- */
void rt_thread_enter(CpuState *c);       /* applies the guest FPCR to the host (D-017) */
typedef struct GuestThread {
    uint32_t handle;
    uint64_t id;
    int priority, core;
    uint64_t core_mask;
    CpuState *c;
} GuestThread;
GuestThread *thread_register(uint32_t handle, int priority, int core, CpuState *c);
void thread_set_current(GuestThread *t);
GuestThread *thread_current(void);
GuestThread *thread_by_handle(uint32_t handle);
void host_sleep_ns(uint64_t ns);

/* ---- program metadata (main.npdm) ---- */
typedef struct Npdm { int main_priority, main_core; uint32_t main_stack_size; uint8_t flags; } Npdm;
int npdm_parse(const void *file, size_t len, Npdm *out);

#endif
