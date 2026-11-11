// PS5 system save data for the game's save (ps5_savedata.c, MKW_PS5_SAVEDATA). Ours. Used by sdk/fs/fs_host.c on the
// PS5 only (__PROSPERO__): the host save tree (save/, save-tx/, save-backup/) goes into a mounted save-data directory
// instead of the profile directory, so the system lists it under Settings > Saved Data and backs it up.
#pragma once
#include <stddef.h>

// MKW_PS5_SAVEDATA=1|2 (Mount2) or 3 (Mount3 with a transaction, Mount2 if that fails): mounts the starting user's
// save data once, sets its title and icon and checks it can be written. 1 with dir set to the mounted directory (an
// absolute path), 0 with nothing mounted: off, or a call failed (logged once); the caller keeps the profile's files.
int ps5_savedata_open(char *dir, size_t cap);
// The mount is not used after all (the migration failed): unmounted, later calls do nothing.
void ps5_savedata_abandon(void);
// After the host save tree changed completely (a save Commit, the migration): the system's commit in Mount3 mode,
// nothing in Mount2 mode. Failures are logged (the first 8, then every 64th).
void ps5_savedata_commit(void);
