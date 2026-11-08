#include <errno.h>
/* The game's RomFS, presented as the byte image the SDK expects (it parses RomFS itself from the
 * IStorage that fsp-srv hands out) but built from the extracted directory in the dump: the header
 * and metadata tables are made here in memory, and reads in the data region go to the files.
 *
 * RomFS layout (Switch 1 format, as documented publicly; written from that description):
 *   header (0x50): header size, then (offset, size) of the directory hash table, directory
 *     metadata, file hash table and file metadata, then the data offset (all u64).
 *   directory entry: u32 parent, sibling, first child directory, first file, hash-chain next,
 *     name length; name padded to 4 bytes. File entry: u32 parent, sibling; u64 data offset,
 *     size; u32 hash-chain next, name length; name padded. "None" is 0xFFFFFFFF. Offsets are
 *     relative to their table (data offsets to the data region). The root directory is at 0.
 *   hash of an entry: h = parent offset ^ 123456789, then for each name byte h = ror(h, 5) ^ b;
 *     bucket = h % number of buckets (the table size / 4).
 * Entry order (sorted names) and data placement (16-byte aligned, in file-table order) are ours;
 * the original image's offsets are not reproduced, and nothing reads them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#define NONE 0xffffffffu

typedef struct {
    char *name;
    int parent;
    int *dirs, ndirs, cdirs;
    int *files, nfiles, cfiles;
    uint32_t meta_off;
} Dir;

typedef struct {
    char *name;
    int parent;
    uint64_t size, data_off;
    uint32_t meta_off;
} File;

static char root_path[1024];
static Dir *dirs;
static int ndirs, cdirs;
static File *files;
static int nfiles, cfiles;
static uint8_t *meta;          /* header and tables, [0, data_offset) */
static uint64_t data_offset, total_size;

static int add_dir(const char *name, int parent) {
    if (ndirs == cdirs) dirs = realloc(dirs, sizeof *dirs * (size_t)(cdirs = cdirs ? cdirs * 2 : 64));
    Dir *d = &dirs[ndirs];
    memset(d, 0, sizeof *d);
    d->name = strdup(name);
    d->parent = parent;
    return ndirs++;
}

static void push(int **v, int *n, int *cap, int x) {
    if (*n == *cap) *v = realloc(*v, sizeof **v * (size_t)(*cap = *cap ? *cap * 2 : 8));
    (*v)[(*n)++] = x;
}

typedef struct { char **names; int *is_dir; uint64_t *sizes; int n, cap; } Listing;

static void list_cb(void *ctx, const char *name, int is_dir, uint64_t size) {
    Listing *l = ctx;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->names = realloc(l->names, sizeof *l->names * (size_t)l->cap);
        l->is_dir = realloc(l->is_dir, sizeof *l->is_dir * (size_t)l->cap);
        l->sizes = realloc(l->sizes, sizeof *l->sizes * (size_t)l->cap);
    }
    l->names[l->n] = strdup(name);
    l->is_dir[l->n] = is_dir;
    l->sizes[l->n++] = size;
}

static char *dir_path(int d, char *buf, size_t cap) {
    if (d == 0) { snprintf(buf, cap, "%s", root_path); return buf; }
    char parent[4096];
    dir_path(dirs[d].parent, parent, sizeof parent);
    snprintf(buf, cap, "%s/%s", parent, dirs[d].name);
    return buf;
}

static char **sort_names;  /* for by_name: the scan runs once, single-threaded */
static int by_name(const void *a, const void *b) { return strcmp(sort_names[*(const int *)a], sort_names[*(const int *)b]); }

static void scan(int d) {
    char path[4096];
    dir_path(d, path, sizeof path);
    Listing l = {0};
    if (host_list_dir(path, list_cb, &l)) rt_fatal("romfs: cannot list %s", path);
    /* Sorted by name (byte order) for a deterministic image. */
    int *order = malloc(sizeof *order * (size_t)(l.n ? l.n : 1));
    for (int i = 0; i < l.n; i++) order[i] = i;
    sort_names = l.names;
    qsort(order, (size_t)l.n, sizeof *order, by_name);
    for (int oi = 0; oi < l.n; oi++) {
        int i = order[oi];
        if (l.is_dir[i]) {
            int c = add_dir(l.names[i], d);
            push(&dirs[d].dirs, &dirs[d].ndirs, &dirs[d].cdirs, c);
        } else {
            if (nfiles == cfiles) files = realloc(files, sizeof *files * (size_t)(cfiles = cfiles ? cfiles * 2 : 1024));
            files[nfiles] = (File){.name = strdup(l.names[i]), .parent = d, .size = l.sizes[i]};
            push(&dirs[d].files, &dirs[d].nfiles, &dirs[d].cfiles, nfiles++);
        }
        free(l.names[i]);
    }
    free(order); free(l.names); free(l.is_dir); free(l.sizes);
    for (int i = 0; i < dirs[d].ndirs; i++) scan(dirs[d].dirs[i]);
}

static uint32_t entry_hash(uint32_t parent, const char *name) {
    uint32_t h = parent ^ 123456789u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) h = ((h >> 5) | (h << 27)) ^ *p;
    return h;
}

static uint32_t bucket_count(int n) {
    if (n < 3) return 3;
    uint32_t c = (uint32_t)n | 1;
    for (;; c += 2) {  /* not divisible by small primes: spreads the chains */
        int ok = 1;
        for (uint32_t p = 3; p < 20 && p < c; p += 2) if (c % p == 0) { ok = 0; break; }
        if (ok) return c;
    }
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t name_bytes(const char *n) { return ((uint32_t)strlen(n) + 3) & ~3u; }

/* A ready-made image (a path ending in ".img", e.g. one streamed to the console by
 * `romfstest --image`): reads go straight to the file. */
static char image_path[1024];
static uint64_t image_size;

int romfs_open(const char *dir) {
    size_t n = strlen(dir);
    if (n > 4 && strcmp(dir + n - 4, ".img") == 0) {
        uint8_t hdr[0x50];
        if (host_read_at(dir, 0, hdr, sizeof hdr) != (long)sizeof hdr) return -1;
        snprintf(image_path, sizeof image_path, "%s", dir);
        uint64_t data_off;
        memcpy(&data_off, hdr + 0x48, 8);
        /* The size is the end of the last file's data; take it from the file itself. */
        uint64_t step = 1ull << 40, sz = 0;
        uint8_t b;
        for (; step; step >>= 1)
            if (host_read_at(dir, sz + step - 1, &b, 1) == 1) sz += step;
        image_size = sz;
        rt_log("romfs: image %s, 0x%llx bytes, data at 0x%llx", dir, (unsigned long long)image_size, (unsigned long long)data_off);
        return 0;
    }
    snprintf(root_path, sizeof root_path, "%s", dir);
    uint64_t t0 = host_ticks_ns();
    add_dir("", 0);
    scan(0);
    /* Directory and file table offsets, in index order (root first). */
    uint32_t dir_meta_size = 0, file_meta_size = 0;
    for (int i = 0; i < ndirs; i++) { dirs[i].meta_off = dir_meta_size; dir_meta_size += 0x18 + name_bytes(dirs[i].name); }
    for (int i = 0; i < nfiles; i++) { files[i].meta_off = file_meta_size; file_meta_size += 0x20 + name_bytes(files[i].name); }
    uint32_t dir_buckets = bucket_count(ndirs), file_buckets = bucket_count(nfiles);
    uint64_t dir_hash_off = 0x200, dir_hash_size = 4ull * dir_buckets;
    uint64_t dir_meta_off = dir_hash_off + dir_hash_size;
    uint64_t file_hash_off = (dir_meta_off + dir_meta_size + 15) & ~15ull, file_hash_size = 4ull * file_buckets;
    uint64_t file_meta_off = file_hash_off + file_hash_size;
    data_offset = (file_meta_off + file_meta_size + 0x1ff) & ~0x1ffull;
    meta = calloc(1, data_offset);
    put64(meta + 0x00, 0x50);
    put64(meta + 0x08, dir_hash_off);  put64(meta + 0x10, dir_hash_size);
    put64(meta + 0x18, dir_meta_off);  put64(meta + 0x20, dir_meta_size);
    put64(meta + 0x28, file_hash_off); put64(meta + 0x30, file_hash_size);
    put64(meta + 0x38, file_meta_off); put64(meta + 0x40, file_meta_size);
    put64(meta + 0x48, data_offset);
    uint8_t *dh = meta + dir_hash_off, *dm = meta + dir_meta_off, *fh = meta + file_hash_off, *fm = meta + file_meta_off;
    memset(dh, 0xff, dir_hash_size);
    memset(fh, 0xff, file_hash_size);
    uint64_t data = 0;
    for (int i = 0; i < nfiles; i++) {
        File *f = &files[i];
        f->data_off = data;
        data = (data + f->size + 15) & ~15ull;
    }
    total_size = data_offset + data;
    for (int i = 0; i < ndirs; i++) {
        Dir *d = &dirs[i];
        uint8_t *e = dm + d->meta_off;
        uint32_t parent = dirs[d->parent].meta_off;
        uint32_t sibling = NONE;
        if (i != 0) {
            Dir *p = &dirs[d->parent];
            for (int k = 0; k + 1 < p->ndirs; k++) if (p->dirs[k] == i) sibling = dirs[p->dirs[k + 1]].meta_off;
        }
        put32(e + 0x00, parent);
        put32(e + 0x04, sibling);
        put32(e + 0x08, d->ndirs ? dirs[d->dirs[0]].meta_off : NONE);
        put32(e + 0x0c, d->nfiles ? files[d->files[0]].meta_off : NONE);
        uint32_t b = entry_hash(parent, d->name) % dir_buckets;
        uint32_t head; memcpy(&head, dh + 4 * b, 4);
        put32(e + 0x10, head);
        put32(dh + 4 * b, d->meta_off);
        put32(e + 0x14, (uint32_t)strlen(d->name));
        memcpy(e + 0x18, d->name, strlen(d->name));
    }
    for (int i = 0; i < nfiles; i++) {
        File *f = &files[i];
        uint8_t *e = fm + f->meta_off;
        Dir *p = &dirs[f->parent];
        uint32_t parent = p->meta_off, sibling = NONE;
        for (int k = 0; k + 1 < p->nfiles; k++) if (p->files[k] == i) sibling = files[p->files[k + 1]].meta_off;
        put32(e + 0x00, parent);
        put32(e + 0x04, sibling);
        put64(e + 0x08, f->data_off);
        put64(e + 0x10, f->size);
        uint32_t b = entry_hash(parent, f->name) % file_buckets;
        uint32_t head; memcpy(&head, fh + 4 * b, 4);
        put32(e + 0x18, head);
        put32(fh + 4 * b, f->meta_off);
        put32(e + 0x1c, (uint32_t)strlen(f->name));
        memcpy(e + 0x20, f->name, strlen(f->name));
    }
    rt_log("romfs: %d directories, %d files, image 0x%llx bytes (tables 0x%llx), built in %llu ms", ndirs, nfiles,
           (unsigned long long)total_size, (unsigned long long)data_offset, (unsigned long long)((host_ticks_ns() - t0) / 1000000));
    return 0;
}

uint64_t romfs_size(void) { return image_path[0] ? image_size : total_size; }

static void file_path(int i, char *buf, size_t cap) {
    char d[4096];
    dir_path(files[i].parent, d, sizeof d);
    snprintf(buf, cap, "%s/%s", d, files[i].name);
}

uint64_t rt_stat_romfs_bytes, rt_stat_romfs_reads;

int romfs_read(uint64_t off, void *buf, uint64_t n) {
    __atomic_add_fetch(&rt_stat_romfs_bytes, n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rt_stat_romfs_reads, 1, __ATOMIC_RELAXED);
    if (image_path[0]) {
        if (off + n > image_size) return -1;
        for (uint64_t done = 0; done < n;) {
            long r = host_read_at(image_path, off + done, (uint8_t *)buf + done, (size_t)(n - done));
            if (r <= 0) return -1;
            done += (uint64_t)r;
        }
        return 0;
    }
    uint8_t *out = buf;
    if (off + n > total_size || off + n < off) return -1;
    if (off < data_offset) {
        uint64_t k = data_offset - off < n ? data_offset - off : n;
        memcpy(out, meta + off, k);
        out += k; off += k; n -= k;
    }
    while (n) {
        uint64_t d = off - data_offset;
        /* Last file starting at or before d. */
        int lo = 0, hi = nfiles - 1;
        while (lo < hi) {
            int mid = (lo + hi + 1) / 2;
            if (files[mid].data_off <= d) lo = mid; else hi = mid - 1;
        }
        File *f = &files[lo];
        uint64_t in_file = d - f->data_off, k;
        if (in_file < f->size) {
            k = f->size - in_file < n ? f->size - in_file : n;
            char path[4096];
            file_path(lo, path, sizeof path);
            long r = host_read_at(path, in_file, out, (size_t)k);
            if (r != (long)k) {
                MemRegion m;
                mem_query((uint64_t)(uintptr_t)out, &m);
                rt_fatal("romfs: short read of %s at 0x%llx: %ld of %llu bytes (errno %d) into 0x%llx (guest state 0x%x perm %u)",
                         path, (unsigned long long)in_file, r, (unsigned long long)k, errno, (unsigned long long)(uintptr_t)out,
                         m.state, m.perm);
            }
        } else {  /* alignment padding after the file */
            uint64_t next = lo + 1 < nfiles ? files[lo + 1].data_off : total_size - data_offset;
            k = next - d < n ? next - d : n;
            memset(out, 0, k);
        }
        out += k; off += k; n -= k;
    }
    return 0;
}
