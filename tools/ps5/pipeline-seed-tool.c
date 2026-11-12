// Helper of tools/ps5/pipeline-seed.sh and harvest-pipelines.sh (D-102): the shipped pipeline cache seed's files.
// Built on the Mac by pipeline-seed.sh with PS5_Mesa's BLAKE3 (src/util/blake3, CC0-1.0 OR Apache-2.0), into the work
// dir. Ours, no game data.
//
//   pipeline-seed-tool uuid REV            RADV's pipelineCacheUUID for a Mesa revision: our RADV is built with
//                                          -Dradv-build-id=<revision> (PS5_Vulkan tools/build-radv.sh), and
//                                          radv_device_get_cache_uuid hashes those bytes with BLAKE3 (no LLVM)
//   pipeline-seed-tool pack OUT MAIN [RECORDS...]  the seed: MAIN (a VkPipelineCache file) as the first record, then
//                                          the whole records of each RECORDS file (MKW_PIPE_DELTA's <cache>.delta,
//                                          vk_pipe_delta.c, or another seed); every record must carry MAIN's header
//                                          (vendor, device, UUID)
//   pipeline-seed-tool compare A B         the cache entries of two seeds (Mesa's vk_pipeline_cache format inside each
//                                          record): keys in both, and how many of those hold the same bytes (an offline
//                                          bake against the console's own compile, D-107)
//   pipeline-seed-tool info SEED           checks a seed's records; prints "records N bytes B vendor V device D uuid U"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blake3.h"

#define REC_MAGIC 0x52444350u   // "PCDR", vk_pipe_delta.c
typedef struct { uint32_t magic, size; uint64_t hash; } RecHdr;
typedef struct { uint32_t size, version, vendor, device; uint8_t uuid[16]; } CacheHdr;   // VkPipelineCacheHeaderVersionOne

static uint64_t fnv64(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(len > 0 ? (size_t)len : 1);
    if (d && len > 0 && fread(d, 1, (size_t)len, f) != (size_t)len) free(d), d = NULL;
    fclose(f);
    *n = len > 0 ? (size_t)len : 0;
    return d;
}

static void hex(const uint8_t *u, char out[33]) {
    for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", u[i]);
}

static int cache_hdr(const uint8_t *d, size_t n, CacheHdr *h) {
    if (n < sizeof *h) return 0;
    memcpy(h, d, sizeof *h);
    return h->version == 1 && h->size >= sizeof *h;
}

// The records of a delta-format buffer: count of whole ones (all with header ref when ref), *end after the last.
static int walk(const uint8_t *d, size_t n, const CacheHdr *ref, size_t *end, int *bad_hdr) {
    size_t at = 0;
    int k = 0;
    *bad_hdr = 0;
    while (at + sizeof(RecHdr) <= n) {
        RecHdr r;
        memcpy(&r, d + at, sizeof r);
        if (r.magic != REC_MAGIC || r.size > n - at - sizeof r || fnv64(d + at + sizeof r, r.size) != r.hash) break;
        CacheHdr c;
        if (!cache_hdr(d + at + sizeof r, r.size, &c)) break;
        if (ref && (c.vendor != ref->vendor || c.device != ref->device || memcmp(c.uuid, ref->uuid, 16))) {
            *bad_hdr = 1;
            break;
        }
        at += sizeof r + r.size, k++;
    }
    *end = at;
    return k;
}

// ---- compare: the objects inside each record (vk_pipeline_cache.c vk_pipeline_cache_get_data: header, count, then
// per object {type, key size, data size, key, align 8, data})
typedef struct { uint64_t kh, dh; uint32_t ks, ds; int32_t type; } Obj;
static Obj *objs;
static size_t nobj, capobj;

static void objs_of(const uint8_t *c, size_t n) {
    size_t at = 32;
    if (n < at + 4) return;
    uint32_t count;
    memcpy(&count, c + at, 4), at += 4;
    for (uint32_t i = 0; i < count && at + 12 <= n; i++) {
        uint32_t t, ks, ds;
        memcpy(&t, c + at, 4), memcpy(&ks, c + at + 4, 4), memcpy(&ds, c + at + 8, 4);
        at += 12;
        if (ks > n - at) return;
        const uint8_t *k = c + at;
        at = (at + ks + 7) & ~(size_t)7;
        if (ds > n - at) return;
        if (nobj == capobj) objs = realloc(objs, (capobj = capobj ? capobj * 2 : 4096) * sizeof *objs);
        objs[nobj++] = (Obj){fnv64(k, ks), fnv64(c + at, ds), ks, ds, (int32_t)t};
        at += ds;
    }
}

static int obj_cmp(const void *a, const void *b) {
    const Obj *x = a, *y = b;
    return x->kh < y->kh ? -1 : x->kh > y->kh;
}

static Obj *load_objs(const char *path, size_t *n) {
    size_t sz = 0, at = 0;
    uint8_t *d = slurp(path, &sz);
    objs = NULL, nobj = capobj = 0;
    while (d && at + sizeof(RecHdr) <= sz) {
        RecHdr r;
        memcpy(&r, d + at, sizeof r);
        if (r.magic != REC_MAGIC || r.size > sz - at - sizeof r) break;
        objs_of(d + at + sizeof r, r.size);
        at += sizeof r + r.size;
    }
    free(d);
    qsort(objs, nobj, sizeof *objs, obj_cmp);
    size_t u = 0;   // one per key (records repeat objects)
    for (size_t i = 0; i < nobj; i++)
        if (!u || objs[u - 1].kh != objs[i].kh) objs[u++] = objs[i];
    *n = u;
    return objs;
}

static int compare(const char *a, const char *b) {
    size_t na, nb, both = 0, same = 0, same_size = 0;
    Obj *A = load_objs(a, &na), *B = load_objs(b, &nb);
    for (size_t i = 0, j = 0; i < na && j < nb;) {
        if (A[i].kh < B[j].kh) i++;
        else if (A[i].kh > B[j].kh) j++;
        else {
            both++, same += A[i].dh == B[j].dh && A[i].ds == B[j].ds, same_size += A[i].ds == B[j].ds;
            i++, j++;
        }
    }
    printf("objects: %zu in %s, %zu in %s; %zu keys in both: %zu with the same bytes, %zu of the same size\n", na, a, nb,
           b, both, same, same_size);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "uuid")) {
        const char *h = argv[2];
        size_t n = strlen(h) / 2;
        uint8_t b[64];
        if (n > sizeof b) return 2;
        for (size_t i = 0; i < n; i++)
            if (sscanf(h + 2 * i, "%2hhx", &b[i]) != 1) return 2;
        blake3_hasher x;
        blake3_hasher_init(&x);
        blake3_hasher_update(&x, b, n);
        uint8_t o[32];
        char s[33];
        blake3_hasher_finalize(&x, o, 32);
        hex(o, s);
        printf("%s\n", s);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "pack")) {
        size_t mn = 0;
        uint8_t *m = slurp(argv[3], &mn);
        CacheHdr h;
        if (!m || !cache_hdr(m, mn, &h)) {
            fprintf(stderr, "pipeline-seed-tool: %s is not a pipeline cache\n", argv[3]);
            return 1;
        }
        FILE *f = fopen(argv[2], "wb");
        RecHdr r = {REC_MAGIC, (uint32_t)mn, fnv64(m, mn)};
        int ok = f && fwrite(&r, sizeof r, 1, f) == 1 && fwrite(m, 1, mn, f) == mn, total = 1;
        size_t bytes = sizeof r + mn;
        for (int a = 4; ok && a < argc; a++) {
            size_t dn = 0, end;
            int bad;
            uint8_t *d = slurp(argv[a], &dn);
            int nd = d ? walk(d, dn, &h, &end, &bad) : 0;
            if (d && bad) fprintf(stderr, "pipeline-seed-tool: %s: record %d is another driver's: it and the rest left out\n", argv[a], nd);
            else if (d && end < dn) fprintf(stderr, "pipeline-seed-tool: %s: a torn record at %zu left out\n", argv[a], end);
            if (nd) ok = fwrite(d, 1, end, f) == end, total += nd, bytes += end;
            free(d);
        }
        if (f) ok = !fclose(f) && ok;
        if (!ok) {
            fprintf(stderr, "pipeline-seed-tool: cannot write %s\n", argv[2]);
            return 1;
        }
        char s[33];
        hex(h.uuid, s);
        printf("records %d bytes %zu vendor 0x%x device 0x%x uuid %s\n", total, bytes, h.vendor, h.device, s);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "info")) {
        size_t n = 0, end;
        int bad;
        uint8_t *d = slurp(argv[2], &n);
        CacheHdr h;
        if (!d || n < sizeof(RecHdr) + sizeof h || !cache_hdr(d + sizeof(RecHdr), n - sizeof(RecHdr), &h)) {
            fprintf(stderr, "pipeline-seed-tool: %s is not a seed\n", argv[2]);
            return 1;
        }
        int k = walk(d, n, &h, &end, &bad);
        if (bad || end != n || !k) {
            fprintf(stderr, "pipeline-seed-tool: %s: %s after %d records\n", argv[2], bad ? "another driver's record" : "damaged", k);
            return 1;
        }
        char s[33];
        hex(h.uuid, s);
        printf("records %d bytes %zu vendor 0x%x device 0x%x uuid %s\n", k, n, h.vendor, h.device, s);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "compare")) return compare(argv[2], argv[3]);
    fprintf(stderr, "usage: pipeline-seed-tool uuid REV | pack OUT MAIN [RECORDS...] | info SEED | compare A B\n");
    return 2;
}
