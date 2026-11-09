/* Integer vertex attributes (D-046): retype a translated vertex shader's generic inputs to match
 * the vertex attribute formats it is drawn with. Plain C, header only (like nvsh_cache.h), so the
 * runtime can use it without the translator.
 *
 * Why: the machine code loads attributes with ALD as raw 32-bit words; the hardware fills them
 * according to the NVN attribute format: floats for float, normalized and *_UI2F / *_I2F formats,
 * the integer itself (zero- or sign-extended) for the integer formats (R8UI, RGBA16I, ...). The
 * translator does not know the formats, so it declares every generic input as a float vec4 and
 * bitcasts each loaded component to uint. In Vulkan the input's numeric type must match the
 * format's (VUID-...-Input-08733): a float input fed by a UINT format is undefined (MoltenVK
 * refuses the pipeline, "Vertex attribute type mismatch"). This retypes the inputs whose format
 * is an integer one to uvec4 / ivec4, which makes the shader see exactly the hardware's words.
 *
 * Contract the translator guarantees for vertex shaders (gfx/shader/src/translate.cpp,
 * declare_interface / h_ald_ast), on which this relies:
 *   - each generic input is `OpVariable %ptr_Input_v4float Input` decorated with Location = the
 *     attribute index (0..31);
 *   - it is used only as the base of `OpAccessChain %ptr_Input_float %var %component`, whose
 *     result is used only by `OpLoad %float`, whose result is used only by `OpBitcast %uint`;
 *   - the module declares 32-bit int and uint, their vec4s and Input pointers to all four.
 * The rewrite changes types in place (variable, chain, load) and turns the bitcast of a uint load
 * into OpCopyObject; the module keeps its size and ids. */
#ifndef NVSH_VINPUT_H
#define NVSH_VINPUT_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* Retypes the generic inputs at the locations in uint_mask to uvec4 and in sint_mask to ivec4
 * (bit n = location n). words / nwords: a copy of the module, patched in place. Returns 1 on
 * success, 0 if the module does not follow the contract (the copy is then unspecified). */
static inline int nvsh_vinput_retype(uint32_t *w, size_t nw, uint32_t uint_mask, uint32_t sint_mask) {
    enum { TypeInt = 21, TypeFloat = 22, TypeVector = 23, TypePointer = 32, Variable = 59, Load = 61,
           AccessChain = 65, Decorate = 71, CopyObject = 83, Bitcast = 124, Location = 30, Input = 1 };
    if (nw < 5 || w[0] != 0x07230203u || ((uint_mask | sint_mask) == 0)) return nw >= 5;
    if (uint_mask & sint_mask) return 0;
    uint32_t bound = w[3];
    /* Per id: location + 1 (decorations), then role: bit 0..1 class (1 uint, 2 sint), 4 variable,
       8 access chain, 16 load. */
    uint8_t *loc = (uint8_t *)calloc(bound ? bound : 1, 2);
    if (!loc) return 0;
    uint8_t *role = loc + bound;
    uint32_t f32 = 0, u32 = 0, i32 = 0, v4f = 0, v4u = 0, v4i = 0;
    uint32_t p_v4f = 0, p_v4u = 0, p_v4i = 0, p_u = 0, p_i = 0;
    int ok = 1, pass;
    for (pass = 0; pass < 2 && ok; pass++) {
        size_t i = 5;
        while (i < nw) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
            if (!len || i + len > nw) { ok = 0; break; }
            uint32_t *a = w + i + 1;  /* operands */
            if (pass == 0) {
                if (op == Decorate && len >= 4 && a[1] == Location && a[0] < bound && a[2] < 32) loc[a[0]] = (uint8_t)(a[2] + 1);
                else if (op == TypeInt && len >= 4 && a[1] == 32) { if (a[2]) i32 = a[0]; else u32 = a[0]; }
                else if (op == TypeFloat && len >= 3 && a[1] == 32) f32 = a[0];
                else if (op == TypeVector && len >= 4 && a[2] == 4) {
                    if (a[1] == f32 && f32) v4f = a[0];
                    else if (a[1] == u32 && u32) v4u = a[0];
                    else if (a[1] == i32 && i32) v4i = a[0];
                } else if (op == TypePointer && len >= 4 && a[1] == Input) {
                    if (a[2] == v4f && v4f) p_v4f = a[0];
                    else if (a[2] == v4u && v4u) p_v4u = a[0];
                    else if (a[2] == v4i && v4i) p_v4i = a[0];
                    else if (a[2] == u32 && u32) p_u = a[0];
                    else if (a[2] == i32 && i32) p_i = a[0];
                } else if (op == Variable && len >= 4 && a[2] == Input && a[1] < bound && loc[a[1]] && a[0] == p_v4f && p_v4f) {
                    uint32_t l = loc[a[1]] - 1u;
                    if (uint_mask >> l & 1) role[a[1]] = 4 | 1;
                    else if (sint_mask >> l & 1) role[a[1]] = 4 | 2;
                }
            } else {
                if (op == Variable && len >= 4 && a[1] < bound && (role[a[1]] & 4)) {
                    a[0] = (role[a[1]] & 3) == 1 ? p_v4u : p_v4i;
                } else if (op == AccessChain && len >= 5 && a[2] < bound && (role[a[2]] & 4)) {
                    if (len != 5 || a[1] >= bound) { ok = 0; break; }
                    role[a[1]] = (uint8_t)(8 | (role[a[2]] & 3));
                    a[0] = (role[a[2]] & 3) == 1 ? p_u : p_i;
                } else if (op == Load && len >= 4 && a[2] < bound && (role[a[2]] & (4 | 8))) {
                    if ((role[a[2]] & 4) || a[1] >= bound) { ok = 0; break; }  /* whole-vector load: not in the contract */
                    role[a[1]] = (uint8_t)(16 | (role[a[2]] & 3));
                    a[0] = (role[a[2]] & 3) == 1 ? u32 : i32;
                } else if (op == Bitcast && len == 4 && a[2] < bound && (role[a[2]] & 16)) {
                    if (a[0] != u32) { ok = 0; break; }
                    if ((role[a[2]] & 3) == 1) w[i] = (4u << 16) | CopyObject;  /* uint -> uint */
                }
            }
            i += len;
        }
        if (pass == 0) {
            uint32_t want = 0;
            for (uint32_t id = 0; id < bound; id++) want |= role[id];
            if (((want & 3) & 1) && !(p_v4u && p_u && u32)) ok = 0;
            if (((want & 3) & 2) && !(p_v4i && p_i && i32)) ok = 0;
        }
    }
    free(loc);
    return ok;
}

#endif /* NVSH_VINPUT_H */
