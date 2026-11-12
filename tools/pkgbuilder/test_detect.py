#!/usr/bin/env python3
"""Tests of dump.py's detection and normalisation on small synthetic inputs (fake headers, no game data).

    python3 -I tools/pkgbuilder/test_detect.py        (uses build/tools/romfstest for the RomFS image case when built)

Every case builds its input in a temporary folder, runs `dump.py prepare` (MKW_PKGB_ROMFS_MIN=3 so a 3-file RomFS
passes) and checks the outcome or the error message.
"""

import os
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DUMP = HERE / "dump.py"
GOOD_ID = bytes.fromhex("9e244438c3d8ef1c") + bytes(24)
BAD_ID = bytes.fromhex("0123456789abcdef") + bytes(24)


def nso(build_id: bytes) -> bytes:
    return b"NSO0" + bytes(0x3C) + build_id + bytes(0x100)


def make_exefs(d: Path, build_id: bytes = GOOD_ID) -> Path:
    d.mkdir(parents=True, exist_ok=True)
    for m in ("main", "rtld", "sdk", "subsdk0"):
        (d / m).write_bytes(nso(build_id if m == "main" else bytes([len(m)]) * 32))
    (d / "main.npdm").write_bytes(b"META" + bytes(0x80))
    return d


def make_romfs(d: Path, n: int = 3) -> Path:
    (d / "Layout").mkdir(parents=True, exist_ok=True)
    for i in range(n):
        (d / ("Layout" if i % 2 else "") / f"f{i}.bin").write_bytes(bytes([i]) * (100 + i))
    return d


def pfs0(entries: list[tuple[str, bytes]]) -> bytes:
    strs = b"".join(n.encode() + b"\0" for n, _ in entries)
    strs += bytes(-len(strs) % 0x20)
    tab, off, noff = b"", 0, 0
    for n, data in entries:
        tab += struct.pack("<QQII", off, len(data), noff, 0)
        off += len(data)
        noff += len(n) + 1
    return b"PFS0" + struct.pack("<II", len(entries), len(strs)) + bytes(4) + tab + strs + b"".join(d for _, d in entries)


def run(work: Path, *inputs, env=None) -> tuple[int, str]:
    e = dict(os.environ, MKW_PKGB_ROMFS_MIN="3", **(env or {}))
    r = subprocess.run([sys.executable, "-I", str(DUMP), "prepare", "--work", str(work), *map(str, inputs)],
                       capture_output=True, text=True, env=e, check=False)
    return r.returncode, r.stdout + r.stderr


def field(out: str, key: str) -> str:
    return next(l.split("=", 1)[1] for l in out.splitlines() if l.startswith(key + "="))


failures = 0


def case(name: str, ok: bool, out: str = "") -> None:
    global failures
    print(f"{'pass' if ok else 'FAIL'}  {name}")
    if not ok:
        failures += 1
        print("      " + out.strip().replace("\n", "\n      "))


def main() -> int:
    t = Path(tempfile.mkdtemp(prefix="pkgb-test-"))
    try:
        # 1. a plain folder: exefs/ + romfs/ at the top -> a folder of links in the work dir
        d = t / "plain"
        make_exefs(d / "exefs"), make_romfs(d / "romfs")
        rc, out = run(t / "w1", d)
        root = Path(field(out, "DUMP_ROOT")) if rc == 0 else Path("/")
        case("folder exefs/ + romfs/", rc == 0 and (root / "base/exefs/main").is_file()
             and (root / "base/romfs").is_symlink(), out)

        # 2. OunceCake-like: <dump>/base/{exefs,romfs} plus an update -> used in place, base chosen
        d = t / "ounce"
        make_exefs(d / "base/exefs"), make_romfs(d / "base/romfs")
        make_exefs(d / "update/exefs", BAD_ID), make_romfs(d / "update/romfs", 1)
        rc, out = run(t / "w2", d)
        case("OunceCake base/ + update/ used in place", rc == 0 and field(out, "DUMP_ROOT") == str(d.resolve()), out)

        # 3. the same again: answered from the cache
        rc, out = run(t / "w2", d)
        case("second check from the cache", rc == 0 and "unchanged since the last check" in out, out)

        # 4. wrong version
        d = t / "old"
        make_exefs(d / "exefs", BAD_ID), make_romfs(d / "romfs")
        rc, out = run(t / "w4", d)
        case("not 1.0.0 is refused", rc == 1 and "not Mario Kart World 1.0.0" in out, out)

        # 5. an incomplete RomFS
        d = t / "short"
        make_exefs(d / "exefs"), make_romfs(d / "romfs", 2)
        rc, out = run(t / "w5", d)
        case("incomplete RomFS is refused", rc == 1 and "incomplete copy" in out, out)

        # 6. zip and tar.gz of a plain folder
        z = t / "dump.zip"
        with zipfile.ZipFile(z, "w") as zf:
            for p in (t / "plain").rglob("*"):
                zf.write(p, Path("MKW") / p.relative_to(t / "plain"))
        rc, out = run(t / "w6", z)
        case("zip archive", rc == 0, out)
        tg = t / "dump.tgz"
        with tarfile.open(tg, "w:gz") as tf:
            tf.add(t / "plain", arcname="MKW")
        rc, out = run(t / "w7", tg)
        case("tar.gz archive", rc == 0, out)
        bad = t / "evil.zip"
        with zipfile.ZipFile(bad, "w") as zf:
            zf.writestr("../escape.txt", "x")
        rc, out = run(t / "w7b", bad)
        case("zip with a path outside is refused", rc == 1 and "outside the unpack folder" in out, out)

        # 7. ExeFS as a PFS0 file plus a romfs/ folder, given as two inputs
        ex = make_exefs(t / "exsrc")
        pf = t / "exefs.nsp"
        pf.write_bytes(pfs0([(p.name, p.read_bytes()) for p in sorted(ex.iterdir())]))
        rc, out = run(t / "w8", pf, t / "plain/romfs")
        case("ExeFS PFS0 + romfs/ folder", rc == 0 and "ExeFS as a PFS0" in out, out)

        # 8. RomFS image (made by the repository's romfstest) + exefs/ folder: extracted and compared
        rt = ROOT / "build/tools/romfstest"
        if rt.is_file():
            img = t / "romfs.img"
            with open(img, "wb") as f:
                subprocess.run([str(rt), "--image", str(t / "plain/romfs")], stdout=f, check=True)
            rc, out = run(t / "w9", t / "plain/exefs", img)
            same = rc == 0 and subprocess.run(["diff", "-r", str(t / "plain/romfs"), str(t / "w9/romfs-extracted")],
                                              capture_output=True).returncode == 0
            case("romfs.img + exefs/: extracted tree equals the source", same, out)
        else:
            print("skip  romfs.img case (no build/tools/romfstest: ninja -C build)")

        # 9. encrypted containers without a tool: a clear message
        nsp = t / "game.nsp"
        nsp.write_bytes(pfs0([("0123456789abcdef0123456789abcdef.nca", bytes(0x400)), ("x.tik", bytes(0x2C0))]))
        xci = t / "game.xci"
        xci.write_bytes(bytes(0x100) + b"HEAD" + bytes(0x200))
        nca = t / "program.nca"
        nca.write_bytes(os.urandom(0x400))
        for p in (nsp, xci, nca):
            rc, out = run(t / f"w10{p.suffix}", p, env={"MKW_HACTOOL": "", "MKW_KEYS": ""})
            case(f"{p.suffix} without a tool asks for MKW_HACTOOL + MKW_KEYS", rc == 1 and "MKW_HACTOOL" in out, out)

        # 10. NSP through a stand-in for hactool (writes a fake program): the plumbing, not real decryption
        fake = t / "fakehactool"
        fake.write_text(f"""#!/bin/sh
ex="" rf=""
while [ $# -gt 1 ]; do case "$1" in --exefsdir) ex=$2; shift ;; --romfsdir) rf=$2; shift ;; esac; shift; done
mkdir -p "$ex" "$rf" && cp -R "{t}/plain/exefs/." "$ex/" && cp -R "{t}/plain/romfs/." "$rf/"
""")
        fake.chmod(0o755)
        keys = t / "dummy.keys"
        keys.write_text("not_a_real_key = 00\n")
        rc, out = run(t / "w11", nsp, env={"MKW_HACTOOL": str(fake), "MKW_KEYS": str(keys)})
        case("NSP through MKW_HACTOOL (stand-in tool)", rc == 0 and "--exefsdir" in out, out)

        # 11. something else
        junk = t / "junk.bin"
        junk.write_bytes(b"hello" * 100)
        rc, out = run(t / "w12", junk)
        case("unknown file is refused", rc == 1 and "not a dump form" in out, out)
        rc, out = run(t / "w13", t / "nothing-here")
        case("missing path is refused", rc == 1 and "no such file" in out, out)
    finally:
        shutil.rmtree(t, ignore_errors=True)
    print(f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
