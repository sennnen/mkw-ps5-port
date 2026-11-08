// Advanced SIMD (NEON) decode and C emission. Included inside the Lifter class (lift.cpp).
// Encodings: Arm ARM C4.1.69 onwards (AdvSIMD three same, two-register misc, across lanes,
// permute, extract, table lookup, three different, shift by immediate, vector x indexed element,
// scalar forms, load/store multiple and single structures). Semantics: the matching pseudocode.

static const char *ut_(unsigned es) { switch (es) { case 1: return "uint8_t"; case 2: return "uint16_t"; case 4: return "uint32_t"; default: return "uint64_t"; } }
static const char *st_(unsigned es) { switch (es) { case 1: return "int8_t"; case 2: return "int16_t"; case 4: return "int32_t"; default: return "int64_t"; } }
static std::string ones_(unsigned es) { return std::format("({})~({})0", ut_(es), ut_(es)); }

// Lane loop over `bytes` bytes of result: a = Vn, b = Vm, d = Vd as element type t, r as rt.
// `pair` adds p[] = lanes of Vn followed by lanes of Vm (pairwise operations).
std::string lanes(unsigned bytes, unsigned es, const char *t, const char *rt, unsigned rd, unsigned rn, int rm,
                  const std::string &expr, bool pair = false) {
    unsigned L = bytes / es, N = 16 / es;
    std::string s = std::format("{{ {0} a[{1}], b[{1}] = {{0}}, d[{1}]; {2} r[{1}]; memcpy(a, {3}, 16); ", t, N, rt, V(rn));
    if (rm >= 0) s += std::format("memcpy(b, {}, 16); ", V(rm));
    s += std::format("memcpy(d, {}, 16); (void)b; (void)d; ", V(rd));
    if (pair) s += std::format("{0} p[{1}]; memcpy(p, a, {2}); memcpy(p + {3}, b, {2}); ", t, 2 * N, bytes, L);
    s += std::format("for (int i = 0; i < {}; i++) r[i] = ({})({}); vst(c, {}, r, {}); }}", L, rt, expr, rd, bytes);
    return s;
}

// ---------------------------------------------------------------- three same (vector)
bool v_three_same(uint32_t w) {
    unsigned Q = bit(w, 30), U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 15, 11);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16), bytes = Q ? 16 : 8;
    if (opc >= 0b11000) return v_three_same_fp(w, false);
    unsigned es = 1u << size;
    const char *u = ut_(es), *s = st_(es);
    if (opc == 0b00011) {  // logical, on whole 64-bit lanes
        static const char *nm[2][4] = {{"and", "bic", "orr", "orn"}, {"eor", "bsl", "bit", "bif"}};
        static const char *ex[2][4] = {{"a[i] & b[i]", "a[i] & ~b[i]", "a[i] | b[i]", "a[i] | ~b[i]"},
                                       {"a[i] ^ b[i]", "b[i] ^ ((b[i] ^ a[i]) & d[i])", "d[i] ^ ((d[i] ^ a[i]) & b[i])", "d[i] ^ ((d[i] ^ a[i]) & ~b[i])"}};
        mnem_ = std::format("{} (vector)", nm[U][size]);
        body_ = lanes(bytes, 8, "uint64_t", "uint64_t", rd, rn, rm, ex[U][size]);
        return true;
    }
    if (size == 3 && !Q) return false;
    // Element size 64 is reserved for the halving adds/subtracts, min/max, absolute difference,
    // multiplies and pairwise min/max (SQADD, SQSUB, shifts, compares, ADD/SUB, ADDP allow it).
    bool no64 = opc == 0b00000 || opc == 0b00010 || opc == 0b00100 || (opc >= 0b01100 && opc <= 0b01111) ||
                opc == 0b10010 || opc == 0b10011 || opc == 0b10100 || opc == 0b10101 || opc == 0b10110;
    if (no64 && size == 3) return false;
    std::string sa = std::format("({}){}a[i]", "__int128", U ? "" : std::format("({})", s));
    std::string sb = std::format("({}){}b[i]", "__int128", U ? "" : std::format("({})", s));
    std::string e;
    const char *sg = U ? "u" : "s";
    switch (opc) {
    case 0b00000: mnem_ = std::format("{}hadd", sg); e = std::format("({} + {}) >> 1", sa, sb); break;
    case 0b00001: mnem_ = std::format("{}qadd", U ? "uq" : "sq"); e = std::format("sat_{}({} + {}, {})", sg, sa, sb, es); break;
    case 0b00010: mnem_ = std::format("{}rhadd", sg); e = std::format("({} + {} + 1) >> 1", sa, sb); break;
    case 0b00100: mnem_ = std::format("{}hsub", sg); e = std::format("({} - {}) >> 1", sa, sb); break;
    case 0b00101: mnem_ = std::format("{}qsub", U ? "uq" : "sq"); e = std::format("sat_{}({} - {}, {})", sg, sa, sb, es); break;
    case 0b00110: mnem_ = U ? "cmhi" : "cmgt"; e = std::format("{} > {} ? {} : 0", sa, sb, ones_(es)); break;
    case 0b00111: mnem_ = U ? "cmhs" : "cmge"; e = std::format("{} >= {} ? {} : 0", sa, sb, ones_(es)); break;
    case 0b01000: mnem_ = std::format("{}shl", sg); e = std::format("neon_shl(a[i], b[i], {}, {}, 0, 0)", es, (int)!U); break;
    case 0b01001: mnem_ = std::format("{}qshl", sg); e = std::format("neon_shl(a[i], b[i], {}, {}, 0, 1)", es, (int)!U); break;
    case 0b01010: mnem_ = std::format("{}rshl", sg); e = std::format("neon_shl(a[i], b[i], {}, {}, 1, 0)", es, (int)!U); break;
    case 0b01011: mnem_ = std::format("{}qrshl", sg); e = std::format("neon_shl(a[i], b[i], {}, {}, 1, 1)", es, (int)!U); break;
    case 0b01100: mnem_ = std::format("{}max", sg); e = std::format("{} > {} ? a[i] : b[i]", sa, sb); break;
    case 0b01101: mnem_ = std::format("{}min", sg); e = std::format("{} < {} ? a[i] : b[i]", sa, sb); break;
    case 0b01110: mnem_ = std::format("{}abd", sg); e = std::format("{0} > {1} ? {0} - {1} : {1} - {0}", sa, sb); break;
    case 0b01111: mnem_ = std::format("{}aba", sg); e = std::format("d[i] + ({0} > {1} ? {0} - {1} : {1} - {0})", sa, sb); break;
    case 0b10000: mnem_ = U ? "sub (vector)" : "add (vector)"; e = U ? "(uint64_t)a[i] - b[i]" : "(uint64_t)a[i] + b[i]"; break;
    case 0b10001: mnem_ = U ? "cmeq" : "cmtst"; e = U ? std::format("a[i] == b[i] ? {} : 0", ones_(es)) : std::format("(a[i] & b[i]) ? {} : 0", ones_(es)); break;
    case 0b10010: mnem_ = U ? "mls (vector)" : "mla (vector)"; e = std::format("(uint64_t)d[i] {} (uint64_t)a[i] * b[i]", U ? "-" : "+"); break;
    case 0b10011:
        if (U) { if (size) return false; mnem_ = "pmul"; e = "pmul64_lo(a[i], b[i], 0)"; }
        else { mnem_ = "mul (vector)"; e = "(uint64_t)a[i] * b[i]"; }
        break;
    case 0b10100: mnem_ = std::format("{}maxp", sg); e = std::format("({0})p[2*i] > ({0})p[2*i+1] ? p[2*i] : p[2*i+1]", U ? u : s);
        body_ = lanes(bytes, es, u, u, rd, rn, rm, e, true); return true;
    case 0b10101: mnem_ = std::format("{}minp", sg); e = std::format("({0})p[2*i] < ({0})p[2*i+1] ? p[2*i] : p[2*i+1]", U ? u : s);
        body_ = lanes(bytes, es, u, u, rd, rn, rm, e, true); return true;
    case 0b10110:
        if (size == 0) return false;
        mnem_ = U ? "sqrdmulh (vector)" : "sqdmulh (vector)"; e = std::format("neon_sqdmulh(a[i], b[i], {}, {})", es, U); break;
    case 0b10111:
        if (U) return false;
        mnem_ = "addp (vector)"; body_ = lanes(bytes, es, u, u, rd, rn, rm, "(uint64_t)p[2*i] + p[2*i+1]", true); return true;
    default: return false;
    }
    body_ = lanes(bytes, es, u, u, rd, rn, rm, e);
    return true;
}

// Floating-point three same, vector or scalar.
bool v_three_same_fp(uint32_t w, bool scalar) {
    unsigned Q = bit(w, 30), U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 15, 11);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    unsigned a = size >> 1, sz = size & 1;
    if (!scalar && sz && !Q) return false;
    unsigned es = sz ? 8 : 4, bytes = scalar ? es : (Q ? 16 : 8);
    const char *T = sz ? "double" : "float", *B = sz ? "64" : "32", *RT = sz ? "uint64_t" : "uint32_t";
    std::string on = ones_(es), e;
    bool pair = false;
    auto bin = [&](const char *op) { return std::format("fp_{}_{}(c, a[i], b[i])", op, B); };
    auto pbin = [&](const char *op) { pair = true; return std::format("fp_{}_{}(c, p[2*i], p[2*i+1])", op, B); };
    unsigned key = (U << 6) | (opc << 1) | a;
    switch (key) {
    case (0 << 6) | (0b11000 << 1) | 0: mnem_ = "fmaxnm"; e = bin("maxnm"); break;
    case (0 << 6) | (0b11000 << 1) | 1: mnem_ = "fminnm"; e = bin("minnm"); break;
    case (0 << 6) | (0b11001 << 1) | 0: mnem_ = "fmla"; e = std::format("fp_fma_{}(c, d[i], a[i], b[i])", B); break;
    case (0 << 6) | (0b11001 << 1) | 1: mnem_ = "fmls"; e = std::format("fp_fma_{0}(c, d[i], fp_neg_{0}(a[i]), b[i])", B); break;
    case (0 << 6) | (0b11010 << 1) | 0: mnem_ = "fadd"; e = bin("add"); break;
    case (0 << 6) | (0b11010 << 1) | 1: mnem_ = "fsub"; e = bin("sub"); break;
    case (0 << 6) | (0b11011 << 1) | 0: mnem_ = "fmulx"; e = bin("mulx"); break;
    case (0 << 6) | (0b11100 << 1) | 0: mnem_ = "fcmeq"; e = std::format("a[i] == b[i] ? {} : 0", on); break;
    case (0 << 6) | (0b11110 << 1) | 0: mnem_ = "fmax"; e = bin("max"); break;
    case (0 << 6) | (0b11110 << 1) | 1: mnem_ = "fmin"; e = bin("min"); break;
    case (0 << 6) | (0b11111 << 1) | 0: mnem_ = "frecps"; e = bin("recps"); break;
    case (0 << 6) | (0b11111 << 1) | 1: mnem_ = "frsqrts"; e = bin("rsqrts"); break;
    case (1 << 6) | (0b11000 << 1) | 0: if (scalar) return false; mnem_ = "fmaxnmp"; e = pbin("maxnm"); break;
    case (1 << 6) | (0b11000 << 1) | 1: if (scalar) return false; mnem_ = "fminnmp"; e = pbin("minnm"); break;
    case (1 << 6) | (0b11010 << 1) | 0: if (scalar) return false; mnem_ = "faddp"; e = pbin("add"); break;
    case (1 << 6) | (0b11010 << 1) | 1: mnem_ = "fabd"; e = std::format("fp_sub_{}(c, a[i], b[i]) & ~((({})1) << {})", B, RT, sz ? 63 : 31); break;
    case (1 << 6) | (0b11011 << 1) | 0: if (scalar) return false; mnem_ = "fmul (vector)"; e = bin("mul"); break;
    case (1 << 6) | (0b11100 << 1) | 0: mnem_ = "fcmge"; e = std::format("a[i] >= b[i] ? {} : 0", on); break;
    case (1 << 6) | (0b11100 << 1) | 1: mnem_ = "fcmgt"; e = std::format("a[i] > b[i] ? {} : 0", on); break;
    case (1 << 6) | (0b11101 << 1) | 0: mnem_ = "facge"; e = std::format("fabs{}(a[i]) >= fabs{}(b[i]) ? {} : 0", sz ? "" : "f", sz ? "" : "f", on); break;
    case (1 << 6) | (0b11101 << 1) | 1: mnem_ = "facgt"; e = std::format("fabs{}(a[i]) > fabs{}(b[i]) ? {} : 0", sz ? "" : "f", sz ? "" : "f", on); break;
    case (1 << 6) | (0b11110 << 1) | 0: if (scalar) return false; mnem_ = "fmaxp"; e = pbin("max"); break;
    case (1 << 6) | (0b11110 << 1) | 1: if (scalar) return false; mnem_ = "fminp"; e = pbin("min"); break;
    case (1 << 6) | (0b11111 << 1) | 0: if (scalar) return false; mnem_ = "fdiv (vector)"; e = bin("div"); break;
    default: return false;
    }
    if (scalar && (key == ((0 << 6) | (0b11000 << 1) | 0) || key == ((0 << 6) | (0b11000 << 1) | 1) ||
                   key == ((0 << 6) | (0b11001 << 1) | 0) || key == ((0 << 6) | (0b11001 << 1) | 1) ||
                   key == ((0 << 6) | (0b11010 << 1) | 0) || key == ((0 << 6) | (0b11010 << 1) | 1) ||
                   key == ((0 << 6) | (0b11110 << 1) | 0) || key == ((0 << 6) | (0b11110 << 1) | 1)))
        return false;  // these exist only as vector forms (scalar ones are the FP data-processing class)
    body_ = lanes(bytes, es, T, RT, rd, rn, rm, e, pair);
    return true;
}

// ---------------------------------------------------------------- two-register misc (vector)
bool v_two_misc(uint32_t w) {
    unsigned Q = bit(w, 30), U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 16, 12);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), bytes = Q ? 16 : 8;
    unsigned es = 1u << size;
    const char *u = ut_(es), *s = st_(es);
    std::string e;
    // Floating-point group: opcodes 01100-01111 with size<1> = 1, and 10110-11111.
    bool fpop = (opc >= 0b01100 && opc <= 0b01111 && (size & 2)) || opc >= 0b10110;
    if (fpop && !(opc == 0b11100 && (size & 2)) && !(opc == 0b10110 || opc == 0b10111)) return v_two_misc_fp(w, false);
    switch ((U << 5) | opc) {
    case (0 << 5) | 0b00000: if (size == 3) return false; mnem_ = "rev64"; return v_rev(Q, es, 8, rd, rn);
    case (1 << 5) | 0b00000: if (size >= 2) return false; mnem_ = "rev32"; return v_rev(Q, es, 4, rd, rn);
    case (0 << 5) | 0b00001: if (size >= 1) return false; mnem_ = "rev16 (vector)"; return v_rev(Q, es, 2, rd, rn);
    case (0 << 5) | 0b00010: case (1 << 5) | 0b00010: case (0 << 5) | 0b00110: case (1 << 5) | 0b00110: {  // [SU]ADDLP, [SU]ADALP
        if (size == 3) return false;
        bool acc = opc == 0b00110;
        mnem_ = std::format("{}{}", U ? "u" : "s", acc ? "adalp" : "addlp");
        std::string x = U ? "(uint64_t)" : std::format("(uint64_t)(int64_t)({})", s);
        body_ = std::format("{{ {0} a[{1}]; {2} r[{3}], d[{3}]; memcpy(a, {4}, 16); memcpy(d, {5}, 16); for (int i = 0; i < {6}; i++) r[i] = ({2})({7}{8}a[2*i] + {8}a[2*i+1]); vst(c, {9}, r, {10}); }}",
                            u, 16 / es, ut_(2 * es), 8 / es, V(rn), V(rd), bytes / (2 * es), acc ? "d[i] + " : "", x, rd, bytes);
        return true;
    }
    case (0 << 5) | 0b00100: if (size == 3) return false; mnem_ = "cls (vector)";
        // Sign-extending to 64 bits adds (64 - element bits) sign bits, which are subtracted.
        e = std::format("({0} == 8 ? cls64((uint64_t)a[i]) : (cls64((uint64_t)(int64_t)({1})a[i]) - {2}))", es, s, 64 - 8 * es);
        break;
    case (1 << 5) | 0b00100: if (size == 3) return false; mnem_ = "clz (vector)"; e = std::format("clz64((uint64_t)a[i]) - {}", 64 - 8 * es); break;
    case (0 << 5) | 0b00101: if (size) return false; mnem_ = "cnt"; e = "__builtin_popcount(a[i])"; break;
    case (1 << 5) | 0b00101:
        if (size == 0) { mnem_ = "not"; e = "~a[i]"; }
        else if (size == 1) { mnem_ = "rbit (vector)"; es = 1; u = ut_(1); e = "rbit32(a[i]) >> 24"; }
        else return false;
        break;
    case (0 << 5) | 0b01000: mnem_ = "cmgt (zero)"; e = std::format("({})a[i] > 0 ? {} : 0", s, ones_(es)); break;
    case (1 << 5) | 0b01000: mnem_ = "cmge (zero)"; e = std::format("({})a[i] >= 0 ? {} : 0", s, ones_(es)); break;
    case (0 << 5) | 0b01001: mnem_ = "cmeq (zero)"; e = std::format("a[i] == 0 ? {} : 0", ones_(es)); break;
    case (1 << 5) | 0b01001: mnem_ = "cmle (zero)"; e = std::format("({})a[i] <= 0 ? {} : 0", s, ones_(es)); break;
    case (0 << 5) | 0b01010: mnem_ = "cmlt (zero)"; e = std::format("({})a[i] < 0 ? {} : 0", s, ones_(es)); break;
    case (0 << 5) | 0b01011: mnem_ = "abs (vector)"; e = std::format("({})a[i] < 0 ? 0 - (uint64_t)a[i] : a[i]", s); break;
    case (1 << 5) | 0b01011: mnem_ = "neg (vector)"; e = "0 - (uint64_t)a[i]"; break;
    case (0 << 5) | 0b00111: mnem_ = "sqabs"; e = std::format("sat_s(({0})a[i] < 0 ? -(__int128)({0})a[i] : (__int128)({0})a[i], {1})", s, es); break;
    case (1 << 5) | 0b00111: mnem_ = "sqneg"; e = std::format("sat_s(-(__int128)({})a[i], {})", s, es); break;
    case (0 << 5) | 0b10010: case (0 << 5) | 0b10100: case (1 << 5) | 0b10100: case (1 << 5) | 0b10010: {  // XTN, SQXTN, UQXTN, SQXTUN
        if (size == 3) return false;
        static const char *nm[4] = {"xtn", "sqxtn", "uqxtn", "sqxtun"};
        int k = opc == 0b10010 ? (U ? 3 : 0) : (U ? 2 : 1);
        mnem_ = nm[k];
        const char *ws_ = st_(2 * es), *wu = ut_(2 * es);
        std::string x = k == 0 ? "a[i]" : k == 1 ? std::format("sat_s(({})a[i], {})", ws_, es) : k == 2 ? std::format("sat_u(a[i], {})", es) : std::format("sat_u(({})a[i], {})", ws_, es);
        return v_narrow(Q, es, wu, rd, rn, x);
    }
    case (1 << 5) | 0b10011: {  // SHLL
        if (size == 3) return false;
        mnem_ = "shll";
        body_ = std::format("{{ {0} a[{1}]; {2} r[{3}]; memcpy(a, {4} + {5}, 8); for (int i = 0; i < {3}; i++) r[i] = ({2})((uint64_t)a[i] << {6}); vst(c, {7}, r, 16); }}",
                            u, 8 / es, ut_(2 * es), 8 / es, V(rn), Q ? 8 : 0, 8 * es, rd);
        return true;
    }
    case (0 << 5) | 0b10110: case (0 << 5) | 0b10111: {  // FCVTN, FCVTL
        unsigned sz = size & 1;
        if (size & 2) return false;
        if (opc == 0b10110) {
            mnem_ = "fcvtn";
            std::string x = sz ? "fp_cvt_d2s(c, a[i])" : "fp_s2h(c, a[i])";
            return v_narrow(Q, sz ? 4 : 2, sz ? "double" : "float", rd, rn, x, sz ? "uint32_t" : "uint16_t");
        }
        mnem_ = "fcvtl";
        if (sz) body_ = std::format("{{ float a[2]; uint64_t r[2]; memcpy(a, {} + {}, 8); for (int i = 0; i < 2; i++) r[i] = fp_cvt_s2d(c, a[i]); vst(c, {}, r, 16); }}", V(rn), Q ? 8 : 0, rd);
        else body_ = std::format("{{ uint16_t a[4]; uint32_t r[4]; memcpy(a, {} + {}, 8); for (int i = 0; i < 4; i++) r[i] = fp_h2s(c, a[i]); vst(c, {}, r, 16); }}", V(rn), Q ? 8 : 0, rd);
        return true;
    }
    default: return false;
    }
    if (size == 3 && !Q) return false;
    body_ = lanes(bytes, es, u, u, rd, rn, -1, e);
    return true;
}

bool v_rev(unsigned Q, unsigned es, unsigned container, unsigned rd, unsigned rn) {
    // Reverse elements of size es within each container of `container` bytes.
    body_ = std::format("{{ uint8_t a[16], r[16]; memcpy(a, {}, 16); for (int i = 0; i < {}; i++) {{ int cb = i / {} * {}, k = (i % {}) / {}, off = i % {}; r[i] = a[cb + ({} - 1 - k) * {} + off]; }} vst(c, {}, r, {}); }}",
                        V(rn), Q ? 16 : 8, container, container, container, es, es, container / es, es, rd, Q ? 16 : 8);
    return true;
}

// Narrowing result: lanes of the source (element type `src`) map to es-byte results written to the
// lower half (Q = 0, upper cleared) or the upper half (Q = 1, lower kept).
bool v_narrow(unsigned Q, unsigned es, const char *src, unsigned rd, unsigned rn, const std::string &x, const char *rt = nullptr) {
    unsigned L = 8 / es;
    const char *r = rt ? rt : ut_(es);
    body_ = std::format("{{ {0} a[{1}]; {2} r[{1}]; memcpy(a, {3}, 16); for (int i = 0; i < {1}; i++) r[i] = ({2})({4}); ", src, L, r, V(rn), x);
    if (Q) body_ += std::format("memcpy({} + 8, r, 8); }}", V(rd));
    else body_ += std::format("vst(c, {}, r, 8); }}", rd);
    return true;
}

// Floating-point two-register misc, vector or scalar (size<1> = a, size<0> = sz).
bool v_two_misc_fp(uint32_t w, bool scalar) {
    unsigned Q = bit(w, 30), U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 16, 12);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    unsigned a = size >> 1, sz = size & 1;
    if (!scalar && sz && !Q) return false;
    unsigned es = sz ? 8 : 4, bytes = scalar ? es : (Q ? 16 : 8);
    const char *T = sz ? "double" : "float", *B = sz ? "64" : "32", *RT = sz ? "uint64_t" : "uint32_t";
    std::string on = ones_(es), e, z = sz ? "0.0" : "0.0f";
    unsigned key = (U << 6) | (opc << 1) | a;
    auto cvt = [&](int rm, bool uns) {
        return std::format("({})fp_to_{}{}((double)a[i], {}, 0)", RT, uns ? "u" : "s", sz ? "64" : "32", rm);
    };
    switch (key) {
    case (0 << 6) | (0b01100 << 1) | 1: mnem_ = "fcmgt (zero)"; e = std::format("a[i] > {} ? {} : 0", z, on); break;
    case (1 << 6) | (0b01100 << 1) | 1: mnem_ = "fcmge (zero)"; e = std::format("a[i] >= {} ? {} : 0", z, on); break;
    case (0 << 6) | (0b01101 << 1) | 1: mnem_ = "fcmeq (zero)"; e = std::format("a[i] == {} ? {} : 0", z, on); break;
    case (1 << 6) | (0b01101 << 1) | 1: mnem_ = "fcmle (zero)"; e = std::format("a[i] <= {} ? {} : 0", z, on); break;
    case (0 << 6) | (0b01110 << 1) | 1: mnem_ = "fcmlt (zero)"; e = std::format("a[i] < {} ? {} : 0", z, on); break;
    case (0 << 6) | (0b01111 << 1) | 1: if (scalar) return false; mnem_ = "fabs (vector)"; e = std::format("fp_absb_{}(a[i])", B); break;
    case (1 << 6) | (0b01111 << 1) | 1: if (scalar) return false; mnem_ = "fneg (vector)"; e = std::format("fp_negb_{}(a[i])", B); break;
    case (1 << 6) | (0b11111 << 1) | 1: if (scalar) return false; mnem_ = "fsqrt (vector)"; e = std::format("fp_sqrt_{}(c, a[i])", B); break;
    case (0 << 6) | (0b11000 << 1) | 0: if (scalar) return false; mnem_ = "frintn (vector)"; e = std::format("fp_rint_{}(c, a[i], 0)", B); break;
    case (0 << 6) | (0b11000 << 1) | 1: if (scalar) return false; mnem_ = "frintp (vector)"; e = std::format("fp_rint_{}(c, a[i], 1)", B); break;
    case (0 << 6) | (0b11001 << 1) | 0: if (scalar) return false; mnem_ = "frintm (vector)"; e = std::format("fp_rint_{}(c, a[i], 2)", B); break;
    case (0 << 6) | (0b11001 << 1) | 1: if (scalar) return false; mnem_ = "frintz (vector)"; e = std::format("fp_rint_{}(c, a[i], 3)", B); break;
    case (1 << 6) | (0b11000 << 1) | 0: if (scalar) return false; mnem_ = "frinta (vector)"; e = std::format("fp_rint_{}(c, a[i], 4)", B); break;
    case (1 << 6) | (0b11001 << 1) | 0: if (scalar) return false; mnem_ = "frintx (vector)"; e = std::format("fp_rint_{}(c, a[i], 5)", B); break;
    case (1 << 6) | (0b11001 << 1) | 1: if (scalar) return false; mnem_ = "frinti (vector)"; e = std::format("fp_rint_{}(c, a[i], 5)", B); break;
    case (0 << 6) | (0b11010 << 1) | 0: case (1 << 6) | (0b11010 << 1) | 0: mnem_ = "fcvtn[su] (vector)"; e = cvt(0, U); break;
    case (0 << 6) | (0b11010 << 1) | 1: case (1 << 6) | (0b11010 << 1) | 1: mnem_ = "fcvtp[su] (vector)"; e = cvt(1, U); break;
    case (0 << 6) | (0b11011 << 1) | 0: case (1 << 6) | (0b11011 << 1) | 0: mnem_ = "fcvtm[su] (vector)"; e = cvt(2, U); break;
    case (0 << 6) | (0b11011 << 1) | 1: case (1 << 6) | (0b11011 << 1) | 1: mnem_ = "fcvtz[su] (vector)"; e = cvt(3, U); break;
    case (0 << 6) | (0b11100 << 1) | 0: case (1 << 6) | (0b11100 << 1) | 0: mnem_ = "fcvta[su] (vector)"; e = cvt(4, U); break;
    case (0 << 6) | (0b11101 << 1) | 0: case (1 << 6) | (0b11101 << 1) | 0: {
        mnem_ = U ? "ucvtf (vector)" : "scvtf (vector)";
        std::string i = U ? "x" : std::format("({})x", sz ? "int64_t" : "int32_t");
        body_ = std::format("{{ {0} a[{1}]; {0} r[{1}]; memcpy(a, {2}, 16); for (int k = 0; k < {3}; k++) {{ {0} x = a[k]; {4} f = ({4}){5}; memcpy(&r[k], &f, {6}); }} vst(c, {7}, r, {8}); }}",
                            RT, 16 / es, V(rn), bytes / es, T, i, es, rd, bytes);
        return true;
    }
    case (0 << 6) | (0b11101 << 1) | 1: mnem_ = "frecpe"; e = std::format("fp_recpe_{}(c, a[i])", B); break;
    case (1 << 6) | (0b11101 << 1) | 1: mnem_ = "frsqrte"; e = std::format("fp_rsqrte_{}(c, a[i])", B); break;
    default: return false;
    }
    body_ = lanes(bytes, es, T, RT, rd, rn, -1, e);
    return true;
}

// ---------------------------------------------------------------- across lanes
bool v_across(uint32_t w) {
    unsigned Q = bit(w, 30), U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 16, 12);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), bytes = Q ? 16 : 8;
    if (U && (opc == 0b01100 || opc == 0b01111)) {  // FMAXNMV, FMINNMV, FMAXV, FMINV (single, Q=1)
        if ((size & 1) || !Q) return false;
        bool mn = size & 2;
        const char *f = opc == 0b01100 ? (mn ? "minnmv" : "maxnmv") : (mn ? "minv" : "maxv");
        mnem_ = std::format("f{}", f);
        body_ = std::format("{{ float a[4]; memcpy(a, {}, 16); uint32_t r = fp_{}_32(c, a, 4); vst(c, {}, &r, 4); }}", V(rn), f, rd);
        return true;
    }
    if (size == 3 || (size == 2 && !Q)) return false;
    unsigned es = 1u << size, L = bytes / es;
    const char *u = ut_(es), *s = st_(es);
    std::string init, step, out_t = u;
    unsigned out_es = es;
    switch ((U << 5) | opc) {
    case (0 << 5) | 0b00011: case (1 << 5) | 0b00011:
        mnem_ = U ? "uaddlv" : "saddlv"; out_es = 2 * es; out_t = ut_(2 * es);
        init = "0"; step = U ? "acc += a[i];" : std::format("acc += (int64_t)({})a[i];", s); break;
    case (0 << 5) | 0b01010: mnem_ = "smaxv"; init = "a[0]"; step = std::format("if (({0})a[i] > ({0})acc) acc = a[i];", s); break;
    case (1 << 5) | 0b01010: mnem_ = "umaxv"; init = "a[0]"; step = std::format("if (a[i] > ({})acc) acc = a[i];", u); break;
    case (0 << 5) | 0b11010: mnem_ = "sminv"; init = "a[0]"; step = std::format("if (({0})a[i] < ({0})acc) acc = a[i];", s); break;
    case (1 << 5) | 0b11010: mnem_ = "uminv"; init = "a[0]"; step = std::format("if (a[i] < ({})acc) acc = a[i];", u); break;
    case (0 << 5) | 0b11011: mnem_ = "addv"; init = "0"; step = "acc += a[i];"; break;
    default: return false;
    }
    body_ = std::format("{{ {0} a[{1}]; memcpy(a, {2}, 16); uint64_t acc = {3}; for (int i = 0; i < {4}; i++) {{ {5} }} {6} r = ({6})acc; vst(c, {7}, &r, {8}); }}",
                        u, 16 / es, V(rn), init, L, step, out_t, rd, out_es);
    return true;
}

// ---------------------------------------------------------------- permute, extract, table
bool v_permute(uint32_t w) {
    unsigned Q = bit(w, 30), size = bits(w, 23, 22), opc = bits(w, 14, 12);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    if (size == 3 && !Q) return false;
    unsigned es = 1u << size, L = (Q ? 16 : 8) / es;
    const char *u = ut_(es);
    std::string e;
    switch (opc) {
    case 1: mnem_ = "uzp1"; e = "p[2*i]"; break;
    case 5: mnem_ = "uzp2"; e = "p[2*i+1]"; break;
    case 2: mnem_ = "trn1"; e = "(i & 1) ? b[i - 1] : a[i]"; break;
    case 6: mnem_ = "trn2"; e = "(i & 1) ? b[i] : a[i + 1]"; break;
    case 3: mnem_ = "zip1"; e = "(i & 1) ? b[i / 2] : a[i / 2]"; break;
    case 7: mnem_ = std::format("zip2"); e = std::format("(i & 1) ? b[{0} + i / 2] : a[{0} + i / 2]", L / 2); break;
    default: return false;
    }
    body_ = lanes(Q ? 16 : 8, es, u, u, rd, rn, rm, e, true);
    return true;
}

bool v_ext(uint32_t w) {
    unsigned Q = bit(w, 30), imm4 = bits(w, 14, 11), rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    if (!Q && imm4 >= 8) return false;
    unsigned len = Q ? 16 : 8;
    mnem_ = "ext";
    body_ = std::format("{{ uint8_t t[32], r[16]; memcpy(t, {}, {}); memcpy(t + {}, {}, {}); for (int i = 0; i < {}; i++) r[i] = t[i + {}]; vst(c, {}, r, {}); }}",
                        V(rn), len, len, V(rm), len, len, imm4, rd, len);
    return true;
}

bool v_tbl(uint32_t w) {
    unsigned Q = bit(w, 30), len = bits(w, 14, 13) + 1, op = bit(w, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    mnem_ = op ? "tbx" : "tbl";
    std::string s = "{ uint8_t t[64], ix[16], d[16], r[16]; ";
    for (unsigned k = 0; k < len; k++) s += std::format("memcpy(t + {}, {}, 16); ", 16 * k, V((rn + k) % 32));
    s += std::format("memcpy(ix, {}, 16); memcpy(d, {}, 16); for (int i = 0; i < {}; i++) r[i] = ix[i] < {} ? t[ix[i]] : {}; vst(c, {}, r, {}); }}",
                     V(rm), V(rd), Q ? 16 : 8, 16 * len, op ? "d[i]" : "0", rd, Q ? 16 : 8);
    body_ = s;
    return true;
}

// ---------------------------------------------------------------- three different (widening / narrowing)
bool v_three_diff(uint32_t w) {
    unsigned Q = bit(w, 30), U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 15, 12);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    unsigned es = 1u << size, L = 8 / es, off = Q ? 8 : 0;
    if (opc == 0b1110 && !U && (size == 0 || size == 3)) {  // PMULL, PMULL2
        mnem_ = "pmull";
        if (size == 0) body_ = std::format("{{ uint8_t a[8], b[8]; uint16_t r[8]; memcpy(a, {} + {}, 8); memcpy(b, {} + {}, 8); for (int i = 0; i < 8; i++) r[i] = (uint16_t)pmul64_lo(a[i], b[i], 0); vst(c, {}, r, 16); }}",
                                           V(rn), off, V(rm), off, rd);
        else body_ = std::format("{{ uint64_t a, b, r[2]; memcpy(&a, {} + {}, 8); memcpy(&b, {} + {}, 8); r[0] = pmul64_lo(a, b, &r[1]); vst(c, {}, r, 16); }}",
                                 V(rn), off, V(rm), off, rd);
        return true;
    }
    if (size == 3) return false;
    const char *nu = ut_(es), *ns = st_(es), *wu = ut_(2 * es), *wsg = st_(2 * es);
    std::string xa = U ? "(__int128)a[i]" : std::format("(__int128)({})a[i]", ns);
    std::string xb = U ? "(__int128)b[i]" : std::format("(__int128)({})b[i]", ns);
    std::string wa = U ? "(__int128)wa[i]" : std::format("(__int128)({})wa[i]", wsg);
    std::string e;
    bool wide_n = false;
    switch (opc) {
    case 0b0000: mnem_ = std::format("{}addl", U ? "u" : "s"); e = std::format("{} + {}", xa, xb); break;
    case 0b0001: mnem_ = std::format("{}addw", U ? "u" : "s"); e = std::format("{} + {}", wa, xb); wide_n = true; break;
    case 0b0010: mnem_ = std::format("{}subl", U ? "u" : "s"); e = std::format("{} - {}", xa, xb); break;
    case 0b0011: mnem_ = std::format("{}subw", U ? "u" : "s"); e = std::format("{} - {}", wa, xb); wide_n = true; break;
    case 0b0101: mnem_ = std::format("{}abal", U ? "u" : "s"); e = std::format("d[i] + ({0} > {1} ? {0} - {1} : {1} - {0})", xa, xb); break;
    case 0b0111: mnem_ = std::format("{}abdl", U ? "u" : "s"); e = std::format("{0} > {1} ? {0} - {1} : {1} - {0}", xa, xb); break;
    case 0b1000: mnem_ = std::format("{}mlal", U ? "u" : "s"); e = std::format("d[i] + {} * {}", xa, xb); break;
    case 0b1010: mnem_ = std::format("{}mlsl", U ? "u" : "s"); e = std::format("d[i] - {} * {}", xa, xb); break;
    case 0b1100: mnem_ = std::format("{}mull", U ? "u" : "s"); e = std::format("{} * {}", xa, xb); break;
    case 0b1001: case 0b1011: case 0b1101: {  // SQDMLAL, SQDMLSL, SQDMULL
        if (U || size == 0) return false;
        std::string p = std::format("sat_s(2 * {} * {}, {})", xa, xb, 2 * es);
        mnem_ = opc == 0b1101 ? "sqdmull" : opc == 0b1001 ? "sqdmlal" : "sqdmlsl";
        e = opc == 0b1101 ? p : std::format("sat_s((__int128)({})d[i] {} (__int128){}, {})", wsg, opc == 0b1001 ? "+" : "-", p, 2 * es);
        break;
    }
    case 0b0100: case 0b0110: {  // ADDHN, RADDHN, SUBHN, RSUBHN
        mnem_ = std::format("{}{}hn", U ? "r" : "", opc == 0b0100 ? "add" : "sub");
        std::string x = std::format("((__int128)a[i] {} (__int128)b[i] {}) >> {}", opc == 0b0100 ? "+" : "-",
                                    U ? std::format("+ ((__int128)1 << {})", 8 * es - 1) : "", 8 * es);
        body_ = std::format("{{ {0} a[{1}], b[{1}]; {2} r[{1}]; memcpy(a, {3}, 16); memcpy(b, {4}, 16); for (int i = 0; i < {1}; i++) r[i] = ({2})({5}); ",
                            wu, L, nu, V(rn), V(rm), x);
        body_ += Q ? std::format("memcpy({} + 8, r, 8); }}", V(rd)) : std::format("vst(c, {}, r, 8); }}", rd);
        return true;
    }
    default: return false;
    }
    body_ = std::format("{{ {0} a[{1}], b[{1}]; {2} wa[{1}], d[{1}], r[{1}]; memcpy(a, {3} + {4}, 8); memcpy(b, {5} + {4}, 8); memcpy(wa, {6}, 16); memcpy(d, {7}, 16); (void)wa; (void)d; for (int i = 0; i < {1}; i++) r[i] = ({2})({8}); vst(c, {9}, r, 16); }}",
                        nu, L, wu, V(rn), off, V(rm), V(rn), V(rd), e, rd);
    (void)wide_n;
    return true;
}

// ---------------------------------------------------------------- shift by immediate (vector and scalar)
bool v_shift_imm(uint32_t w, bool scalar) {
    unsigned Q = bit(w, 30), U = bit(w, 29), immh = bits(w, 22, 19), immb = bits(w, 18, 16), opc = bits(w, 15, 11);
    unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    if (!immh) return false;
    unsigned hb = 31 - __builtin_clz(immh), es = 1u << hb, eb = 8 * es, immhb = (immh << 3) | immb;
    unsigned shr = 2 * eb - immhb, shl = immhb - eb;
    const char *u = ut_(es), *s = st_(es);
    bool narrow = opc >= 0b10000 && opc <= 0b10011, widen = opc == 0b10100;
    if (narrow || widen) {
        if (immh & 8) return false;
        if (widen && scalar) return false;
    } else if (!scalar && es == 8 && !Q) return false;
    bool sat_ok = opc == 0b01100 || opc == 0b01110 || narrow || opc == 0b11100 || opc == 0b11111;
    if (scalar && !sat_ok && es != 8) return false;
    unsigned bytes = scalar ? es : (Q ? 16 : 8);
    std::string sa = U ? "(__int128)a[i]" : std::format("(__int128)({})a[i]", s);
    std::string e;
    switch ((U << 5) | opc) {
    case (0 << 5) | 0b00000: case (1 << 5) | 0b00000: mnem_ = std::format("{}shr", U ? "u" : "s"); e = std::format("{} >> {}", sa, shr); break;
    case (0 << 5) | 0b00010: case (1 << 5) | 0b00010: mnem_ = std::format("{}sra", U ? "u" : "s"); e = std::format("(__int128)d[i] + ({} >> {})", sa, shr); break;
    case (0 << 5) | 0b00100: case (1 << 5) | 0b00100: mnem_ = std::format("{}rshr", U ? "u" : "s"); e = std::format("({} + ((__int128)1 << {})) >> {}", sa, shr - 1, shr); break;
    case (0 << 5) | 0b00110: case (1 << 5) | 0b00110: mnem_ = std::format("{}rsra", U ? "u" : "s"); e = std::format("(__int128)d[i] + (({} + ((__int128)1 << {})) >> {})", sa, shr - 1, shr); break;
    case (1 << 5) | 0b01000: {  // SRI
        mnem_ = "sri";
        if (shr == eb) e = "d[i]";
        else e = std::format("(d[i] & ~(({0})~({0})0 >> {1})) | (a[i] >> {1})", u, shr);
        break;
    }
    case (0 << 5) | 0b01010: mnem_ = "shl (imm)"; e = std::format("(uint64_t)a[i] << {}", shl); break;
    case (1 << 5) | 0b01010: mnem_ = "sli"; e = std::format("(d[i] & ~(({0})~({0})0 << {1})) | ((uint64_t)a[i] << {1})", u, shl); break;
    case (1 << 5) | 0b01100: mnem_ = "sqshlu"; e = std::format("sat_u((__int128)({})a[i] * ((__int128)1 << {}), {})", s, shl, es); break;
    case (0 << 5) | 0b01110: mnem_ = "sqshl (imm)"; e = std::format("sat_s((__int128)({})a[i] * ((__int128)1 << {}), {})", s, shl, es); break;
    case (1 << 5) | 0b01110: mnem_ = "uqshl (imm)"; e = std::format("sat_u((__int128)a[i] * ((__int128)1 << {}), {})", shl, es); break;
    case (0 << 5) | 0b10000: case (0 << 5) | 0b10001: case (1 << 5) | 0b10000: case (1 << 5) | 0b10001:
    case (0 << 5) | 0b10010: case (0 << 5) | 0b10011: case (1 << 5) | 0b10010: case (1 << 5) | 0b10011: {
        // SHRN, RSHRN, SQSHRUN, SQRSHRUN, SQSHRN, SQRSHRN, UQSHRN, UQRSHRN: source elements 2*es.
        bool rnd = opc & 1;
        bool sgn_src = !(U && opc >= 0b10010);  // UQ*SHRN read unsigned sources
        int kind = opc <= 0b10001 ? (U ? 2 : 0) : (U ? 3 : 1);  // 0 plain, 1 signed sat, 2 signed->unsigned sat, 3 unsigned sat
        static const char *nm[4][2] = {{"shrn", "rshrn"}, {"sqshrn", "sqrshrn"}, {"sqshrun", "sqrshrun"}, {"uqshrn", "uqrshrn"}};
        mnem_ = nm[kind][rnd];
        std::string src = sgn_src && kind != 0 ? std::format("(__int128)({})a[i]", st_(2 * es)) : "(__int128)a[i]";
        std::string v = std::format("({}{}) >> {}", src, rnd ? std::format(" + ((__int128)1 << {})", shr - 1) : "", shr);
        std::string x = kind == 0 ? v : kind == 1 ? std::format("sat_s({}, {})", v, es) : std::format("sat_u({}, {})", v, es);
        if (scalar) {
            if (kind == 0) return false;  // SHRN and RSHRN have no scalar form
            body_ = std::format("{{ {0} a[1]; const int i = 0; memcpy(a, {1}, {2}); {3} r = ({3})({4}); vst(c, {5}, &r, {6}); }}", ut_(2 * es), V(rn), 2 * es, u, x, rd, es);
            return true;
        }
        return v_narrow(Q, es, ut_(2 * es), rd, rn, x);
    }
    case (0 << 5) | 0b10100: case (1 << 5) | 0b10100: {  // SSHLL, USHLL
        mnem_ = std::format("{}shll", U ? "u" : "s");
        std::string x = U ? std::format("(uint64_t)a[i] << {}", shl) : std::format("(uint64_t)(int64_t)({})a[i] << {}", s, shl);
        body_ = std::format("{{ {0} a[{1}]; {2} r[{1}]; memcpy(a, {3} + {4}, 8); for (int i = 0; i < {1}; i++) r[i] = ({2})({5}); vst(c, {6}, r, 16); }}",
                            u, 8 / es, ut_(2 * es), V(rn), Q ? 8 : 0, x, rd);
        return true;
    }
    case (0 << 5) | 0b11100: case (1 << 5) | 0b11100: {  // SCVTF, UCVTF (vector/scalar, fixed point)
        if (es < 4) return false;
        mnem_ = std::format("{}cvtf (fixed, vector)", U ? "u" : "s");
        const char *T = es == 8 ? "double" : "float";
        std::string iv = U ? "x" : std::format("({})x", s);
        body_ = std::format("{{ {0} a[{1}], r[{1}]; memcpy(a, {2}, 16); for (int k = 0; k < {3}; k++) {{ {0} x = a[k]; {4} f = {5}(({4}){6}, -{7}); memcpy(&r[k], &f, {8}); }} vst(c, {9}, r, {10}); }}",
                            u, 16 / es, V(rn), bytes / es, T, es == 8 ? "ldexp" : "ldexpf", iv, shr, es, rd, bytes);
        return true;
    }
    case (0 << 5) | 0b11111: case (1 << 5) | 0b11111: {  // FCVTZS, FCVTZU (fixed point)
        if (es < 4) return false;
        mnem_ = std::format("fcvtz{} (fixed, vector)", U ? "u" : "s");
        const char *T = es == 8 ? "double" : "float";
        body_ = lanes(bytes, es, T, u, rd, rn, -1, std::format("fp_to_{}{}((double)a[i], 3, {})", U ? "u" : "s", 8 * es, shr));
        return true;
    }
    default: return false;
    }
    body_ = lanes(bytes, es, u, u, rd, rn, -1, e);
    return true;
}

// ---------------------------------------------------------------- vector x indexed element (vector and scalar)
bool v_by_elem(uint32_t w, bool scalar) {
    unsigned Q = bit(w, 30), U = bit(w, 29), size = bits(w, 23, 22), L = bit(w, 21), M = bit(w, 20), rm4 = bits(w, 19, 16);
    unsigned opc = bits(w, 15, 12), H = bit(w, 11), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    bool fp = opc == 0b0001 || opc == 0b0101 || opc == 0b1001;
    if (fp && !(U && opc != 0b1001)) {
        if (size < 2) return false;  // FP16 forms: not yet
        unsigned sz = size & 1;
        if (sz && L) return false;
        if (!scalar && sz && !Q) return false;
        unsigned idx = sz ? H : (H << 1) | L, rm = (M << 4) | rm4, es = sz ? 8 : 4, bytes = scalar ? es : (Q ? 16 : 8);
        const char *T = sz ? "double" : "float", *B = sz ? "64" : "32", *RT = sz ? "uint64_t" : "uint32_t";
        std::string el = std::format("b[{}]", idx), e;
        if (opc == 0b0001) { mnem_ = "fmla (element)"; e = std::format("fp_fma_{}(c, d[i], a[i], {})", B, el); }
        else if (opc == 0b0101) { mnem_ = "fmls (element)"; e = std::format("fp_fma_{0}(c, d[i], fp_neg_{0}(a[i]), {1})", B, el); }
        else { mnem_ = U ? "fmulx (element)" : "fmul (element)"; e = std::format("fp_{}_{}(c, a[i], {})", U ? "mulx" : "mul", B, el); }
        body_ = lanes(bytes, es, T, RT, rd, rn, rm, e);
        return true;
    }
    if (size == 0 || size == 3) return false;
    unsigned es = 1u << size, idx = size == 1 ? (H << 2) | (L << 1) | M : (H << 1) | L, rm = size == 1 ? rm4 : (M << 4) | rm4;
    const char *u = ut_(es), *s = st_(es);
    std::string el = std::format("b[{}]", idx);
    std::string xa = U ? "(__int128)a[i]" : std::format("(__int128)({})a[i]", s);
    std::string xb = U ? std::format("(__int128){}", el) : std::format("(__int128)({}){}", s, el);
    unsigned bytes = scalar ? es : (Q ? 16 : 8);
    switch ((U << 4) | opc) {
    case (1 << 4) | 0b0000: if (scalar) return false; mnem_ = "mla (element)"; body_ = lanes(bytes, es, u, u, rd, rn, rm, std::format("(uint64_t)d[i] + (uint64_t)a[i] * {}", el)); return true;
    case (1 << 4) | 0b0100: if (scalar) return false; mnem_ = "mls (element)"; body_ = lanes(bytes, es, u, u, rd, rn, rm, std::format("(uint64_t)d[i] - (uint64_t)a[i] * {}", el)); return true;
    case (0 << 4) | 0b1000: if (scalar) return false; mnem_ = "mul (element)"; body_ = lanes(bytes, es, u, u, rd, rn, rm, std::format("(uint64_t)a[i] * {}", el)); return true;
    case (0 << 4) | 0b1100: case (0 << 4) | 0b1101:
        mnem_ = opc == 0b1101 ? "sqrdmulh (element)" : "sqdmulh (element)";
        body_ = lanes(bytes, es, u, u, rd, rn, rm, std::format("neon_sqdmulh(a[i], {}, {}, {})", el, es, (int)(opc == 0b1101)));
        return true;
    default: break;
    }
    if (scalar) return false;  // scalar widening forms: not yet
    // Widening: SMLAL/UMLAL, SMLSL/UMLSL, SMULL/UMULL, SQDMLAL, SQDMLSL, SQDMULL by element.
    std::string e;
    const char *wsg = st_(2 * es);
    switch ((U << 4) | opc) {
    case (0 << 4) | 0b0010: case (1 << 4) | 0b0010: mnem_ = std::format("{}mlal (element)", U ? "u" : "s"); e = std::format("d[i] + {} * {}", xa, xb); break;
    case (0 << 4) | 0b0110: case (1 << 4) | 0b0110: mnem_ = std::format("{}mlsl (element)", U ? "u" : "s"); e = std::format("d[i] - {} * {}", xa, xb); break;
    case (0 << 4) | 0b1010: case (1 << 4) | 0b1010: mnem_ = std::format("{}mull (element)", U ? "u" : "s"); e = std::format("{} * {}", xa, xb); break;
    case (0 << 4) | 0b0011: case (0 << 4) | 0b0111: case (0 << 4) | 0b1011: {
        std::string p = std::format("sat_s(2 * {} * {}, {})", xa, xb, 2 * es);
        mnem_ = opc == 0b1011 ? "sqdmull (element)" : opc == 0b0011 ? "sqdmlal (element)" : "sqdmlsl (element)";
        e = opc == 0b1011 ? p : std::format("sat_s((__int128)({})d[i] {} (__int128){}, {})", wsg, opc == 0b0011 ? "+" : "-", p, 2 * es);
        break;
    }
    default: return false;
    }
    body_ = std::format("{{ {0} a[{1}], b[{2}]; {3} d[{1}], r[{1}]; memcpy(a, {4} + {5}, 8); memcpy(b, {6}, 16); memcpy(d, {7}, 16); for (int i = 0; i < {1}; i++) r[i] = ({3})({8}); vst(c, {9}, r, 16); }}",
                        u, 8 / es, 16 / es, ut_(2 * es), V(rn), Q ? 8 : 0, V(rm), V(rd), e, rd);
    return true;
}

// ---------------------------------------------------------------- scalar forms
bool s_three_same(uint32_t w) {
    unsigned U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 15, 11), rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
    if (opc >= 0b11000) return v_three_same_fp(w, true);
    unsigned es = 1u << size;
    const char *u = ut_(es), *s = st_(es);
    std::string sa = U ? "(__int128)a[i]" : std::format("(__int128)({})a[i]", s);
    std::string sb = U ? "(__int128)b[i]" : std::format("(__int128)({})b[i]", s);
    bool d_only = true;
    std::string e;
    const char *sg = U ? "u" : "s";
    switch (opc) {
    case 0b00001: d_only = false; mnem_ = std::format("{}qadd (scalar)", U ? "uq" : "sq"); e = std::format("sat_{}({} + {}, {})", sg, sa, sb, es); break;
    case 0b00101: d_only = false; mnem_ = std::format("{}qsub (scalar)", U ? "uq" : "sq"); e = std::format("sat_{}({} - {}, {})", sg, sa, sb, es); break;
    case 0b00110: mnem_ = U ? "cmhi (scalar)" : "cmgt (scalar)"; e = std::format("{} > {} ? {} : 0", sa, sb, ones_(es)); break;
    case 0b00111: mnem_ = U ? "cmhs (scalar)" : "cmge (scalar)"; e = std::format("{} >= {} ? {} : 0", sa, sb, ones_(es)); break;
    case 0b01000: mnem_ = std::format("{}shl (scalar)", sg); e = std::format("neon_shl(a[i], b[i], 8, {}, 0, 0)", (int)!U); break;
    case 0b01001: d_only = false; mnem_ = std::format("{}qshl (scalar)", sg); e = std::format("neon_shl(a[i], b[i], {}, {}, 0, 1)", es, (int)!U); break;
    case 0b01010: mnem_ = std::format("{}rshl (scalar)", sg); e = std::format("neon_shl(a[i], b[i], 8, {}, 1, 0)", (int)!U); break;
    case 0b01011: d_only = false; mnem_ = std::format("{}qrshl (scalar)", sg); e = std::format("neon_shl(a[i], b[i], {}, {}, 1, 1)", es, (int)!U); break;
    case 0b10000: mnem_ = U ? "sub (scalar)" : "add (scalar)"; e = U ? "a[i] - b[i]" : "a[i] + b[i]"; break;
    case 0b10001: mnem_ = U ? "cmeq (scalar)" : "cmtst (scalar)"; e = U ? std::format("a[i] == b[i] ? {} : 0", ones_(es)) : std::format("(a[i] & b[i]) ? {} : 0", ones_(es)); break;
    case 0b10110:
        if (size != 1 && size != 2) return false;
        d_only = false; mnem_ = U ? "sqrdmulh (scalar)" : "sqdmulh (scalar)"; e = std::format("neon_sqdmulh(a[i], b[i], {}, {})", es, U); break;
    default: return false;
    }
    if (d_only && size != 3) return false;
    body_ = lanes(es, es, u, u, rd, rn, rm, e);
    return true;
}

bool s_pairwise(uint32_t w) {
    unsigned U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 16, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    if (!U) {
        if (opc != 0b11011 || size != 3) return false;
        mnem_ = "addp (scalar)";
        body_ = std::format("{{ uint64_t a[2]; memcpy(a, {}, 16); uint64_t r = a[0] + a[1]; vst(c, {}, &r, 8); }}", V(rn), rd);
        return true;
    }
    unsigned sz = size & 1, a = size >> 1;
    const char *T = sz ? "double" : "float", *B = sz ? "64" : "32", *RT = sz ? "uint64_t" : "uint32_t";
    const char *op;
    if (opc == 0b01100) op = a ? "minnm" : "maxnm";
    else if (opc == 0b01101 && !a) op = "add";
    else if (opc == 0b01111) op = a ? "min" : "max";
    else return false;
    mnem_ = std::format("f{}p (scalar)", op);
    body_ = std::format("{{ {0} a[2]; memcpy(a, {1}, {2}); {3} r = fp_{4}_{5}(c, a[0], a[1]); vst(c, {6}, &r, {7}); }}", T, V(rn), 2 * (sz ? 8 : 4), RT, op, B, rd, sz ? 8 : 4);
    return true;
}

bool s_two_misc(uint32_t w) {
    unsigned U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 16, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
    if ((opc >= 0b01100 && opc <= 0b01110 && (size & 2)) || (opc == 0b11101 && (size & 2)))
        return v_two_misc_fp(w, true);
    unsigned es = 1u << size;
    const char *u = ut_(es), *s = st_(es);
    std::string e;
    bool d_only = true;
    switch ((U << 5) | opc) {
    case (0 << 5) | 0b01000: mnem_ = "cmgt (zero, scalar)"; e = std::format("({})a[i] > 0 ? {} : 0", s, ones_(es)); break;
    case (1 << 5) | 0b01000: mnem_ = "cmge (zero, scalar)"; e = std::format("({})a[i] >= 0 ? {} : 0", s, ones_(es)); break;
    case (0 << 5) | 0b01001: mnem_ = "cmeq (zero, scalar)"; e = std::format("a[i] == 0 ? {} : 0", ones_(es)); break;
    case (1 << 5) | 0b01001: mnem_ = "cmle (zero, scalar)"; e = std::format("({})a[i] <= 0 ? {} : 0", s, ones_(es)); break;
    case (0 << 5) | 0b01010: mnem_ = "cmlt (zero, scalar)"; e = std::format("({})a[i] < 0 ? {} : 0", s, ones_(es)); break;
    case (0 << 5) | 0b01011: mnem_ = "abs (scalar)"; e = std::format("({})a[i] < 0 ? 0 - a[i] : a[i]", s); break;
    case (1 << 5) | 0b01011: mnem_ = "neg (scalar)"; e = "0 - a[i]"; break;
    case (0 << 5) | 0b00111: d_only = false; mnem_ = "sqabs (scalar)"; e = std::format("sat_s(({0})a[i] < 0 ? -(__int128)({0})a[i] : (__int128)({0})a[i], {1})", s, es); break;
    case (1 << 5) | 0b00111: d_only = false; mnem_ = "sqneg (scalar)"; e = std::format("sat_s(-(__int128)({})a[i], {})", s, es); break;
    case (0 << 5) | 0b10100: case (1 << 5) | 0b10100: case (1 << 5) | 0b10010: {  // SQXTN, UQXTN, SQXTUN (scalar)
        if (size == 3) return false;
        int k = opc == 0b10010 ? 3 : (U ? 2 : 1);
        static const char *nm[4] = {"", "sqxtn (scalar)", "uqxtn (scalar)", "sqxtun (scalar)"};
        mnem_ = nm[k];
        std::string x = k == 1 ? std::format("sat_s(({})a, {})", st_(2 * es), es) : k == 2 ? std::format("sat_u(a, {})", es) : std::format("sat_u(({})a, {})", st_(2 * es), es);
        body_ = std::format("{{ {0} a; memcpy(&a, {1}, {2}); {3} r = ({3})({4}); vst(c, {5}, &r, {6}); }}", ut_(2 * es), V(rn), 2 * es, u, x, rd, es);
        return true;
    }
    default: return false;
    }
    if (d_only && size != 3) return false;
    body_ = lanes(es, es, u, u, rd, rn, -1, e);
    return true;
}

// ---------------------------------------------------------------- loads and stores: structures
bool ldst_simd_struct(uint32_t w) {
    unsigned Q = bit(w, 30), single = bit(w, 24), post = bit(w, 23), L = bit(w, 22), R = bit(w, 21), rm = bits(w, 20, 16);
    unsigned opc = bits(w, 15, 12), S = bit(w, 12), size = bits(w, 11, 10), rn = bits(w, 9, 5), rt = bits(w, 4, 0);
    if (!post && rm != 0) return false;
    std::string base = XSP(rn), wb;
    if (!single) {
        if (R) return false;
        unsigned rpt, selem;
        switch (opc) {
        case 0b0000: rpt = 1; selem = 4; break;
        case 0b0010: rpt = 4; selem = 1; break;
        case 0b0100: rpt = 1; selem = 3; break;
        case 0b0110: rpt = 3; selem = 1; break;
        case 0b0111: rpt = 1; selem = 1; break;
        case 0b1000: rpt = 1; selem = 2; break;
        case 0b1010: rpt = 2; selem = 1; break;
        default: return false;
        }
        if (size == 3 && !Q && selem != 1) return false;
        unsigned eb = 1u << size, elems = (Q ? 16 : 8) / eb, total = rpt * elems * selem * eb;
        mnem_ = std::format("{}{} (multiple, {} reg)", L ? "ld" : "st", selem, rpt * selem);
        std::string s = std::format("{{ uint64_t a = {}; ", base);
        if (L && !Q) for (unsigned k = 0; k < rpt * selem; k++) s += std::format("memset({} + 8, 0, 8); ", V((rt + k) % 32));
        s += std::format("unsigned off = 0; for (int r = 0; r < {}; r++) for (int e = 0; e < {}; e++) for (int s = 0; s < {}; s++) {{ int tt = ({} + r + s) & 31; ",
                         rpt, elems, selem, rt);
        s += L ? std::format("memcpy(c->vreg[tt] + e * {0}, MEM(a + off), {0}); ", eb) : std::format("WATCH_STORE(a + off, {0}, 0); memcpy(MEM(a + off), c->vreg[tt] + e * {0}, {0}); ", eb);
        s += std::format("off += {}; }} ", eb);
        if (post) s += std::format("{} = a + {}; ", base, rm == 31 ? hex(total) : X(rm));
        body_ = s + "}";
        return true;
    }
    unsigned scale = bits(w, 15, 14);  // opcode<2:1>
    unsigned selem = ((bit(w, 13)) << 1 | R) + 1, index = 0;
    bool replicate = false;
    switch (scale) {
    case 3: if (!L || S) return false; scale = size; replicate = true; break;
    case 0: index = (Q << 3) | (S << 2) | size; break;
    case 1: if (size & 1) return false; index = (Q << 2) | (S << 1) | (size >> 1); break;
    case 2:
        if (size & 2) return false;
        if (!(size & 1)) index = (Q << 1) | S;
        else { if (S) return false; index = Q; scale = 3; }
        break;
    }
    unsigned eb = 1u << scale;
    mnem_ = std::format("{}{}{} (single)", L ? "ld" : "st", selem, replicate ? "r" : "");
    std::string s = std::format("{{ uint64_t a = {}; ", base);
    for (unsigned k = 0; k < selem; k++) {
        std::string reg = V((rt + k) % 32);
        if (replicate)
            s += std::format("{{ uint8_t e[8], t[16] = {{0}}; memcpy(e, MEM(a + {}), {}); for (int i = 0; i < {}; i++) memcpy(t + i * {}, e, {}); vst(c, {}, t, {}); }} ",
                             k * eb, eb, (Q ? 16 : 8) / eb, eb, eb, (rt + k) % 32, Q ? 16 : 8);
        else if (L) s += std::format("memcpy({} + {}, MEM(a + {}), {}); ", reg, index * eb, k * eb, eb);
        else s += std::format("WATCH_STORE(a + {0}, {3}, 0); memcpy(MEM(a + {0}), {1} + {2}, {3}); ", k * eb, reg, index * eb, eb);
    }
    if (post) s += std::format("{} = a + {}; ", base, rm == 31 ? hex(selem * eb) : X(rm));
    body_ = s + "}";
    return true;
}
