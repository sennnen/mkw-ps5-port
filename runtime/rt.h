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
/* Guest addresses must stay below 2^39: Horizon's 39-bit address space. HIPC buffer descriptors
 * carry address bits 0..38 only, so the game's IPC code silently drops bit 39 and above (D-048). */
#define GUEST_ADDR_LIMIT (1ull << 39)
void *host_reserve(size_t size);                 /* address range below GUEST_ADDR_LIMIT, no access */
int host_commit(void *addr, size_t size);        /* make [addr, addr+size) readable and writable */
int host_commit_lazy(void *addr, size_t size);   /* the same, but memory may be taken only when first touched (D-050) */
void host_touch(void *addr, size_t size);        /* before the kernel or the GPU is handed guest memory: make it real now */
extern int rt_eager_heap;                        /* commit the whole heap at SetHeapSize (MKW_EAGER_HEAP=1, or game/eagerheap.txt) */
uint64_t host_ticks_ns(void);                    /* monotonic nanoseconds */
void *host_read_file(const char *path, size_t *size);
void host_sync_lock(void);
void *host_cond_new(void);
void host_cond_signal(void *cv);
int host_cond_wait(void *cv, uint64_t deadline_ns);  /* on the sync lock; 1 if the deadline passed */
void host_sync_unlock(void);
void host_sync_wake_all(void);
int host_sync_wait(uint64_t deadline_ns);
int host_list_dir(const char *path, void (*cb)(void *ctx, const char *name, int is_dir, uint64_t size), void *ctx);
long host_read_at(const char *path, uint64_t off, void *buf, size_t n);  /* bytes read, -1 on error */
/* Controllers (runtime/hid.c, D-044): one HostPad per player slot (slot i = npad id i), already in
 * nn::hid's terms: Switch npad button bits, sticks -32767..32767 after the dead zone, motion in
 * Switch axes and units (x right, y toward the top edge, z out of the face; acceleration in G as
 * gravity reads, angular velocity in revolutions per second; rot = DirectionState: rot[3i..3i+2]
 * = controller axis i in the reference frame). */
#define HOST_MAX_PADS 8
typedef struct HostPad {
    int connected, has_motion;
    uint64_t buttons;
    int32_t sticks[4];        /* left x, y, right x, y (up = +y) */
    float accel[3], gyro[3], rot[9];
} HostPad;
void host_pads(HostPad pads[HOST_MAX_PADS]);    /* current state of every slot (zero = no pad) */
void host_rumble(int slot, float left, float right); /* motor strengths 0..1 (left = large, right = small) */
/* nn::hid npad button bits (Switch 1 numbering, which the SDK's state layout matches; Switch 2
 * additions UNVERIFIED). The stick-direction bits 16-23 are derived in hid.c. */
enum { NPAD_A = 1u << 0, NPAD_B = 1u << 1, NPAD_X = 1u << 2, NPAD_Y = 1u << 3, NPAD_LS = 1u << 4, NPAD_RS = 1u << 5,
       NPAD_L = 1u << 6, NPAD_R = 1u << 7, NPAD_ZL = 1u << 8, NPAD_ZR = 1u << 9, NPAD_PLUS = 1u << 10,
       NPAD_MINUS = 1u << 11, NPAD_LEFT = 1u << 12, NPAD_UP = 1u << 13, NPAD_RIGHT = 1u << 14, NPAD_DOWN = 1u << 15 };
int host_language(char code[8]);                 /* the system language as a Switch language code; 0 if unknown */
int host_user_name(char *out, size_t size);      /* the launching user's name (UTF-8); 0 if unknown */
int hid_user_nickname(char out[33]);             /* acc nickname: MKW_USER_NAME, else the host user, else "Player" */
int hid_language(char code[8]);                  /* MKW_LANGUAGE, else the host's, else "en-GB" */
/* System audio output (D-047): 48 kHz, interleaved 16-bit stereo. host_audio_open returns the
 * frames each host_audio_output call takes (it blocks until the device takes them, which paces the
 * mixer), or 0 when there is no output device (the mixer then paces itself by the clock). */
unsigned host_audio_open(void);
void host_audio_output(const int16_t *frames);
void host_map_lock(void);                        /* recursive; guards the guest memory map */
void host_map_unlock(void);
size_t host_thread_stack_size(void);            /* host stack for each guest thread */
void *host_thread_stack(size_t size);            /* memory for one (NULL: the threads library's own) */
void host_install_crash_handler(void);
/* Asynchronous preemption (sched.c): a signal interrupts a thread running lifted code. */
uintptr_t host_thread_self(void);
void host_thread_started(void);                         /* placement of a new host thread (PS5: CPU mask) */
void host_preempt_install(void (*handler)(void *ucontext));  /* process-wide */
void host_preempt_signal(uintptr_t host_thread);
uint64_t host_signal_pc(const void *ucontext);              /* the interrupted host instruction */
void host_watch_arm(void);                       /* MKW_WATCH write watchpoint (diagnostics) */
void rt_watch_hit(uint64_t addr, const char *host_fn);           /* per host thread (alternate signal stack) */
void rt_crash(int sig, uint64_t fault_addr);     /* called by the host's crash handler */        /* with the sync lock held; ~0 = no deadline; 1 on timeout */

/* ---- guest memory map (Horizon MemoryState / MemoryPermission values; Switch 1 numbering,
 * which rtld's checks confirm for Code = 3: BINARY_MAP.md) ---- */
enum { MS_FREE = 0x00, MS_CODE = 0x03, MS_CODEDATA = 0x04, MS_NORMAL = 0x05, MS_SHARED = 0x06, MS_STACK = 0x0b,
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
const char *module_symbolize(uint64_t addr);
uint64_t rt_export(const char *module, const char *symbol);  /* by module name; 0 if none */  /* "module+off (symbol+delta)"; two rotating buffers */
void rt_backtrace(CpuState *c);

/* ---- function tables ---- */
typedef void (*GuestFn)(CpuState *);
void ft_register(const char *module, uint64_t base, const RtFunction *table, size_t n);
void ft_module(const char *module, uint64_t base, uint64_t size);  /* address range, for messages */
void ft_override(uint64_t addr, GuestFn fn, const char *name);
GuestFn ft_lookup(uint64_t addr);
int ft_is_runtime(uint64_t addr);       /* a native slot or an override (runtime code), not lifted code */
int ft_host_pc_is_lifted(uint64_t pc);  /* host code address inside the lifted modules' code */
const char *ft_describe(uint64_t addr);  /* "module+offset" for messages */
void ft_dump_stats(void);                /* MKW_INDIRECT_STATS=1: indirect transfers per target */

/* ---- threads ---- */
void rt_thread_enter(CpuState *c);       /* applies the guest FPCR to the host (D-017) */
/* ---- kernel objects: events (kobj.c) ---- */
typedef struct KEvent KEvent;
KEvent *kevent_new(const char *name);              /* not signalled; no handles yet */
uint32_t kevent_readable_handle(KEvent *e);        /* a new handle to its readable side */
void kevent_signal(KEvent *e);
void kevent_clear(KEvent *e);
int kobj_close(uint32_t handle);                   /* 0 if it was a kernel-object handle */
/* Shared memory made by a service: data points at the current contents (the guest mapping while
 * mapped, else the service's own copy), so the service always writes through it. */
typedef struct KSharedMemory { char name[32]; uint64_t size; uint8_t *data, *backing; uint64_t mapped_at; } KSharedMemory;
KSharedMemory *kshmem_new(const char *name, uint64_t size);
uint32_t kshmem_handle(KSharedMemory *m);
int kobj_transfer_memory(uint32_t handle, uint64_t *addr, uint64_t *size);  /* 0 if it is one */
int kobj_svc(CpuState *c, uint32_t n);             /* event and wait SVCs; 0 if not one of them */
struct GuestThread;
uint32_t kobj_thread_handle(struct GuestThread *t); /* a handle that names the thread (waitable: exit) */
struct GuestThread *kobj_thread(uint32_t handle);
struct GuestThread *kobj_thread_locked(uint32_t handle);  /* caller holds the sync lock */
int thread_count(void);
int thread_running_count(void);             /* started and not exited */

typedef struct GuestThread {
    uint32_t handle;
    uint64_t id;
    int priority, core;
    uint64_t core_mask;
    CpuState *c;
    uint64_t entry, arg, stack_top, tlr;
    int started, exited;
    KEvent *exit_event;
    /* Arbitration wait state (sync.c), under the host sync lock. */
    int wait_kind;          /* 0 none, 1 mutex (lock word wait_addr), 2 condition variable (key wait_key), 3 address */
    uint64_t wait_addr, wait_key;
    uint32_t wait_tag;
    uint64_t wait_seq;      /* arrival order, for FIFO among equal priorities */
    int woken;              /* set by the waker: lock granted / address signalled */
    /* Scheduling (sched.c), under the host sync lock. */
    int run_core;           /* guest core held while executing guest code, -1 when not */
    int sched_ready;        /* waiting for a core */
    uint64_t sched_seq;     /* when it became ready (FIFO among equal priorities) */
    /* Preemption (sched.c): the host thread, whether it is inside runtime code (SVCs, native
     * functions: never interrupted there), and a pending request to give its core up. */
    uintptr_t host;
    volatile int in_runtime;
    volatile int preempt;
    uint32_t hist[8][3];        /* diagnostics: the last SVCs (number, result, lr low bits), ring */
    uint32_t nhist;
    uint64_t core_ns, core_since;  /* time spent holding a core */
    void *cv;                   /* its own wake-up (host_cond_*), waited on with the sync lock */
    int event_wait;             /* inside svcWaitSynchronization (woken by any event signal) */
    int sync_cancel;            /* svcCancelSynchronization: the current or next WaitSynchronization is cancelled */
    volatile int sample;        /* diagnostics: record the host pc at the next preemption signal */
    volatile uint64_t sample_pc;
} GuestThread;
void sched_sample_running(void);
extern int rt_verbose;            /* per-call log lines (MKW_VERBOSE=1, or game/verbose.txt on the PS5) */
#define rt_vlog(...) do { if (rt_verbose) rt_log(__VA_ARGS__); } while (0)
extern int rt_null_audio;         /* the audio renderer answers updates without mixing (MKW_NULL_AUDIO=1, or game/nullaudio.txt) */
extern int rt_draws;              /* execute NVN draws (MKW_DRAWS=1, or game/draws.txt); else counted only (D-035) */
extern int rt_profile;            /* sampling profiler on (MKW_PROFILE=1, or game/profile.txt on the PS5) */
void sched_profile_start(void);
void sched_profile_report(void);  /* diagnostics: log where each thread holding a core is executing */
void sched_acquire_locked(GuestThread *t);
void sched_release_locked(GuestThread *t);
void sched_acquire(GuestThread *t);
void sched_release(GuestThread *t);
void sched_check(GuestThread *t);       /* at SVC entry: yield to higher priority */
void sched_yield_guest(GuestThread *t);
int sched_core_of(const GuestThread *t);
int sched_cores_text(char *out, int size);  /* diagnostics, sync lock held */   /* the core it holds, or -1 */
GuestThread *thread_new(int priority, int core, CpuState *c);
void thread_wake(GuestThread *t);          /* sync lock held: wake this thread if it waits */
void thread_wake_event_waiters(void);      /* sync lock held: every thread in svcWaitSynchronization */  /* registers it and gives it a handle */
void thread_set_current(GuestThread *t);
GuestThread *thread_current(void);
GuestThread *thread_by_handle(uint32_t handle);
GuestThread *thread_at(int i);
uint64_t thread_tlr_alloc(void);         /* a zeroed 0x200-byte thread-local region */           /* i < thread_count(), or 0 */
int thread_svc(CpuState *c, uint32_t n);
void thread_dump_all(void);
void thread_dump(int summary_only);
extern uint64_t rt_stat_svc_by_number[256];
typedef struct SleepStat { uint64_t lr, count; int64_t last_ns; } SleepStat;
extern SleepStat rt_sleep_stats[16];
extern uint64_t rt_stat_svcs, rt_stat_ipc, rt_stat_romfs_bytes, rt_stat_romfs_reads;  /* activity counters */             /* state and stack of every thread */ /* create/start/exit; 0 if not one of them */
int sync_svc(CpuState *c, uint32_t n);   /* mutex, condition variable and address arbitration */
void host_sleep_ns(uint64_t ns);

/* ---- RomFS presented from an extracted directory (romfs.c) ---- */
int romfs_open(const char *dir);                     /* builds the image's tables; 0 on success */
uint64_t romfs_size(void);
int romfs_read(uint64_t off, void *buf, uint64_t n); /* 0 on success */

/* ---- native functions with guest addresses (native.c) ---- */
uint64_t native_function(const char *name, GuestFn fn);   /* a guest address that runs fn */
const char *native_name(uint64_t addr);
void native_count(uint64_t addr, int core);                /* count a call if addr is a native slot */
void native_dump_counts(void);                             /* calls per native function */
void native_override(const char *module, const char *symbol, GuestFn fn);
void gfx_install(void);                                    /* graphics boundary (gfx.c) */
void nvn_install(void);                                    /* NVN (nvn.c) */
void nvn_report_conditional(void);                         /* what conditional rendering compared (diagnostics) */
void hid_install(void);                                    /* input (hid.c) */
void trace_install(void);                                  /* diagnostic wrappers (trace.c) */
void store_watch_init(void);                               /* MKW_STORE_WATCH (trace.c) */
uint64_t guest_call_fn(CpuState *c, GuestFn f, int n, const uint64_t *args);
uint64_t guest_call(CpuState *c, uint64_t fn, int n, const uint64_t *args);
#define GCALL(c, fn, ...) guest_call((c), (fn), (int)(sizeof((uint64_t[]){__VA_ARGS__}) / 8), (uint64_t[]){__VA_ARGS__})
#define GCALLF(c, f, ...) guest_call_fn((c), (f), (int)(sizeof((uint64_t[]){__VA_ARGS__}) / 8), (uint64_t[]){__VA_ARGS__})
uint64_t guest_alloc(uint64_t size);                       /* zeroed guest memory for runtime-made objects */

/* ---- IPC (D-023) ---- */
typedef struct IpcBuffer { uint64_t addr, size; } IpcBuffer;
typedef struct IpcRequest {
    uint32_t *msg;
    uint32_t type, cmd;
    int tipc;
    int num_x, num_a, num_b, num_w, num_data_words;
    int send_pid, num_copy, num_move;
    uint64_t pid;
    uint32_t copy[16], move[16];
    IpcBuffer x[16], a[16], b[16], w[16], cbuf[16];
    int num_c;
    uint32_t domain_cmd, object_id;
    uint32_t *data, *args;   /* args: the command's raw input after the SFCI header */
    int nargs;
} IpcRequest;
typedef struct IpcCtx IpcCtx;
typedef void (*ServiceHandler)(CpuState *c, IpcCtx *x);
typedef struct IpcObject { char name[32]; ServiceHandler handler; void *state; } IpcObject;
struct IpcCtx {
    struct Session *session;
    IpcRequest req;
    char obj_name[32];
    void *state;             /* the target object's state */
    uint32_t result;         /* Horizon result code, 0 = success */
    uint32_t out[64];        /* output words */
    int nout;
    IpcObject obj[8];        /* objects returned (sessions or domain ids, decided by the framework) */
    int nobj;
    uint32_t copy[8], move[8];
    int ncopy, nmove;
};
#define MAX_DOMAIN_OBJECTS 64
typedef struct Session {
    uint32_t handle;
    struct Session *domain_of;  /* clones of a domain session share the original's object table */
    int refs;                   /* clones pointing here: the slot stays until they close too */
    IpcObject obj;            /* the session's object (domain object 1 after conversion) */
    int is_domain;
    IpcObject domain[MAX_DOMAIN_OBJECTS];
} Session;
Session *session_new(const char *name, ServiceHandler handler, void *state);
Session *session_by_handle(uint32_t h);
void session_close(uint32_t h);
void ipc_dump(const char *what, const uint32_t *msg, int words);
int ipc_parse(uint32_t *msg, IpcRequest *r, int domain);
void ipc_reply(const IpcRequest *r, uint32_t result, const uint32_t *out, int nout, const uint32_t *move, int nmove,
               const uint32_t *copy, int ncopy, int domain, const uint32_t *ids, int nids);
void ipc_dispatch(CpuState *c, Session *se, uint32_t *msg);
void ipc_return_object(IpcCtx *x, const char *name, ServiceHandler h, void *state);
/* "Auto-select" buffers: the client fills one of A/X (input) or B/C (output) per buffer argument. */
static inline IpcBuffer ipc_in_buffer(const IpcCtx *x, int i) {
    if (i < x->req.num_a && x->req.a[i].size) return x->req.a[i];
    return i < x->req.num_x ? x->req.x[i] : (IpcBuffer){0, 0};
}
static inline IpcBuffer ipc_out_buffer(const IpcCtx *x, int i) {
    if (i < x->req.num_b && x->req.b[i].size) return x->req.b[i];
    return i < x->req.num_c ? x->req.cbuf[i] : (IpcBuffer){0, 0};
}
static inline void ipc_out_u32(IpcCtx *x, uint32_t v) { x->out[x->nout++] = v; }
static inline void ipc_out_u64(IpcCtx *x, uint64_t v) { x->out[x->nout++] = (uint32_t)v; x->out[x->nout++] = (uint32_t)(v >> 32); }
static inline uint64_t ipc_arg_u64(const IpcCtx *x, int word) { return x->req.args[word] | (uint64_t)x->req.args[word + 1] << 32; }
extern const uint32_t rt_player_uid[4];  /* the one offline user (services_misc.c) */
#define APPLET_RESOURCE_USER_ID 0x100ull  /* any nonzero id: one process, one applet (assumption) */
Session *service_sm_session(void);
void applet_oe_service(CpuState *c, IpcCtx *x);
void pctl_service(CpuState *c, IpcCtx *x);
void time_service(CpuState *c, IpcCtx *x);
void fs_service(CpuState *c, IpcCtx *x);
void acc_service(CpuState *c, IpcCtx *x);
void nifm_service(CpuState *c, IpcCtx *x);
void friend_service(CpuState *c, IpcCtx *x);
void aoc_service(CpuState *c, IpcCtx *x);
void hid_service(CpuState *c, IpcCtx *x);
void prepo_service(CpuState *c, IpcCtx *x);
void aud_service(CpuState *c, IpcCtx *x);
void hwopus_service(CpuState *c, IpcCtx *x);
extern char rt_romfs_dir[1024];  /* the extracted RomFS (set by the boot code) */
extern char rt_save_dir[1024];   /* host directory for save data (set by the boot code) */
void save_open(CpuState *c, IpcCtx *x);
_Noreturn void ipc_unimplemented(CpuState *c, IpcCtx *x);

/* ---- program metadata (main.npdm) ---- */
typedef struct Npdm { int main_priority, main_core; uint32_t main_stack_size; uint8_t flags;
                      uint64_t core_mask, priority_mask;
                      uint32_t system_resource_size;
                      char services[64][9]; int nservices; } Npdm;  /* client services from ACI0's SAC */
extern Npdm rt_npdm;
int npdm_parse(const void *file, size_t len, Npdm *out);

#endif
