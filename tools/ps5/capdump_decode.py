#!/usr/bin/env python3
"""Decode logs/<TITLE>/capdump.json (from titles/capdump) into Markdown, naming feature fields and
formats from vulkan_core.h.

  capdump_decode.py logs/PPSA99201/capdump.json path/to/vulkan_core.h > docs/hardware/vulkan-capdump.md
"""
import json, re, sys


def parse_header(path):
    src = open(path).read()
    structs = {}
    for m in re.finditer(r"typedef struct (\w+) \{(.*?)\} \1;", src, re.S):
        fields = re.findall(r"^\s*(?:const\s+)?(\w+)\s*\*?\s*(\w+)(?:\[[^\]]*\])?;", m.group(2), re.M)
        structs[m.group(1)] = [(t, n) for t, n in fields if n not in ("sType", "pNext")]
    formats = {}
    for m in re.finditer(r"^\s*VK_FORMAT_(\w+) = (\d+),", src, re.M):
        formats.setdefault(int(m.group(1 + 1)), m.group(1))
    bits = {}
    for m in re.finditer(r"static const VkFormatFeatureFlagBits2 VK_FORMAT_FEATURE_2_(\w+)_BIT(?:_KHR|_EXT)? = (0x[0-9A-Fa-f]+)ULL;", src):
        bits.setdefault(int(m.group(2), 16), m.group(1))
    return structs, formats, bits


def flag_names(v, bits):
    return [bits.get(1 << i, f"bit{i}") for i in range(64) if v >> i & 1]


def main():
    d = json.load(open(sys.argv[1]))
    structs, formats, bits = parse_header(sys.argv[2])
    out = []
    w = out.append
    v = d["api_version"]
    w(f"- Device: **{d['device_name']}**, Vulkan {v >> 22}.{(v >> 12) & 0x3ff}.{v & 0xfff}, "
      f"driver {d['driver_name']} ({d['driver_info']}), conformance version {d['conformance']}")
    w(f"- Vendor 0x{d['vendor_id']:x}, device id 0x{d['device_id']:x}")
    w(f"- Largest plain-mmap PROT_NONE reservation inside a title process: "
      f"{'none of 1 GiB or more' if not d['title_vm_reserve_log2'] else '2^%d bytes' % d['title_vm_reserve_log2']}")
    w("")
    w("### Memory")
    for i, h in enumerate(d["memory_heaps"]):
        w(f"- heap {i}: {h['size'] >> 20} MiB, flags {h['flags']} ({'DEVICE_LOCAL' if h['flags'] & 1 else 'host'}), budget {h['budget'] >> 20} MiB")
    tnames = {1: "DEVICE_LOCAL", 2: "HOST_VISIBLE", 4: "HOST_COHERENT", 8: "HOST_CACHED", 64: "DEVICE_COHERENT_AMD", 128: "DEVICE_UNCACHED_AMD"}
    for i, t in enumerate(d["memory_types"]):
        w(f"- type {i}: heap {t['heap']}, " + "|".join(n for b, n in tnames.items() if t["flags"] & b))
    w("")
    w("### Queues")
    qn = {1: "GRAPHICS", 2: "COMPUTE", 4: "TRANSFER", 8: "SPARSE"}
    for i, q in enumerate(d["queue_families"]):
        w(f"- family {i}: {q['count']} queue(s), " + "|".join(n for b, n in qn.items() if q["flags"] & b) + f", timestamp bits {q['timestampValidBits']}")
    w("")
    w("### Shader float behaviour, subgroups")
    w("- " + ", ".join(f"{k} {v}" for k, v in d["float_controls"].items()))
    w("- subgroup: " + ", ".join(f"{k} {v}" for k, v in d["subgroup"].items()))
    w("")
    w("### Limits")
    w("| limit | value |\n|---|---|")
    for k, val in d["limits"].items():
        if k != "_end":
            w(f"| {k} | {val} |")
    for k, val in d["misc_properties"].items():
        w(f"| {k} | {val} |")
    w("")
    w("### Features not supported")
    w("Every feature struct below was queried; listed are the fields reported as 0 (unlisted fields are supported).")
    w("")
    for sname, vals in d["features"].items():
        if sname == "_end":
            continue
        fields = structs.get(sname, [])
        names = [n for t, n in fields if t == "VkBool32"]
        if len(vals) == len(names) + 1:  # tail padding of an 8-byte-aligned struct
            vals = vals[:-1]
        if len(names) != len(vals):
            w(f"- {sname}: {sum(vals)}/{len(vals)} supported (field names unavailable: header mismatch)")
            continue
        off = [n for n, x in zip(names, vals) if not x]
        w(f"- **{sname}**: {len(vals) - len(off)}/{len(vals)} supported" + (f"; not: {', '.join(off)}" if off else ""))
    w("")
    w(f"### Device extensions ({len(d['device_extensions'])})")
    w(", ".join(sorted(d["device_extensions"])))
    w("")
    w("### Formats")
    w("Formats with any support (optimal-tiling features abbreviated: S sampled, F linear filter, C colour attachment, "
      "B blend, D depth/stencil, I storage image, A storage atomic, T transfer). Compressed families summarised first.")
    w("")
    fam = {"BC": 0, "ETC2": 0, "EAC": 0, "ASTC": 0}
    famn = {k: 0 for k in fam}
    for k in formats.values():
        for f in fam:
            if k.startswith(f + ("_" if f != "BC" else "")) or (f == "BC" and re.match(r"BC\d", k)):
                famn[f] += 1
    for code, (lin, opt, buf) in d["formats"].items():
        n = formats.get(int(code), code)
        for f in fam:
            if str(n).startswith(f) and opt & 1:
                fam[f] += 1
    for f in fam:
        w(f"- {f}: {fam[f]} of {famn[f]} formats sampleable")
    w("")
    short = {"SAMPLED_IMAGE": "S", "SAMPLED_IMAGE_FILTER_LINEAR": "F", "COLOR_ATTACHMENT": "C", "COLOR_ATTACHMENT_BLEND": "B",
             "DEPTH_STENCIL_ATTACHMENT": "D", "STORAGE_IMAGE": "I", "STORAGE_IMAGE_ATOMIC": "A", "TRANSFER_DST": "T"}
    w("| format | optimal | buffer bits |\n|---|---|---|")
    for code, (lin, opt, buf) in sorted(d["formats"].items(), key=lambda x: int(x[0])):
        names = set(flag_names(opt, bits))
        w(f"| {formats.get(int(code), code)} | {''.join(s for k, s in short.items() if k in names)} | 0x{buf:x} |")
    print("\n".join(out))


if __name__ == "__main__":
    main()
