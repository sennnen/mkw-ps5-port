// The game's save in PS5 system save data (ps5_savedata.h). Ours.
//
// MKW_PS5_SAVEDATA (default 0, off): 1 or 2 mounts a save-data directory of the user who started the title with
// sceSaveDataMount2; 3 tries sceSaveDataMount3 with a transaction resource first (the PS5's own call, committed with
// sceSaveDataPrepare + sceSaveDataCommit after every save) and falls back to Mount2 when any of that fails. fs_host.c
// then keeps its whole host save tree (save/<uid>/, save-tx/, save-backup/, its own journaled Commit unchanged) in
// the mounted directory, and on first use copies the profile's committed save in (fs_host.c savedata_migrate: the old
// files are only read and stay where they were). Off, or when the library, a symbol or any call fails, it logs once
// and the profile's files are used as before.
//
// The library is loaded when first needed (sceKernelLoadStartModule, sceKernelDlsym), not imported, as swkbd_ps5.c
// does for libSceImeDialog: the payload SDK has no libSceSaveData stub, and an import the loader could not satisfy
// would stop the title before main.
//
// Layouts (all UNVERIFIED on the PS5 itself): the PS4 library's, as documented by the shadPS4 emulator
// (src/core/libraries/save_data/savedata.cpp, GPL-2.0-or-later) and the AnyPS5 compatibility layer
// (core/libs/SceTypes.hpp, core/libs/prx/libSceSaveData.native, GPL-2.0), which also lists the PS5-only calls (Mount3,
// Prepare, Commit, transaction resources) and their parameter blocks; both read 2026-11-11 for the field lists, no
// code copied (docs/REFERENCES.md). The two agree on Mount2, the mount result, SetParam's 0x530-byte parameter (also
// measured on a PS4 by AnyPS5) and the icon. Mount3, Prepare and Commit come from AnyPS5 only, whose bodies for them
// are stubs: what the console does with them is not known, so mode 3 is opt-in and falls back. Every block the
// library writes is a zeroed 256-byte buffer, so a PS5 structure longer than the PS4 one finds room and zeros.
//
// Environment:
//   MKW_PS5_SAVEDATA=0|1|2|3      off (default) / Mount2 / Mount2 / Mount3 with a transaction, else Mount2
//   MKW_PS5_SAVEDATA_BLOCKS=n     the directory's size in blocks at creation (default 1024: 32 MiB at the PS4's
//                                 32 KiB block, 64 MiB at 64 KiB; the host save tree needs ~7x the save's size)
//   MKW_PS5_SAVEDATA_DIR=name     the save-data directory's name (default MKWSAVE: letters and digits only)
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "host.h"
#include "platform/ps5_int.h"
#include "platform/ps5_savedata.h"

int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv, uint32_t flags, void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);

typedef struct { char data[16]; } SdMountPoint;
typedef struct { char data[32]; } SdDirName;

typedef struct {   // SceSaveDataMount2
    int32_t user_id;
    int32_t pad0;
    const SdDirName *dir_name;
    uint64_t blocks;
    uint32_t mount_mode;
    uint8_t reserved[32];
    int32_t pad1;
} SdMount2;
_Static_assert(sizeof(SdMount2) == 0x40 && offsetof(SdMount2, mount_mode) == 0x18, "SceSaveDataMount2 layout");

typedef struct {   // SceSaveDataMount3 (PS5)
    int32_t user_id;
    int32_t pad0;
    const SdDirName *dir_name;
    uint64_t blocks;
    uint64_t system_blocks;
    uint32_t mount_mode;
    int32_t pad1;
    int32_t resource;
    uint8_t reserved[32];
} SdMount3;
_Static_assert(offsetof(SdMount3, mount_mode) == 0x20 && offsetof(SdMount3, resource) == 0x28,
               "SceSaveDataMount3 layout");

typedef struct {   // SceSaveDataMountResult
    SdMountPoint mount_point;
    uint64_t required_blocks;
    uint32_t unused;
    uint32_t mount_status;   // 1: created by this mount (PS4)
    uint8_t reserved[28];
    int32_t pad;
} SdMountResult;
_Static_assert(sizeof(SdMountResult) == 0x40, "SceSaveDataMountResult layout");

typedef struct {   // SceSaveDataParam
    char title[128];
    char sub_title[128];
    char detail[1024];
    uint32_t user_param;
    int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
} SdParam;
_Static_assert(sizeof(SdParam) == 0x530 && offsetof(SdParam, mtime) == 0x508, "SceSaveDataParam layout");

typedef struct {   // SceSaveDataIcon
    void *buf;
    size_t buf_size;
    size_t data_size;
    uint8_t reserved[32];
} SdIcon;

typedef struct {   // SceSaveDataPrepareParam, SceSaveDataCommitParam (PS5): 40 bytes
    int32_t resource;
    uint32_t mode;
    uint8_t reserved[32];
} SdTxParam;
_Static_assert(sizeof(SdTxParam) == 40, "SceSaveDataPrepareParam layout");

typedef struct {   // SceSaveDataMountInfo
    uint64_t blocks;
    uint64_t free_blocks;
    uint8_t reserved[32];
} SdMountInfo;

enum { MODE_RDONLY = 1, MODE_RDWR = 2, MODE_CREATE = 4, MODE_CREATE2 = 32 };
enum { PARAM_ALL = 0, PARAM_TITLE = 1, PARAM_SUB_TITLE = 2, PARAM_DETAIL = 3 };

static struct {
    int (*init3)(const void *param);
    int (*init)(const void *param);
    int (*mount2)(const SdMount2 *m, SdMountResult *r);
    int (*mount3)(const SdMount3 *m, SdMountResult *r);
    int (*umount)(const SdMountPoint *mp);
    int (*umount2)(uint32_t mode, const SdMountPoint *mp);
    int (*set_param)(const SdMountPoint *mp, uint32_t type, const void *buf, size_t size);
    int (*save_icon)(const SdMountPoint *mp, const SdIcon *icon);
    int (*mount_info)(const SdMountPoint *mp, SdMountInfo *info);
    int (*tx_create)(uint32_t size);
    int (*tx_delete)(int32_t resource);
    int (*prepare)(const SdMountPoint *mp, const SdTxParam *p);
    int (*commit)(const SdTxParam *p);
} sd;

static SdMountPoint point;            // the mounted directory's mount point, as the library names it
static int mounted, tx_mode, resource = -1, fails;

static void sym(int h, const char *name, void *slot) {
    void *p = NULL;
    if (sceKernelDlsym(h, name, &p) != 0) p = NULL;
    memcpy(slot, &p, sizeof p);
    if (!p) rt_log("savedata: %s not found in libSceSaveData", name);
}

// The library's entry points; 0 when it or a call Mount2 mode needs is missing.
static int sd_load(void) {
    static const char *const paths[] = {"/system/common/lib/libSceSaveData.sprx", "libSceSaveData.sprx"};
    int h = -1;
    for (size_t i = 0; i < sizeof paths / sizeof *paths && h < 0; i++) {
        h = sceKernelLoadStartModule(paths[i], 0, NULL, 0, NULL, NULL);
        rt_log("savedata: sceKernelLoadStartModule(%s) -> %#x", paths[i], (unsigned)h);
    }
    if (h < 0) return 0;
    sym(h, "sceSaveDataInitialize3", &sd.init3);
    if (!sd.init3) sym(h, "sceSaveDataInitialize", &sd.init);
    sym(h, "sceSaveDataMount2", &sd.mount2);
    sym(h, "sceSaveDataUmount", &sd.umount);
    if (!sd.umount) sym(h, "sceSaveDataUmount2", &sd.umount2);
    sym(h, "sceSaveDataSetParam", &sd.set_param);
    sym(h, "sceSaveDataSaveIcon", &sd.save_icon);
    sym(h, "sceSaveDataGetMountInfo", &sd.mount_info);
    if (tx_mode) {
        sym(h, "sceSaveDataMount3", &sd.mount3);
        sym(h, "sceSaveDataCreateTransactionResource", &sd.tx_create);
        sym(h, "sceSaveDataDeleteTransactionResource", &sd.tx_delete);
        sym(h, "sceSaveDataPrepare", &sd.prepare);
        sym(h, "sceSaveDataCommit", &sd.commit);
        if (!sd.mount3 || !sd.tx_create || !sd.prepare || !sd.commit) tx_mode = 0;
    }
    if ((!sd.init3 && !sd.init) || (!sd.umount && !sd.umount2) || (!sd.mount2 && !tx_mode)) return 0;
    return 1;
}

static void sd_umount(void) {
    if (!mounted) return;
    int r = sd.umount ? sd.umount(&point) : sd.umount2(0, &point);
    rt_log("savedata: unmount %.16s -> %#x", point.data, (unsigned)r);
    mounted = 0;
}

static int env_int(const char *name, int def) {
    const char *v = getenv(name);
    return v && *v ? atoi(v) : def;
}

// The title id from /app0/sce_sys/param.json ("titleId": "PPSA99203"), for the sandbox's view of the mount point.
static int title_id(char *out, size_t cap) {
    FILE *f = fopen("/app0/sce_sys/param.json", "r");
    if (!f) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *p = strstr(buf, "\"titleId\"");
    if (!p || !(p = strchr(p + 9, '"'))) return 0;
    char *e = strchr(++p, '"');
    if (!e || e == p || (size_t)(e - p) >= cap) return 0;
    memcpy(out, p, (size_t)(e - p));
    out[e - p] = 0;
    return 1;
}

// Whether dir takes what fs_host.c does to the save tree: a directory, a file written and flushed, a rename, deletes.
static int writable(const char *dir) {
    struct stat st;
    if (stat(dir, &st) || !S_ISDIR(st.st_mode)) return 0;
    char d[600], a[640], b[640];
    snprintf(d, sizeof d, "%s/probe-tmp", dir);
    snprintf(a, sizeof a, "%s/a", d);
    snprintf(b, sizeof b, "%s/b", d);
    unlink(a), unlink(b), rmdir(d);
    if (mkdir(d, 0777)) return 0;
    int ok = 0, fd = open(a, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        ok = write(fd, "mkw\n", 4) == 4 && !fsync(fd);
        ok &= !close(fd);
        ok = ok && !rename(a, b) && !stat(b, &st) && st.st_size == 4;
    }
    unlink(a), unlink(b);
    return !rmdir(d) && ok;
}

// The directory this process sees for the mount point: the mount point itself (the title's sandbox), else the
// sandbox's path from outside it (a process whose root was moved by the jailbreak; UNVERIFIED which one applies).
static int resolve(char *dir, size_t cap) {
    char p[600], id[32];
    snprintf(p, sizeof p, "%.16s", point.data);
    if (writable(p)) return snprintf(dir, cap, "%s", p) < (int)cap;
    rt_log("savedata: %s is not a writable directory here", p);
    if (title_id(id, sizeof id)) {
        snprintf(p, sizeof p, "/mnt/sandbox/%s_000%.16s", id, point.data);
        if (writable(p)) return snprintf(dir, cap, "%s", p) < (int)cap;
        rt_log("savedata: %s is not a writable directory either", p);
    }
    return 0;
}

static int tx_commit(void) {
    SdTxParam p;
    memset(&p, 0, sizeof p);
    p.resource = resource;
    int r1 = sd.prepare(&point, &p);
    int r2 = r1 ? r1 : sd.commit(&p);
    if (r1 || r2) {
        if (fails < 8 || !(fails % 64))
            rt_log("savedata: system commit failed (sceSaveDataPrepare -> %#x, sceSaveDataCommit -> %#x; %d so far)",
                   (unsigned)r1, (unsigned)r2, fails + 1);
        fails++;
        return 0;
    }
    return 1;
}

// One mount: Mount3 with the resource when tx, else Mount2; tries create-or-open, open, then create. 1 when mounted.
static int try_mount(int32_t user, const SdDirName *dir, uint64_t blocks, int tx, uint32_t *status) {
    static const uint32_t modes[] = {MODE_RDWR | MODE_CREATE2, MODE_RDWR, MODE_RDWR | MODE_CREATE};
    for (size_t i = 0; i < sizeof modes / sizeof *modes; i++) {
        union { SdMountResult r; uint8_t block[256]; } res;
        memset(&res, 0, sizeof res);
        int r;
        if (tx) {
            union { SdMount3 m; uint8_t block[256]; } m;
            memset(&m, 0, sizeof m);
            m.m.user_id = user, m.m.dir_name = dir, m.m.blocks = blocks, m.m.mount_mode = modes[i];
            m.m.resource = resource;
            r = sd.mount3(&m.m, &res.r);
        } else {
            union { SdMount2 m; uint8_t block[256]; } m;
            memset(&m, 0, sizeof m);
            m.m.user_id = user, m.m.dir_name = dir, m.m.blocks = blocks, m.m.mount_mode = modes[i];
            r = sd.mount2(&m.m, &res.r);
        }
        rt_log("savedata: sceSaveDataMount%d(user %#x, %s, %llu blocks, mode %#x) -> %#x, mount point \"%.16s\", "
               "status %u, required blocks %llu", tx ? 3 : 2, (unsigned)user, dir->data, (unsigned long long)blocks,
               modes[i], (unsigned)r, res.r.mount_point.data, res.r.mount_status,
               (unsigned long long)res.r.required_blocks);
        if (!r && res.r.mount_point.data[0]) {
            memcpy(&point, &res.r.mount_point, sizeof point);
            point.data[15] = 0;
            *status = res.r.mount_status;
            mounted = 1;
            return 1;
        }
    }
    return 0;
}

// The title, subtitle and detail the system's save-data list shows, and the icon (/app0/sce_sys/save_data.png, from
// tools/ps5/make-art.sh through build-mkwr.sh, when present). Failures only logged: the save works without them.
static void describe(void) {
    if (sd.set_param) {
        static union { SdParam p; uint8_t block[2048]; } prm;
        memset(&prm, 0, sizeof prm);
        snprintf(prm.p.title, sizeof prm.p.title, "MKW port");
        snprintf(prm.p.sub_title, sizeof prm.p.sub_title, "Game save");
        snprintf(prm.p.detail, sizeof prm.p.detail, "Profiles, settings, unlocks and records.");
        prm.p.mtime = (int64_t)time(NULL);
        int r = sd.set_param(&point, PARAM_ALL, &prm.p, sizeof prm.p);
        if (r) {   // one field at a time, in case the PS5 refuses the whole block
            int t = sd.set_param(&point, PARAM_TITLE, prm.p.title, sizeof prm.p.title);
            int s = sd.set_param(&point, PARAM_SUB_TITLE, prm.p.sub_title, sizeof prm.p.sub_title);
            int d = sd.set_param(&point, PARAM_DETAIL, prm.p.detail, sizeof prm.p.detail);
            rt_log("savedata: sceSaveDataSetParam all -> %#x; title -> %#x, subtitle -> %#x, detail -> %#x", (unsigned)r,
                   (unsigned)t, (unsigned)s, (unsigned)d);
        } else
            rt_log("savedata: sceSaveDataSetParam -> 0");
    }
    FILE *f = sd.save_icon ? fopen("/app0/sce_sys/save_data.png", "rb") : NULL;
    if (!f) {
        if (sd.save_icon) rt_log("savedata: no /app0/sce_sys/save_data.png; the system's default icon");
        return;
    }
    static uint8_t png[1 << 20];
    size_t n = fread(png, 1, sizeof png, f);
    int whole = feof(f);
    fclose(f);
    if (!n || !whole) {
        rt_log("savedata: save_data.png empty or over 1 MiB; not set");
        return;
    }
    SdIcon icon;
    memset(&icon, 0, sizeof icon);
    icon.buf = png, icon.buf_size = n, icon.data_size = n;
    rt_log("savedata: sceSaveDataSaveIcon(%zu bytes) -> %#x", n, (unsigned)sd.save_icon(&point, &icon));
}

static void forget_resource(void) {
    if (resource >= 0 && sd.tx_delete) sd.tx_delete(resource);
    resource = -1;
}

int ps5_savedata_open(char *dir, size_t cap) {
    int want = env_int("MKW_PS5_SAVEDATA", 0);
    if (want <= 0) return 0;
    tx_mode = want == 3;
    if (!sd_load()) {
        rt_log("savedata: libSceSaveData unusable; the save stays in the profile directory");
        return 0;
    }
    int r = sd.init3 ? sd.init3(NULL) : sd.init(NULL);
    rt_log("savedata: sceSaveDataInitialize%s(NULL) -> %#x", sd.init3 ? "3" : "", (unsigned)r);
    int32_t user = -1;
    if (!ps5_user(0, &user, NULL, 0) || user == -1) {
        rt_log("savedata: no starting user; the save stays in the profile directory");
        return 0;
    }
    SdDirName name;
    memset(&name, 0, sizeof name);
    const char *n = getenv("MKW_PS5_SAVEDATA_DIR");
    snprintf(name.data, sizeof name.data, "%s", n && *n ? n : "MKWSAVE");
    int blocks = env_int("MKW_PS5_SAVEDATA_BLOCKS", 1024);
    if (blocks < 96) blocks = 96;
    uint32_t status = 0;
    int ok = 0;
    if (tx_mode) {
        resource = sd.tx_create(0);
        rt_log("savedata: sceSaveDataCreateTransactionResource(0) -> %#x", (unsigned)resource);
        if (resource < 0) {
            resource = sd.tx_create(1u << 20);
            rt_log("savedata: sceSaveDataCreateTransactionResource(1 MiB) -> %#x", (unsigned)resource);
        }
        // The commit is tried once here, after the write probe: a mode whose commit fails is not used.
        ok = resource >= 0 && try_mount(user, &name, (uint64_t)blocks, 1, &status) && resolve(dir, cap) && tx_commit();
        if (!ok) {
            rt_log("savedata: the Mount3 transaction path failed; Mount2 instead");
            sd_umount();
            forget_resource();
            tx_mode = 0;
            fails = 0;
        }
    }
    if (!ok && sd.mount2) ok = try_mount(user, &name, (uint64_t)blocks, 0, &status) && resolve(dir, cap);
    if (!ok) {
        sd_umount();
        rt_log("savedata: no usable save data; the save stays in the profile directory");
        return 0;
    }
    describe();
    if (sd.mount_info) {
        union { SdMountInfo i; uint8_t block[256]; } info;
        memset(&info, 0, sizeof info);
        int ri = sd.mount_info(&point, &info.i);
        rt_log("savedata: sceSaveDataGetMountInfo -> %#x: %llu blocks, %llu free", (unsigned)ri,
               (unsigned long long)info.i.blocks, (unsigned long long)info.i.free_blocks);
    }
    rt_log("savedata: PS5 save data %s at %s (%s, mount status %u)", name.data, dir,
           tx_mode ? "Mount3 with a system commit after each save" : "Mount2", status);
    return 1;
}

void ps5_savedata_abandon(void) {
    sd_umount();
    forget_resource();
    tx_mode = 0;
}

void ps5_savedata_commit(void) {
    if (!mounted || !tx_mode) return;
    static int logged;
    if (tx_commit() && !logged++) rt_log("savedata: system commit -> 0 (logged once)");
}
