"""Hand-written lifter test cases.

Each case is (name, assembly, setup). In the assembly, END is the address just past the snippet
(the harness epilogue), STUB a bare RET, DATA/DATA16 a literal pool after the stub.
setup maps register names ("x1", "sp") to:
  int                 literal value
  "MEM+n"             address n bytes into the 4 KiB test buffer
  "END" / "STUB"      as above
  ("r", lo, hi)       random in [lo, hi] (two's complement, inclusive)
  ("hi", lo, hi)      random upper 32 bits, low 32 bits random in [lo, hi] (for UXTW/SXTW)
Registers not named get random values, biased towards edge cases. sp defaults to MEM+2048.
x18 (macOS platform register) and x28 (harness state pointer) must not be used.
"""

CONDS = ["eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"]

CASES = [
    # ---- data processing, immediate ----
    ("add_imm", """
        add x0, x1, #123
        add w2, w3, #0xfff
        add x4, x5, #1, lsl #12
        add w6, w7, #4095, lsl #12
        sub x8, x9, #1
        sub w10, w11, #0x800, lsl #12
    """, {}),
    ("adds_imm", """
        adds x0, x1, #1
        mrs x10, nzcv
        adds w2, w3, #7
        mrs x11, nzcv
        subs x4, x5, #9
        mrs x12, nzcv
        subs w6, w7, #4095
        mrs x13, nzcv
        cmp x8, #0
        mrs x14, nzcv
        cmn w9, #1
    """, {}),
    ("addsub_imm_sp", """
        add x0, sp, #16
        sub sp, sp, #32
        add x1, sp, #0
        mov x2, sp
        add sp, sp, #32
        mov sp, x3
        add w4, wsp, #4
        mov sp, x5
    """, {"x3": "MEM+1024", "x5": "MEM+2048"}),
    ("logical_imm", """
        and x0, x1, #0xff
        orr w2, w3, #0x80000001
        eor x4, x5, #0x5555555555555555
        ands w6, w7, #0xf0
        mrs x8, nzcv
        tst x9, #0x8000000000000000
        mrs x10, nzcv
        and x11, x12, #0x3fff00003fff0000
        orr x13, xzr, #0xfffffffffffffffe
        eor w14, w15, #0x7fffffff
        and x16, x17, #0x0f0f0f0f0f0f0f0f
    """, {}),
    ("logical_imm_sp", """
        and sp, x1, #0xfffffffffffffff0
        mov x0, sp
        orr sp, xzr, #0x10
        mov x2, sp
        mov sp, x3
    """, {"x1": "MEM+1000", "x3": "MEM+2048"}),
    ("move_wide", """
        movz x0, #0x1234, lsl #48
        movk x0, #0x5678, lsl #16
        movn w1, #5
        movn x2, #0xffff, lsl #32
        movk w3, #0xbeef, lsl #16
        mov x4, #-2
        movz w5, #0xffff, lsl #16
        movk x6, #0
        movk xzr, #1
    """, {}),
    ("adr", """
        adr x0, .
        adr x1, END
        adr x2, DATA
        .inst 0x90000003
        .inst 0xb0000004
        .inst 0x9000ffe5
        .inst 0xf0ffffe6
    """, {}),
    ("bitfield", """
        ubfx x0, x1, #4, #8
        sbfx w2, w3, #3, #5
        bfi x4, x5, #12, #20
        bfxil w6, w7, #0, #16
        lsl x8, x9, #13
        lsr w10, w11, #31
        asr x12, x13, #63
        sxtb x14, w15
        uxth w16, w17
        sxtw x19, w20
        ubfiz w21, w22, #5, #3
        sbfiz x23, x24, #60, #4
        bfc x25, #8, #40
        sbfx x26, x27, #0, #64
        ubfx w29, w30, #31, #1
    """, {}),
    ("extract", """
        extr x0, x1, x2, #13
        extr w3, w4, w5, #31
        ror x6, x7, #1
        extr x8, x9, x10, #0
        ror w11, w12, #16
    """, {}),

    # ---- data processing, register ----
    ("logical_shifted", """
        and x0, x1, x2, lsl #3
        bic w3, w4, w5, ror #7
        orr x6, x7, x8, asr #63
        orn w9, w10, w11, lsr #1
        eor x12, x13, x14, ror #32
        eon x15, x16, x17
        ands x19, x20, x21, lsl #60
        mrs x22, nzcv
        bics w23, w24, w25
        mrs x26, nzcv
        mvn x27, x29
        tst w30, w0, lsr #5
    """, {}),
    ("addsub_shifted", """
        add x0, x1, x2, lsl #12
        sub w3, w4, w5, asr #31
        adds x6, x7, x8, lsr #63
        mrs x9, nzcv
        subs w10, w11, w12, lsl #1
        mrs x13, nzcv
        neg x14, x15
        negs w16, w17
        mrs x19, nzcv
        cmp x20, x21
        mrs x22, nzcv
        cmn w23, w24, asr #3
        mrs x25, nzcv
    """, {}),
    ("addsub_extended", """
        add x0, x1, w2, uxtb #2
        add x3, x4, w5, sxth
        sub x6, x7, w8, sxtw #4
        add w9, w10, w11, uxtb #1
        adds x12, x13, x14, uxtx #3
        mrs x15, nzcv
        add x16, sp, x17
        add w19, w20, w21, sxtb
        subs x22, x23, w24, uxth #4
        mrs x25, nzcv
        cmp x26, w27, sxtw
        mrs x29, nzcv
        sub sp, sp, w30, uxtw #4
    """, {}),
    ("adc_sbc", """
        adc x0, x1, x2
        adcs w3, w4, w5
        mrs x6, nzcv
        sbc x7, x8, x9
        sbcs w10, w11, w12
        mrs x13, nzcv
        ngc x14, x15
        ngcs x16, x17
        mrs x19, nzcv
        adcs x20, x21, x22
        mrs x23, nzcv
    """, {}),
    ("ccmp", """
        ccmp x1, x2, #4, eq
        mrs x0, nzcv
        ccmn w3, #5, #15, lt
        mrs x4, nzcv
        ccmp x5, #31, #0, hi
        mrs x6, nzcv
        ccmp w7, w8, #9, al
        mrs x9, nzcv
        ccmn x10, x11, #2, vs
        mrs x12, nzcv
    """, {}),
    ("csel", "\n".join(f"csel x{i}, x20, x21, {c}" if i < 10 else f"csel w{i}, w20, w21, {c}"
                      for i, c in zip([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13], CONDS)), {}),
    ("csinc_csinv_csneg", """
        csinc x0, x1, x2, eq
        csinv w3, w4, w5, lt
        csneg x6, x7, x8, hi
        cset x9, ge
        csetm w10, vc
        cinc x11, x12, mi
        cneg w13, w14, ls
        cinv x15, x16, cc
        csinc w17, wzr, wzr, ne
    """, {}),
    ("dp_2source", """
        udiv x0, x1, x2
        sdiv w3, w4, w5
        udiv w6, w7, wzr
        sdiv x8, x9, xzr
        lsl x10, x11, x12
        lsr w13, w14, w15
        asr x16, x17, x19
        ror w20, w21, w22
        sdiv x25, x23, x24
        sdiv w26, w23, w24
    """, {"x23": 0x8000000000000000, "x24": 0xffffffffffffffff}),
    ("dp_1source", """
        rbit x0, x1
        rbit w2, w3
        rev16 x4, x5
        rev16 w6, w7
        rev32 x8, x9
        rev w10, w11
        rev x12, x13
        clz x14, x15
        clz w16, w17
        cls x19, x20
        cls w21, w22
        clz x23, xzr
        cls x24, xzr
    """, {}),
    ("dp_3source", """
        madd x0, x1, x2, x3
        msub w4, w5, w6, w7
        smaddl x8, w9, w10, x11
        umsubl x12, w13, w14, x15
        smulh x16, x17, x19
        umulh x20, x21, x22
        mul w23, w24, w25
        mneg x26, x27, x29
        smull x30, w0, w1
        umull x2, w3, w4
        smnegl x5, w6, w7
    """, {}),

    # ---- branches ----
    ("bcond", "\n".join(f"mov x{i}, #0\n b.{c} 1f\n mov x{i}, #1\n1:" for i, c in enumerate(CONDS)), {}),
    ("cbz_tbz", """
        mov x0, #0
        cbz x1, 1f
        mov x0, #1
    1:  mov x3, #0
        cbnz w2, 2f
        mov x3, #1
    2:  mov x5, #0
        tbz x4, #63, 3f
        mov x5, #1
    3:  mov x7, #0
        tbnz w6, #0, 4f
        mov x7, #1
    4:  mov x9, #0
        tbz x8, #33, 5f
        mov x9, #1
    5:  mov x11, #0
        cbz w10, 6f
        mov x11, #1
    6:
    """, {}),
    ("loop", """
        mov x0, #0
        mov x1, #10
    1:  add x0, x0, x1
        subs x1, x1, #1
        b.ne 1b
    """, {}),
    ("b_out", """
        mov x0, #5
        b END
        mov x0, #6
    """, {}),
    ("bl_stub", """
        mov x0, #1
        bl STUB
        add x0, x0, #1
        mov x1, x30
    """, {}),
    ("blr_stub", """
        blr x5
        mov x1, x30
        blr x5
    """, {"x5": "STUB"}),
    ("ret_out", """
        mov x0, #3
        ret
        mov x0, #4
    """, {"x30": "END"}),
    ("ret_reg", """
        ret x7
    """, {"x7": "END"}),
    ("br_out", """
        mov x0, #9
        br x7
    """, {"x7": "END"}),

    # ---- loads and stores ----
    ("ldst_uimm", """
        ldr x0, [x1]
        ldr w2, [x1, #4]
        ldrb w3, [x1, #255]
        ldrh w4, [x1, #510]
        ldrsb x5, [x1, #3]
        ldrsb w6, [x1, #7]
        ldrsh x7, [x1, #10]
        ldrsh w8, [x1, #12]
        ldrsw x9, [x1, #16]
        str x10, [x1, #24]
        str w11, [x1, #32]
        strb w12, [x1, #33]
        strh w13, [x1, #36]
        ldr x14, [sp, #8]
        str x15, [sp, #16]
        prfm pldl1keep, [x1]
        str xzr, [x1, #40]
        ldr xzr, [x1, #48]
    """, {"x1": "MEM+256"}),
    ("ldst_unscaled", """
        ldur x0, [x1, #-1]
        ldur w2, [x1, #3]
        sturh w3, [x1, #-255]
        stur x4, [x1, #255]
        ldursw x5, [x1, #-7]
        ldtr x6, [x1, #8]
        sttrb w7, [x1, #-3]
        ldursb w8, [x1, #-100]
        prfum pldl1keep, [x1, #1]
    """, {"x1": "MEM+1024"}),
    ("ldst_index", """
        ldr x0, [x1], #8
        ldr w2, [x1, #-4]!
        str x3, [x4, #16]!
        strb w5, [x4], #-1
        ldrsh x6, [x4, #2]!
        ldr x7, [sp, #-16]!
        str x8, [sp], #16
        ldrsb w9, [x4], #255
        str w10, [x4, #-256]!
    """, {"x1": "MEM+512", "x4": "MEM+1024"}),
    ("ldst_regoff", """
        ldr x0, [x1, x2, lsl #3]
        ldr w3, [x1, w4, uxtw #2]
        ldrb w5, [x1, x6]
        ldrsh x7, [x1, w8, sxtw #1]
        str x9, [x1, x10]
        strh w11, [x1, w12, uxtw]
        ldrsw x13, [x1, x14, sxtx #2]
        ldrb w15, [x1, w16, sxtw]
        prfm pldl1keep, [x1, x2]
    """, {"x1": "MEM+2048", "x2": ("r", 0, 60), "x4": ("hi", 0, 100), "x6": ("r", 0, 255),
          "x8": ("hi", -100, 100), "x10": ("r", 0, 200), "x12": ("hi", 0, 200),
          "x14": ("r", -50, 50), "x16": ("hi", -255, 255)}),
    ("ldst_literal", """
        ldr x0, DATA
        ldr w1, DATA+8
        ldrsw x2, DATA+12
        ldr d3, DATA
        ldr q4, DATA16
        ldr s5, DATA+4
        prfm pldl1keep, DATA
    """, {}),
    ("ldst_pair", """
        ldp x0, x2, [x1]
        ldp w3, w4, [x1, #-8]
        stp x5, x6, [x1, #16]
        stp w7, w8, [x1, #32]!
        ldp x9, x10, [x1], #-16
        ldpsw x11, x12, [x1, #8]
        stp x29, x30, [sp, #-32]!
        ldp x13, x14, [sp], #32
        stnp x15, x16, [x1, #64]
        ldnp x17, x19, [x1, #64]
        stp xzr, xzr, [x1, #-64]
    """, {"x1": "MEM+1024"}),
    ("ldst_fp", """
        ldr q0, [x1]
        ldr d1, [x1, #16]
        ldr s2, [x1, #20]
        ldr h3, [x1, #22]
        ldr b4, [x1, #23]
        str q5, [x1, #32]
        str d6, [x1, #48]
        str s7, [x1, #56]
        stp q8, q9, [x1, #64]
        ldp d10, d11, [x1, #96]
        ldp s12, s13, [x1, #-8]
        stp d14, d15, [sp, #-16]!
        ldp d16, d17, [sp], #16
        ldur q18, [x1, #-3]
        ldr q19, [x1, x2, lsl #4]
        str b20, [x1], #1
        ldr s21, [x1, #4]!
        str h22, [x1, #-2]!
        ldp q23, q24, [x1, #128]
        stur d25, [x1, #-77]
    """, {"x1": "MEM+1024", "x2": ("r", 0, 20)}),

    # ---- atomics and ordering ----
    ("exclusive", """
        ldxr x0, [x1]
        add x0, x0, #1
        stxr w2, x0, [x1]
        ldaxr w3, [x4]
        stlxr w5, w3, [x4]
        ldxrb w6, [x7]
        stxrb w8, w6, [x7]
        ldxrh w9, [x1]
        clrex
        stxrh w10, w9, [x1]
        stxr w11, x0, [x4]
    """, {"x1": "MEM+512", "x4": "MEM+600", "x7": "MEM+701"}),
    ("acquire_release", """
        ldar x0, [x1]
        ldarb w2, [x1]
        ldarh w3, [x1]
        stlr x4, [x5]
        stlrb w6, [x5]
        ldapr x7, [x5]
        ldaprb w8, [x1]
        ldaprh w9, [x1]
        stlrh w10, [x5]
        ldapr w11, [x1]
    """, {"x1": "MEM+512", "x5": "MEM+520"}),
    ("lse", """
        ldadd x0, x2, [x1]
        ldaddal w3, w4, [x1]
        ldclr x5, x6, [x1]
        ldeora w7, w8, [x1]
        ldsetl x9, x10, [x1]
        ldsmax x11, x12, [x1]
        ldsmin w13, w14, [x1]
        ldumax x15, x16, [x1]
        ldumin w17, w19, [x1]
        swp x20, x21, [x1]
        swpal w22, w23, [x1]
        ldaddb w24, w25, [x1]
        ldsmaxh w26, w27, [x1]
        stadd x29, [x1]
        ldsminab w30, w0, [x1]
        ldumaxh w3, w4, [x1]
    """, {"x1": "MEM+768"}),
    ("cas", """
        ldr x0, [x1]
        cas x0, x2, [x1]
        ldr x3, [x1]
        cas x4, x5, [x1]
        ldr x6, [x1]
        casa w8, w9, [x1]
        ldr w10, [x1]
        casal w10, w11, [x1]
        casb w12, w13, [x1]
        ldrh w14, [x1]
        caslh w14, w15, [x1]
        ldr x16, [x1]
    """, {"x1": "MEM+896"}),
    ("barriers_hints", """
        dmb ish
        dsb sy
        isb
        dmb ishld
        nop
        yield
        hint #34
        add x0, x1, x2
    """, {}),
    ("pac_identity", """
        paciasp
        autiasp
        pacibsp
        autibsp
        xpaclri
        pacia x0, x1
        autia x0, x1
        mov x2, x30
    """, {"x0": "MEM+16", "x30": "END"}),
    ("nzcv_sysreg", """
        msr nzcv, x1
        mrs x0, nzcv
        cset x2, eq
        cset x3, cs
        cset x4, mi
        cset x5, vs
    """, {}),
    ("dc_zva", """
        dc zva, x1
        dc cvac, x2
        dc civac, x2
        ic ivau, x2
    """, {"x1": "MEM+1000", "x2": "MEM+64"}),
]
