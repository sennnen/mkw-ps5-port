/* SPIR-V edits that link a translated mesh program to its fragment program (D-045).
 *
 * The translator works on one program at a time and sees only its code, but which values a mesh
 * program writes per primitive is said by a second header that follows the code (runtime/shaders.h,
 * SHADER_ISA.md "Mesh and task programs"), and its limits by its control section; the fragment
 * program it is drawn with must mark the same inputs. The translator declares NVSH_MESH_PERPRIM placeholder
 * outputs (scalar floats decorated PerPrimitiveEXT, Location / Component as placeholders) and the
 * maximum vertex / primitive counts as specialization constants plus OutputVertices /
 * OutputPrimitivesEXT literals; here, per pipeline:
 *   - mesh: the literals become the program's limits, placeholder j moves to the location (generic
 *     index) and component of per-primitive output j (unused ones to free locations);
 *   - fragment: the linked inputs get PerPrimitiveEXT (plus the MeshShadingEXT capability, the
 *     extension, and SPIR-V 1.4 with every global variable in the entry point's interface);
 *   - bindings move up for stages sharing the descriptor set (as nvn_vk.c's FS_BIND).
 * Instruction layouts from the SPIR-V 1.6 specification (section 2.3, 3). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "mesh_link.h"

enum {
    OP_EXTENSION = 10, OP_EXT_INST_IMPORT = 11, OP_MEMORY_MODEL = 14, OP_ENTRY_POINT = 15, OP_EXECUTION_MODE = 16,
    OP_CAPABILITY = 17, OP_VARIABLE = 59, OP_DECORATE = 71,
    DEC_BUILTIN = 11, DEC_LOCATION = 30, DEC_COMPONENT = 31, DEC_BINDING = 33, DEC_PER_PRIMITIVE = 5271,
    MODE_OUTPUT_VERTICES = 26, MODE_OUTPUT_PRIMITIVES = 5270, CAP_MESH_SHADING = 5283, SC_INPUT = 1, SC_FUNCTION = 7,
};

/* Each instruction: word count in the high half of its first word. 0 when malformed. */
static int walk_ok(const uint32_t *w, uint32_t n) {
    if (n < 5 || w[0] != 0x07230203u) return 0;
    for (uint32_t i = 5; i < n;) {
        uint32_t len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        i += len;
    }
    return 1;
}

void mesh_link_bindings(uint32_t *w, uint32_t n, uint32_t add) {
    if (!add || !walk_ok(w, n)) return;
    for (uint32_t i = 5; i < n; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OP_DECORATE && (w[i] >> 16) >= 4 && w[i + 2] == DEC_BINDING) w[i + 3] += add;
}

int mesh_link_mesh(uint32_t *w, uint32_t n, uint32_t vertices, uint32_t primitives, const uint8_t *loc, const uint8_t *comp,
                   uint32_t count) {
    if (!walk_ok(w, n)) return 0;
    /* Placeholder ids (PerPrimitiveEXT, not built-ins) and their current location / component. */
    uint32_t ids[MESH_LINK_MAX], nid = 0, ploc[MESH_LINK_MAX], pcomp[MESH_LINK_MAX];
    for (uint32_t i = 5; i < n; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OP_DECORATE && (w[i] >> 16) == 3 && w[i + 2] == DEC_PER_PRIMITIVE && nid < MESH_LINK_MAX) {
            int builtin = 0;
            for (uint32_t k = 5; k < n; k += w[k] >> 16)
                if ((w[k] & 0xffff) == OP_DECORATE && w[k + 1] == w[i + 1] && w[k + 2] == DEC_BUILTIN) builtin = 1;
            if (!builtin) { ploc[nid] = ~0u; pcomp[nid] = 0; ids[nid++] = w[i + 1]; }
        }
    uint32_t base = ~0u;
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        if ((w[i] & 0xffff) != OP_DECORATE || (w[i] >> 16) != 4) continue;
        for (uint32_t j = 0; j < nid; j++) {
            if (w[i + 1] != ids[j]) continue;
            if (w[i + 2] == DEC_LOCATION) { ploc[j] = w[i + 3]; if (w[i + 3] < base) base = w[i + 3]; }
            if (w[i + 2] == DEC_COMPONENT) pcomp[j] = w[i + 3];
        }
    }
    if (nid != MESH_LINK_MAX || count > nid) return 0;
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OP_EXECUTION_MODE && len == 4 && w[i + 2] == MODE_OUTPUT_VERTICES) w[i + 3] = vertices;
        if (op == OP_EXECUTION_MODE && len == 4 && w[i + 2] == MODE_OUTPUT_PRIMITIVES) w[i + 3] = primitives;
        if (op != OP_DECORATE || len != 4 || (w[i + 2] != DEC_LOCATION && w[i + 2] != DEC_COMPONENT)) continue;
        for (uint32_t j = 0; j < nid; j++) {
            if (w[i + 1] != ids[j] || ploc[j] == ~0u) continue;
            uint32_t slot = (ploc[j] - base) * 4 + pcomp[j];  /* the translator's placeholder numbering */
            if (slot >= MESH_LINK_MAX) return 0;
            w[i + 3] = w[i + 2] == DEC_LOCATION ? loc[slot] : comp[slot];
        }
    }
    return 1;
}

uint32_t *mesh_link_fragment(const uint32_t *w, uint32_t n, uint32_t perprim_locations, uint32_t *n_out) {
    if (!walk_ok(w, n)) return 0;
    /* Input variables at the linked locations. */
    uint32_t marks[64], nmark = 0, nglobal = 0;
    for (uint32_t i = 5; i < n; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OP_VARIABLE && w[i + 3] != SC_FUNCTION) nglobal++;
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        if ((w[i] & 0xffff) != OP_DECORATE || (w[i] >> 16) != 4 || w[i + 2] != DEC_LOCATION || w[i + 3] >= 32) continue;
        if (!(perprim_locations >> w[i + 3] & 1)) continue;
        for (uint32_t k = 5; k < n; k += w[k] >> 16)
            if ((w[k] & 0xffff) == OP_VARIABLE && w[k + 2] == w[i + 1] && w[k + 3] == SC_INPUT && nmark < 64) marks[nmark++] = w[i + 1];
    }
    int to14 = w[1] < 0x00010400u;
    uint32_t cap = (n + 16 + 3 * nmark + (to14 ? nglobal : 0)) * 4;
    uint32_t *o = malloc(cap), m = 0;
    if (!o) return 0;
    memcpy(o, w, 20);
    if (to14) o[1] = 0x00010400u;
    m = 5;
    int caps_done = 0, decs_done = 0;
    for (uint32_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!caps_done && op != OP_CAPABILITY) {
            /* after the capabilities: the mesh capability and the extension */
            o[m++] = 2u << 16 | OP_CAPABILITY;
            o[m++] = CAP_MESH_SHADING;
            static const char ext[] = "SPV_EXT_mesh_shader";  /* 19 characters + NUL: 5 words */
            o[m++] = 6u << 16 | OP_EXTENSION;
            memset(o + m, 0, 20);
            memcpy(o + m, ext, sizeof ext);
            m += 5;
            caps_done = 1;
        }
        if (!decs_done && op == OP_DECORATE) {
            for (uint32_t k = 0; k < nmark; k++) { o[m++] = 3u << 16 | OP_DECORATE; o[m++] = marks[k]; o[m++] = DEC_PER_PRIMITIVE; }
            decs_done = 1;
        }
        if (op == OP_ENTRY_POINT && to14) {
            /* model, function, name (a NUL-terminated string), interface: every global variable */
            uint32_t name_end = i + 3;
            while (name_end < i + len && (w[name_end] >> 24)) name_end++;
            name_end++;
            if (name_end > i + len) { free(o); return 0; }
            uint32_t at = m;
            memcpy(o + m, w + i, (name_end - i) * 4);
            m += name_end - i;
            for (uint32_t k = 5; k < n; k += w[k] >> 16)
                if ((w[k] & 0xffff) == OP_VARIABLE && w[k + 3] != SC_FUNCTION) o[m++] = w[k + 2];
            o[at] = (m - at) << 16 | OP_ENTRY_POINT;
            i += len;
            continue;
        }
        memcpy(o + m, w + i, len * 4);
        m += len;
        i += len;
    }
    if (!decs_done && nmark) { free(o); return 0; }
    *n_out = m;
    return o;
}
