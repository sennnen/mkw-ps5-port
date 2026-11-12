#!/usr/bin/env bash
# Fails when the repository holds anything that looks game-derived or secret, before a commit or a push to the
# (private) GitHub repository. Looks at every file git would take: tracked ones and untracked ones not ignored.
#   tools/pkgbuilder/check-clean.sh [--verbose]
# Checks: size (over 2 MiB), names (dump containers, keys, tickets, RomFS/ExeFS/spirv/generated folders, game asset
# formats, packages and images, logs, config/local.env), magic bytes (NSO0, PFS0, META, NCA, XCI, RomFS, SELF/ELF),
# lifted C (mkw-recomp's "MKW_RECOMP_GENERATED_FROM_GAME_CODE" marker, or hundreds of f_<address>(Cpu *c) functions),
# key material (prod.keys / title.keys lines, private keys). Our own art (tools/ps5/pad_art.swift's pictures) is made in
# the work dir at build time, so no picture of it is expected here either.
set -euo pipefail
cd "$(dirname "$0")/../.."
verbose=0; [ "${1:-}" = --verbose ] && verbose=1
git ls-files -z -c -o --exclude-standard | python3 -I -c '
import os, re, sys
verbose = sys.argv[1] == "1"
files = [f for f in sys.stdin.buffer.read().decode().split("\0") if f]
LIMIT = 2 << 20
bad_ext = {".nsp", ".xci", ".nca", ".ncz", ".nsz", ".xcz", ".nso", ".nro", ".npdm", ".keys", ".tik", ".cert",
           ".spv", ".pipecache", ".pkg", ".ffpkg", ".exfat", ".ffpfs", ".ffpfsc", ".img", ".self", ".prx", ".elf",
           ".astc", ".bntx", ".bfres", ".blarc", ".sarc", ".szs", ".zs", ".byml", ".bgyml", ".bars", ".bwav", ".bfstm",
           ".bfsha", ".log", ".sqlite"}
bad_name = {"prod.keys", "title.keys", "dev.keys", "eboot.bin", "romfs.img", "main.npdm", "pipeline-cache.bin",
            "pipeline-keys.bin", "pipeline-keys.use", "pipeline-vsouts.bin", "local.env", "bindb.sqlite", "seq_nodes.tsv"}
bad_dir = re.compile(r"(^|/)(romfs|exefs|spirv|generated|lifted|obj-ps5|ps5-title|ps5-deps|nvidia|captures)(/|$)|^game/", re.I)
allow = {"config/local.env.example"}
key_line = re.compile(rb"^\s*(header_key|master_key_[0-9a-f]{2}|titlekek_[0-9a-f]{2}|key_area_key_\w+|package2_key_[0-9a-f]{2}|[0-9a-f]{32})\s*=\s*[0-9a-fA-F]{32,64}\s*$", re.M | re.I)
lifted = re.compile(rb"void f_[0-9a-f]{8,12}\(Cpu \*c\)")
problems = []
for f in files:
    if f in allow or not os.path.isfile(f):
        continue
    why = []
    size = os.path.getsize(f)
    base = os.path.basename(f).lower()
    ext = os.path.splitext(base)[1]
    if size > LIMIT:
        why.append(f"{size >> 20} MiB")
    if ext in bad_ext:
        why.append(f"{ext} file")
    if base.startswith("pipeline-cache.seed.") or base.startswith("pipeline-cache.bin"):   # D-102: compiled game shaders
        why.append("pipeline cache")
    if base in bad_name:
        why.append("name")
    if bad_dir.search(f):
        why.append("folder name")
    with open(f, "rb") as fh:
        head = fh.read(0x210)
        body = head + fh.read(min(size, 4 << 20))
    binary = b"\0" in body[:8192]
    magic = binary and {b"NSO0": "NSO", b"PFS0": "PFS0", b"META": "NPDM", b"HFS0": "HFS0", b"\x4f\x15\x3d\x1d": "SELF",
             b"\x54\x14\xf5\xee": "SELF", b"\x7fELF": "ELF"}.get(head[:4])
    if magic:
        why.append(f"{magic} magic")
    if binary and head[0x100:0x104] == b"HEAD":
        why.append("XCI magic")
    if binary and head[0x200:0x204] in (b"NCA3", b"NCA2"):
        why.append("NCA magic")
    if binary and len(head) >= 0x50 and head[:8] == b"\x50\0\0\0\0\0\0\0" and head[0x48:0x50] != bytes(8):
        why.append("RomFS header")
    if b"MKW_RECOMP_GENERATED_FROM_GAME_CODE" in body and not f.endswith((".py", ".md", ".sh")):
        why.append("lifted C marker")
    if len(lifted.findall(body)) > 200:
        why.append("lifted C (many f_<address> functions)")
    if key_line.search(body):
        why.append("key material line")
    if re.search(rb"-----BEGIN [A-Z ]*PRIVATE " rb"KEY-----", body):
        why.append("private key")
    if why:
        problems.append(f + ": " + ", ".join(why))
    elif verbose:
        print(f"ok  {f}")
for p in problems:
    print(f"check-clean: {p}")
print(f"check-clean: {len(files)} files checked, {len(problems)} problem(s)")
sys.exit(1 if problems else 0)
' "$verbose"
