/* vmprobe: what address space and memory a PS5 title can get, to settle the guest memory layout
 * (DECISIONS D-002). Plain mmap gave a title no reservation of 1 GiB or more (capdump), so this
 * uses the console's own calls: sceKernelReserveVirtualRange, direct memory, flexible memory.
 * Results go to klog ([vmprobe]) and /app0/vmprobe.json. Nothing here touches other processes;
 * every reservation and mapping is released before the next probe. */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <ps5platform/kernel.h>

int sceKernelDebugOutText(int channel, const char *text);

static FILE *J;
static int first = 1;

static void say(const char *fmt, ...) {
    char line[400], out[440];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    snprintf(out, sizeof out, "[vmprobe] %s\n", line);
    sceKernelDebugOutText(0, out);
}
static void jkv(const char *k, const char *fmt, ...) {
    va_list ap;
    fprintf(J, "%s\n  \"%s\": ", first ? "" : ",", k);
    first = 0;
    va_start(ap, fmt);
    vfprintf(J, fmt, ap);
    va_end(ap);
}

int main(void) {
    J = fopen("/app0/vmprobe.json", "w");
    if (!J) return 1;
    fprintf(J, "{");
    say("start");

    /* ---- budgets ---- */
    size_t flex_conf = 0, flex_avail = 0;
    sceKernelConfiguredFlexibleMemorySize(&flex_conf);
    sceKernelAvailableFlexibleMemorySize(&flex_avail);
    int64_t dmem = sceKernelGetDirectMemorySize();
    int64_t run_start = 0;
    size_t run = 0;
    sceKernelAvailableDirectMemorySize(0, dmem, 0x10000, &run_start, &run);
    say("flexible memory: configured %zu MiB, available %zu MiB", flex_conf >> 20, flex_avail >> 20);
    say("direct memory: %lld MiB in all, largest free run %zu MiB at 0x%llx", (long long)(dmem >> 20), run >> 20, (long long)run_start);
    jkv("flexible_configured", "%zu", flex_conf);
    jkv("flexible_available", "%zu", flex_avail);
    jkv("direct_total", "%lld", (long long)dmem);
    jkv("direct_largest_free", "%zu", run);

    /* ---- largest single reservation, anywhere ---- */
    int largest = 0;
    void *largest_at = 0;
    for (int shift = 40; shift >= 28; shift--) {
        void *p = 0;
        int r = sceKernelReserveVirtualRange(&p, (size_t)1 << shift, 0, 0x10000);
        if (r == 0) {
            largest = shift;
            largest_at = p;
            sceKernelMunmap(p, (size_t)1 << shift);
            break;
        }
        if (shift == 40) say("reserve 2^40 refused: 0x%08x", r);
    }
    say("largest reservation: 2^%d bytes (%llu GiB) at %p", largest, (unsigned long long)(((size_t)1 << largest) >> 30), largest_at);
    jkv("reserve_largest_log2", "%d", largest);
    jkv("reserve_largest_at", "\"%p\"", largest_at);

    /* ---- several reservations at once: how much address space in total ---- */
    void *held[64];
    int nheld = 0;
    size_t chunk = (size_t)1 << (largest ? largest : 30);
    while (nheld < 64) {
        void *p = 0;
        if (sceKernelReserveVirtualRange(&p, chunk, 0, 0x10000) != 0) break;
        held[nheld++] = p;
    }
    say("could hold %d reservations of 2^%d at once (%llu GiB); first %p last %p", nheld, largest,
        (unsigned long long)((chunk >> 30) * nheld), nheld ? held[0] : 0, nheld ? held[nheld - 1] : 0);
    jkv("reserve_count_of_largest", "%d", nheld);
    for (int i = 0; i < nheld; i++) sceKernelMunmap(held[i], chunk);

    /* ---- chosen addresses (hints): could guest addresses be used as host addresses? ---- */
    static const uint64_t fixed[] = {0x08000000ull, 0x80000000ull, 0x100000000ull, 0x800000000ull,
                                     0x1000000000ull, 0x2000000000ull, 0x4000000000ull, 0x8000000000ull,
                                     0x10000000000ull, 0x100000000000ull};
    fprintf(J, ",\n  \"fixed\": {");
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        for (int shift = 36; shift >= 30; shift -= 2) {
            void *p = (void *)(uintptr_t)fixed[i];
            /* A hint, not MAP_FIXED: a fixed mapping would silently replace whatever the process
             * already has there. The address is usable only if the kernel returns it unchanged. */
            int r = sceKernelReserveVirtualRange(&p, (size_t)1 << shift, 0, 0x10000);
            if (r == 0 && (uint64_t)(uintptr_t)p == fixed[i]) {
                say("fixed 0x%llx: 2^%d ok", (unsigned long long)fixed[i], shift);
                fprintf(J, "%s\"0x%llx\": %d", i ? ", " : "", (unsigned long long)fixed[i], shift);
                sceKernelMunmap(p, (size_t)1 << shift);
                break;
            }
            if (r == 0) sceKernelMunmap(p, (size_t)1 << shift);
            if (shift == 30) {
                say("fixed 0x%llx: refused (0x%08x)", (unsigned long long)fixed[i], r);
                fprintf(J, "%s\"0x%llx\": 0", i ? ", " : "", (unsigned long long)fixed[i]);
            }
        }
    }
    fprintf(J, "}");

    /* ---- the guest-memory model: reserve, then map direct memory into it at fixed offsets ---- */
    void *base = 0;
    size_t span = (size_t)1 << (largest > 36 ? 36 : largest);
    int ok = 0;
    if (sceKernelReserveVirtualRange(&base, span, 0, 0x10000) == 0) {
        int64_t phys = 0;
        size_t len = 256u << 20;
        int r = sceKernelAllocateDirectMemory(0, dmem, len, 0x10000, PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
        if (r == 0) {
            void *at = (char *)base + (span / 2);
            void *want = at;
            r = sceKernelMapDirectMemory(&at, len, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                         PS5_KERNEL_MAP_FIXED, phys, 0x10000);
            if (r == 0 && at == want) {
                volatile uint64_t *q = (volatile uint64_t *)at;
                for (size_t i = 0; i < len / 8; i += 2048) q[i] = i * 0x9e3779b97f4a7c15ull;
                ok = 1;
                for (size_t i = 0; i < len / 8; i += 2048) if (q[i] != i * 0x9e3779b97f4a7c15ull) ok = 0;
                /* A second view of the same physical memory elsewhere in the range. */
                void *alias = (char *)base + span / 4, *want2 = alias;
                int r2 = sceKernelMapDirectMemory(&alias, len, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                                  PS5_KERNEL_MAP_FIXED, phys, 0x10000);
                int alias_ok = r2 == 0 && alias == want2 && ((volatile uint64_t *)alias)[2048] == q[2048];
                say("map 256 MiB direct memory at a fixed offset inside a 2^%d reservation: %s; alias view: %s (0x%08x)",
                    largest > 36 ? 36 : largest, ok ? "ok, data reads back" : "data mismatch", alias_ok ? "ok" : "failed", r2);
                jkv("map_inside_reservation", "%s", ok ? "true" : "false");
                jkv("alias_view", "%s", alias_ok ? "true" : "false");
                if (r2 == 0) sceKernelMunmap(alias, len);
                sceKernelMunmap(at, len);
            } else {
                say("map direct memory at a fixed offset inside the reservation failed: 0x%08x (at %p, wanted %p)", r, at, want);
                jkv("map_inside_reservation", "false");
            }
            sceKernelReleaseDirectMemory(phys, len);
        } else {
            say("allocate 256 MiB direct memory failed: 0x%08x", r);
        }
        sceKernelMunmap(base, span);
    }

    /* ---- how much direct memory one title can actually hold ---- */
    int64_t got[64];
    size_t got_len[64];
    int ng = 0;
    size_t step = 1u << 30;
    uint64_t total = 0;
    while (ng < 64 && step >= (64u << 20)) {
        int64_t phys;
        if (sceKernelAllocateDirectMemory(0, dmem, step, 0x10000, PS5_KERNEL_DIRECT_TYPE_CPU, &phys) == 0) {
            got[ng] = phys; got_len[ng] = step; ng++; total += step;
        } else {
            step /= 2;
        }
    }
    say("allocated %llu MiB of direct memory in %d pieces before refusal", (unsigned long long)(total >> 20), ng);
    jkv("direct_allocatable", "%llu", (unsigned long long)total);
    for (int i = 0; i < ng; i++) sceKernelReleaseDirectMemory(got[i], got_len[i]);

    fprintf(J, "\n}\n");
    fclose(J);
    say("done");
    return 0;
}
