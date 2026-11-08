/* Calling guest functions from native code, on the calling guest thread's CpuState: arguments in
 * x0-x7, result in x0; all integer registers are restored afterwards (the callee runs below the
 * current guest stack pointer, so the guest stack is untouched above it). */
#include <string.h>

#include "rt.h"

uint64_t guest_call_fn(CpuState *c, GuestFn f, int n, const uint64_t *args) {
    uint64_t saved[31], sp = c->sp;
    memcpy(saved, c->x, sizeof saved);
    for (int i = 0; i < n && i < 8; i++) c->x[i] = args[i];
    f(c);
    uint64_t r = c->x[0];
    memcpy(c->x, saved, sizeof saved);
    c->sp = sp;
    return r;
}

uint64_t guest_call(CpuState *c, uint64_t fn, int n, const uint64_t *args) {
    GuestFn f = ft_lookup(fn);
    if (!f) rt_fatal("guest_call: no function at %s", ft_describe(fn));
    return guest_call_fn(c, f, n, args);
}
