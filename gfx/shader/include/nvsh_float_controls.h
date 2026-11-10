/* Float controls of translated shaders (D-046). Plain C, header only (like nvsh_cache.h).
 *
 * Every translated module declares the SignedZeroInfNanPreserve execution mode for 32-bit floats
 * (SPV_KHR_float_controls): the game's machine code computes with NaN, infinity and signed zero
 * as IEEE values, and a driver that may assume they never occur (the default in Vulkan) can fold
 * such code differently from the console. The mode is only legal where the device reports
 * shaderSignedZeroInfNanPreserveFloat32; elsewhere the runtime removes it with this function
 * before creating the module. */
#ifndef NVSH_FLOAT_CONTROLS_H
#define NVSH_FLOAT_CONTROLS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Removes `OpCapability SignedZeroInfNanPreserve`, `OpExtension "SPV_KHR_float_controls"` and
 * every `OpExecutionMode ... SignedZeroInfNanPreserve` from the module in w[0..nw), in place.
 * Returns the new word count (nw if there was nothing to remove or the module is malformed). */
static inline size_t nvsh_float_controls_strip(uint32_t *w, size_t nw) {
    enum { Extension = 10, ExecutionMode = 16, Capability = 17, Function = 54, CapPreserve = 4466, ModePreserve = 4461 };
    static const char name[] = "SPV_KHR_float_controls";
    if (nw < 5 || w[0] != 0x07230203u) return nw;
    size_t i = 5, o = 5;
    while (i < nw) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) return nw;
        if (op == Function) break;  /* the instructions to remove come before the first function */
        int drop = 0;
        if (op == Capability && len == 2 && w[i + 1] == CapPreserve) drop = 1;
        else if (op == ExecutionMode && len >= 3 && w[i + 2] == ModePreserve) drop = 1;
        else if (op == Extension && (len - 1) * 4 >= sizeof name && !memcmp(w + i + 1, name, sizeof name)) drop = 1;
        if (!drop) {
            if (o != i) memmove(w + o, w + i, len * sizeof *w);
            o += len;
        }
        i += len;
    }
    if (o != i) memmove(w + o, w + i, (nw - i) * sizeof *w);
    return o + (nw - i);
}

#endif /* NVSH_FLOAT_CONTROLS_H */
