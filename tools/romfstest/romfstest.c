/* Checks runtime/romfs.c: builds the image from an extracted RomFS directory, then, for every Nth
 * file, finds it through the image's own hash tables (as a RomFS reader does: walk each path
 * component from the root) and compares the bytes read through the image with the file itself.
 *   romfstest <romfs dir> [step]
 *   romfstest --image <romfs dir> [offset length]   writes the image (or a byte range of it) to stdout
 *   romfstest --size <romfs dir>                    prints the image size
 * Prints counts only. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

void rt_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr); }
_Noreturn void rt_fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr); exit(1); }
Layout rt_layout;
void rt_watch_hit(uint64_t a, const char *fn) { (void)a; (void)fn; }
void rt_crash(int sig, uint64_t a) { fprintf(stderr, "crash %d at %llx\n", sig, (unsigned long long)a); }

static uint8_t *img_meta;
static uint64_t h[10];
static uint32_t m32(uint64_t o) { uint32_t v; memcpy(&v, img_meta + o, 4); return v; }
static uint64_t m64(uint64_t o) { uint64_t v; memcpy(&v, img_meta + o, 8); return v; }

static uint32_t hash(uint32_t parent, const char *n, size_t len) {
    uint32_t x = parent ^ 123456789u;
    for (size_t i = 0; i < len; i++) x = ((x >> 5) | (x << 27)) ^ (unsigned char)n[i];
    return x;
}

/* Find a child (dir or file) named n[0..len) of the directory at parent offset. */
static uint32_t lookup(int file, uint32_t parent, const char *n, size_t len) {
    uint64_t ht = file ? h[5] : h[1], hs = file ? h[6] : h[2], mt = file ? h[7] : h[3];
    uint32_t buckets = (uint32_t)(hs / 4);
    uint32_t e = m32(ht + 4 * (hash(parent, n, len) % buckets));
    while (e != 0xffffffffu) {
        uint64_t at = mt + e;
        uint32_t p = m32(at), nl = m32(at + (file ? 0x1c : 0x14));
        const char *en = (const char *)img_meta + at + (file ? 0x20 : 0x18);
        if (p == parent && nl == len && memcmp(en, n, len) == 0) return e;
        e = m32(at + (file ? 0x18 : 0x10));
    }
    return 0xffffffffu;
}

typedef struct { char **paths; int n, cap; } List;
static void walk(const char *root, const char *rel, List *l);
typedef struct { const char *root, *rel; List *l; } Ctx;
static void cb(void *vc, const char *name, int is_dir, uint64_t size) {
    (void)size;
    Ctx *c = vc;
    char r[4096];
    snprintf(r, sizeof r, "%s%s%s", c->rel, *c->rel ? "/" : "", name);
    if (is_dir) { walk(c->root, r, c->l); return; }
    if (c->l->n == c->l->cap) c->l->paths = realloc(c->l->paths, sizeof(char *) * (size_t)(c->l->cap = c->l->cap ? c->l->cap * 2 : 1024));
    c->l->paths[c->l->n++] = strdup(r);
}
static void walk(const char *root, const char *rel, List *l) {
    char p[4096];
    snprintf(p, sizeof p, "%s%s%s", root, *rel ? "/" : "", rel);
    Ctx c = {root, rel, l};
    host_list_dir(p, cb, &c);
}

static int write_image(const char *dir, uint64_t from, uint64_t len) {
    if (romfs_open(dir)) return 1;
    static uint8_t buf[8 << 20];
    uint64_t total = romfs_size();
    if (from > total) from = total;
    if (len > total - from) len = total - from;
    total = from + len;
    for (uint64_t off = from; off < total;) {
        uint64_t n = total - off < sizeof buf ? total - off : sizeof buf;
        if (romfs_read(off, buf, n) || fwrite(buf, 1, n, stdout) != n) { fprintf(stderr, "write failed at 0x%llx\n", (unsigned long long)off); return 1; }
        off += n;
    }
    fprintf(stderr, "romfstest: wrote 0x%llx bytes\n", (unsigned long long)(total - from));
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--image") == 0) return write_image(argv[2], 0, ~0ull);
    if (argc == 5 && strcmp(argv[1], "--image") == 0) return write_image(argv[2], strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0));
    if (argc == 3 && strcmp(argv[1], "--size") == 0) {
        if (romfs_open(argv[2])) return 1;
        printf("%llu\n", (unsigned long long)romfs_size());
        return 0;
    }
    if (argc < 2) { fprintf(stderr, "usage: romfstest <romfs dir> [step]\n"); return 2; }
    int step = argc > 2 ? atoi(argv[2]) : 97;
    if (romfs_open(argv[1])) return 1;
    uint8_t hdr[0x50];
    romfs_read(0, hdr, 0x50);
    memcpy(h, hdr, 0x50);
    img_meta = malloc(h[9]);
    romfs_read(0, img_meta, h[9]);
    List l = {0};
    walk(argv[1], "", &l);
    int checked = 0, bad = 0;
    uint64_t bytes = 0;
    for (int i = 0; i < l.n; i += step) {
        const char *p = l.paths[i];
        uint32_t dir = 0;
        const char *s = p, *slash;
        while ((slash = strchr(s, '/'))) {
            dir = lookup(0, dir, s, (size_t)(slash - s));
            if (dir == 0xffffffffu) break;
            s = slash + 1;
        }
        uint32_t f = dir == 0xffffffffu ? dir : lookup(1, dir, s, strlen(s));
        if (f == 0xffffffffu) { if (bad++ < 5) fprintf(stderr, "not found: %s\n", p); continue; }
        uint64_t off = m64(h[7] + f + 8), size = m64(h[7] + f + 0x10);
        uint64_t n = size < 65536 ? size : 65536;  /* compare the first 64 KiB and the last 4 KiB */
        uint8_t *a = malloc(n + 4096), *b = malloc(n + 4096);
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", argv[1], p);
        romfs_read(h[9] + off, a, n);
        long r = host_read_at(full, 0, b, (size_t)n);
        int same = r == (long)n && memcmp(a, b, n) == 0;
        if (size > 4096) {
            romfs_read(h[9] + off + size - 4096, a, 4096);
            same &= host_read_at(full, size - 4096, b, 4096) == 4096 && memcmp(a, b, 4096) == 0;
        }
        if (!same && bad++ < 5) fprintf(stderr, "content differs: %s\n", p);
        bytes += n;
        free(a); free(b);
        checked++;
    }
    printf("romfstest: %d files listed, %d checked through the image's tables, %d problems, %llu bytes compared\n", l.n, checked, bad,
           (unsigned long long)bytes);
    return bad != 0;
}
