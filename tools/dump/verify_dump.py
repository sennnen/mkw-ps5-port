#!/usr/bin/env python3
"""Check a game dump before Phase 1 and print what identifies it.

  verify_dump.py [DUMP_DIR]      (default: MKW_DUMP_DIR from config/local.env)

Expects DUMP_DIR/<label>/exefs and DUMP_DIR/<label>/romfs (one <label> per base game, update or
DLC as dumped). For every ExeFS module it prints the container magic and the 32-byte module (build)
ID; for main.npdm the program ID. The layouts read here are the Switch 1 ones (NSO0 header with
the module ID at 0x40; META/ACI0 with the program ID at ACI0+0x10): **unverified for Switch 2**,
and the script says so when a magic does not match. Writes a SHA-256 manifest to
logs/dump-manifest-<label>.txt (outside git). Reads only; changes nothing in the dump.
"""
import hashlib, os, struct, sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


def dump_dir():
    if len(sys.argv) > 1:
        return sys.argv[1]
    for line in open(os.path.join(ROOT, "config", "local.env")):
        if line.startswith("MKW_DUMP_DIR="):
            return line.split("=", 1)[1].strip().strip('"')
    sys.exit("no dump directory given and MKW_DUMP_DIR not set")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def module_info(path):
    with open(path, "rb") as f:
        head = f.read(0x100)
    magic = head[:4]
    if magic == b"NSO0":
        return f"NSO0, module id {head[0x40:0x60].hex()}"
    return f"magic {magic!r} (not NSO0: Switch 2 format differs from Switch 1, or not a module)"


def npdm_info(path):
    data = open(path, "rb").read()
    if data[:4] != b"META":
        return f"magic {data[:4]!r} (not META)"
    aci_off, = struct.unpack_from("<I", data, 0x70)
    if data[aci_off:aci_off + 4] != b"ACI0":
        return "META, but no ACI0 at the expected offset"
    pid, = struct.unpack_from("<Q", data, aci_off + 0x10)
    name = data[0x20:0x30].split(b"\0")[0].decode(errors="replace")
    return f"META, name {name!r}, program id {pid:016x}"


def main():
    base = dump_dir()
    if os.path.abspath(base).startswith(ROOT + os.sep):
        sys.exit(f"{base} is inside the repository: the dump must live outside it")
    labels = sorted(d for d in os.listdir(base) if os.path.isdir(os.path.join(base, d)))
    if not labels:
        sys.exit(f"nothing in {base}")
    os.makedirs(os.path.join(ROOT, "logs"), exist_ok=True)
    for label in labels:
        top = os.path.join(base, label)
        print(f"== {label}")
        exefs, romfs = os.path.join(top, "exefs"), os.path.join(top, "romfs")
        for part in (exefs, romfs):
            print(f"  {os.path.basename(part)}: {'present' if os.path.isdir(part) else 'MISSING'}")
        if os.path.isdir(exefs):
            for n in sorted(os.listdir(exefs)):
                p = os.path.join(exefs, n)
                info = npdm_info(p) if n.endswith(".npdm") else module_info(p)
                print(f"  exefs/{n}: {os.path.getsize(p)} bytes, {info}")
        if os.path.isdir(romfs):
            files = sum(len(fs) for _, _, fs in os.walk(romfs))
            size = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(romfs) for f in fs)
            print(f"  romfs: {files} files, {size / 1e9:.2f} GB")
        manifest = os.path.join(ROOT, "logs", f"dump-manifest-{label}.txt")
        with open(manifest, "w") as out:
            for d, _, fs in os.walk(top):
                for f in sorted(fs):
                    p = os.path.join(d, f)
                    out.write(f"{sha256(p)}  {os.path.relpath(p, top)}\n")
        print(f"  sha256 manifest: {os.path.relpath(manifest, ROOT)}")


if __name__ == "__main__":
    main()
