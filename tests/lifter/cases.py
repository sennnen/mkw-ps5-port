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

    # ---- floating point, scalar ----
    ("fp_arith_s", """
        fadd s0, s1, s2
        fsub s3, s4, s5
        fmul s6, s7, s8
        fdiv s9, s10, s11
        fnmul s12, s13, s14
        fmax s15, s16, s17
        fmin s18, s19, s20
        fmaxnm s21, s22, s23
        fminnm s24, s25, s26
        fadd s27, s1, s1
        fdiv s28, s2, s29
    """, {}),
    ("fp_arith_d", """
        fadd d0, d1, d2
        fsub d3, d4, d5
        fmul d6, d7, d8
        fdiv d9, d10, d11
        fnmul d12, d13, d14
        fmax d15, d16, d17
        fmin d18, d19, d20
        fmaxnm d21, d22, d23
        fminnm d24, d25, d26
        fsub d27, d28, d28
    """, {}),
    ("fp_fma", """
        fmadd s0, s1, s2, s3
        fmsub s4, s5, s6, s7
        fnmadd s8, s9, s10, s11
        fnmsub s12, s13, s14, s15
        fmadd d16, d17, d18, d19
        fmsub d20, d21, d22, d23
        fnmadd d24, d25, d26, d27
        fnmsub d28, d29, d30, d31
    """, {}),
    ("fp_unary", """
        fmov s0, s1
        fabs s2, s3
        fneg s4, s5
        fsqrt s6, s7
        fabs d8, d9
        fneg d10, d11
        fsqrt d12, d13
        frintn s14, s15
        frintp d16, d17
        frintm s18, s19
        frintz d20, d21
        frinta s22, s23
        frintx d24, d25
        frinti s26, s27
        frinta d28, d29
        fmov d30, d31
    """, {}),
    ("fp_convert_precision", """
        fcvt d0, s1
        fcvt s2, d3
        fcvt h4, s5
        fcvt s6, h7
        fcvt h8, d9
        fcvt d10, h11
        fcvt d12, s13
        fcvt s14, d15
    """, {}),
    ("fp_compare", """
        fcmp s1, s2
        mrs x0, nzcv
        fcmp d3, d4
        mrs x1, nzcv
        fcmp s5, #0.0
        mrs x2, nzcv
        fcmpe d6, #0.0
        mrs x3, nzcv
        fccmp s7, s8, #5, ne
        mrs x4, nzcv
        fccmpe d9, d10, #10, ge
        mrs x5, nzcv
        fcsel s11, s12, s13, mi
        fcsel d14, d15, d16, vc
        fcmp s17, s17
        mrs x6, nzcv
    """, {}),
    ("fp_to_int", """
        fcvtzs w0, s1
        fcvtzs x2, d3
        fcvtzu w4, d5
        fcvtzu x6, s7
        fcvtns w8, s9
        fcvtms x10, d11
        fcvtps w12, d13
        fcvtas x14, s15
        fcvtau w16, s17
        fcvtnu x19, d20
        fcvtmu w21, s22
        fcvtpu x23, s24
        fcvtzs w25, s26, #4
        fcvtzu x27, d29, #60
        fcvtzs x30, d31, #1
    """, {}),
    ("int_to_fp", """
        scvtf s0, w1
        scvtf d2, x3
        ucvtf s4, x5
        ucvtf d6, w7
        scvtf s8, x9
        ucvtf s10, w11
        scvtf d12, w13, #3
        ucvtf s14, x15, #64
        scvtf s16, x17, #20
    """, {}),
    ("fmov_general", """
        fmov w0, s1
        fmov x2, d3
        fmov s4, w5
        fmov d6, x7
        fmov x8, v9.d[1]
        fmov v10.d[1], x11
        fmov s12, wzr
        fmov h13, w14
        fmov w15, h16
    """, {}),
    ("fp_immediates", """
        fmov s0, #1.0
        fmov d1, #-0.125
        fmov s2, #31.0
        fmov d3, #0.1875
        movi d4, #0
        movi v5.2d, #0xff00ff00ff00ff00
        movi v6.4s, #0x7f, lsl #8
        movi v7.8b, #0xa5
        movi v8.16b, #0x01
        mvni v9.4s, #0x12, msl #16
        orr v10.4s, #0x80, lsl #24
        bic v11.8h, #0x0f
        fmov v12.4s, #-2.0
        fmov v13.2d, #0.5
        movi v14.2s, #0x40, msl #8
        mvni v15.4h, #0x3
    """, {}),
    ("simd_copy", """
        dup v0.4s, v1.s[2]
        dup v2.8b, v3.b[15]
        dup v4.2d, v5.d[1]
        dup v6.8h, w7
        dup v8.2d, x9
        mov v10.s[3], v11.s[0]
        mov v12.b[7], v13.b[2]
        mov v14.d[0], x15
        mov v16.h[5], w17
        umov w19, v20.b[9]
        umov w21, v22.h[3]
        mov w23, v24.s[1]
        mov x25, v26.d[1]
        smov w27, v29.b[1]
        smov x30, v0.h[7]
        smov x1, v2.s[3]
        mov s3, v4.s[3]
        mov d5, v6.d[1]
        mov h7, v8.h[6]
        mov b9, v10.b[13]
    """, {}),
    ("simd_scalar_cvt", """
        scvtf s0, s1
        ucvtf d2, d3
        fcvtzs s4, s5
        fcvtzu d6, d7
        fcvtns s8, s9
        fcvtms d10, d11
        fcvtps s12, s13
        fcvtas d14, d15
        fcvtnu s16, s17
        fcvtau d18, d19
    """, {}),
    ("fpcr_default_nan", """
        mrs x0, fpcr
        orr x1, x0, #0x2000000
        msr fpcr, x1
        fadd s2, s3, s4
        fmul d5, d6, d7
        fsqrt s8, s9
        fcvt d10, s11
        fmax s12, s13, s14
        mrs x2, fpcr
        msr fpcr, x0
    """, {}),
    ("fpcr_flush_to_zero", """
        mrs x0, fpcr
        orr x1, x0, #0x1000000
        msr fpcr, x1
        fmul s2, s3, s4
        fadd d5, d6, d7
        fmadd s8, s9, s10, s11
        fsub s12, s13, s14
        fmax s15, s16, s17
        fminnm d18, d19, d20
        fcvt d21, s22
        fcvt s23, d24
        fcvt h25, s26
        fcmp s27, #0.0
        mrs x3, nzcv
        fsqrt d28, d29
        fdiv s30, s31, s1
        mrs x2, fpcr
        msr fpcr, x0
    """, {}),
    ("fpcr_rounding_modes", """
        mrs x0, fpcr
        orr x1, x0, #0x400000
        msr fpcr, x1
        fadd s2, s3, s4
        fdiv d5, d6, d7
        scvtf s8, x9
        frinti s10, s11
        orr x1, x0, #0x800000
        msr fpcr, x1
        fmul s12, s13, s14
        fcvt s15, d16
        frintx d17, d18
        orr x1, x0, #0xc00000
        msr fpcr, x1
        fsub d19, d20, d21
        ucvtf d22, x23
        fmadd s24, s25, s26, s27
        msr fpcr, x0
    """, {}),
    # Tininess: (1 - 2^-24) * 2^-126 is exactly halfway below 2^-126 and rounds up to it. Arm FZ
    # tests tininess before rounding (flush to zero); the double case is the same at 2^-1022.
    ("fpcr_fz_tininess", """
        fmov s0, w1
        fmov s1, w2
        fmov d3, x4
        fmov d5, x6
        mrs x0, fpcr
        orr x7, x0, #0x1000000
        msr fpcr, x7
        fmul s2, s0, s1
        fmul d8, d3, d5
        fmadd s9, s0, s1, s10
        fnmul s11, s0, s1
        fdiv s12, s1, s13
        msr fpcr, x0
        fmul s14, s0, s1
        fmul d15, d3, d5
    """, {"x1": 0x3f7fffff, "x2": 0x00800000, "x4": 0x3fefffffffffffff, "x6": 0x0010000000000000}),
    # ---- NEON loads and stores (need valid addresses, so hand-written) ----
    ("neon_ld_multiple", """
        ld1 {v0.16b}, [x1]
        ld1 {v1.8h, v2.8h}, [x1], #32
        ld2 {v3.4s, v4.4s}, [x1]
        ld3 {v5.8b, v6.8b, v7.8b}, [x2]
        ld4 {v8.4s, v9.4s, v10.4s, v11.4s}, [x2], x3
        ld1 {v21.1d, v22.1d, v23.1d, v24.1d}, [x2]
        ld2 {v25.4h, v26.4h}, [x1], x3
        ld4 {v30.8b, v31.8b, v0.8b, v1.8b}, [x2]
        ld1 {v12.2s, v13.2s, v14.2s}, [sp]
    """, {"x1": "MEM+256", "x2": "MEM+600", "x3": ("r", 0, 64)}),
    ("neon_st_multiple", """
        st1 {v12.4s, v13.4s, v14.4s}, [x4]
        st2 {v15.8b, v16.8b}, [x4], #16
        st4 {v17.16b, v18.16b, v19.16b, v20.16b}, [x5]
        st3 {v25.4h, v26.4h, v27.4h}, [x5], x3
        st1 {v0.1d}, [x4], x3
        st2 {v31.2d, v0.2d}, [x5]
        st1 {v1.16b, v2.16b, v3.16b, v4.16b}, [x4], #64
    """, {"x4": "MEM+1200", "x5": "MEM+1800", "x3": ("r", 0, 48)}),
    ("neon_ldst_single", """
        ld1 {v0.s}[1], [x1]
        ld1 {v1.b}[15], [x1], #1
        ld2 {v2.h, v3.h}[5], [x2]
        ld3 {v4.d, v5.d, v6.d}[1], [x2], x3
        ld4 {v7.s, v8.s, v9.s, v10.s}[3], [x1]
        ld1r {v11.4s}, [x1]
        ld2r {v12.8b, v13.8b}, [x2], #2
        ld3r {v14.4h, v15.4h, v16.4h}, [x1]
        ld4r {v17.2d, v18.2d, v19.2d, v20.2d}, [x2]
        st1 {v20.d}[1], [x4]
        st2 {v21.b, v22.b}[7], [x4], #2
        st4 {v23.h, v24.h, v25.h, v26.h}[2], [x5]
        st3 {v27.s, v28.s, v29.s}[0], [x5], x3
        ld1 {v31.h}[0], [x2]
        ld2 {v31.s, v0.s}[2], [x1]
    """, {"x1": "MEM+256", "x2": "MEM+600", "x4": "MEM+1200", "x5": "MEM+1800", "x3": ("r", 0, 40)}),
    ("neon_tbl_ext", """
        movi v31.16b, #0x3f
        and v2.16b, v2.16b, v31.16b
        and v6.16b, v6.16b, v31.16b
        and v11.16b, v11.16b, v31.16b
        and v13.16b, v13.16b, v31.16b
        tbl v0.16b, {v1.16b}, v2.16b
        tbl v3.8b, {v4.16b, v5.16b}, v6.8b
        tbx v7.16b, {v8.16b, v9.16b, v10.16b}, v11.16b
        tbx v12.8b, {v30.16b, v31.16b, v0.16b, v1.16b}, v13.8b
        ext v14.16b, v15.16b, v16.16b, #3
        ext v17.8b, v18.8b, v19.8b, #7
        ext v20.16b, v21.16b, v21.16b, #8
    """, {}),
    ("neon_float_mix", """
        fmul v0.4s, v1.4s, v2.4s
        fadd v3.2d, v4.2d, v5.2d
        fmla v6.4s, v7.4s, v8.s[2]
        fmls v9.2d, v10.2d, v11.d[1]
        fmul s12, s13, v14.s[3]
        fmla s15, s16, v17.s[1]
        faddp v18.4s, v19.4s, v20.4s
        faddp s21, v22.2s
        fmaxv s23, v24.4s
        fminnmv s25, v26.4s
        frecpe v27.4s, v28.4s
        frsqrte v29.2d, v30.2d
        frecps v31.4s, v0.4s, v1.4s
        frsqrts d2, d3, d4
        fcvtzs v5.4s, v6.4s
        scvtf v7.2d, v8.2d
        fcvtn v9.4h, v10.4s
        fcvtn2 v11.4s, v12.2d
        fcvtl v13.2d, v14.2s
        fcvtl2 v15.4s, v16.8h
        fabd s17, s18, s19
        fcmgt v20.4s, v21.4s, #0.0
    """, {}),
    ("neon_int_mix", """
        add v0.4s, v1.4s, v2.4s
        mul v3.8h, v4.8h, v5.h[3]
        sqrdmulh v6.4s, v7.4s, v8.4s
        smull v9.2d, v10.2s, v11.s[1]
        umlal2 v12.4s, v13.8h, v14.8h
        sshll v15.4s, v16.4h, #3
        ushll2 v17.2d, v18.4s, #0
        shrn v19.8b, v20.8h, #4
        sqrshrn2 v21.8h, v22.4s, #7
        sqxtn v23.4h, v24.4s
        uzp1 v25.16b, v26.16b, v27.16b
        trn2 v28.8h, v29.8h, v30.8h
        zip1 v31.4s, v0.4s, v1.4s
        addv s2, v3.4s
        umaxv b4, v5.16b
        uaddlv h6, v7.16b
        cnt v8.16b, v9.16b
        rev64 v10.8h, v11.8h
        bsl v12.16b, v13.16b, v14.16b
        bit v15.8b, v16.8b, v17.8b
        sri v18.4s, v19.4s, #13
        sli d20, d21, #40
        ushl v22.2d, v23.2d, v24.2d
        sqadd b25, b26, b27
    """, {}),
    ("crc32", """
        crc32b w0, w1, w2
        crc32h w3, w4, w5
        crc32w w6, w7, w8
        crc32x w9, w10, x11
        crc32cb w12, w13, w14
        crc32ch w15, w16, w17
        crc32cw w19, w20, w21
        crc32cx w22, w23, x24
    """, {}),
    ("casp", """
        ldp x0, x1, [x20]
        casp x0, x1, x2, x3, [x20]
        ldp x4, x5, [x20]
        caspal x6, x7, x8, x9, [x20]
        ldp x10, x11, [x20]
        ldp w12, w13, [x21]
        caspa w12, w13, w14, w15, [x21]
        ldp w16, w17, [x21]
        caspl w22, w23, w24, w25, [x21]
        ldp x26, x27, [x20]
    """, {"x20": "MEM+1024", "x21": "MEM+2048"}),
]

