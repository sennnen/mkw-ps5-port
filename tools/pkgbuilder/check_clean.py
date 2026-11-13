#!/usr/bin/env python3
"""Refuse game-derived or sensitive material in the repository (docs/CLEAN_REPO.md). Called by check-clean.sh.

    check_clean.py tree [--verbose]   every file git would take: tracked, and untracked not ignored (the default)
    check_clean.py staged             what the index holds for the files a commit adds or changes (the pre-commit hook)
    check_clean.py history            every blob reachable from any ref, with the commits that added each problem

Two kinds of finding:
  hard   never allowed, allowlist or not: dump containers and executables of the game (NSO, NRO, PFS0, HFS0, NCA, XCI,
         NPDM, RomFS, SELF), game asset formats (BNTX, BFRES, SARC, Yaz0, zstd, BARS, BWAV, BFSTM, ...), compiled
         shaders (SPIR-V files), GPU textures (ASTC, KTX, DDS), packages and disk images, executables and libraries
         (ELF, Mach-O, PE), databases (SQLite), lifted C, key material (hactool-style key lines, title keys, private
         keys, certificates, tokens), forbidden names and folders (dump/, romfs/, exefs/, generated/, logs, ...)
  soft   allowed only for paths in tools/pkgbuilder/clean-allow.txt: any binary file, files over 2 MiB, pictures
         over 32 KiB, fonts, audio and video, SPIR-V embedded as text (0x07230203 words)
Warnings (printed, never fatal): text files with over 1000 32-bit hex literals (copied tables), not allowlisted.
"""

import fnmatch
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
ALLOW_FILE = "tools/pkgbuilder/clean-allow.txt"
SIZE_LIMIT = 2 << 20
PICTURE_LIMIT = 32 << 10
READ = 4 << 20  # bytes of each file looked at

HARD_EXT = {
    # dump containers, executables, keys, tickets
    ".nsp", ".xci", ".nca", ".ncz", ".nsz", ".xcz", ".nso", ".nro", ".npdm", ".nrr", ".keys", ".tik", ".cert",
    ".pfs0", ".hfs0", ".istorage",
    # game asset formats (RomFS)
    ".bntx", ".bfres", ".blarc", ".sarc", ".szs", ".zs", ".zst", ".yaz0", ".byml", ".bgyml", ".bars", ".bwav", ".bfstm",
    ".bfwav", ".bfsha", ".bnsh", ".bflyt", ".bflan", ".bflim", ".msbt", ".msbp", ".pack", ".rstbl",
    # compiled shaders, textures, caches
    ".spv", ".pipecache", ".astc", ".ktx", ".ktx2", ".dds", ".pak",
    # packages, images, executables, libraries, databases, logs
    ".pkg", ".ffpkg", ".exfat", ".ffpfs", ".ffpfsc", ".img", ".iso", ".self", ".sprx", ".prx", ".elf", ".so",
    ".dylib", ".dll", ".exe", ".a", ".o", ".sqlite", ".sqlite3", ".db", ".log",
}
HARD_NAME = {"prod.keys", "title.keys", "dev.keys", "keys.txt", "eboot.bin", "romfs.img", "romfs.bin", "main.npdm",
             "pipeline-cache.bin", "pipeline-keys.bin", "pipeline-keys.use", "pipeline-vsouts.bin", "texbake.pak",
             "local.env", "bindb.sqlite", "seq_nodes.tsv", "hactool", "hactoolnet", "nstool"}
HARD_DIR = re.compile(r"(^|/)(romfs|exefs|spirv|generated|lifted|obj-ps5|ps5-title|ps5-deps|nvidia|captures|logs|"
                      r"padart-src|texbake|refs|unpack)(/|$)|^(game|dump)/", re.I)
EXEFS_NAMES = re.compile(r"(^|/)(main|sdk|rtld|subsdk[0-9])$")
SOFT_EXT_PICTURE = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".tga", ".tif", ".tiff", ".heic", ".psd"}
SOFT_EXT_MEDIA = {".ttf", ".otf", ".woff", ".woff2", ".bfttf", ".bfotf", ".wav", ".ogg", ".opus", ".mp3", ".flac",
                  ".aac", ".m4a", ".mp4", ".mov", ".webm", ".mkv", ".avi", ".ivf", ".h264", ".h265"}
NEVER_ALLOW = {"config/local.env"}
ALWAYS_OK = {"config/local.env.example"}

MAGIC0 = {  # at offset 0
    b"NSO0": "NSO", b"PFS0": "PFS0", b"HFS0": "HFS0", b"META": "NPDM", b"SARC": "SARC", b"Yaz0": "Yaz0",
    b"Yaz1": "Yaz1", b"\x28\xb5\x2f\xfd": "zstd", b"BNTX": "BNTX", b"FRES": "BFRES", b"BARS": "BARS", b"BWAV": "BWAV",
    b"FSTM": "BFSTM", b"FWAV": "BFWAV", b"BNSH": "BNSH", b"FLYT": "BFLYT", b"MsgStdBn": "MSBT",
    b"\x03\x02\x23\x07": "SPIR-V", b"\x13\xab\xa1\x5c": "ASTC", b"\xabKTX 11\xbb": "KTX", b"\xabKTX 20\xbb": "KTX2",
    b"DDS ": "DDS", b"\x7fELF": "ELF", b"\xcf\xfa\xed\xfe": "Mach-O", b"\xce\xfa\xed\xfe": "Mach-O",
    b"\xfe\xed\xfa\xcf": "Mach-O", b"\xca\xfe\xba\xbe": "Mach-O universal", b"SQLite format 3\0": "SQLite",
    b"\x4f\x15\x3d\x1d": "SELF", b"\x54\x14\xf5\xee": "SELF", b"\x7fCNT": "PS4/PS5 package",
}
KEY_LINE = re.compile(
    rb"^\s*(header_key|header_kek_source|header_key_source|master_key_[0-9a-f]{2}|master_kek_[0-9a-f]{2}|"
    rb"master_key_source|titlekek_[0-9a-f]{2}|titlekek_source|key_area_key_\w+|package1_key_[0-9a-f]{2}|"
    rb"package2_key_[0-9a-f]{2}|aes_kek_generation_source|aes_key_generation_source|eticket_rsa_kek\w*|"
    rb"keyblob_\w+|tsec_\w+|mariko_\w+|sd_card_\w+|[0-9a-f]{32})\s*=\s*[0-9a-fA-F]{32,}\s*$", re.M | re.I)
KEYISH_LINES = re.compile(rb"^\s*[a-z][a-z0-9_]{2,40}\s*=\s*[0-9a-fA-F]{32,}\s*$", re.M)
PRIVATE_KEY = re.compile(rb"-----BEGIN [A-Z ]*PRIVATE " rb"KEY-----")
CERTIFICATE = re.compile(rb"-----BEGIN (TRUSTED )?CERTIFICATE-----")
TOKEN = re.compile(rb"\b(gh[pousr]_[A-Za-z0-9]{36}|github_pat_[A-Za-z0-9_]{60,}|AKIA[0-9A-Z]{16}|"
                   rb"sk-[A-Za-z0-9]{40,}|xox[bpas]-[A-Za-z0-9-]{20,})\b")
LIFTED = re.compile(rb"void f_[0-9a-f]{8,12}\(Cpu \*c\)")
MARKER = b"MKW_RECOMP_" b"GENERATED_FROM_GAME_CODE"
SPIRV_TEXT = re.compile(rb"0x07230203\b")
HEX32 = re.compile(rb"\b0x[0-9a-fA-F]{8}\b")


def load_allow() -> list[str]:
    try:
        with open(os.path.join(ROOT, ALLOW_FILE), encoding="utf-8") as f:
            return [l.split("#", 1)[0].strip() for l in f if l.split("#", 1)[0].strip()]
    except OSError:
        return []


ALLOW = load_allow()


def allowed(path: str) -> bool:
    return path not in NEVER_ALLOW and any(fnmatch.fnmatchcase(path, g) for g in ALLOW)


def classify(path: str, size: int, data: bytes) -> tuple[list[str], list[str], list[str]]:
    """(hard, soft, warnings) for one file: its path, full size and first READ bytes."""
    hard, soft, warn = [], [], []
    if path in ALWAYS_OK:
        return hard, soft, warn
    base = os.path.basename(path).lower()
    ext = os.path.splitext(base)[1]
    if ext in HARD_EXT:
        hard.append(f"{ext} file")
    if base in HARD_NAME or base.startswith(("pipeline-cache.seed.", "pipeline-cache.bin", "astc-alpha", "tex-known")):  # astc-alpha: D-117
        hard.append("forbidden name")
    if HARD_DIR.search(path):
        hard.append("forbidden folder")
    binary = b"\0" in data[:8192]
    if binary and EXEFS_NAMES.search(path):
        hard.append("ExeFS module name")
    for magic, what in MAGIC0.items():  # a magic of printable bytes only counts in a binary file
        if data.startswith(magic) and (binary or any(c < 0x20 or c > 0x7e for c in magic)):
            hard.append(f"{what} magic")
    if binary:
        if data[0x10:0x14] == b"NRO0":
            hard.append("NRO magic")
        if data[0x100:0x104] == b"HEAD":
            hard.append("XCI magic")
        if data[0x200:0x204] in (b"NCA3", b"NCA2", b"NCA0"):
            hard.append("NCA magic")
        if data[3:11] == b"EXFAT   ":
            hard.append("exFAT image")
        if len(data) >= 0x50 and data[:8] == b"\x50\0\0\0\0\0\0\0" and data[0x48:0x50] != bytes(8):
            hard.append("RomFS header")
        if data[:2] == b"MZ" and b"PE\0\0" in data[:0x400]:
            hard.append("PE executable")
    if MARKER in data and not path.endswith((".py", ".md", ".sh")) and not path.endswith("check_clean.py"):
        hard.append("lifted C marker")
    if len(LIFTED.findall(data)) > 200:
        hard.append("lifted C (many f_<address> functions)")
    if KEY_LINE.search(data):
        hard.append("key material line")
    if len(KEYISH_LINES.findall(data)) >= 3:
        hard.append("key-file-like lines (name = long hex)")
    if PRIVATE_KEY.search(data):
        hard.append("private key")
    if CERTIFICATE.search(data):
        hard.append("certificate")
    if TOKEN.search(data):
        hard.append("access token")
    # soft: need an allowlist entry
    if size > SIZE_LIMIT:
        soft.append(f"{size >> 20} MiB")
    if binary:
        soft.append("binary file")
    if ext in SOFT_EXT_PICTURE or data[:8] == b"\x89PNG\r\n\x1a\n" or data[:3] == b"\xff\xd8\xff":
        if size > PICTURE_LIMIT:
            soft.append(f"picture over {PICTURE_LIMIT >> 10} KiB")
    if ext in SOFT_EXT_MEDIA:
        soft.append("font, audio or video")
    if not binary and any(len(HEX32.findall(data[m.end():m.end() + 400])) >= 20 for m in SPIRV_TEXT.finditer(data)):
        soft.append("SPIR-V embedded as text")
    if not binary and len(HEX32.findall(data)) > 1000:
        warn.append(f"{len(HEX32.findall(data))} 32-bit hex literals (a copied table?)")
    if allowed(path):
        soft, warn = [], []
    return hard, soft, warn


def git(*args: str) -> bytes:
    return subprocess.run(["git", "-C", ROOT, *args], check=True, capture_output=True).stdout


class Blobs:
    """Reads blobs through one `git cat-file --batch`, keeping READ bytes of each."""

    def __init__(self):
        self.p = subprocess.Popen(["git", "-C", ROOT, "cat-file", "--batch"], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE)

    def read(self, sha: str) -> tuple[int, bytes]:
        self.p.stdin.write(sha.encode() + b"\n")
        self.p.stdin.flush()
        hdr = self.p.stdout.readline().split()
        if len(hdr) < 3:
            return 0, b""
        size = int(hdr[2])
        keep = self.p.stdout.read(min(size, READ))
        left = size - len(keep)
        while left:
            left -= len(self.p.stdout.read(min(left, 8 << 20)))
        self.p.stdout.read(1)  # the newline after the content
        return size, keep


def report(rows: list[tuple[str, list[str], list[str], list[str]]], verbose: bool, label: str, n: int) -> int:
    bad = 0
    for path, hard, soft, warn in rows:
        if hard or soft:
            bad += 1
            why = hard + [s + " (not in " + ALLOW_FILE + ")" for s in soft]
            print(f"check-clean: {path}: {', '.join(why)}")
        elif warn:
            print(f"check-clean: warning: {path}: {', '.join(warn)}")
        elif verbose:
            print(f"ok  {path}")
    print(f"check-clean: {n} {label} checked, {bad} problem(s)")
    return 1 if bad else 0


def tree(verbose: bool) -> int:
    files = [f for f in git("ls-files", "-z", "-c", "-o", "--exclude-standard").decode().split("\0") if f]
    rows = []
    for f in files:
        p = os.path.join(ROOT, f)
        if not os.path.isfile(p) or os.path.islink(p):
            continue
        size = os.path.getsize(p)
        with open(p, "rb") as fh:
            data = fh.read(READ)
        rows.append((f, *classify(f, size, data)))
    return report(rows, verbose, "files", len(rows))


def staged(verbose: bool) -> int:
    names = [f for f in git("diff", "--cached", "--name-only", "-z", "--diff-filter=ACMR").decode().split("\0") if f]
    if not names:
        return 0
    entries = git("ls-files", "-s", "-z", "--", *names).decode().split("\0")
    blobs, rows = Blobs(), []
    for e in entries:
        if not e:
            continue
        meta, path = e.split("\t", 1)
        mode, sha, _ = meta.split()
        if mode == "160000" or mode == "120000":  # submodule, symlink
            continue
        size, data = blobs.read(sha)
        rows.append((path, *classify(path, size, data)))
    return report(rows, verbose, "staged files", len(rows))


def history(verbose: bool) -> int:
    objs = git("rev-list", "--objects", "--all").decode().splitlines()
    pairs = {}
    for line in objs:
        sha, _, path = line.partition(" ")
        if path:
            pairs.setdefault((sha, path), None)
    check = subprocess.run(["git", "-C", ROOT, "cat-file", "--batch-check"], input="\n".join(s for s, _ in pairs).encode(),
                           capture_output=True, check=True).stdout.decode().splitlines()
    kinds = {l.split()[0]: l.split()[1] for l in check if len(l.split()) >= 2}
    blobs, bad, n, seen = Blobs(), 0, 0, {}
    for sha, path in pairs:
        if kinds.get(sha) != "blob":
            continue
        n += 1
        if sha not in seen:
            seen[sha] = blobs.read(sha)
            seen[sha] = (seen[sha][0], seen[sha][1][:READ])
        size, data = seen[sha]
        hard, soft, warn = classify(path, size, data)
        if hard or soft:
            bad += 1
            commits = git("log", "--all", "--format=%h %ad %s", "--date=short", f"--find-object={sha}").decode()
            first = commits.strip().splitlines()[-1] if commits.strip() else "?"
            print(f"check-clean: history: {path} (blob {sha[:12]}, {size} bytes): {', '.join(hard + soft)}; "
                  f"added in {first}")
        elif verbose:
            print(f"ok  {path} {sha[:12]}")
        if len(seen) > 4096:
            seen.clear()
    print(f"check-clean: {n} blob/path pairs in the history checked, {bad} problem(s)")
    return 1 if bad else 0


def main() -> int:
    args = sys.argv[1:]
    verbose = "--verbose" in args
    mode = next((a for a in args if not a.startswith("-")), "tree")
    if mode in ("-h", "--help", "help"):
        print(__doc__)
        return 0
    if mode not in ("tree", "staged", "history"):
        print(f"check-clean: unknown mode {mode} (tree, staged, history)", file=sys.stderr)
        return 2
    return {"tree": tree, "staged": staged, "history": history}[mode](verbose)


if __name__ == "__main__":
    sys.exit(main())
