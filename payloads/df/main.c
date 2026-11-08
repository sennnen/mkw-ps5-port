/* df: free space on the console's storage, printed back over the elfldr socket. Read-only. */
#include <stdio.h>
#include <sys/mount.h>

int main(void) {
    const char *paths[] = {"/data", "/user", "/mnt/usb0"};
    for (int i = 0; i < 3; i++) {
        struct statfs s;
        if (statfs(paths[i], &s) == 0)
            printf("%s: %.1f GiB free of %.1f GiB\n", paths[i], (double)s.f_bavail * s.f_bsize / (1u << 30),
                   (double)s.f_blocks * s.f_bsize / (1u << 30));
        else
            printf("%s: not available\n", paths[i]);
    }
    return 0;
}
