/* The port as a PS5 homebrew title: runs the same boot as the Mac (tools/boot/boot.c) against the
 * game files in the title's own folder (/app0 = /data/homebrew/PPSA99203; game/exefs/ and
 * game/romfs.img: a title process does not see the rest of /data), logging to klog.
 * A time limit stops early runs with a report of every thread: 120 s, or the number in
 * /app0/game/seconds.txt (0 = no limit), so it can change without rebuilding. */
#include <stdio.h>
#include <stdlib.h>

int boot_main(const char *exefs_dir, unsigned seconds);

int main(void) {
    unsigned seconds = 120;
    FILE *f = fopen("/app0/game/seconds.txt", "r");
    if (f) {
        unsigned v;
        if (fscanf(f, "%u", &v) == 1) seconds = v;
        fclose(f);
    }
    return boot_main("/app0/game/exefs", seconds);
}
