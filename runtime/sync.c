/* Horizon's user-mode synchronisation support: mutexes (ArbitrateLock/Unlock), condition variables
 * (WaitProcessWideKeyAtomic / SignalProcessWideKey) and address arbitration (WaitForAddress /
 * SignalToAddress). Behaviour as the SDK's own callers need it (read from sdk's nn::os
 * InternalCriticalSection / InternalConditionVariable code, see BINARY_MAP.md):
 *   - a lock word holds the owner's thread handle; bit 30 means "has waiters";
 *   - a condition-variable wait releases the lock; when signalled, the kernel re-acquires it for the
 *     waiter before returning success; on a timeout it returns 0xEA01 without the lock (the SDK
 *     then calls Enter() itself).
 * All waiting is on the host's one sync lock and condition; waiters check their own `woken`. */
#include <string.h>

#include "rt.h"

#define R_SUCCESS 0
#define R_INVALID_HANDLE 0xe401u
#define R_INVALID_ADDRESS 0xcc01u
#define R_TIMED_OUT 0xea01u
#define R_INVALID_ENUM 0xf001u
#define R_INVALID_STATE 0xfa01u
#define HAS_WAITERS 0x40000000u

enum { W_NONE, W_MUTEX, W_CONDVAR, W_ADDRESS };

static uint64_t seq;

static uint32_t *word(uint64_t a) { return (uint32_t *)(uintptr_t)a; }
static uint32_t load(uint64_t a) { return __atomic_load_n(word(a), __ATOMIC_SEQ_CST); }
static void store(uint64_t a, uint32_t v) { __atomic_store_n(word(a), v, __ATOMIC_SEQ_CST); }

/* Highest-priority (lowest number), then earliest, thread waiting with this kind on this address. */
static GuestThread *best_waiter(int kind, uint64_t addr, int *count) {
    GuestThread *best = 0;
    int n = 0;
    for (int i = 0; i < thread_count(); i++) {
        GuestThread *t = thread_at(i);
        if (t->wait_kind != kind || t->woken) continue;
        if ((kind == W_CONDVAR ? t->wait_key : t->wait_addr) != addr) continue;
        n++;
        if (!best || t->priority < best->priority || (t->priority == best->priority && t->wait_seq < best->wait_seq)) best = t;
    }
    if (count) *count = n;
    return best;
}

/* Wait (sync lock held) until woken or the deadline; 1 if it timed out still waiting. The core is
 * given up while blocked and taken again before returning. */
static int block_inner(GuestThread *t, int64_t timeout_ns);
static int block(GuestThread *t, int64_t timeout_ns) {
    if (t->woken || timeout_ns == 0) return block_inner(t, timeout_ns);
    sched_release_locked(t);
    int r = block_inner(t, timeout_ns);
    sched_acquire_locked(t);
    /* Taking a core back can wait, with the sync lock released: a timed-out thread may be woken
     * meanwhile (a condition variable signalled and its mutex handed over). Then it was not a
     * timeout: reporting one would leave the thread owning a lock it believes it lacks (seen: a
     * worker waiting forever on a mutex whose word named itself). */
    if (r && t->woken) r = 0;
    return r;
}
static int block_inner(GuestThread *t, int64_t timeout_ns) {
    uint64_t deadline = timeout_ns < 0 ? ~0ull : host_ticks_ns() + (uint64_t)timeout_ns;
    while (!t->woken) {
        if (timeout_ns == 0) return 1;
        if (deadline == ~0ull && thread_running_count() <= 1) {
            host_sync_unlock();
            rt_backtrace(t->c);
            rt_fatal("thread 0x%x waits forever (kind %d at 0x%llx) and no other thread is running", t->handle,
                     t->wait_kind, (unsigned long long)(t->wait_kind == W_CONDVAR ? t->wait_key : t->wait_addr));
        }
        if (host_cond_wait(t->cv, deadline) && !t->woken) return 1;
    }
    return 0;
}

/* Release the lock word at addr: hand it to the best waiter, or clear it. */
static void unlock_word(uint64_t addr) {
    int n;
    GuestThread *w = best_waiter(W_MUTEX, addr, &n);
    if (!w) { store(addr, 0); return; }
    store(addr, w->handle | (n > 1 ? HAS_WAITERS : 0));
    w->woken = 1;
    thread_wake(w);
}

/* A woken condition-variable waiter takes its lock now if free, else queues for it. */
static void cv_to_mutex(GuestThread *t) {
    uint64_t addr = t->wait_addr;
    uint32_t tag = t->wait_tag;
    for (;;) {
        uint32_t v = load(addr);
        if (v == 0) {
            if (__atomic_compare_exchange_n(word(addr), &v, tag, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                t->woken = 1;
                thread_wake(t);
                return;
            }
            continue;
        }
        if (__atomic_compare_exchange_n(word(addr), &v, v | HAS_WAITERS, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            t->wait_kind = W_MUTEX;
            t->wait_seq = ++seq;
            return;
        }
    }
}

int sync_svc(CpuState *c, uint32_t n) {
    GuestThread *self = thread_current();
    switch (n) {
    case 0x1a: {  /* ArbitrateLock(owner handle w0, lock word x1, own handle w2) */
        uint32_t owner = (uint32_t)c->x[0], tag = (uint32_t)c->x[2];
        uint64_t addr = c->x[1];
        if (addr & 3) { c->x[0] = R_INVALID_ADDRESS; return 1; }
        host_sync_lock();
        if (load(addr) != (owner | HAS_WAITERS)) {  /* changed meanwhile: the caller retries */
            host_sync_unlock();
            c->x[0] = R_SUCCESS;
            return 1;
        }
        if (owner == tag) {  /* waiting for a lock it owns: a wake-up was lost; say how it got here */
            static int said;
            if (said++ < 3) {
                rt_log("sync: thread 0x%x arbitrates for lock 0x%llx that it owns; its last SVCs (oldest first):", tag,
                       (unsigned long long)addr);
                for (uint32_t i = 0; i < 8; i++) {
                    const uint32_t *h = self->hist[(self->nhist + i) & 7];
                    rt_log("  svc 0x%02x -> 0x%x (lr low 0x%x)", h[0], h[1], h[2]);
                }
                rt_backtrace(c);
            }
        }
        if (!kobj_thread_locked(owner) && owner != 0) {  /* the sync lock is held here */
            host_sync_unlock();
            c->x[0] = R_INVALID_HANDLE;
            return 1;
        }
        self->wait_kind = W_MUTEX;
        self->wait_addr = addr;
        self->wait_tag = tag;
        self->wait_seq = ++seq;
        self->woken = 0;
        block(self, -1);
        self->wait_kind = W_NONE;
        host_sync_unlock();
        c->x[0] = R_SUCCESS;
        return 1;
    }
    case 0x1b: {  /* ArbitrateUnlock(lock word x0) */
        uint64_t addr = c->x[0];
        if (addr & 3) { c->x[0] = R_INVALID_ADDRESS; return 1; }
        host_sync_lock();
        unlock_word(addr);
        host_sync_unlock();
        c->x[0] = R_SUCCESS;
        return 1;
    }
    case 0x1c: {  /* WaitProcessWideKeyAtomic(lock word x0, key x1, own handle w2, timeout x3) */
        uint64_t addr = c->x[0], key = c->x[1];
        int64_t timeout = (int64_t)c->x[3];
        if (addr & 3) { c->x[0] = R_INVALID_ADDRESS; return 1; }
        host_sync_lock();
        unlock_word(addr);
        store(key, 1);
        self->wait_kind = W_CONDVAR;
        self->wait_key = key;
        self->wait_addr = addr;
        self->wait_tag = (uint32_t)c->x[2];
        self->wait_seq = ++seq;
        self->woken = 0;
        uint32_t r = R_SUCCESS;
        if (block(self, timeout)) {
            if (self->wait_kind == W_CONDVAR) {
                r = R_TIMED_OUT;  /* never signalled: return without the lock */
                int left;
                self->wait_kind = W_NONE;
                best_waiter(W_CONDVAR, key, &left);
                if (!left) store(key, 0);
            } else {
                block(self, -1);  /* signalled and queued for the lock: finish acquiring it */
            }
        }
        self->wait_kind = W_NONE;
        host_sync_unlock();
        c->x[0] = r;
        return 1;
    }
    case 0x1d: {  /* SignalProcessWideKey(key x0, count w1); count <= 0 wakes all */
        uint64_t key = c->x[0];
        int count = (int)(int32_t)c->x[1];
        host_sync_lock();
        for (int k = 0; count <= 0 || k < count; k++) {
            GuestThread *w = best_waiter(W_CONDVAR, key, 0);
            if (!w) break;
            cv_to_mutex(w);
        }
        int left;
        best_waiter(W_CONDVAR, key, &left);
        if (!left) store(key, 0);
        host_sync_unlock();
        c->x[0] = R_SUCCESS;
        return 1;
    }
    case 0x34: {  /* WaitForAddress(addr x0, type w1, value w2, timeout x3) */
        uint64_t addr = c->x[0];
        uint32_t type = (uint32_t)c->x[1];
        int32_t value = (int32_t)c->x[2];
        int64_t timeout = (int64_t)c->x[3];
        if (addr & 3) { c->x[0] = R_INVALID_ADDRESS; return 1; }
        host_sync_lock();
        uint32_t r = R_SUCCESS;
        int32_t cur = (int32_t)load(addr);
        switch (type) {
        case 0: if (!(cur < value)) r = R_INVALID_STATE; break;           /* WaitIfLessThan */
        case 1:                                                          /* DecrementAndWaitIfLessThan */
            for (;;) {
                if (!(cur < value)) { r = R_INVALID_STATE; break; }
                uint32_t e = (uint32_t)cur;
                if (__atomic_compare_exchange_n(word(addr), &e, (uint32_t)(cur - 1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) break;
                cur = (int32_t)e;
            }
            break;
        case 2: if (cur != value) r = R_INVALID_STATE; break;             /* WaitIfEqual */
        default:
            host_sync_unlock();
            rt_fatal("svcWaitForAddress type %u not implemented", type);
        }
        if (r == R_SUCCESS) {
            self->wait_kind = W_ADDRESS;
            self->wait_addr = addr;
            self->wait_seq = ++seq;
            self->woken = 0;
            if (block(self, timeout)) r = R_TIMED_OUT;
            self->wait_kind = W_NONE;
        }
        host_sync_unlock();
        c->x[0] = r;
        return 1;
    }
    case 0x35: {  /* SignalToAddress(addr x0, type w1, value w2, count w3); count <= 0 wakes all */
        uint64_t addr = c->x[0];
        uint32_t type = (uint32_t)c->x[1];
        int32_t value = (int32_t)c->x[2];
        int count = (int)(int32_t)c->x[3];
        if (addr & 3) { c->x[0] = R_INVALID_ADDRESS; return 1; }
        host_sync_lock();
        uint32_t r = R_SUCCESS;
        if (type == 1 || type == 2) {
            /* 1: SignalAndIncrementIfEqual. 2: SignalAndModifyByWaitingCountIfEqual: the new value
             * says whether waiters remain after this signal. */
            int waiting;
            best_waiter(W_ADDRESS, addr, &waiting);
            int32_t nv = value + 1;
            if (type == 2 && waiting) {
                if (count <= 0) nv = value - 2;
                else nv = waiting <= count ? value - 1 : value;
            }
            uint32_t e = (uint32_t)value;
            if (!__atomic_compare_exchange_n(word(addr), &e, (uint32_t)nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                r = R_INVALID_STATE;
        } else if (type != 0) {
            host_sync_unlock();
            rt_fatal("svcSignalToAddress type %u not implemented", type);
        }
        if (r == R_SUCCESS) {
            for (int k = 0; count <= 0 || k < count; k++) {
                GuestThread *w = best_waiter(W_ADDRESS, addr, 0);
                if (!w) break;
                w->woken = 1;
                thread_wake(w);
            }
        }
        host_sync_unlock();
        c->x[0] = r;
        return 1;
    }
    default:
        return 0;
    }
}
