#!/usr/bin/env python3
"""Instruction mix of a module's functions, and what the lifter does not implement yet.

  insnmix.py <module> <ranges> --lift build/mkw-lift --work <dir outside repo>

Words are taken only from function ranges (functions.py). LLVM's disassembler names each word
(-mattr=+v8.4a,+lse,+rcpc,+pauth plus v8.2 extensions the Cortex-A78C has); `mkw-lift accept`
says whether the lifter implements it. Prints mnemonic counts and the unimplemented mnemonics by
count: the lifter's work order.
"""
import argparse, collections, os, re, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nso  # noqa: E402

LLVM = "/opt/homebrew/opt/llvm/bin"
# Cortex-A78C: Armv8.2-A plus RCpc (8.3), dot product, FP16, PAuth (8.3), LSE (8.1). Unverified
# list (Arm's TRM, not re-checked); LLVM accepts a superset so nothing valid is lost.
MATTR = "+v8.4a,+fullfp16,+dotprod,+rcpc,+pauth,+lse,+crc,+aes,+sha2,+sm4,+sha3,+i8mm,+bf16"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("module")
    ap.add_argument("ranges")
    ap.add_argument("--lift", required=True)
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    if work.startswith(nso.ROOT + os.sep):
        sys.exit("work directory must be outside the repository")
    name = os.path.basename(a.module)
    n = nso.parse(a.module)
    text = nso.load_segments(n)["text"]
    ranges = [tuple(int(x, 16) for x in l.split()) for l in open(a.ranges)]
    words = bytearray()
    for s, e in ranges:
        words += text[s:e]
    wpath = os.path.join(work, f"{name}.funcwords.bin")
    open(wpath, "wb").write(words)
    # Lifter acceptance per word.
    apath = wpath + ".accept"
    subprocess.run([a.lift, "accept", wpath, apath], check=True)
    accept = open(apath, "rb").read()
    # LLVM names: wrap the words in an ELF and disassemble.
    elf = wpath + ".elf"
    subprocess.run([f"{LLVM}/llvm-objcopy", "-I", "binary", "-O", "elf64-littleaarch64",
                    "--rename-section=.data=.text,alloc,load,readonly,code", wpath, elf], check=True)
    p = subprocess.Popen([f"{LLVM}/llvm-objdump", "-d", f"--mattr={MATTR}", "--no-leading-addr", elf],
                         stdout=subprocess.PIPE, text=True, bufsize=1 << 20)
    total = collections.Counter()
    missing = collections.Counter()
    missing_example = {}
    idx = 0
    line_re = re.compile(r"^\s*([0-9a-f]{8})\s+(\S+)(.*)$")
    for line in p.stdout:
        m = line_re.match(line)
        if not m:
            continue
        mn = m.group(2)
        if mn == "<unknown>":
            mn = "<unknown>"
        # Group vector forms by arrangement-free mnemonic; keep the scalar/vector distinction
        # LLVM shows through the first operand's register class.
        ops = m.group(3).strip()
        cls = "v" if re.match(r"v\d+\.", ops) else ("q" if re.match(r"q\d+", ops) else
              ("d" if re.match(r"d\d+", ops) else ("s" if re.match(r"s\d+", ops) else
              ("h" if re.match(r"h\d+", ops) else ""))))
        key = mn + (f" ({cls})" if cls else "")
        total[key] += 1
        if idx < len(accept) and not accept[idx]:
            missing[key] += 1
            missing_example.setdefault(key, f"{m.group(1)}  {mn} {ops}")
        idx += 1
    p.wait()
    n_words = len(words) // 4
    n_missing = sum(missing.values())
    print(f"{name}: {n_words} instructions in {len(ranges)} functions; lifter implements "
          f"{n_words - n_missing} ({100 * (n_words - n_missing) / n_words:.1f}%), {n_missing} not yet")
    print(f"  decoded lines {idx} (should equal instructions)")
    print("  top mnemonics:", ", ".join(f"{k} {v}" for k, v in total.most_common(40)))
    print("  not implemented, by count:")
    for k, v in missing.most_common(80):
        print(f"    {v:8d}  {k:24s} e.g. {missing_example[k]}")
    with open(os.path.join(work, f"{name}.insnmix.txt"), "w") as f:
        for k, v in total.most_common():
            f.write(f"{v}\t{missing.get(k, 0)}\t{k}\n")


if __name__ == "__main__":
    main()
