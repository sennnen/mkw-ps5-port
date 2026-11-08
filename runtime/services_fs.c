/* fsp-srv: the file-system proxy. The game's RomFS is an IStorage over the virtual image built by
 * romfs.c (the SDK parses RomFS itself). Command numbers are the Switch 1 ones (IFileSystemProxy,
 * IStorage) until a request shows otherwise. Save data: services_save.c. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

char rt_romfs_dir[1024];

#define FS_RESULT_OUT_OF_RANGE 0xd401u  /* fs module 2, description 3, as "invalid offset" (assumption) */

static void romfs_storage(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: {  /* Read(u64 offset, u64 size, out buffer) */
        uint64_t off = ipc_arg_u64(x, 0), size = ipc_arg_u64(x, 2);
        IpcBuffer b = ipc_out_buffer(x, 0);
        if (size > b.size) size = b.size;
        if (romfs_read(off, (void *)(uintptr_t)b.addr, size)) x->result = FS_RESULT_OUT_OF_RANGE;
        return;
    }
    case 4: ipc_out_u64(x, romfs_size()); return;  /* GetSize -> u64 */
    default: ipc_unimplemented(c, x);
    }
}

void fs_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 1: return;  /* SetCurrentProcess(pid) */
    case 200: {      /* OpenDataStorageByCurrentProcess -> IStorage (the game's RomFS) */
        static int opened;
        if (!opened) {
            if (romfs_open(rt_romfs_dir)) rt_fatal("fsp-srv: cannot build RomFS from %s", rt_romfs_dir);
            opened = 1;
        }
        ipc_return_object(x, "fs:IStorage(romfs)", romfs_storage, 0);
        return;
    }
    case 51: save_open(c, x); return;      /* OpenSaveDataFileSystem (services_save.c) */
    case 1005: ipc_out_u32(x, 0); return;  /* GetGlobalAccessLogMode -> u32: logging off */
    default: ipc_unimplemented(c, x);
    }
}
