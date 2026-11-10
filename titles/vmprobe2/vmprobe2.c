/* vmprobe2: can a PS5 title hold several address reservations at once, at the fixed addresses
 * mkw-recomp's memory layout uses (D-054)? Each line reports a reservation kept while the next is
 * tried; everything is released at the end. Results go to klog ([vmprobe2]). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include <ps5platform/kernel.h>

int sceKernelDebugOutText(int channel, const char *text);

static void say(const char *fmt, ...) {
    char line[400], out[440];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    snprintf(out, sizeof out, "[vmprobe2] %s\n", line);
    sceKernelDebugOutText(0, out);
}

#define GiB (1ull << 30)
static void *held[64];
static size_t held_len[64];
static int nheld;

static int reserve(const char *what, uint64_t at, uint64_t size) {
    void *p = (void *)(uintptr_t)at;
    int r = sceKernelReserveVirtualRange(&p, size, 0, 0x10000);
    int exact = r == 0 && (uint64_t)(uintptr_t)p == at;
    say("%-28s %#14llx + %6llu MiB: %s%s (got %p, 0x%08x)", what, (unsigned long long)at, (unsigned long long)(size >> 20),
        r == 0 ? "ok" : "refused", r == 0 && !exact ? ", elsewhere" : "", p, r);
    if (r == 0 && nheld < 64) { held[nheld] = p; held_len[nheld++] = size; }
    if (r == 0 && !exact) { sceKernelMunmap(p, size); nheld--; return 0; }
    return r == 0;
}

int main(void) {
    say("start");
    /* mkw-recomp: modules from 0x7000000000 (about 66 MiB for MKW), kernel and host-function windows */
    reserve("module window", 0x7000000000ull, 0x4800000ull);
    reserve("kernel region", 0x7010000000ull, 0x10000000ull);
    reserve("host-function window", 0x7020000000ull, 0x100000ull);
    /* the 14 GiB stack and heap block, searched from 4 GiB */
    uint64_t low = 0;
    for (uint64_t at = 0x100000000ull; at + 14 * GiB <= 0x7000000000ull && !low; at += GiB)
        if (reserve("low block 14 GiB", at, 14 * GiB)) low = at;
    if (!low) {
        for (uint64_t sz = 12; sz >= 8 && !low; sz -= 2)
            for (uint64_t at = 0x100000000ull; at < 0x2000000000ull && !low; at += 4 * GiB)
                if (reserve("low block (smaller)", at, sz * GiB)) low = at;
    }
    /* the alias region: 64 GiB wanted, then smaller, 4 GiB aligned above the low block */
    uint64_t from = low ? ((low + 14 * GiB + 4 * GiB - 1) & ~(4 * GiB - 1)) : 0x1000000000ull;
    for (uint64_t sz = 64; sz >= 2; sz /= 2) {
        int got = 0;
        for (uint64_t at = from; at + sz * GiB <= 0x7000000000ull && !got; at += 4 * GiB) {
            char w[40];
            snprintf(w, sizeof w, "alias %llu GiB", (unsigned long long)sz);
            got = reserve(w, at, sz * GiB);
            if (!got && at > from + 64 * GiB) break;
        }
        if (got) break;
    }
    /* how many more 1 GiB pieces fit beside those */
    int more = 0;
    for (uint64_t at = 0x5000000000ull; more < 40; at += GiB) {
        void *p = (void *)(uintptr_t)at;
        if (sceKernelReserveVirtualRange(&p, GiB, 0, 0x10000) != 0) break;
        if (nheld < 64) { held[nheld] = p; held_len[nheld++] = GiB; }
        more++;
    }
    say("then %d more 1 GiB reservations from 0x5000000000", more);
    for (int i = 0; i < nheld; i++) sceKernelMunmap(held[i], held_len[i]);
    say("done");
    return 0;
}
