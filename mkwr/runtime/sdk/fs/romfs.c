// Adapted from MacNativeGames games/totk/runtime/romfs.c @ b75be8cf (MIT, Copyright (c) 2026 MacNativeGames
// contributors).
// Read-only game RomFS: the dump's loose romfs/ directory (rt_config()->romfs), walked at fs_init into an in-memory
// index of paths and sizes; each file is opened by its host path when the game opens it. Reads are positional
// (platform.h plat_file_pread), so threads read in parallel without a file-pointer lock. totk-pc-recomp's packed
// romfs.bin (its index, SHA-256 proof and mapping) has no MKW counterpart.
//
// Overlays: files listed in a directory's manifest.tsv are served in place of the originals. Each line names a RomFS
// path, the overlay's size and SHA-256 and the original's SHA-256 ("-" adds a file the RomFS lacks; it is numbered
// after the RomFS's own files, file_count + k in path order). The directories, in this order: MKW_ROMFS_PATCHES and
// MKW_ROMFS_MODS; unset or "0" = none. A missing path, a size or hash mismatch or a changed original stops the start.
// An overlay file is opened when the game opens it; its identity (volume, file id, size, last write) is kept from the
// start check, and an open that finds another file there stops the game.
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "romfs_path.h"
#include "platform/platform.h"
#include "sha256.h"

#define NH 65536                     // RomFS handle slots
#define READ_CHUNK (64u << 20)       // largest single read
#define HASH_CHUNK (8u << 20)
#define ADDED UINT64_MAX             // an added overlay file's index until overlay_init numbers it

typedef struct { uint64_t offset, size; uint32_t name, len; } Entry;
_Static_assert(sizeof(Entry) == 24, "index entry layout");

typedef struct { uint32_t volume, pad; uint64_t file_id, size, write_time, create_time; } Identity;   // no padding
typedef struct { uint64_t index, size; char *path, *name; Identity id; } Overlay;

static uint8_t *index_bytes;
static size_t index_size;
static uint64_t file_count, strings_offset;
static char loose_root[2048];   // set by load_loose_index
static PlatFile *image_file;       // image mode: the RomFS image every handle reads (load_image_index)
static char mount_name[32];
static PlatMutex lock = PLAT_MUTEX_INIT;
static uint64_t handles[NH];         // file index + 1; 0 is free
static uint32_t handle_ovl[NH];      // overlay slot + 1 of an open handle, 0 = original
static PlatFile *handle_file[NH];    // the handle's open overlay file, when handle_ovl is set
static Overlay *overlays;            // sorted by RomFS index after overlay_init
static size_t noverlay, overlay_cap;
static char **added;                 // RomFS paths of the added files, sorted; added[k] is index file_count + k
static size_t nadded;

static void need(int c, const char *m) {
    if (!c) rt_fatal("RomFS: %s", m);
}

static Entry entry(uint64_t i) {
    Entry e;
    memcpy(&e, index_bytes + 24 + i * 24, 24);
    return e;
}
static const char *entry_name(Entry e) { return (const char *)index_bytes + strings_offset + e.name; }

static double now_s(void) { return (double)plat_now_ns() / 1e9; }

// ---- positional reads
// Bytes read at off (0 at or past the end of the file), -1 on an I/O error.
static int64_t read_at(PlatFile *f, void *buf, uint32_t n, uint64_t off) {
    mem_thaw((uintptr_t)buf, n);   // the kernel's write would fail on a frozen page instead of faulting
    int64_t got = plat_file_pread(f, buf, n, off);
    if (got == -2)   // a read-only page in the buffer: a frozen region missed its thaw
        rt_log("RomFS: read of %u bytes into %p refused: the buffer is not writable", n, buf);
    return got < 0 ? -1 : got;
}

static PlatFile *open_read(const char *path) { return plat_file_open(path); }

static Identity identity_of(PlatFile *f) {
    PlatFileId i;
    need(plat_file_id(f, &i), "file information");
    return (Identity){(uint32_t)i.volume, 0, i.file_id, i.size, i.write_time, i.create_time};
}

// ---- SHA-256 over a file range, streaming
static void hex32(const uint8_t d[32], char out[65]) {
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static void sha_range(PlatFile *f, uint64_t offset, uint64_t size, char hex[65], int progress) {
    Sha256 h;
    sha256_init(&h);
    uint8_t *buf = malloc(HASH_CHUNK);
    need(buf != NULL, "hash buffer");
    double t0 = now_s();
    for (uint64_t done = 0; done < size;) {
        uint32_t want = size - done > HASH_CHUNK ? HASH_CHUNK : (uint32_t)(size - done);
        int64_t n = read_at(f, buf, want, offset + done);
        need(n > 0, "read of hash input");
        sha256_update(&h, buf, (size_t)n);
        done += (uint64_t)n;
        if (progress && (done % (2ull << 30) < (uint64_t)n || done == size))
            rt_log("RomFS: hashed %.1f of %.1f GiB (%.0f MiB/s)", done / 1073741824.0, size / 1073741824.0,
                   done / 1048576.0 / (now_s() - t0 + 1e-9));
    }
    uint8_t d[32];
    sha256_final(&h, d);
    free(buf);
    hex32(d, hex);
}

// ---- index lookup
static uint64_t lower(const char *name) {
    uint64_t lo = 0, hi = file_count;
    while (lo < hi) {
        uint64_t m = lo + (hi - lo) / 2;
        if (strcmp(entry_name(entry(m)), name) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static size_t added_lower(const char *p) {
    size_t lo = 0, hi = nadded;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        if (strcmp(added[m], p) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

// The index of RomFS path p (an added file: file_count + k), or UINT64_MAX.
static uint64_t file_index(const char *p) {
    uint64_t i = lower(p);
    if (i < file_count && !strcmp(p, entry_name(entry(i)))) return i;
    size_t k = added_lower(p);
    return k < nadded && !strcmp(added[k], p) ? file_count + k : UINT64_MAX;
}

// 1 when a RomFS file or an added one lies under folder (a path ending in '/').
static int folder_exists(const char *folder) {
    size_t n = strlen(folder);
    uint64_t i = lower(folder);
    if (i < file_count && !strncmp(entry_name(entry(i)), folder, n)) return 1;
    size_t k = added_lower(folder);
    return k < nadded && !strncmp(added[k], folder, n);
}

// The overlay slot + 1 that replaces RomFS file i, or 0.
static uint32_t overlay_slot(uint64_t i) {
    size_t lo = 0, hi = noverlay;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        if (overlays[m].index < i) lo = m + 1;
        else hi = m;
    }
    return lo < noverlay && overlays[lo].index == i ? (uint32_t)(lo + 1) : 0;
}

// ---- overlays
static void overlay_load(const char *dir) {
    char path[2100];
    need(snprintf(path, sizeof path, "%s/manifest.tsv", dir) < (int)sizeof path, "overlay path");
    FILE *m = fopen(path, "rb");
    if (!m) {
        rt_log("RomFS overlay: none (%s)", path);
        return;
    }
    char line[8192];
    size_t first = noverlay;
    uint64_t hashed = 0;
    double t0 = now_s();
    while (fgets(line, sizeof line, m)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char name[4096], sha[65], orig[65], hex[65];
        unsigned long long size = 0;
        need(sscanf(line, "%4095[^\t]\t%llu\t%64[0-9a-f]\t%64[0-9a-f-]", name, &size, sha, orig) == 4 &&
             strlen(sha) == 64 && (strlen(orig) == 64 || !strcmp(orig, "-")), "overlay manifest line");
        need(romfs_path_valid_relative(name), "overlay path");
        uint64_t i = lower(name);
        int known = i < file_count && !strcmp(entry_name(entry(i)), name), add = !strcmp(orig, "-");
        if (!known && !add)
            rt_fatal("RomFS overlay: %s/manifest.tsv names %s, which the RomFS lacks; a new file has \"-\" as its "
                     "original's SHA-256", dir, name);
        if (known && add)
            rt_fatal("RomFS overlay: %s/manifest.tsv adds %s, which the RomFS already has; give its original's SHA-256",
                     dir, name);
        Entry e = {0};
        if (known) {
            e = entry(i);
            char orig_file[4200];
            need(snprintf(orig_file, sizeof orig_file, "%s/%s", loose_root, name) < (int)sizeof orig_file,
                 "overlay original path");
            PlatFile *of = image_file ? image_file : open_read(orig_file);
            if (!of) rt_fatal("RomFS overlay: original %s missing", orig_file);
            sha_range(of, e.offset, e.size, hex, 0);   // e.offset: 0 for a loose file, its place in an image
            if (of != image_file) plat_file_close(of);
            if (strcmp(hex, orig)) rt_fatal("RomFS overlay: the original of %s has SHA-256 %s, %s/manifest.tsv says %s",
                                            name, hex, dir, orig);
        } else {
            i = ADDED;
        }
        char file[8200];
        need(snprintf(file, sizeof file, "%s/%s", dir, name) < (int)sizeof file, "overlay file path");
        PlatFile *f = open_read(file);
        if (!f) rt_fatal("RomFS overlay: %s missing", file);
        Identity id = identity_of(f);
        if (id.size != size) rt_fatal("RomFS overlay: %s has %llu bytes, its manifest says %llu", file,
                                      (unsigned long long)id.size, size);
        sha_range(f, 0, size, hex, 0);
        plat_file_close(f);
        if (strcmp(hex, sha)) rt_fatal("RomFS overlay: %s has SHA-256 %s, its manifest says %s", file, hex, sha);
        hashed += e.size + size;
        if (noverlay == overlay_cap) {
            overlay_cap = overlay_cap ? overlay_cap * 2 : 16;
            overlays = realloc(overlays, overlay_cap * sizeof *overlays);
            need(overlays != NULL, "overlay table");
        }
        char *copy = strdup(file), *rel = strdup(name);
        need(copy && rel, "overlay path copy");
        overlays[noverlay++] = (Overlay){i, size, copy, rel, id};
        if (noverlay - first <= 16)
            rt_log("RomFS overlay: %s (%llu bytes) %s", name, size, add ? "is added" : "replaces the original");
    }
    fclose(m);
    if (noverlay - first > 16) rt_log("RomFS overlay: %zu files from %s (%zu not listed)", noverlay - first, dir,
                                      noverlay - first - 16);
    if (noverlay > first) rt_log("RomFS overlay: %s checked, %zu files, %.1f MiB hashed in %.2f s", dir,
                                 noverlay - first, hashed / 1048576.0, now_s() - t0);
}

static int overlay_order(const void *a, const void *b) {
    uint64_t x = ((const Overlay *)a)->index, y = ((const Overlay *)b)->index;
    return (x > y) - (x < y);
}

static int added_order(const void *a, const void *b) {
    return strcmp((*(Overlay *const *)a)->name, (*(Overlay *const *)b)->name);
}

// Number the added files in path order after the RomFS's own (file_count + k); two overlays adding one path stop.
static void added_init(void) {
    Overlay **list = NULL;
    for (size_t k = 0; k < noverlay; k++)
        if (overlays[k].index == ADDED) {
            list = realloc(list, (nadded + 1) * sizeof *list);
            need(list != NULL, "added files");
            list[nadded++] = &overlays[k];
        }
    if (!nadded) return;
    qsort(list, nadded, sizeof *list, added_order);
    added = malloc(nadded * sizeof *added);
    need(added != NULL, "added files");
    for (size_t k = 0; k < nadded; k++) {
        if (k && !strcmp(list[k]->name, list[k - 1]->name))
            rt_fatal("RomFS overlay: %s and %s both add %s", list[k - 1]->path, list[k]->path, list[k]->name);
        list[k]->index = file_count + k;
        added[k] = list[k]->name;
    }
    free(list);
    rt_log("RomFS overlay: %zu files added to the RomFS", nadded);
}

static void overlay_init(void) {
    // MKW_ROMFS_PATCHES (the scripts' build/romfs-res) wins; else the resolution setting writes its own
    const char *patches = cfg_get("MKW_ROMFS_PATCHES");
    const char *dirs[2] = {patches && *patches ? patches : romfs_resolution_overlay(), cfg_get("MKW_ROMFS_MODS")};
    if (patches && *patches && strcmp(patches, "0")) romfs_resolution_external();
    for (int i = 0; i < 2; i++)
        if (dirs[i] && *dirs[i] && strcmp(dirs[i], "0")) overlay_load(dirs[i]);
    added_init();
    if (noverlay) qsort(overlays, noverlay, sizeof *overlays, overlay_order);
    for (size_t k = 1; k < noverlay; k++)
        if (overlays[k].index == overlays[k - 1].index)
            rt_fatal("RomFS overlay: %s and %s replace the same file %s", overlays[k - 1].path, overlays[k].path,
                     overlays[k].name);
}

// ---- start
#include <ftw.h>
#include <sys/stat.h>

static size_t loose_root_len;
typedef struct { char *name; uint64_t size; } LooseFile;
static LooseFile *loose_files;
static size_t loose_n, loose_cap;

static int loose_visit(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)ftw;
    if (type != FTW_F) return 0;
    const char *rel = path + loose_root_len;
    while (*rel == '/') rel++;
    if (*rel == '.') return 0;   // the dump tool's .listing files are not game files
    if (loose_n == loose_cap) {
        loose_cap = loose_cap ? loose_cap * 2 : 65536;
        loose_files = realloc(loose_files, loose_cap * sizeof *loose_files);
        need(loose_files != NULL, "loose index memory");
    }
    loose_files[loose_n].name = strdup(rel);
    loose_files[loose_n].size = (uint64_t)st->st_size;
    need(loose_files[loose_n].name != NULL, "loose index memory");
    loose_n++;
    return 0;
}

static int loose_order(const void *a, const void *b) {
    return strcmp(((const LooseFile *)a)->name, ((const LooseFile *)b)->name);
}

// The index (MKW_RFS1 layout: header, sorted entries, names), built from a walk of the loose directory.
static void load_loose_index(const char *dir) {
    need(snprintf(loose_root, sizeof loose_root, "%s", dir) < (int)sizeof loose_root, "RomFS path");
#ifndef _WIN32
    // FTW_PHYS does not enter a symbolic link given as the root: a romfs/ link next to the executable to the copy
    char real[PATH_MAX];
    if (realpath(dir, real) && strlen(real) < sizeof loose_root) strcpy(loose_root, real);
#endif
    loose_root_len = strlen(loose_root);
    if (nftw(loose_root, loose_visit, 64, FTW_PHYS) != 0 || !loose_n)
        rt_fatal("RomFS directory %s missing or empty (set it with --romfs)", loose_root);
    qsort(loose_files, loose_n, sizeof *loose_files, loose_order);
    size_t strings = 0;
    for (size_t i = 0; i < loose_n; i++) strings += strlen(loose_files[i].name) + 1;
    file_count = loose_n;
    strings_offset = 24 + file_count * 24;
    index_size = (size_t)strings_offset + strings;
    index_bytes = malloc(index_size);
    need(index_bytes != NULL, "loose index memory");
    memcpy(index_bytes, "MKW_RFS1", 8);
    memcpy(index_bytes + 8, &file_count, 8);
    memcpy(index_bytes + 16, &strings_offset, 8);
    uint32_t at = 0;
    for (size_t i = 0; i < loose_n; i++) {
        uint32_t len = (uint32_t)strlen(loose_files[i].name) + 1;
        Entry e = {0, loose_files[i].size, at, len};
        memcpy(index_bytes + 24 + i * 24, &e, sizeof e);
        memcpy(index_bytes + strings_offset + at, loose_files[i].name, len);
        at += len;
        free(loose_files[i].name);
    }
    free(loose_files);
    loose_files = NULL;
}

// ---- a RomFS image (ours, D-054): a romfs path ending in ".img" is one file in the Switch RomFS layout (the PS5
// keeps the 22 GB RomFS as /app0/game/romfs.img, tools/ps5/upload-romfs.sh). Its tables give the same index as a
// loose walk, with each entry's offset in the image; every handle reads the one image file at that offset.
//   header (0x50): header size, then (offset, size) of the directory hash table, directory metadata, file hash
//   table and file metadata, then the data offset (u64 each). Directory entry: u32 parent, sibling, first child,
//   first file, hash next, name length, name (padded to 4). File entry: u32 parent, sibling, u64 data offset, size,
//   u32 hash next, name length, name. 0xFFFFFFFF is none; the root directory is at 0.
static uint8_t *img_dirs, *img_files;
static uint64_t img_dirs_size, img_files_size, img_data;
typedef struct { char *name; uint64_t size, offset; } ImageFile;
static ImageFile *img_list;          // plat_mem_alloc: the C heap may be small (the PS5's)
static size_t img_n, img_cap;
static char *img_names;              // every path, NUL-terminated, one after another (plat_mem_alloc)
static size_t img_names_at, img_names_cap;

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void image_walk(uint32_t dir, const char *prefix, int depth) {
    need(depth < 64 && dir + 0x18 <= img_dirs_size, "RomFS image directory table");
    const uint8_t *d = img_dirs + dir;
    char path[4096];
    for (uint32_t f = rd32(d + 0x0c); f != 0xffffffffu;) {
        need(f + 0x20 <= img_files_size, "RomFS image file table");
        const uint8_t *e = img_files + f;
        uint32_t len = rd32(e + 0x1c);
        need(f + 0x20 + len <= img_files_size, "RomFS image file name");
        need(snprintf(path, sizeof path, "%s%.*s", prefix, (int)len, (const char *)e + 0x20) < (int)sizeof path,
             "RomFS image path");
        size_t pl = strlen(path) + 1;
        need(img_n < img_cap && img_names_at + pl <= img_names_cap, "RomFS image: more files than its tables hold");
        img_list[img_n].name = memcpy(img_names + img_names_at, path, pl);
        img_names_at += pl;
        img_list[img_n].size = rd64(e + 0x10), img_list[img_n].offset = img_data + rd64(e + 0x08);
        img_n++;
        f = rd32(e + 0x04);
    }
    for (uint32_t c = rd32(d + 0x08); c != 0xffffffffu;) {
        need(c + 0x18 <= img_dirs_size, "RomFS image directory table");
        const uint8_t *e = img_dirs + c;
        uint32_t len = rd32(e + 0x14);
        need(c + 0x18 + len <= img_dirs_size, "RomFS image directory name");
        need(snprintf(path, sizeof path, "%s%.*s/", prefix, (int)len, (const char *)e + 0x18) < (int)sizeof path,
             "RomFS image path");
        image_walk(c, path, depth + 1);
        c = rd32(e + 0x04);
    }
}

static int image_order(const void *a, const void *b) {
    return strcmp(((const ImageFile *)a)->name, ((const ImageFile *)b)->name);
}

static uint8_t *image_table(uint64_t off, uint64_t size) {
    uint8_t *t = plat_mem_alloc(size ? size : 1);
    need(t != NULL, "RomFS image table memory");
    for (uint64_t done = 0; done < size;) {
        int64_t n = read_at(image_file, t + done, (uint32_t)(size - done), off + done);
        need(n > 0, "RomFS image table read");
        done += (uint64_t)n;
    }
    return t;
}

static void load_image_index(const char *path) {
    need(snprintf(loose_root, sizeof loose_root, "%s", path) < (int)sizeof loose_root, "RomFS path");
    image_file = open_read(path);
    if (!image_file) rt_fatal("RomFS image %s missing (set it with --romfs)", path);
    uint8_t h[0x50];
    need(read_at(image_file, h, sizeof h, 0) == sizeof h && rd64(h) == 0x50, "RomFS image header");
    img_dirs_size = rd64(h + 0x20), img_files_size = rd64(h + 0x40), img_data = rd64(h + 0x48);
    img_dirs = image_table(rd64(h + 0x18), img_dirs_size);
    img_files = image_table(rd64(h + 0x38), img_files_size);
    uint64_t resident = 0, priv = 0;
    plat_process_memory(&resident, &priv);
    rt_log("RomFS image: tables %llu + %llu KiB; process memory %llu MiB (%llu MiB of it lazily backed)",
           (unsigned long long)(img_dirs_size >> 10), (unsigned long long)(img_files_size >> 10),
           (unsigned long long)(resident >> 20), (unsigned long long)(priv >> 20));
    // At most one file per 0x20 bytes of the file table; paths of at most 4 KiB, ~64 bytes on average
    img_cap = img_files_size / 0x20 + 1;
    img_names_cap = img_cap * 160 + (1u << 20);
    img_list = plat_mem_alloc(img_cap * sizeof *img_list);
    img_names = plat_mem_alloc(img_names_cap);
    need(img_list && img_names, "RomFS image index memory");
    image_walk(0, "", 0);   // the tables stay (plat_mem_alloc memory is kept until exit)
    need(img_n > 0, "RomFS image has no files");
    qsort(img_list, img_n, sizeof *img_list, image_order);
    size_t strings = 0;
    for (size_t i = 0; i < img_n; i++) strings += strlen(img_list[i].name) + 1;
    file_count = img_n;
    strings_offset = 24 + file_count * 24;
    index_size = (size_t)strings_offset + strings;
    index_bytes = plat_mem_alloc(index_size);
    need(index_bytes != NULL, "RomFS image index memory");
    memcpy(index_bytes, "MKW_RFS1", 8);
    memcpy(index_bytes + 8, &file_count, 8);
    memcpy(index_bytes + 16, &strings_offset, 8);
    uint32_t at = 0;
    for (size_t i = 0; i < img_n; i++) {
        uint32_t len = (uint32_t)strlen(img_list[i].name) + 1;
        Entry e = {img_list[i].offset, img_list[i].size, at, len};
        memcpy(index_bytes + 24 + i * 24, &e, sizeof e);
        memcpy(index_bytes + strings_offset + at, img_list[i].name, len);
        at += len;
    }
}

// The host path of RomFS file i (the image itself in image mode, shared by every handle).
static PlatFile *loose_open(uint64_t i) {
    if (image_file) return image_file;
    char path[4096];
    need(snprintf(path, sizeof path, "%s/%s", loose_root, entry_name(entry(i))) < (int)sizeof path, "RomFS path");
    return open_read(path);
}

static void init_once(void *param) {
    (void)param;
    double t0 = now_s();
    const char *r = rt_config()->romfs;
    size_t rl = strlen(r);
    if (rl > 4 && !strcmp(r + rl - 4, ".img")) load_image_index(r);
    else load_loose_index(r);
    overlay_init();
    rt_log("RomFS ready: %llu %s files under %s, %zu overlays, %zu added, %.2f s", (unsigned long long)file_count,
           image_file ? "image" : "loose", loose_root, noverlay, nadded, now_s() - t0);
}

void fs_init(void) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, init_once, NULL);
}

// ---- the RomFS interface (fs.h)
void fs_trace(const char *what, const char *path) {
    static double t0;
    if (!(rt_trace & RT_TRACE_FS)) return;
    if (!t0) t0 = now_s();
    rt_log("fs %8.3f %s %s", now_s() - t0, what, path ? path : "(null)");
}

uint64_t romfs_file_count(void) { return file_count; }

const char *romfs_entry(uint64_t i, uint64_t *offset, uint64_t *size) {
    if (i >= file_count) return NULL;
    Entry e = entry(i);
    if (offset) *offset = e.offset;
    if (size) *size = e.size;
    return entry_name(e);
}

const char *romfs_source_path(uint64_t i, char *buf, size_t n) {
    if (i >= file_count) return NULL;
    return snprintf(buf, n, "%s/%s", loose_root, entry_name(entry(i))) < (int)n ? buf : NULL;
}

size_t romfs_overlay_count(void) { return noverlay; }

const char *romfs_overlay(size_t k, const char **file, uint64_t *size, int *is_added) {
    if (k >= noverlay) return NULL;
    *file = overlays[k].path;
    *size = overlays[k].size;
    *is_added = overlays[k].index >= file_count;
    return overlays[k].name;
}

int romfs_owns(const char *path) {
    size_t n = strlen(mount_name);
    return n && path && !strncmp(path, mount_name, n) && path[n] == ':';
}

int romfs_handle(uint64_t h) { return h > ROMFS_HANDLE_BASE && h < ROMFS_HANDLE_BASE + NH; }

uint32_t romfs_mount(const char *name) {
    fs_init();
    if (!name || !romfs_path_valid_relative(name) || strlen(name) >= sizeof mount_name || strchr(name, '/') ||
        strchr(name, ':'))
        return FS_R_INVALID;
    plat_mutex_lock(&lock);
    if (*mount_name && strcmp(name, mount_name)) rt_fatal("second RomFS mount %s (%s is mounted)", name, mount_name);
    strcpy(mount_name, name);
    plat_mutex_unlock(&lock);
    rt_log("fs mount %s: -> RomFS", name);
    return 0;
}

uint32_t romfs_open(uint64_t *out, const char *path, int mode) {
    fs_trace("rom", path);
    if (!out || mode != FS_OPEN_READ) return FS_R_UNSUPPORTED_OPEN;
    const char *p = romfs_path_relative(mount_name, path);
    if (!p) return FS_R_PATH_NOT_FOUND;
    uint64_t i = file_index(p);
    if (i == UINT64_MAX) return FS_R_PATH_NOT_FOUND;
    uint32_t ov = overlay_slot(i);
    PlatFile *f = NULL;
    if (!ov && i < file_count) {
        f = loose_open(i);
        if (!f) return FS_R_PATH_NOT_FOUND;
    }
    if (ov) {
        const Overlay *o = &overlays[ov - 1];
        f = open_read(o->path);
        Identity id;
        if (f) id = identity_of(f);
        if (!f || memcmp(&id, &o->id, sizeof id))
            rt_fatal("RomFS overlay %s is missing or changed since the start check (restart the game)", o->path);
    }
    plat_mutex_lock(&lock);
    for (unsigned j = 1; j < NH; j++)
        if (!handles[j]) {
            handles[j] = i + 1;
            handle_ovl[j] = ov;
            handle_file[j] = f;
            *out = ROMFS_HANDLE_BASE + j;
            plat_mutex_unlock(&lock);
            return 0;
        }
    plat_mutex_unlock(&lock);
    rt_fatal("RomFS file handle table full (%d)", NH);
}

// The handle's open file (the overlay's or the original's) and its size.
static int handle_source(uint64_t h, PlatFile **f, uint64_t *size, uint64_t *base) {
    if (!romfs_handle(h)) return 0;
    uint64_t j = h - ROMFS_HANDLE_BASE;
    plat_mutex_lock_shared(&lock);
    uint64_t i = handles[j];
    uint32_t ov = handle_ovl[j];
    PlatFile *of = handle_file[j];
    plat_mutex_unlock_shared(&lock);
    if (!i) return 0;
    *f = of;
    *size = ov ? overlays[ov - 1].size : entry(i - 1).size;
    *base = ov ? 0 : entry(i - 1).offset;   // the file's place in the image; 0 for a loose file
    return 1;
}

uint32_t romfs_read(uint64_t *out, uint64_t h, int64_t offset, void *buffer, uint64_t size) {
    PlatFile *f;
    uint64_t fsize, base;
    if (!out || offset < 0 || !handle_source(h, &f, &fsize, &base)) return FS_R_INVALID;
    if ((uint64_t)offset > fsize || (!buffer && size)) return FS_R_INVALID;
    uint64_t n = size < fsize - (uint64_t)offset ? size : fsize - (uint64_t)offset, done = 0;
    while (done < n) {
        uint32_t chunk = n - done > READ_CHUNK ? READ_CHUNK : (uint32_t)(n - done);
        int64_t r = read_at(f, (uint8_t *)buffer + done, chunk, base + (uint64_t)offset + done);
        if (r <= 0) rt_fatal("RomFS read failure at %#llx", (unsigned long long)(offset + done));
        done += (uint64_t)r;
    }
    *out = done;
    return 0;
}

uint32_t romfs_size(int64_t *out, uint64_t h) {
    PlatFile *f;
    uint64_t size, base;
    if (!out || !handle_source(h, &f, &size, &base)) return FS_R_INVALID;
    *out = (int64_t)size;
    return 0;
}

void romfs_close(uint64_t h) {
    PlatFile *f;
    uint64_t size, base;
    if (!handle_source(h, &f, &size, &base))
        rt_fatal("RomFS: close of invalid file handle %#llx", (unsigned long long)h);
    uint64_t j = h - ROMFS_HANDLE_BASE;
    plat_mutex_lock(&lock);
    PlatFile *of = handle_file[j];   // an overlay's, or a loose RomFS file's
    handles[j] = 0;
    handle_ovl[j] = 0;
    handle_file[j] = NULL;
    plat_mutex_unlock(&lock);
    if (of && of != image_file) plat_file_close(of);
}

uint32_t romfs_entry_type(int *out, const char *path) {
    if (!out) return FS_R_INVALID;
    const char *p = romfs_path_relative(mount_name, path);
    if (!p) return FS_R_PATH_NOT_FOUND;
    if (file_index(p) != UINT64_MAX) {
        *out = FS_ENTRY_FILE;
        return 0;
    }
    char dir[4096];
    if (snprintf(dir, sizeof dir, "%s/", p) >= (int)sizeof dir) return FS_R_INVALID;
    if (folder_exists(dir)) {
        *out = FS_ENTRY_DIRECTORY;
        return 0;
    }
    return FS_R_PATH_NOT_FOUND;
}

// The index holds file paths only, sorted: a folder's entries are the paths that start with "folder/"; the part up to
// the next '/' names a child folder (consecutive paths share it) or, without one, a file. Added files follow.
static int list_from(const char *prefix, size_t n, const char *name, uint64_t size, char *last, size_t cap,
                     int (*add)(const char *, int, uint64_t, void *), void *ctx, int *found) {
    if (strncmp(name, prefix, n)) return -1;   // past the folder
    const char *rest = name + n, *slash = strchr(rest, '/');
    *found = 1;
    if (!slash) return add(rest, 0, size, ctx);
    size_t k = (size_t)(slash - rest);
    if (k >= cap || (!strncmp(last, rest, k) && !last[k])) return 0;   // the same child folder as the last path
    memcpy(last, rest, k), last[k] = 0;
    return add(last, 1, 0, ctx);
}

uint32_t romfs_list(const char *path, int (*add)(const char *name, int is_dir, uint64_t size, void *ctx), void *ctx) {
    const char *p = romfs_path_relative(mount_name, path);
    if (!p) return FS_R_PATH_NOT_FOUND;
    char prefix[4096], last[1024] = "";
    if (snprintf(prefix, sizeof prefix, *p ? "%s/" : "%s", p) >= (int)sizeof prefix) return FS_R_INVALID;
    size_t n = strlen(prefix);
    int found = 0, r = 0;
    for (uint64_t i = lower(prefix); i < file_count && r == 0; i++) {
        Entry e = entry(i);
        r = list_from(prefix, n, entry_name(e), e.size, last, sizeof last, add, ctx, &found);
    }
    last[0] = 0;
    for (size_t k = added_lower(prefix); k < nadded && r >= 0; k++)
        if ((r = list_from(prefix, n, added[k], 0, last, sizeof last, add, ctx, &found)) > 0) break;
    return found || !*p ? 0 : FS_R_PATH_NOT_FOUND;
}

// ---- overrides
// nn::Result nn::fs::MountRom(const char *name, void *cache, size_t cache_size)
static void ov_mount_rom(Cpu *c) { ret_x(c, romfs_mount(arg_p(c, 0))); }
// nn::Result nn::fs::QueryMountRomCacheSize(size_t *out): no cache needed, the host reads the files directly
static void ov_query_cache(Cpu *c) {
    uint64_t *out = arg_p(c, 0);
    if (out) *out = 0;
    ret_x(c, out ? 0 : FS_R_INVALID);
}
// void nn::fs::InitializeForApplication(): SDK-internal; opens the index instead of the fs service session
static void ov_initialize(Cpu *c) {
    (void)c;
    fs_init();
}

HOST_OVERRIDE("_ZN2nn2fs8MountRomEPKcPvm", ov_mount_rom);
HOST_OVERRIDE("_ZN2nn2fs22QueryMountRomCacheSizeEPm", ov_query_cache);
HOST_OVERRIDE("_ZN2nn2fs24InitializeForApplicationEv", ov_initialize);
