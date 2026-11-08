/* Compiled as C: checks that nvsh.h is plain C and that nvsh_translate works end to end on a
 * hand-encoded vertex program (no game data): ALD.128 R0, a[0x80]; FMUL R4, R0, c[0x3][0x0];
 * AST.128 a[0x70], R0; AST.32 a[0x80], R4; EXIT; BRA to self. */
#include <stdio.h>
#include <string.h>

#include "nvsh.h"

static void put_bits(uint8_t *insn, unsigned first, unsigned count, uint64_t v) {
    unsigned i;
    for (i = 0; i < count; i++) {
        unsigned n = first + i;
        if ((v >> i) & 1) insn[n / 8] |= (uint8_t)(1u << (n % 8));
        else insn[n / 8] &= (uint8_t)~(1u << (n % 8));
    }
}

static uint8_t *insn(uint8_t *prog, unsigned index, unsigned opform) {
    uint8_t *p = prog + 0x80 + 16 * index;
    memset(p, 0, 16);
    put_bits(p, 0, 12, opform);
    put_bits(p, 12, 3, 7);  /* guard PT */
    put_bits(p, 110, 3, 7); /* no write barrier */
    put_bits(p, 113, 3, 7); /* no read barrier */
    return p;
}

int main(void) {
    uint8_t prog[0x80 + 16 * 8];
    uint8_t *p;
    uint32_t w0 = 1u | (4u << 5) | (1u << 10) | (6u << 17);
    NvshInput in;
    NvshOutput out;
    int fail = 0;

    memset(prog, 0, sizeof prog);
    memcpy(prog, &w0, 4);
    prog[0x18] = 0x0f; /* input: generic 0 xyzw */
    prog[0x35] = 0xf0; /* output: position */
    prog[0x36] = 0x0f; /* output: generic 0 */

    p = insn(prog, 0, 0x321); /* ALD.128 R0, a[0x80] */
    put_bits(p, 16, 8, 0); put_bits(p, 24, 8, 255); put_bits(p, 32, 8, 255);
    put_bits(p, 40, 10, 0x80); put_bits(p, 74, 2, 3);
    p = insn(prog, 1, 0xa20); /* FMUL R4, R0, c[0x3][0x0] */
    put_bits(p, 16, 8, 4); put_bits(p, 24, 8, 0); put_bits(p, 54, 5, 3);
    put_bits(p, 80, 1, 1); put_bits(p, 84, 3, 4);
    p = insn(prog, 2, 0x322); /* AST.128 a[0x70], R0 */
    put_bits(p, 24, 8, 255); put_bits(p, 32, 8, 0); put_bits(p, 40, 10, 0x70);
    put_bits(p, 64, 8, 255); put_bits(p, 74, 2, 3);
    p = insn(prog, 3, 0x322); /* AST.32 a[0x80], R4 */
    put_bits(p, 24, 8, 255); put_bits(p, 32, 8, 4); put_bits(p, 40, 10, 0x80);
    put_bits(p, 64, 8, 255);
    p = insn(prog, 4, 0x94d); /* EXIT */
    put_bits(p, 87, 3, 7);
    p = insn(prog, 5, 0x947); /* BRA to self */
    put_bits(p, 32, 50, 0x3fffffffffff0ull); put_bits(p, 87, 3, 7);
    insn(prog, 6, 0x918);
    insn(prog, 7, 0x918);

    memset(&in, 0, sizeof in);
    in.stage = NVSH_STAGE_VERTEX;
    in.code = prog;
    in.code_size = sizeof prog;
    in.flags = NVSH_FLAG_STRICT;
    nvsh_translate(&in, &out);
    if (out.status != NVSH_OK) { printf("FAIL status %u: %s\n", out.status, out.message); fail = 1; }
    if (out.word_count < 5 || out.words[0] != 0x07230203u) { printf("FAIL no SPIR-V\n"); fail = 1; }
    if (out.cbuf_count != 1 || out.cbufs[0].bank != 3 || out.cbufs[0].binding != 0) { printf("FAIL cbuf reflection\n"); fail = 1; }
    if (out.input_count != 1 || out.inputs[0].location != 0 || out.inputs[0].component_mask != 0xf) { printf("FAIL inputs\n"); fail = 1; }
    if (!(out.builtin_outputs & NVSH_BUILTIN_POSITION)) { printf("FAIL position\n"); fail = 1; }
    if (out.code_bytes != 0x80 + 16 * 6) { printf("FAIL code_bytes %zu\n", out.code_bytes); fail = 1; }
    nvsh_output_free(&out);

    in.stage = NVSH_STAGE_FRAGMENT; /* wrong stage must be refused */
    if (nvsh_translate(&in, &out) != NVSH_BAD_INPUT) { printf("FAIL stage mismatch accepted\n"); fail = 1; }
    nvsh_output_free(&out);

    if (!fail) printf("ok   C API\n");
    return fail;
}
