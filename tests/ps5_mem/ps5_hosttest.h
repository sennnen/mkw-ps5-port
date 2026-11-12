// mkwr/runtime/platform/ps5_mem.c built for the Mac (MKW_PS5_HOSTTEST): a model of the console's memory calls over
// mmap, so the lazy backing, the swap's paths and the packed store (D-077) run under threads, ASan and TSan here.
// Ours. The model, as the console behaves (platprobe, D-055) where the tests depend on it:
//   - direct memory is a file of POOL bytes: an allocation is a range of it in 64 KiB units (lowest free first), a map
//     is mmap(MAP_SHARED | MAP_FIXED) of that range, so one range mapped at two places shows the same bytes (the
//     clearing window, page_in's windows);
//   - released memory is filled with POISON and fresh memory with JUNK (both through a view of the whole file), so a
//     read through a stale mapping or of memory never cleared shows up as wrong content;
//   - a reservation is PROT_NONE anonymous memory; the CPU protection bits map to PROT_READ / PROT_WRITE, the GPU bits
//     to nothing (the Mac has no GPU mappings here: the tests check pinned units are never packed instead);
//   - the host page is 16 KiB on Apple silicon, as on the console.
// The kernel answers EFAULT when a system call meets an unmapped or protected page, as the console does (tests use
// pread and write on guest memory).
#pragma once
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

#ifndef O_DIRECT
#define O_DIRECT 0   // the swap file's probe only (not run here)
#endif

#define PS5_KERNEL_PROT_CPU_READ 0x01
#define PS5_KERNEL_PROT_CPU_WRITE 0x02
#define PS5_KERNEL_PROT_CPU_EXEC 0x04
#define PS5_KERNEL_PROT_GPU_READ 0x10
#define PS5_KERNEL_PROT_GPU_WRITE 0x20
#define PS5_KERNEL_MAP_FIXED 0x10
#define PS5_KERNEL_DIRECT_TYPE_CPU 12

int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment,
                                      int memory_type, int64_t *physical_start);
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t direct_start,
                                 size_t alignment);
int64_t sceKernelGetDirectMemorySize(void);
int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment,
                                           int64_t *physical_start, size_t *available);
int32_t sceKernelMprotect(const void *address, size_t length, int protection);
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
int32_t sceKernelMunmap(void *address, size_t length);
int32_t sceKernelQueryMemoryProtection(void *address, void **start, void **end, uint32_t *protection);
int32_t sceKernelAvailableFlexibleMemorySize(size_t *available);

struct ps5_heap_stats {
    uintptr_t range_base;
    size_t range_bytes;
    size_t mapped_bytes;
    size_t peak_bytes;
    unsigned segments;
    unsigned long long libc_fallbacks;
};
void ps5_heap_stats(struct ps5_heap_stats *stats);

static inline int pthread_getthreadid_np(void) {
    uint64_t t = 0;
    pthread_threadid_np(NULL, &t);
    return (int)t;
}

// The faulting access on arm64 (Darwin): ESR's WnR bit says a write.
#define UC_ERR(u) ((((u)->uc_mcontext->__es.__esr >> 6) & 1) ? 2L : 0L)
#define UC_PC(u) ((uintptr_t)(u)->uc_mcontext->__ss.__pc)
#define UC_SP(u) ((uint64_t)(u)->uc_mcontext->__ss.__sp)
#define UC_FP(u) ((uint64_t)(u)->uc_mcontext->__ss.__fp)
