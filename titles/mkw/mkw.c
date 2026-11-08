/* The port as a PS5 homebrew title: runs the same boot as the Mac (tools/boot/boot.c) against the
 * game files on the console's storage (/data/mkw/base: exefs/ and romfs.img), logging to klog.
 * A time limit stops early runs with a report of every thread. */
int boot_main(const char *exefs_dir, unsigned seconds);

int main(void) {
    return boot_main("/data/mkw/base/exefs", 120);
}
