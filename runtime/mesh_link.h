/* Linking translated mesh programs to their fragment programs (runtime/mesh_link.c, D-045). */
#ifndef MKW_MESH_LINK_H
#define MKW_MESH_LINK_H
#include <stdint.h>

#define MESH_LINK_MAX 16  /* = NVSH_MESH_PERPRIM: per-primitive placeholders in a translated mesh module */

/* Adds `add` to every Binding decoration (in place). */
void mesh_link_bindings(uint32_t *w, uint32_t n, uint32_t add);
/* In place: OutputVertices / OutputPrimitivesEXT set to the program's limits; placeholder j (of
 * MESH_LINK_MAX) moved to (loc[j], comp[j]) (the caller gives every placeholder a distinct place).
 * 0 if the module is not a translated mesh module. */
int mesh_link_mesh(uint32_t *w, uint32_t n, uint32_t vertices, uint32_t primitives, const uint8_t *loc, const uint8_t *comp,
                   uint32_t count);
/* A copy of a fragment module whose inputs at the locations in the mask are PerPrimitiveEXT (malloc'd,
 * *n_out words), or NULL. */
uint32_t *mesh_link_fragment(const uint32_t *w, uint32_t n, uint32_t perprim_locations, uint32_t *n_out);
#endif
