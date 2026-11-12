#!/usr/bin/env python3
"""Find, normalise and check the user's Mario Kart World dump for the PS5 package builder (tools/pkgbuilder/build.sh).

    dump.py detect PATH...                      what each input is (by content, not by name)
    dump.py prepare --work DIR PATH...          normalise to DIR/dump/base/{exefs,romfs} (or the dump's own folder when
                                                it already has base/exefs and base/romfs), check it is 1.0.0, print
                                                KEY=VALUE lines (DUMP_ROOT, DUMP_ID, ...) for the shell

Forms (decided by magic bytes; names only pick between candidates):
  folder        exefs/ (main = NSO0, main.npdm = META) and romfs/, at the top or up to three levels below (OunceCake's
                FTP dump: <label>/exefs + <label>/romfs, "base" preferred); exefs may be any folder of loose NSOs
  RomFS image   romfs.img / romfs.bin (Switch RomFS, header 0x50): extracted into the work dir (pure Python)
  ExeFS PFS0    a decrypted exefs.pfs0 / exefs.nsp (PFS0 holding main, main.npdm): unpacked (pure Python)
  archive       .zip, .tar(.gz/.bz2/.xz/.zst) of any of the above: unpacked into the work dir; .7z with 7zz/7z on PATH
  NSP           PFS0 holding .nca files: unpacked here, each NCA then decrypted by an external tool (below)
  XCI           "HEAD" at 0x100: external tool only
  NCA           encrypted (or decrypted, "NCA3" at 0x200): external tool only
External tool (NSP, XCI, NCA): MKW_HACTOOL (hactool or hactoolnet, same options used: -k, -t, --exefsdir, --romfsdir,
--securedir, --titlekey) and MKW_KEYS (the user's own prod.keys dumped from their own console). Never bundled.
UNVERIFIED for Switch 2 containers: their key set and NCA layout may differ from the Switch 1's; only decrypted folders
(OunceCake) were tried with this port.

The game version check is mkw-recomp's (mkwr/tools/prepare/prepare.py): exefs/main's NSO build id starts with
9e244438c3d8ef1c (1.0.0) and the RomFS has at least 95 % of 1.0.0's 205 660 files.
"""

import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import zipfile
from pathlib import Path

MAIN_BUILD_ID = "9e244438c3d8ef1c"  # mkwr/tools/prepare/prepare.py MAIN_BUILD_ID
ROMFS_FILES = 205_660  # mkwr/tools/prepare/prepare.py ROMFS_FILES
ROMFS_MIN = int(os.environ.get("MKW_PKGB_ROMFS_MIN", int(ROMFS_FILES * 0.95)))  # tests lower it
EXEFS_MODULES = ("main", "main.npdm", "rtld", "sdk", "subsdk0")
NONE = 0xFFFFFFFF


class Failed(Exception):
    pass


def head(p: Path, n: int = 0x210) -> bytes:
    try:
        with open(p, "rb") as f:
            return f.read(n)
    except OSError:
        return b""


# ---- what a file is
def romfs_header(p: Path):
    """The 10 u64 of a Switch RomFS header, or None when p is not one."""
    h = head(p, 0x50)
    if len(h) < 0x50:
        return None
    v = struct.unpack("<10Q", h)
    size = p.stat().st_size
    if v[0] != 0x50 or not (0x50 <= v[1] < size and 0x50 <= v[3] < size and 0x50 <= v[5] < size and 0x50 <= v[7] < size):
        return None
    if v[9] > size or v[4] < 0x18 or v[8] > size:
        return None
    return v


def pfs0_entries(p: Path):
    """[(name, offset, size)] of a PFS0 (offsets absolute), or None."""
    with open(p, "rb") as f:
        h = f.read(16)
        if len(h) < 16 or h[:4] != b"PFS0":
            return None
        n, strsz = struct.unpack_from("<II", h, 4)
        if n > 100000:
            return None
        tab = f.read(n * 0x18)
        strs = f.read(strsz)
    base = 16 + n * 0x18 + strsz
    out = []
    for i in range(n):
        off, size, noff = struct.unpack_from("<QQI", tab, i * 0x18)
        name = strs[noff:strs.index(b"\0", noff)].decode("utf-8", "replace")
        out.append((name, base + off, size))
    return out


def kind(p: Path) -> str:
    if p.is_dir():
        return "folder"
    h = head(p)
    if h[:4] == b"NSO0":
        return "nso"
    if h[:4] == b"META":
        return "npdm"
    if h[:4] == b"PFS0":
        names = [e[0] for e in pfs0_entries(p) or []]
        if "main" in names and "main.npdm" in names:
            return "exefs-pfs0"
        if any(n.endswith(".nca") or n.endswith(".ncz") for n in names):
            return "nsp"
        return "pfs0"
    if h[0x100:0x104] == b"HEAD":
        return "xci"
    if h[0x200:0x204] in (b"NCA3", b"NCA2", b"NCA0"):
        return "nca-decrypted"
    if h[:4] == b"PK\x03\x04":
        return "zip"
    if h[257:262] == b"ustar" or h[:2] == b"\x1f\x8b" or h[:3] == b"BZh" or h[:6] == b"\xfd7zXZ\0" \
            or h[:4] == b"\x28\xb5\x2f\xfd":
        return "tar"
    if h[:6] == b"7z\xbc\xaf\x27\x1c":
        return "7z"
    if romfs_header(p):
        return "romfs-image"
    if p.suffix.lower() in (".nca", ".ncz"):
        return "nca"  # encrypted: nothing readable in the header without keys
    if p.suffix.lower() in (".nsz", ".xcz"):
        return "compressed-container"
    return "unknown"


def describe(p: Path) -> str:
    k = kind(p)
    return {
        "folder": "folder",
        "nso": "NSO module (one ExeFS file)",
        "npdm": "NPDM (main.npdm)",
        "exefs-pfs0": "ExeFS as a PFS0 image (decrypted)",
        "nsp": "NSP (PFS0 of NCAs: encrypted, needs MKW_HACTOOL + MKW_KEYS)",
        "pfs0": "PFS0 without ExeFS or NCAs",
        "xci": "XCI game-card image (encrypted, needs MKW_HACTOOL + MKW_KEYS)",
        "nca-decrypted": "NCA with a plain header (needs MKW_HACTOOL)",
        "nca": "NCA (encrypted, needs MKW_HACTOOL + MKW_KEYS)",
        "zip": "zip archive",
        "tar": "tar archive",
        "7z": "7z archive (needs 7zz or 7z on PATH)",
        "romfs-image": "RomFS image (romfs.img / romfs.bin)",
        "compressed-container": "NSZ/XCZ (compressed: decompress with nsz first, then give the NSP/XCI)",
        "unknown": "not a known dump form",
    }[k]


# ---- what a folder holds
def is_exefs(d: Path) -> bool:
    return head(d / "main", 4) == b"NSO0" and head(d / "main.npdm", 4) == b"META"


def walk(top: Path, depth: int = 3):
    """Folders below top (top first), at most depth levels, not into romfs trees."""
    yield top
    if depth == 0:
        return
    try:
        subs = sorted((e for e in os.scandir(top) if e.is_dir()), key=lambda e: e.name)
    except OSError:
        return
    for e in subs:
        if e.name.lower() == "romfs" or e.name.startswith("."):
            continue
        yield from walk(Path(e.path), depth - 1)


def rank(p: Path) -> int:
    s = str(p).lower()
    return (0 if "base" in s else 1) + (2 if ("update" in s or "patch" in s or "dlc" in s) else 0)


def scan_folder(top: Path):
    """(exefs dirs, romfs dirs, romfs images, other files worth unpacking) in top."""
    exefs, romfs, imgs, files = [], [], [], []
    for d in walk(top):
        if is_exefs(d):
            exefs.append(d)
        r = d / "romfs"
        if r.is_dir():
            romfs.append(r)
        try:
            entries = list(os.scandir(d))
        except OSError:
            continue
        for e in entries:
            if not e.is_file() or e.name.startswith("."):
                continue
            p = Path(e.path)
            if e.stat().st_size > (1 << 20) and kind(p) == "romfs-image":
                imgs.append(p)
            elif kind(p) in ("exefs-pfs0", "nsp", "xci", "nca", "nca-decrypted", "zip", "tar", "7z",
                             "compressed-container"):
                files.append(p)
    key = lambda p: (rank(p), len(p.parts))  # noqa: E731
    return sorted(exefs, key=key), sorted(romfs, key=key), sorted(imgs, key=key), sorted(files, key=key)


# ---- identity
def build_id(nso: Path) -> str:
    h = head(nso, 0x60)
    if h[:4] != b"NSO0":
        raise Failed(f"{nso} is not an NSO (decrypted ExeFS needed)")
    return h[0x40:0x60].hex()


def count_files(romfs: Path) -> int:
    n, stack = 0, [romfs]
    while stack:
        with os.scandir(stack.pop()) as it:
            for e in it:
                if e.is_dir(follow_symlinks=False):
                    stack.append(e.path)
                else:
                    n += 1
    return n


def check(exefs: Path, romfs: Path, romfs_count: int | None = None) -> dict:
    missing = [m for m in EXEFS_MODULES if not (exefs / m).is_file()]
    if missing:
        raise Failed(f"ExeFS {exefs} lacks {', '.join(missing)}")
    bid = build_id(exefs / "main")
    if not bid.startswith(MAIN_BUILD_ID):
        raise Failed(f"exefs/main is not Mario Kart World 1.0.0: build id {bid[:16]}, the port supports only 1.0.0 "
                     f"({MAIN_BUILD_ID}...). An update's exefs replaces main: give the base game's.")
    n = count_files(romfs) if romfs_count is None else romfs_count
    if n < ROMFS_MIN:
        raise Failed(f"the RomFS ({romfs}) has {n} files, 1.0.0 has {ROMFS_FILES}: an incomplete copy")
    ids = {m: build_id(exefs / m) for m in ("main", "sdk", "subsdk0", "rtld")}
    npdm = hashlib.sha256((exefs / "main.npdm").read_bytes()).hexdigest()
    ident = hashlib.sha256(json.dumps([ids, npdm, n]).encode()).hexdigest()[:16]
    return {"exefs": str(exefs), "romfs": str(romfs), "main_build_id": ids["main"], "romfs_files": n,
            "dump_id": ident}


# ---- unpacking
def safe_dest(root: Path, name: str) -> Path:
    d = (root / name).resolve()
    if not str(d).startswith(str(root.resolve()) + os.sep):
        raise Failed(f"archive member {name!r} points outside the unpack folder")
    return d


def copy_range(src: Path, off: int, size: int, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    with open(src, "rb") as f, open(dst, "wb") as o:
        f.seek(off)
        while size:
            b = f.read(min(size, 8 << 20))
            if not b:
                raise Failed(f"{src} ends early")
            o.write(b)
            size -= len(b)


def unpack_pfs0(p: Path, out: Path) -> Path:
    for name, off, size in pfs0_entries(p) or []:
        copy_range(p, off, size, safe_dest(out, name))
    return out


def extract_romfs(img: Path, out: Path) -> Path:
    """A Switch RomFS image into a folder (pure Python; tables per the format: directory and file metadata entries)."""
    v = romfs_header(img)
    if not v:
        raise Failed(f"{img} is not a RomFS image")
    _, _, _, dmeta_off, dmeta_size, _, _, fmeta_off, fmeta_size, data_off = v
    part = out.with_name(out.name + ".part")
    shutil.rmtree(part, ignore_errors=True)
    with open(img, "rb") as f:
        f.seek(dmeta_off)
        dm = f.read(dmeta_size)
        f.seek(fmeta_off)
        fm = f.read(fmeta_size)
        n = 0

        def name_at(tab: bytes, off: int, hdr: int) -> str:
            ln = struct.unpack_from("<I", tab, off + hdr - 4)[0]
            s = tab[off + hdr: off + hdr + ln].decode("utf-8")
            if not s or "/" in s or "\\" in s or s in (".", ".."):
                raise Failed(f"{img}: bad entry name {s!r}")
            return s

        stack = [(0, part)]
        while stack:
            doff, path = stack.pop()
            path.mkdir(parents=True, exist_ok=True)
            _, _, child, file_, _, _ = struct.unpack_from("<6I", dm, doff)
            while file_ != NONE:
                _, sib, foff, fsize, _, _ = struct.unpack_from("<IIQQII", fm, file_)
                dst = path / name_at(fm, file_, 0x20)
                with open(dst, "wb") as o:
                    f.seek(data_off + foff)
                    left = fsize
                    while left:
                        b = f.read(min(left, 8 << 20))
                        if not b:
                            raise Failed(f"{img} ends early")
                        o.write(b)
                        left -= len(b)
                n += 1
                file_ = sib
            while child != NONE:
                _, sib, _, _, _, _ = struct.unpack_from("<6I", dm, child)
                stack.append((child, path / name_at(dm, child, 0x18)))
                child = sib
    shutil.rmtree(out, ignore_errors=True)
    part.rename(out)
    return out


def unpack_archive(p: Path, out: Path) -> Path:
    part = out.with_name(out.name + ".part")
    shutil.rmtree(part, ignore_errors=True)
    part.mkdir(parents=True)
    k = kind(p)
    if k == "zip":
        with zipfile.ZipFile(p) as z:
            for m in z.infolist():
                safe_dest(part, m.filename)
            z.extractall(part)
    elif k == "tar":
        if head(p, 4) == b"\x28\xb5\x2f\xfd":
            try:
                from compression import zstd  # Python 3.14
            except ImportError:
                raise Failed(f"{p}: a .tar.zst needs Python 3.14 (uv run) or unpack it first") from None
            with zstd.open(p, "rb") as zf, tarfile.open(fileobj=zf, mode="r|") as t:
                t.extractall(part, filter="data")
        else:
            with tarfile.open(p) as t:
                t.extractall(part, filter="data")
    elif k == "7z":
        tool = shutil.which("7zz") or shutil.which("7z")
        if not tool:
            raise Failed(f"{p} is a 7z archive: install 7-Zip (brew install sevenzip) or unpack it first")
        subprocess.run([tool, "x", "-y", f"-o{part}", str(p)], check=True, stdout=subprocess.DEVNULL)
    shutil.rmtree(out, ignore_errors=True)
    part.rename(out)
    return out


def hactool() -> tuple[str, str]:
    tool, keys = os.environ.get("MKW_HACTOOL", ""), os.environ.get("MKW_KEYS", "")
    if not tool or not (shutil.which(tool) or Path(tool).is_file()):
        raise Failed("this dump is encrypted (NSP/XCI/NCA): set MKW_HACTOOL to hactool or hactoolnet and MKW_KEYS to "
                     "your own prod.keys from your own console (never shared, never in this repository), or dump "
                     "the decrypted ExeFS and RomFS with OunceCake instead (docs/BUILD.md). UNVERIFIED for Switch 2 "
                     "containers.")
    if not keys or not Path(keys).is_file():
        raise Failed(f"MKW_KEYS ({keys or 'unset'}) is not a file: the user's own prod.keys is needed")
    return tool, keys


def tik_titlekey(folder: Path) -> str | None:
    """The common ticket's title key (hex) from a .tik beside the NCAs (signature type 0x10004 layout), or None."""
    for t in folder.glob("*.tik"):
        b = t.read_bytes()
        if len(b) >= 0x2B0 and struct.unpack_from("<I", b, 0)[0] == 0x10004:
            return b[0x180:0x190].hex()
    return None


def decrypt_ncas(ncas: list[Path], out: Path, log) -> Path:
    tool, keys = hactool()
    tk = tik_titlekey(ncas[0].parent) if ncas else None
    for nca in sorted(ncas, key=lambda p: -p.stat().st_size):  # the program NCA is the largest
        dst = out / nca.stem
        shutil.rmtree(dst, ignore_errors=True)
        cmd = [tool, "-k", keys, "-t", "nca", "--exefsdir", str(dst / "exefs"), "--romfsdir", str(dst / "romfs")]
        if tk:
            cmd += ["--titlekey", tk]
        log(f"dump: {' '.join(cmd)} {nca}")
        r = subprocess.run([*cmd, str(nca)], capture_output=True, text=True, check=False)
        if is_exefs(dst / "exefs") and (dst / "romfs").is_dir():
            return dst
        log(f"dump: {nca.name}: no program content ({(r.stderr or r.stdout).strip()[-200:]})")
    raise Failed("no NCA gave an ExeFS and a RomFS: wrong keys, a missing ticket, an update-only package (the port "
                 "needs the base game 1.0.0), or a Switch 2 container the tool cannot read (UNVERIFIED)")


# ---- resolve the inputs
def resolve(inputs: list[Path], work: Path, log) -> tuple[Path, Path]:
    unpack = work / "unpack"
    exefs, romfs = None, None
    queue = list(inputs)
    seen = set()
    while queue and not (exefs and romfs):
        p = queue.pop(0).resolve()
        if p in seen:
            continue
        seen.add(p)
        if not p.exists():
            raise Failed(f"{p}: no such file or folder")
        k = kind(p)
        log(f"dump: {p}: {describe(p)}")
        tag = hashlib.sha256(str(p).encode()).hexdigest()[:8]
        if k == "folder" and p.name.lower() == "romfs" and not is_exefs(p):
            romfs = romfs or p
        elif k == "folder":
            ex, rd, imgs, files = scan_folder(p)
            ok = [d for d in ex if build_id(d / "main").startswith(MAIN_BUILD_ID)]
            if not exefs and (ok or ex):
                exefs = (ok or ex)[0]
                if len(ex) > 1:
                    log(f"dump: ExeFS candidates {', '.join(map(str, ex))}: using {exefs}")
            if not romfs and (rd or imgs):
                romfs = rd[0] if rd else imgs[0]
            if not (exefs and romfs):
                queue = files + queue
        elif k == "nso" or k == "npdm":
            if not exefs and is_exefs(p.parent):
                exefs = p.parent
        elif k == "romfs-image":
            romfs = romfs or p
        elif k == "exefs-pfs0":
            exefs = exefs or unpack_pfs0(p, unpack / f"exefs-{tag}")
        elif k in ("zip", "tar", "7z"):
            done = unpack / f"{p.stem}-{tag}"
            if not (done / ".complete").is_file():
                log(f"dump: unpacking {p} into {done}")
                unpack_archive(p, done)
                (done / ".complete").write_text(str(p))
            queue.insert(0, done)
        elif k == "nsp":
            raw = unpack / f"nsp-{tag}"
            shutil.rmtree(raw, ignore_errors=True)
            unpack_pfs0(p, raw)
            got = decrypt_ncas(sorted(raw.glob("*.nca")), unpack / f"nca-{tag}", log)
            queue.insert(0, got)
        elif k == "xci":
            tool, keys = hactool()
            sec = unpack / f"xci-{tag}"
            shutil.rmtree(sec, ignore_errors=True)
            subprocess.run([tool, "-k", keys, "-t", "xci", "--securedir", str(sec), str(p)], check=False,
                           stdout=subprocess.DEVNULL)
            ncas = sorted(sec.glob("*.nca"))
            if not ncas:
                raise Failed(f"{p}: the XCI's secure partition gave no NCAs (keys? UNVERIFIED for Switch 2 cards)")
            queue.insert(0, decrypt_ncas(ncas, unpack / f"nca-{tag}", log))
        elif k in ("nca", "nca-decrypted"):
            queue.insert(0, decrypt_ncas([p], unpack / f"nca-{tag}", log))
        elif k == "compressed-container":
            raise Failed(f"{p}: NSZ/XCZ are compressed NSP/XCI: decompress them (nsz -D) and give the result")
        else:
            raise Failed(f"{p}: not a dump form this builder knows ({describe(p)}); see docs/BUILD.md")
    if not exefs:
        raise Failed("no ExeFS found (a folder with main = NSO0 and main.npdm = META). Give the folder OunceCake "
                     "wrote, an exefs/ folder, or a container with your keys (docs/BUILD.md)")
    if not romfs:
        raise Failed("no RomFS found (a romfs/ folder or a romfs.img / romfs.bin image)")
    return exefs, romfs


def prepare(inputs: list[Path], work: Path) -> dict:
    work.mkdir(parents=True, exist_ok=True)
    log = lambda s: print(s, file=sys.stderr)  # noqa: E731
    cache = work / "dump.json"
    fp = []
    for p in inputs:
        if not p.exists():
            raise Failed(f"{p}: no such file or folder")
        st = p.resolve().stat()
        fp.append([str(p.resolve()), st.st_size, st.st_mtime_ns])
    old = json.loads(cache.read_text()) if cache.is_file() else {}
    if old.get("inputs") == fp and Path(old.get("root", "/nonexistent"), "base/exefs/main").is_file() \
            and old.get("main_mtime") == (Path(old["root"]) / "base/exefs/main").stat().st_mtime_ns:
        log(f"dump: unchanged since the last check ({old['dump_id']})")
        return old
    exefs, romfs = resolve(inputs, work, log)
    if romfs.is_file():
        out = work / "romfs-extracted"
        stamp = work / "romfs-extracted.source"
        want = f"{romfs} {romfs.stat().st_size} {romfs.stat().st_mtime_ns}"
        if not (stamp.is_file() and stamp.read_text() == want):
            free = shutil.disk_usage(work).free
            if free < romfs.stat().st_size * 1.05:
                raise Failed(f"extracting {romfs} needs {romfs.stat().st_size >> 30} GiB free in {work}")
            log(f"dump: extracting the RomFS image {romfs} into {out} (~{romfs.stat().st_size >> 30} GiB)")
            extract_romfs(romfs, out)
            stamp.write_text(want)
        romfs = out
    info = check(exefs, romfs)
    # The pipeline (tools/ps5/*.sh) reads $MKW_DUMP_DIR/base/{exefs,romfs}: the dump's own folder when it has that
    # shape (no change to any path the existing build was made with), else a folder of links in the work dir.
    if exefs.name == "exefs" and romfs == exefs.parent / "romfs" and exefs.parent.name == "base":
        root = exefs.parent.parent
    else:
        root = work / "dump"
        base = root / "base"
        base.mkdir(parents=True, exist_ok=True)
        for name, target in (("exefs", exefs), ("romfs", romfs)):
            link = base / name
            if link.is_symlink() or link.exists():
                link.unlink()
            link.symlink_to(target.resolve())
    info.update(root=str(root), inputs=fp, main_mtime=(root / "base/exefs/main").stat().st_mtime_ns)
    cache.write_text(json.dumps(info, indent=1))
    return info


def main() -> int:
    if len(sys.argv) < 2 or sys.argv[1] in ("-h", "--help"):
        print(__doc__)
        return 0
    cmd, args = sys.argv[1], sys.argv[2:]
    try:
        if cmd == "detect":
            for a in args:
                p = Path(a)
                print(f"{a}: {describe(p) if p.exists() else 'missing'}")
                if p.is_dir():
                    ex, rd, imgs, files = scan_folder(p)
                    for d in ex:
                        print(f"  exefs  {d}  build id {build_id(d / 'main')[:16]}"
                              f"{' (1.0.0)' if build_id(d / 'main').startswith(MAIN_BUILD_ID) else ' (not 1.0.0)'}")
                    for d in rd + imgs:
                        print(f"  romfs  {d}")
                    for f in files:
                        print(f"  file   {f}: {describe(f)}")
            return 0
        if cmd == "prepare":
            if args[:1] != ["--work"] or len(args) < 3:
                print("usage: dump.py prepare --work DIR PATH...", file=sys.stderr)
                return 2
            info = prepare([Path(a) for a in args[2:]], Path(args[1]))
            for k in ("root", "exefs", "romfs", "main_build_id", "romfs_files", "dump_id"):
                print(f"DUMP_{k.upper()}={info[k]}")
            return 0
    except Failed as e:
        print(f"dump: {e}", file=sys.stderr)
        return 1
    print(f"unknown command {cmd}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
