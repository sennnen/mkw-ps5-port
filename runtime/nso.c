/* NSO modules: decompress and place at a chosen guest address, record their regions the way
 * Horizon reports them (text: Code r-x, ro: Code r--, data and bss: CodeData rw-), and look up
 * exported symbols. Layout as established in BINARY_MAP.md (Switch 1 NSO0, verified by hashes in
 * tools/loader/nso.py; this C version is checked against it by tools/boottest). No relocation is
 * done here: rtld does that itself, as on the console. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

static uint32_t u32le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* LZ4 block decoder (lz4_Block_format.md), bounded on both sides. Returns bytes written or -1. */
static long lz4_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap) {
    size_t i = 0, o = 0;
    while (i < n) {
        unsigned token = src[i++];
        size_t lit = token >> 4;
        if (lit == 15) { unsigned b; do { if (i >= n) return -1; b = src[i++]; lit += b; } while (b == 255); }
        if (i + lit > n || o + lit > cap) return -1;
        memcpy(dst + o, src + i, lit); i += lit; o += lit;
        if (i >= n) break;
        if (i + 2 > n) return -1;
        size_t off = src[i] | (size_t)src[i + 1] << 8; i += 2;
        if (off == 0 || off > o) return -1;
        size_t ml = token & 15;
        if (ml == 15) { unsigned b; do { if (i >= n) return -1; b = src[i++]; ml += b; } while (b == 255); }
        ml += 4;
        if (o + ml > cap) return -1;
        for (size_t k = 0; k < ml; k++, o++) dst[o] = dst[o - off];  /* overlapping copies repeat */
    }
    return (long)o;
}

typedef struct { uint32_t file_off, mem_off, size, comp; } Seg;

static int parse(const uint8_t *f, size_t len, Seg seg[3], uint32_t *flags, uint32_t *bss) {
    if (len < 0x100 || memcmp(f, "NSO0", 4) != 0) return -1;
    *flags = u32le(f + 0xc);
    for (int i = 0; i < 3; i++) {
        seg[i].file_off = u32le(f + 0x10 + 0x10 * i);
        seg[i].mem_off = u32le(f + 0x14 + 0x10 * i);
        seg[i].size = u32le(f + 0x18 + 0x10 * i);
        seg[i].comp = u32le(f + 0x60 + 4 * i);
    }
    *bss = u32le(f + 0x3c);
    return 0;
}

uint64_t nso_image_size(const void *file, size_t len) {
    Seg s[3]; uint32_t flags, bss;
    if (parse(file, len, s, &flags, &bss)) return 0;
    return ((uint64_t)s[2].mem_off + s[2].size + bss + 0xfff) & ~0xfffull;
}

static const Module *loaded[8];
static int nloaded;

int nso_load(const void *file, size_t len, uint64_t base, const char *name, Module *m) {
    const uint8_t *f = file;
    Seg s[3]; uint32_t flags, bss;
    if (parse(f, len, s, &flags, &bss)) return -1;
    uint8_t *dst = (uint8_t *)(uintptr_t)base;
    for (int i = 0; i < 3; i++) {
        int compressed = flags >> i & 1;
        size_t clen = compressed ? s[i].comp : s[i].size;
        if ((size_t)s[i].file_off + clen > len) return -1;
        if (compressed) {
            if (lz4_decode(f + s[i].file_off, clen, dst + s[i].mem_off, s[i].size) != (long)s[i].size) return -1;
        } else {
            memcpy(dst + s[i].mem_off, f + s[i].file_off, s[i].size);
        }
        /* The segment SHA-256 is checked by the offline tools; not repeated here. */
    }
    memset(dst + s[2].mem_off + s[2].size, 0, bss);
    memset(m, 0, sizeof *m);
    strncpy(m->name, name, sizeof m->name - 1);
    m->base = base;
    m->size = nso_image_size(file, len);
    m->text_size = s[1].mem_off;            /* text region runs up to ro */
    m->ro_off = s[1].mem_off;
    m->ro_size = s[2].mem_off - s[1].mem_off;
    m->data_off = s[2].mem_off;
    m->data_size = m->size - s[2].mem_off;  /* data and bss */
    m->bss_size = bss;
    mem_set(base, m->text_size, MS_CODE, MP_R | MP_X);
    mem_set(base + m->ro_off, m->ro_size, MS_CODE, MP_R);
    mem_set(base + m->data_off, m->data_size, MS_CODEDATA, MP_R | MP_W);
    if (nloaded < 8) loaded[nloaded++] = m;
    return 0;
}

/* The module's dynamic symbol table (MOD0 -> dynamic -> DT_SYMTAB/STRTAB/HASH), as offsets. */
static int dynsyms(const Module *m, uint64_t *symtab, uint64_t *strtab, uint32_t *nsym) {
    const uint8_t *img = (const uint8_t *)(uintptr_t)m->base;
    uint32_t mod0 = u32le(img + 4);
    if (memcmp(img + mod0, "MOD0", 4)) return -1;
    const uint8_t *dyn = img + mod0 + (int32_t)u32le(img + mod0 + 4);
    uint64_t hash = 0;
    *symtab = *strtab = 0;
    for (const uint64_t *d = (const uint64_t *)dyn; d[0]; d += 2) {
        if (d[0] == 6) *symtab = d[1];
        else if (d[0] == 5) *strtab = d[1];
        else if (d[0] == 4) hash = d[1];
    }
    if (!*symtab || !*strtab || !hash) return -1;
    /* Before rtld runs these are offsets; afterwards rtld may have rebased them: accept both. */
    if (*symtab >= m->base) { *symtab -= m->base; *strtab -= m->base; hash -= m->base; }
    *nsym = u32le(img + hash + 4);
    return 0;
}

uint64_t rt_export(const char *module, const char *symbol) {
    for (int i = 0; i < nloaded; i++)
        if (strcmp(loaded[i]->name, module) == 0) return module_export(loaded[i], symbol);
    return 0;
}

/* "module+off (symbol+delta)" for diagnostics, using the nearest exported symbol at or below. */
const char *module_symbolize(uint64_t addr) {
    static char buf[2][320];
    static int which;
    char *out = buf[which ^= 1];
    for (int i = 0; i < nloaded; i++) {
        const Module *m = loaded[i];
        if (addr < m->base || addr - m->base >= m->size) continue;
        uint64_t off = addr - m->base, symtab, strtab, best = 0;
        uint32_t nsym;
        const char *name = 0;
        const uint8_t *img = (const uint8_t *)(uintptr_t)m->base;
        if (!dynsyms(m, &symtab, &strtab, &nsym))
            for (uint32_t k = 0; k < nsym; k++) {
                const uint8_t *e = img + symtab + 24 * k;
                uint64_t value;
                memcpy(&value, e + 8, 8);
                if ((e[4] & 15) != 2 || !(e[6] | e[7] << 8) || value > off || value < best) continue;  /* FUNC, defined */
                best = value;
                name = (const char *)img + strtab + u32le(e);
            }
        if (name) snprintf(out, sizeof buf[0], "%s+0x%llx (%s+0x%llx)", m->name, (unsigned long long)off, name, (unsigned long long)(off - best));
        else snprintf(out, sizeof buf[0], "%s+0x%llx", m->name, (unsigned long long)off);
        return out;
    }
    const char *nn = native_name(addr);
    if (nn) snprintf(out, sizeof buf[0], "native:%s", nn);
    else snprintf(out, sizeof buf[0], "0x%llx", (unsigned long long)addr);
    return out;
}

/* Guest call stack from the frame-pointer chain (frames are {previous fp, lr} in guest memory). */
void rt_backtrace(CpuState *c) {
    rt_log("  lr  %s", module_symbolize(c->x[30]));
    uint64_t fp = c->x[29];
    for (int i = 0; i < 32 && fp && !(fp & 15); i++) {
        MemRegion r;
        mem_query(fp, &r);
        if (!(r.perm & MP_W)) break;
        const uint64_t *f = (const uint64_t *)(uintptr_t)fp;
        if (!f[1]) break;
        rt_log("  #%-2d %s", i, module_symbolize(f[1]));
        if (f[0] <= fp) break;
        fp = f[0];
    }
}

/* Exported symbols. */
uint64_t module_export(const Module *m, const char *symbol) {
    const uint8_t *img = (const uint8_t *)(uintptr_t)m->base;
    uint32_t mod0 = u32le(img + 4);
    if (memcmp(img + mod0, "MOD0", 4)) return 0;
    const uint8_t *dyn = img + mod0 + (int32_t)u32le(img + mod0 + 4);
    uint64_t symtab = 0, strtab = 0, hash = 0;
    for (const uint64_t *d = (const uint64_t *)dyn; d[0]; d += 2) {
        if (d[0] == 6) symtab = d[1];
        else if (d[0] == 5) strtab = d[1];
        else if (d[0] == 4) hash = d[1];
    }
    if (!symtab || !strtab || !hash) return 0;
    /* Before rtld runs these are offsets; afterwards rtld may have rebased them: accept both. */
    if (symtab >= m->base) { symtab -= m->base; strtab -= m->base; hash -= m->base; }
    uint32_t nsym = u32le(img + hash + 4);
    for (uint32_t i = 0; i < nsym; i++) {
        const uint8_t *e = img + symtab + 24 * i;
        uint32_t name = u32le(e);
        uint16_t shndx = (uint16_t)(e[6] | e[7] << 8);
        uint64_t value;
        memcpy(&value, e + 8, 8);
        if (shndx && name && strcmp((const char *)img + strtab + name, symbol) == 0) return m->base + value;
    }
    return 0;
}

/* NPDM META header (Switch 1 layout, values checked against main.npdm: flags 0x37, priority 44,
 * core 0, 1 MiB stack). */
int npdm_parse(const void *file, size_t len, Npdm *out) {
    const uint8_t *f = file;
    if (len < 0x80 || memcmp(f, "META", 4)) return -1;
    out->flags = f[0xc];
    out->main_priority = f[0xe];
    out->main_core = f[0xf];
    out->main_stack_size = u32le(f + 0x1c);
    out->system_resource_size = u32le(f + 0x14);  /* Switch 1 META layout; 0x10 (0x0c000000 here) is unknown */
    /* ACI0 kernel capabilities: ThreadInfo (low bits 0111) gives the priority and core ranges. */
    uint32_t aci = u32le(f + 0x70), aci_size = u32le(f + 0x74);
    out->core_mask = 1ull << out->main_core;
    out->priority_mask = 0;
    if (aci + 0x38 <= len && memcmp(f + aci, "ACI0", 4) == 0) {
        uint32_t kc = u32le(f + aci + 0x30), kc_size = u32le(f + aci + 0x34);
        for (uint32_t k = 0; k + 4 <= kc_size && aci + kc + k + 4 <= len; k += 4) {
            uint32_t v = u32le(f + aci + kc + k);
            if ((v & 0xf) == 0x7) {
                unsigned lo_prio = (v >> 4) & 63, hi_prio = (v >> 10) & 63, min_core = (v >> 16) & 255, max_core = (v >> 24) & 255;
                out->core_mask = 0;
                for (unsigned cc = min_core; cc <= max_core && cc < 64; cc++) out->core_mask |= 1ull << cc;
                for (unsigned pp = hi_prio; pp <= lo_prio && pp < 64; pp++) out->priority_mask |= 1ull << pp;
            }
        }
    }
    /* ACI0 service access control: entries of a control byte (low 3 bits: name length - 1, bit 7:
     * server) and the name. Client entries are the services this program may open. */
    out->nservices = 0;
    if (aci + 0x30 <= len && memcmp(f + aci, "ACI0", 4) == 0) {
        uint32_t sac = aci + u32le(f + aci + 0x28), sac_size = u32le(f + aci + 0x2c);
        for (uint32_t k = 0; k < sac_size && sac + k < len;) {
            uint8_t ctl = f[sac + k];
            unsigned n = (ctl & 7) + 1;
            if (!(ctl & 0x80) && out->nservices < 64 && sac + k + 1 + n <= len) {
                memcpy(out->services[out->nservices], f + sac + k + 1, n);
                out->services[out->nservices++][n] = 0;
            }
            k += 1 + n;
        }
    }
    (void)aci_size;
    return 0;
}
