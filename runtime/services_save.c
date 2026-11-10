/* Save data for fsp-srv: each save (type and user id from the SaveDataAttribute) is a host
 * directory under rt_save_dir, presented as an IFileSystem with IFile and IDirectory objects.
 * Writes go straight to the host files, so Commit has nothing to do.
 *
 * Command numbers and argument layouts are the Switch 1 ones (Switchbrew, a secondary source);
 * UNVERIFIED on Switch 2 until a request shows otherwise. Result codes: fs module 2, PathNotFound
 * description 1 (0x202, the same code the SDK returns for missing RomFS paths), PathAlreadyExists
 * description 2 (0x402). */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rt.h"

char rt_save_dir[1024];

#define R_PATH_NOT_FOUND 0x202u
#define R_PATH_EXISTS 0x402u
#define R_FS_GENERIC 0x2a02u /* fs, description 21 ("not implemented"-like); used for host failures (assumption) */

typedef struct { char root[1024]; } SaveFs;
typedef struct { char path[1280]; uint32_t mode; } SaveFile;
typedef struct { char path[1280]; int filter, pos; } SaveDir;

static uint32_t errno_result(void) {
    if (errno == ENOENT || errno == ENOTDIR) return R_PATH_NOT_FOUND;
    if (errno == EEXIST || errno == ENOTEMPTY) return R_PATH_EXISTS;
    return R_FS_GENERIC;
}

/* The guest path (an X buffer, NUL-terminated within 0x301 bytes) joined to the save root. Paths
 * with ".." components are refused, so nothing outside the save directory is reachable. */
static int full_path(const SaveFs *fs, IpcCtx *x, int buf, char *out, size_t n) {
    IpcBuffer b = ipc_in_buffer(x, buf);
    char p[0x302] = {0};
    size_t len = b.size < 0x301 ? (size_t)b.size : 0x301;
    if (len) memcpy(p, (const void *)(uintptr_t)b.addr, len);
    p[0x301] = 0;
    if (strstr(p, "..")) return -1;
    snprintf(out, n, "%s%s%s", fs->root, p[0] == '/' ? "" : "/", p);
    size_t l = strlen(out);
    while (l > strlen(fs->root) && out[l - 1] == '/') out[--l] = 0;  /* "dir/" names the directory */
    return 0;
}

static int remove_tree(const char *path, int keep_top) {
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    char sub[1600];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
        struct stat st;
        if (!stat(sub, &st) && S_ISDIR(st.st_mode)) remove_tree(sub, 0);
        else unlink(sub);
    }
    closedir(d);
    return keep_top ? 0 : rmdir(path);
}

static void save_file(CpuState *c, IpcCtx *x) {
    SaveFile *f = x->state;
    switch (x->req.cmd) {
    case 0: {  /* Read(u32 option, s64 offset, s64 size, out buffer) -> s64 bytes read */
        uint64_t off = ipc_arg_u64(x, 2), size = ipc_arg_u64(x, 4);
        IpcBuffer b = ipc_out_buffer(x, 0);
        if (size > b.size) size = b.size;
        int fd = open(f->path, O_RDONLY);
        if (fd < 0) { x->result = errno_result(); return; }
        host_touch((void *)(uintptr_t)b.addr, size);  /* the kernel writes here (D-050) */
        ssize_t r = pread(fd, (void *)(uintptr_t)b.addr, size, (off_t)off);
        close(fd);
        ipc_out_u64(x, r > 0 ? (uint64_t)r : 0);
        return;
    }
    case 1: {  /* Write(u32 option, s64 offset, s64 size, in buffer) */
        uint64_t off = ipc_arg_u64(x, 2), size = ipc_arg_u64(x, 4);
        IpcBuffer b = ipc_in_buffer(x, 0);
        if (size > b.size) size = b.size;
        int fd = open(f->path, O_WRONLY);
        if (fd < 0) { x->result = errno_result(); return; }
        ssize_t r = pwrite(fd, (const void *)(uintptr_t)b.addr, size, (off_t)off);
        close(fd);
        if (r != (ssize_t)size) x->result = R_FS_GENERIC;
        return;
    }
    case 2: return;  /* Flush */
    case 3:          /* SetSize(s64) */
        if (truncate(f->path, (off_t)ipc_arg_u64(x, 0))) x->result = errno_result();
        return;
    case 4: {        /* GetSize -> s64 */
        struct stat st;
        if (stat(f->path, &st)) { x->result = errno_result(); return; }
        ipc_out_u64(x, (uint64_t)st.st_size);
        return;
    }
    default: ipc_unimplemented(c, x);
    }
}

/* DirectoryEntry: name[0x301], 3 bytes padding, u8 type (0 directory, 1 file) at 0x304, 3 bytes
 * padding, s64 size at 0x308; 0x310 bytes. Filter: bit 0 directories, bit 1 files. */
static void save_dir(CpuState *c, IpcCtx *x) {
    SaveDir *d = x->state;
    switch (x->req.cmd) {
    case 0: case 1: {  /* Read(out entries) -> s64 count / GetEntryCount -> s64 */
        IpcBuffer b = x->req.cmd == 0 ? ipc_out_buffer(x, 0) : (IpcBuffer){0, 0};
        uint64_t cap = b.size / 0x310, n = 0;
        DIR *h = opendir(d->path);
        if (!h) { x->result = errno_result(); return; }
        struct dirent *e;
        int idx = 0;
        char sub[1600];
        while ((e = readdir(h))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(sub, sizeof sub, "%s/%s", d->path, e->d_name);
            struct stat st;
            if (stat(sub, &st)) continue;
            int is_dir = S_ISDIR(st.st_mode);
            if (!(d->filter & (is_dir ? 1 : 2))) continue;
            if (x->req.cmd == 1) { n++; continue; }
            if (idx++ < d->pos) continue;
            if (n >= cap) break;
            uint8_t *ent = (uint8_t *)(uintptr_t)b.addr + n * 0x310;
            memset(ent, 0, 0x310);
            snprintf((char *)ent, 0x301, "%s", e->d_name);
            ent[0x304] = is_dir ? 0 : 1;
            int64_t sz = is_dir ? 0 : (int64_t)st.st_size;
            memcpy(ent + 0x308, &sz, 8);
            n++;
        }
        closedir(h);
        if (x->req.cmd == 0) d->pos += (int)n;
        ipc_out_u64(x, n);
        return;
    }
    default: ipc_unimplemented(c, x);
    }
}

static void save_fs(CpuState *c, IpcCtx *x) {
    SaveFs *fs = x->state;
    char p[1280], q[1280];
    if (x->req.cmd <= 9 || (x->req.cmd >= 11 && x->req.cmd <= 14))
        if (full_path(fs, x, 0, p, sizeof p)) { x->result = R_PATH_NOT_FOUND; return; }
    struct stat st;
    switch (x->req.cmd) {
    case 0: {  /* CreateFile(path, u32 option, s64 size) */
        uint64_t size = ipc_arg_u64(x, 2);
        int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) { x->result = errno_result(); return; }
        if (size && ftruncate(fd, (off_t)size)) x->result = R_FS_GENERIC;
        close(fd);
        return;
    }
    case 1: if (unlink(p)) x->result = errno_result(); return;      /* DeleteFile */
    case 2: if (mkdir(p, 0755)) x->result = errno_result(); return; /* CreateDirectory */
    case 3: if (rmdir(p)) x->result = errno_result(); return;       /* DeleteDirectory */
    case 4: if (remove_tree(p, 0)) x->result = errno_result(); return; /* DeleteDirectoryRecursively */
    case 13: if (remove_tree(p, 1)) x->result = errno_result(); return; /* CleanDirectoryRecursively */
    case 5: case 6:  /* RenameFile / RenameDirectory(old, new) */
        if (full_path(fs, x, 1, q, sizeof q)) { x->result = R_PATH_NOT_FOUND; return; }
        if (!stat(q, &st)) { x->result = R_PATH_EXISTS; return; }
        if (rename(p, q)) x->result = errno_result();
        return;
    case 7:  /* GetEntryType(path) -> u32: 0 directory, 1 file */
        if (stat(p, &st)) { x->result = R_PATH_NOT_FOUND; return; }
        ipc_out_u32(x, S_ISDIR(st.st_mode) ? 0 : 1);
        return;
    case 8: {  /* OpenFile(path, u32 mode) -> IFile */
        if (stat(p, &st) || S_ISDIR(st.st_mode)) { x->result = R_PATH_NOT_FOUND; return; }
        SaveFile *f = calloc(1, sizeof *f);
        snprintf(f->path, sizeof f->path, "%s", p);
        f->mode = x->req.args[0];
        ipc_return_object(x, "fs:IFile(save)", save_file, f);
        return;
    }
    case 9: {  /* OpenDirectory(path, u32 filter) -> IDirectory */
        if (stat(p, &st) || !S_ISDIR(st.st_mode)) { x->result = R_PATH_NOT_FOUND; return; }
        SaveDir *d = calloc(1, sizeof *d);
        snprintf(d->path, sizeof d->path, "%s", p);
        d->filter = (int)x->req.args[0];
        ipc_return_object(x, "fs:IDirectory(save)", save_dir, d);
        return;
    }
    case 10: return;                                      /* Commit: writes are already on the host */
    case 11: ipc_out_u64(x, 256ull << 20); return;        /* GetFreeSpaceSize -> 256 MiB (ours) */
    case 12: ipc_out_u64(x, 512ull << 20); return;        /* GetTotalSpaceSize -> 512 MiB (ours) */
    case 14:                                              /* GetFileTimeStampRaw -> 0x20 bytes: not tracked */
        for (int i = 0; i < 8; i++) ipc_out_u32(x, 0);
        return;
    default: ipc_unimplemented(c, x);
    }
}

/* fsp-srv 51 OpenSaveDataFileSystem(u8 space id, SaveDataAttribute): attribute = u64 program id,
 * 16-byte user id, u64 system save id, u8 type, u8 rank, u16 index, ... (0x40 bytes) at args+8.
 * The save is created on first open (the SDK's EnsureSaveData would otherwise create it). */
void save_open(CpuState *c, IpcCtx *x) {
    (void)c;
    const uint32_t *a = x->req.args + 2;
    uint32_t type = a[8] & 0xff;
    SaveFs *fs = calloc(1, sizeof *fs);
    mkdir(rt_save_dir, 0755);
    snprintf(fs->root, sizeof fs->root, "%s/type%u-%08x%08x%08x%08x", rt_save_dir, type, a[5], a[4], a[3], a[2]);
    if (mkdir(fs->root, 0755) && errno != EEXIST) {
        rt_log("fsp-srv: cannot create save directory %s", fs->root);
        free(fs);
        x->result = R_FS_GENERIC;
        return;
    }
    rt_log("fsp-srv: save data (space %u, type %u) at %s", x->req.args[0] & 0xff, type, fs->root);
    ipc_return_object(x, "fs:IFileSystem(save)", save_fs, fs);
}
