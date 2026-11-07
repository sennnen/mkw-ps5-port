#!/usr/bin/env python3
"""Lifter differential tests: assemble snippets with LLVM, lift them with mkw-lift, build the
harness, and run every snippet natively and lifted from the same states.

  run_tests.py --lift build/mkw-lift --out build/lifter-tests [--fuzz N] [--vectors N] [--golden]

Random-encoding fuzz cases ("fuzz_*") draw instruction words from the implemented integer
classes; LLVM's disassembler (llvm-mc) decides which are valid, so the lifter's decoder is also
checked for accepting encodings LLVM calls unallocated, and the reverse.
"""
import argparse, os, random, re, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
from cases import CASES  # noqa: E402

LLVM = os.environ.get("LLVM_BIN", "/opt/homebrew/opt/llvm/bin")
CLANG = os.path.join(LLVM, "clang")
LLVM_MC = os.path.join(LLVM, "llvm-mc")
MARCH = "armv8.4-a+fp16+crypto"  # LSE, RCpc, PAuth, FP16, AES/SHA/PMULL: Apple M1 and (reportedly) the Cortex-A78C

# NativeState layout: x[31] @0, sp @248, nzcv @256, host_sp @264, q[32] @288 (see harness.c)
LOAD_X = ["ldp x0, x1, [x28, #0]", "ldp x2, x3, [x28, #16]", "ldp x4, x5, [x28, #32]",
          "ldp x6, x7, [x28, #48]", "ldp x8, x9, [x28, #64]", "ldp x10, x11, [x28, #80]",
          "ldp x12, x13, [x28, #96]", "ldp x14, x15, [x28, #112]", "ldp x16, x17, [x28, #128]",
          "ldr x19, [x28, #152]", "ldp x20, x21, [x28, #160]", "ldp x22, x23, [x28, #176]",
          "ldp x24, x25, [x28, #192]", "ldp x26, x27, [x28, #208]", "ldp x29, x30, [x28, #232]"]
SAVE_X = [l.replace("ldp", "stp").replace("ldr", "str") for l in LOAD_X]
LOAD_Q = [f"ldp q{i}, q{i+1}, [x9, #{i*16}]" for i in range(0, 32, 2)]
SAVE_Q = [l.replace("ldp", "stp") for l in LOAD_Q]
CALLEE = ["x19, x20", "x21, x22", "x23, x24", "x25, x26", "x27, x28", "d8, d9", "d10, d11", "d12, d13", "d14, d15"]

PROLOGUE = (["stp x29, x30, [sp, #-160]!"] + [f"stp {r}, [sp, #{16 + 16*i}]" for i, r in enumerate(CALLEE)] +
            ["mov x28, x0", "mov x9, sp", "str x9, [x28, #264]", "add x9, x28, #288"] + LOAD_Q +
            ["ldr x9, [x28, #256]", "msr nzcv, x9", "ldr x9, [x28, #248]", "mov sp, x9"] + LOAD_X)
EPILOGUE = (SAVE_X + ["mov x9, sp", "str x9, [x28, #248]", "mrs x9, nzcv", "str x9, [x28, #256]",
                      "add x9, x28, #288"] + SAVE_Q +
            ["ldr x9, [x28, #264]", "mov sp, x9"] + [f"ldp {r}, [sp, #{16 + 16*i}]" for i, r in enumerate(CALLEE)] +
            ["ldp x29, x30, [sp], #160", "ret"])


# ---------------------------------------------------------------- random encodings
FORBIDDEN = {18, 28}

def _regs_ok(w, fields):
    return all(((w >> lo) & 31) not in FORBIDDEN for lo in fields)

def _fp1_ok(w):
    t, op = (w >> 22) & 3, (w >> 15) & 63
    if op in (4, 5, 7):
        return t in (0, 1, 3) and (op & 3) != t
    return t < 2 and op in (0, 1, 2, 3, 8, 9, 10, 11, 12, 14, 15)


def _fpint_ok(w):
    sf, t, rmode, op = w >> 31, (w >> 22) & 3, (w >> 19) & 3, (w >> 16) & 7
    if op in (6, 7):
        return (rmode == 0 and ((t == 0 and not sf) or (t == 1 and sf) or t == 3)) or (t == 2 and rmode == 1 and sf)
    if t > 1:
        return False
    return op in (0, 1) or (rmode == 0 and op in (2, 3, 4, 5))


def _fpfixed_ok(w):
    sf, t, rmode, op, scale = w >> 31, (w >> 22) & 3, (w >> 19) & 3, (w >> 16) & 7, (w >> 10) & 63
    return t < 2 and (sf or scale >= 32) and (rmode, op) in ((3, 0), (3, 1), (0, 2), (0, 3))


def _scvt_ok(w):
    size, op = (w >> 22) & 3, (w >> 12) & 31
    hi = size & 2
    return (not hi and op in (0b11010, 0b11011, 0b11100, 0b11101)) or (hi and op in (0b11010, 0b11011))


def fuzz_words(n, rng):
    """(class, word) pairs from the integer classes the lifter implements."""
    classes = [
        # name, fixed value, fixed mask, register field positions, extra filter
        ("addsub_imm", 0x11000000, 0x1f800000, (0, 5), None),
        ("logical_imm", 0x12000000, 0x1f800000, (0, 5), None),
        ("move_wide", 0x12800000, 0x1f800000, (0,), None),
        ("bitfield", 0x13000000, 0x1f800000, (0, 5), None),
        ("extract", 0x13800000, 0x7fa00000, (0, 5, 16), None),
        ("logical_reg", 0x0a000000, 0x1f000000, (0, 5, 16), None),
        ("addsub_shift", 0x0b000000, 0x1f200000, (0, 5, 16), None),
        ("addsub_ext", 0x0b200000, 0x1fe00000, (0, 5, 16), None),
        ("adc", 0x1a000000, 0x1fe0fc00, (0, 5, 16), None),
        ("ccmp", 0x3a400000, 0x3fe00410, (5, 16), None),
        ("csel", 0x1a800000, 0x3fe00800, (0, 5, 16), None),
        ("dp2", 0x1ac00000, 0x5fe00000, (0, 5, 16), lambda w: ((w >> 10) & 63) in (2, 3, 8, 9, 10, 11)),
        ("dp1", 0x5ac00000, 0x7fff0000, (0, 5), lambda w: ((w >> 10) & 63) <= 5),
        ("dp3", 0x1b000000, 0x7f000000, (0, 5, 10, 16), None),
        # floating point and SIMD (vector register fields need no restriction)
        ("fp_2src", 0x1e200800, 0xff200c00, (), lambda w: (w >> 22) & 3 < 2 and (w >> 12) & 15 <= 8),
        ("fp_1src", 0x1e204000, 0xff207c00, (), _fp1_ok),
        ("fp_3src", 0x1f000000, 0xff000000, (), lambda w: (w >> 22) & 3 < 2),
        ("fp_cmp", 0x1e202000, 0xff20fc07, (), lambda w: (w >> 22) & 3 < 2),
        ("fp_ccmp", 0x1e200400, 0xff200c00, (), lambda w: (w >> 22) & 3 < 2),
        ("fp_csel", 0x1e200c00, 0xff200c00, (), lambda w: (w >> 22) & 3 < 2),
        ("fp_imm", 0x1e201000, 0xff201fe0, (), lambda w: (w >> 22) & 3 < 2),
        ("fp_int", 0x1e200000, 0x7f20fc00, (0, 5), _fpint_ok),
        ("fp_fixed", 0x1e000000, 0x7f200000, (0, 5), _fpfixed_ok),
        ("simd_modimm", 0x0f000400, 0x9ff80c00, (), None),
        ("simd_copy", 0x0e000400, 0x9fe08400, (0, 5), None),
        ("simd_scalar_dup", 0x5e000400, 0xffe0fc00, (), None),
        ("simd_scalar_cvt", 0x5e200800, 0xdf3e0c00, (), _scvt_ok),
        # NEON classes (LLVM decides validity; vector register fields need no restriction)
        ("v3same", 0x0e200400, 0x9f200400, (), None),
        ("v3same_fp", 0x0e20c400, 0x9f20c400, (), None),
        ("v2misc", 0x0e200800, 0x9f3e0c00, (), None),
        ("vacross", 0x0e300800, 0x9f3e0c00, (), None),
        ("v3diff", 0x0e200000, 0x9f200c00, (), None),
        ("vperm", 0x0e000800, 0xbf208c00, (), None),
        ("vext", 0x2e000000, 0xbfe08400, (), None),
        ("vtbl", 0x0e000000, 0xbfe08c00, (), None),
        ("vshift", 0x0f000400, 0x9f800400, (), lambda w: (w >> 19) & 15 != 0),
        ("velem", 0x0f000000, 0x9f000400, (), None),
        ("s3same", 0x5e200400, 0xdf200400, (), None),
        ("spair", 0x5e300800, 0xdf3e0c00, (), None),
        ("s2misc", 0x5e200800, 0xdf3e0c00, (), None),
        ("sshift", 0x5f000400, 0xdf800400, (), lambda w: (w >> 19) & 15 != 0),
        ("selem", 0x5f000000, 0xdf000400, (), None),
        ("crc32", 0x1ac04000, 0x7fe0e000, (0, 5, 16), None),
    ]
    out, seen = [], set()
    while len(out) < n:
        name, val, mask, regs, extra = classes[len(out) % len(classes)]
        w = (rng.getrandbits(32) & ~mask) | val
        if w in seen or not _regs_ok(w, regs) or (extra and not extra(w)):
            continue
        seen.add(w)
        # A random SP write is harmless (the epilogue only reads SP), but keep SP 16-byte
        # aligned if anything were to use it: skip forms that write SP.
        if name in ("addsub_imm", "logical_imm", "addsub_ext") and (w & 31) == 31 and not (w >> 29) & 1:
            continue
        out.append((name, w))
    return out


def llvm_valid(words):
    """Which words LLVM's disassembler accepts (same -march as the assembler)."""
    text = "\n".join(f"0x{w & 0xff:02x} 0x{(w >> 8) & 0xff:02x} 0x{(w >> 16) & 0xff:02x} 0x{w >> 24:02x}" for w in words)
    p = subprocess.run([LLVM_MC, "--disassemble", "-triple=aarch64", f"-mattr=+v8.4a,+fullfp16,+aes,+sha2"],
                       input=text, capture_output=True, text=True)
    bad = {int(m.group(1)) for m in re.finditer(r"<stdin>:(\d+):\d+: warning: invalid instruction encoding", p.stderr)}
    return [i + 1 not in bad for i in range(len(words))]


# ---------------------------------------------------------------- ELF parsing
def parse_elf(path):
    data = open(path, "rb").read()
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3a)
    secs = []
    for i in range(shnum):
        name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize)
        secs.append(dict(name=name, type=typ, off=off, size=size, link=link, info=info))
    strtab = secs[shstrndx]
    def sname(o, tab):
        e = data.index(b"\0", tab["off"] + o)
        return data[tab["off"] + o:e].decode()
    for s in secs:
        s["sname"] = sname(s["name"], strtab)
    syms = {}
    for s in secs:
        if s["type"] == 2:  # SYMTAB
            st = secs[s["link"]]
            for j in range(s["size"] // 24):
                nm, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", data, s["off"] + j * 24)
                if nm and shndx < len(secs):
                    syms[sname(nm, st)] = (secs[shndx]["sname"], value)
    relocs = [s["sname"] for s in secs if s["type"] in (4, 9)]
    contents = {s["sname"]: data[s["off"]:s["off"] + s["size"]] for s in secs if s["type"] == 1}
    return contents, syms, relocs


# ---------------------------------------------------------------- generation
def override_c(reg, spec):
    r = 31 if reg == "sp" else int(reg[1:])
    assert r not in FORBIDDEN, f"{reg} is reserved by the harness"
    if isinstance(spec, int):
        return f"{{{r}, K_LIT, 0x{spec & (2**64 - 1):x}ull, 0}}"
    if isinstance(spec, tuple):
        kind = {"r": "K_RANGE", "hi": "K_HIRANGE"}[spec[0]]
        return f"{{{r}, {kind}, 0x{spec[1] & (2**64 - 1):x}ull, 0x{spec[2] & (2**64 - 1):x}ull}}"
    if spec == "END":
        return f"{{{r}, K_END, 0, 0}}"
    if spec == "STUB":
        return f"{{{r}, K_STUB, 0, 0}}"
    m = re.fullmatch(r"MEM\+(\d+)", spec)
    assert m, spec
    return f"{{{r}, K_MEM, {int(m.group(1))}, 0}}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lift", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--fuzz", type=int, default=9000)
    ap.add_argument("--vectors", type=int, default=24)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--golden", action="store_true", help="also write golden vectors for the PS5 re-run")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)

    cases = [(n, asm, setup, a.vectors) for n, asm, setup in CASES]
    rng = random.Random(a.seed)
    words = fuzz_words(a.fuzz, rng)
    valid = llvm_valid([w for _, w in words])
    sys.path.insert(0, os.path.dirname(a.lift))
    # The lifter's own opinion of each word, via a one-word lift.
    fz = os.path.join(a.out, "fuzz_words.bin")
    with open(fz, "wb") as f:
        for _, w in words:
            f.write(struct.pack("<I", w))
    man = os.path.join(a.out, "fuzz_manifest.txt")
    with open(man, "w") as f:
        for i in range(len(words)):
            f.write(f"w{i} {fz} {i*4} {i*4+4}\n")
    lifted_words = subprocess.run([a.lift, "snippets", man], capture_output=True, text=True, check=True).stdout
    accepted = [("rt_unimplemented" not in chunk) for chunk in lifted_words.split("void w")[1:]]
    too_permissive = [(c, w) for (c, w), v, acc in zip(words, valid, accepted) if acc and not v]
    gaps = [(c, w) for (c, w), v, acc in zip(words, valid, accepted) if v and not acc]
    for c, w in too_permissive:
        print(f"DECODER ACCEPTS UNALLOCATED {c} {w:08x}")
    nfuzz = 0
    for i, ((c, w), v, acc) in enumerate(zip(words, valid, accepted)):
        if v and acc:
            cases.append((f"fuzz_{c}_{w:08x}", f".inst 0x{w:08x}", {}, 8))
            nfuzz += 1

    # One section per case: prologue, snippet, epilogue, stub, data.
    asm = [".text"]
    for name, body, setup, nv in cases:
        body = re.sub(r"\bEND\b", f"{name}_end", body)
        body = re.sub(r"\bSTUB\b", f"{name}_stub", body)
        body = re.sub(r"\bDATA16\b", f"{name}_data16", body)
        body = re.sub(r"\bDATA\b", f"{name}_data", body)
        asm += [f'.section .text.{name},"ax",@progbits', ".p2align 4", f"{name}_entry:"]
        asm += ["  " + l for l in PROLOGUE]
        asm += [f"{name}_snip:"] + ["  " + l.strip() for l in body.strip().splitlines()]
        asm += [f"{name}_end:"] + ["  " + l for l in EPILOGUE]
        asm += [f"{name}_stub:", "  ret", ".p2align 4", f"{name}_data:",
                "  .quad 0x8899aabbccddeeff, 0xfedcba9876543210", f"{name}_data16:",
                "  .quad 0x0123456789abcdef, 0x0f1e2d3c4b5a6978"]
    s_path = os.path.join(a.out, "cases.s")
    o_path = os.path.join(a.out, "cases.o")
    open(s_path, "w").write("\n".join(asm) + "\n")
    subprocess.run([CLANG, "-target", "aarch64-linux-gnu", f"-march={MARCH}", "-c", s_path, "-o", o_path], check=True)
    contents, syms, relocs = parse_elf(o_path)
    if relocs:
        sys.exit(f"snippets need relocations ({relocs[:3]}...): use only local labels")

    hdr = ['/* Generated by run_tests.py. */']
    manifest = []
    entries = []
    for name, _, setup, nv in cases:
        sec = f".text.{name}"
        blob = contents[sec]
        off = {k: syms[f"{name}_{k}"][1] for k in ("entry", "snip", "end", "stub")}
        binp = os.path.join(a.out, f"blob_{name}.bin")
        open(binp, "wb").write(blob)
        manifest.append(f"lifted_{name} {binp} {off['snip']} {off['end']}")
        arr = ",".join(str(b) for b in blob)
        hdr.append(f"static const uint8_t blob_{name}[] = {{{arr}}};")
        ovs = ",".join(override_c(r, s) for r, s in setup.items()) or "{0}"
        hdr.append(f"static const Override ov_{name}[] = {{{ovs}}};")
        hdr.append(f"void lifted_{name}(CpuState *c);")
        entries.append(f'{{"{name}", blob_{name}, {len(blob)}, {off["entry"]}, {off["snip"]}, {off["end"]}, '
                       f'{off["stub"]}, lifted_{name}, ov_{name}, {len(setup)}, {nv}}}')
    hdr.append("static const Case kCases[] = {\n  " + ",\n  ".join(entries) + "\n};")
    open(os.path.join(a.out, "cases.h"), "w").write("\n".join(hdr) + "\n")
    man_path = os.path.join(a.out, "manifest.txt")
    open(man_path, "w").write("\n".join(manifest) + "\n")
    lifted = subprocess.run([a.lift, "snippets", man_path], capture_output=True, text=True, check=True)
    sys.stderr.write(lifted.stderr)
    open(os.path.join(a.out, "lifted.c"), "w").write(lifted.stdout)

    exe = os.path.join(a.out, "harness")
    rt = os.path.join(ROOT, "recomp", "rt")
    common = ["-O1", "-g", "-std=c11", "-ffp-contract=off", "-I", rt, "-I", HERE, "-I", a.out, "-Wall", "-Wno-unused-function"]
    subprocess.run(["clang", *common, "-c", os.path.join(a.out, "lifted.c"), "-o", os.path.join(a.out, "lifted.o")], check=True)
    subprocess.run(["clang", *common, os.path.join(HERE, "harness.c"), os.path.join(a.out, "lifted.o"), "-o", exe], check=True)
    run_args = [exe] + ([os.path.join(a.out, "golden.bin")] if a.golden else [])
    print(f"{len(CASES)} hand-written cases, {nfuzz} fuzz cases ({len(gaps)} valid words the lifter rejects, "
          f"{len(too_permissive)} unallocated words it accepts)")
    r = subprocess.run(run_args, env={**os.environ, "QUIET": "1"})
    if too_permissive:
        print("FAIL: decoder accepts unallocated encodings")
        return 1
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
