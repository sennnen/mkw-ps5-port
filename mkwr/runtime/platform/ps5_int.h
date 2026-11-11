// What the parts of the PS5 platform layer share (ps5.c, ps5_sync.c, ps5_fs.c, ps5_mem.c, ps5_sys.c). Ours (D-054).
#pragma once
#include <stddef.h>
#include <stdint.h>

void alt_stack(void);                         // ps5.c: a signal stack for the calling thread
void *ps5_stack_alloc(size_t size);           // ps5_mem.c: thread and fiber stacks (direct memory, committed on touch)
void ps5_stack_free(void *p, size_t size);
void ps5_mem_touch(const void *p, size_t n);  // ps5_mem.c: lazy pages made real before the kernel writes into them
void ps5_log(const char *line);               // ps5_sys.c: one line to the console's log (klog) and stderr
void *ps5_stack_alloc_now(size_t size);       // ps5_mem.c: backed at once (signal stacks)
void ps5_stack_free_later(void *p, size_t size);   // a thread's own stack, reused a second after it ends
void ps5_mem_init(void);                      // ps5_mem.c: the fault handler, before anything lazy is touched
int64_t ps5_mem_backed(void);                 // direct memory backed so far, bytes
void ps5_log_raw(const char *p, size_t n);   // ps5_sys.c: log text as it is
void ps5_thread_register(const char *name);   // ps5.c: the stack report knows the calling thread
void ps5_stacks_start(void);                  // ps5.c: MKW_PS5_STACKS=<seconds>: every thread logs where it is
void ps5_prof_start(void);                    // ps5.c: MKW_PS5_PROF=<hz>: the sampling profiler (D-055)
void ps5_mem_pin(const void *p, size_t n);   // ps5_mem.c: backed for the GPU and never given back
void ps5_mem_tls_touch(void);                 // ps5_mem.c: its handlers' thread-locals made before any fault (ps5.c tls_touch)
void ps5_futex_log(void);
void ps5_stats_start(void);   // ps5.c: MKW_PS5_STATS
void ps5_mem_probe_log(void);   // ps5_mem.c: MKW_PS5_MAP_PROBE
void ps5_syscall_cost_log(const char *when);  // ps5.c: logs what a system call costs now
