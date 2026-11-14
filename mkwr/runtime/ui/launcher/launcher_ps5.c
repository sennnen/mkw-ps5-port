// The PS5 has no start screen of its own: the console's home screen launches the title, which goes straight to the
// game. Ours (D-054).
#include "launcher.h"

int launcher_run(void) { return LAUNCHER_PLAY; }

// Upstream's launcher pages (mods, profiles, GameBanana installs) take the game's paths before it runs; none here.
void launcher_set_romfs(const char *romfs) { (void)romfs; }
void launcher_set_profile(const char *profile) { (void)profile; }
void launcher_set_exefs(const char *exefs) { (void)exefs; }
void launcher_gb_install(const char *url) { (void)url; }
