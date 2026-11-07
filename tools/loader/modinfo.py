#!/usr/bin/env python3
"""Dynamic-linking view of a set of NSO modules: MOD0, dynamic section, symbols, relocations, and
how each module's imports resolve against the others' exports.

  modinfo.py <exefs dir> [--json out.json]     (json goes OUTSIDE the repository)

Reads the modules directly (decompressing with nso.py); writes nothing into the dump.
ELF structures (Elf64_Dyn, Elf64_Sym, Elf64_Rela, SHT_RELR packing) follow the System V ABI / ELF
specification and the AArch64 ELF ABI (relocation numbers).
"""
import argparse, collections, json, os, struct, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nso  # noqa: E402

ROOT = nso.ROOT
DT = {0: "NULL", 1: "NEEDED", 2: "PLTRELSZ", 3: "PLTGOT", 4: "HASH", 5: "STRTAB", 6: "SYMTAB", 7: "RELA", 8: "RELASZ",
      9: "RELAENT", 10: "STRSZ", 11: "SYMENT", 12: "INIT", 13: "FINI", 14: "SONAME", 20: "PLTREL", 23: "JMPREL",
      25: "INIT_ARRAY", 26: "FINI_ARRAY", 27: "INIT_ARRAYSZ", 28: "FINI_ARRAYSZ", 30: "FLAGS", 35: "RELRSZ", 36: "RELR",
      37: "RELRENT", 0x6ffffef5: "GNU_HASH", 0x6ffffffb: "FLAGS_1"}
RELOC = {257: "ABS64", 1025: "GLOB_DAT", 1026: "JUMP_SLOT", 1027: "RELATIVE", 1028: "TLS_DTPMOD", 1029: "TLS_DTPREL",
         1030: "TLS_TPREL", 1031: "TLSDESC", 1032: "IRELATIVE"}
STB = {0: "LOCAL", 1: "GLOBAL", 2: "WEAK", 10: "GNU_UNIQUE"}
STT = {0: "NOTYPE", 1: "OBJECT", 2: "FUNC", 3: "SECTION", 4: "FILE", 6: "TLS", 10: "IFUNC"}


class Module:
    def __init__(self, path):
        self.path = path
        self.file = os.path.basename(path)
        self.nso = nso.parse(path)
        self.img = nso.memory_image(self.nso, nso.load_segments(self.nso))
        u32 = lambda o: struct.unpack_from("<I", self.img, o)[0]
        i32 = lambda o: struct.unpack_from("<i", self.img, o)[0]
        self.mod0 = u32(4)
        assert self.img[self.mod0:self.mod0 + 4] == b"MOD0", "no MOD0"
        f = [self.mod0 + i32(self.mod0 + 4 * k) for k in range(1, 8)]
        self.mod0_fields = dict(zip(["dynamic", "bss_start", "bss_end", "eh_frame_hdr_start", "eh_frame_hdr_end",
                                     "module_object", "extra_field_7"], f))
        self.dyn = collections.defaultdict(list)
        o = self.mod0_fields["dynamic"]
        while True:
            t, v = struct.unpack_from("<qQ", self.img, o)
            if t == 0:
                break
            self.dyn[DT.get(t, hex(t))].append(v)
            o += 16
        self.strtab = self.dyn["STRTAB"][0]
        self.soname = self.cstr(self.dyn["SONAME"][0]) if "SONAME" in self.dyn else None
        self.needed = [self.cstr(x) for x in self.dyn.get("NEEDED", [])]
        self.syms = self.read_syms()
        self.relocs = self.read_relocs()

    def cstr(self, off):
        a = self.strtab + off
        return self.img[a:self.img.index(b"\0", a)].decode(errors="replace")

    def read_syms(self):
        base = self.dyn["SYMTAB"][0]
        # Symbol count from DT_HASH (nchain).
        nchain = struct.unpack_from("<I", self.img, self.dyn["HASH"][0] + 4)[0]
        out = []
        for i in range(nchain):
            name, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", self.img, base + 24 * i)
            out.append(dict(i=i, name=self.cstr(name) if name else "", bind=STB.get(info >> 4, info >> 4),
                            type=STT.get(info & 15, info & 15), shndx=shndx, value=value, size=size))
        return out

    def read_relocs(self):
        rels = []
        for tag, sz in (("RELA", "RELASZ"), ("JMPREL", "PLTRELSZ")):
            if tag in self.dyn:
                a, n = self.dyn[tag][0], self.dyn[sz][0]
                for o in range(a, a + n, 24):
                    off, info, add = struct.unpack_from("<QQq", self.img, o)
                    rels.append((off, RELOC.get(info & 0xffffffff, info & 0xffffffff), info >> 32, add, tag))
        if "RELR" in self.dyn:  # packed relative relocations: address entries and bitmaps
            a, n = self.dyn["RELR"][0], self.dyn["RELRSZ"][0]
            where = 0
            for o in range(a, a + n, 8):
                e, = struct.unpack_from("<Q", self.img, o)
                if not e & 1:
                    rels.append((e, "RELATIVE", 0, None, "RELR"))
                    where = e + 8
                else:
                    for b in range(63):
                        if e >> (b + 1) & 1:
                            rels.append((where + 8 * b, "RELATIVE", 0, None, "RELR"))
                    where += 63 * 8
        return rels

    def imports(self):
        return [s for s in self.syms if s["shndx"] == 0 and s["name"]]

    def exports(self):
        return [s for s in self.syms if s["shndx"] != 0 and s["name"] and s["bind"] in ("GLOBAL", "WEAK", "GNU_UNIQUE")]


def demangle(names):
    tool = "/opt/homebrew/opt/llvm/bin/llvm-cxxfilt"
    p = subprocess.run([tool], input="\n".join(names), capture_output=True, text=True)
    return p.stdout.splitlines() if p.returncode == 0 else names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exefs")
    ap.add_argument("--json")
    a = ap.parse_args()
    order = ["main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4", "subsdk5", "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk", "rtld"]
    mods = [Module(os.path.join(a.exefs, m)) for m in order if os.path.exists(os.path.join(a.exefs, m))]
    exports = {}
    for m in mods:
        for s in m.exports():
            exports.setdefault(s["name"], (m.file, s))
    report = {}
    for m in mods:
        imps = m.imports()
        resolved = collections.Counter()
        unresolved = []
        for s in imps:
            hit = exports.get(s["name"])
            if hit and hit[0] != m.file:
                resolved[hit[0]] += 1
            elif s["bind"] != "WEAK":
                unresolved.append(s["name"])
        kinds = collections.Counter(r[1] for r in m.relocs)
        funcs = sum(1 for s in m.exports() if s["type"] == "FUNC")
        print(f"== {m.file} (soname {m.soname!r}, needed {m.needed})")
        print("  MOD0: " + ", ".join(f"{k} {v:#x}" for k, v in m.mod0_fields.items()))
        print(f"  symbols {len(m.syms)}: {len(m.exports())} exported ({funcs} functions), {len(imps)} imported")
        print(f"  imports resolved: {dict(resolved)}; unresolved strong: {len(unresolved)}")
        print(f"  relocations: {dict(kinds)}")
        if unresolved:
            print("  first unresolved: " + ", ".join(demangle(unresolved[:8])))
        report[m.file] = dict(soname=m.soname, needed=m.needed, mod0=m.mod0_fields, dyn={k: v for k, v in m.dyn.items()},
                              exports=[(s["name"], s["type"], s["value"], s["size"]) for s in m.exports()],
                              imports=[(s["name"], s["type"], s["bind"]) for s in imps],
                              unresolved=unresolved, reloc_kinds=dict(kinds), resolved=dict(resolved))
    if a.json:
        out = os.path.abspath(a.json)
        if out.startswith(ROOT + os.sep):
            sys.exit("refusing to write game-derived data inside the repository")
        json.dump(report, open(out, "w"))
        print(f"wrote {out}")


if __name__ == "__main__":
    main()
