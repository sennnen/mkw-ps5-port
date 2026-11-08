/* Unit test for runtime/functable.c: lookups, duplicates, overrides, runtime entries, the inline
 * cache used by lifted code (cpu.h RT_INLINE_CACHE) and the fatal message for a missing function.
 * Built with functable.c and the stubs below (no other runtime code). */
#define RT_INLINE_CACHE 1
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

/* ---- stubs for what functable.c uses ---- */
static jmp_buf fatal_jmp;
static char fatal_msg[256];
void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(fatal_msg, sizeof fatal_msg, fmt, ap);
    va_end(ap);
    longjmp(fatal_jmp, 1);
}
void rt_log(const char *fmt, ...) { (void)fmt; }
static GuestThread self;
GuestThread *thread_current(void) { return &self; }
const char *module_symbolize(uint64_t addr) { (void)addr; return "?"; }
static int counted;
void native_count(uint64_t addr, int core) { (void)addr; (void)core; counted++; }

/* ---- functions under test ---- */
static int last, in_runtime_seen;
static void f1(CpuState *c) { (void)c; last = 1; }
static void f2(CpuState *c) { (void)c; last = 2; }
static void f3(CpuState *c) { (void)c; last = 3; }
static void native(CpuState *c) { (void)c; last = 9; in_runtime_seen = self.in_runtime; }

/* One lifted call site, as the lifter emits it. */
static void site(CpuState *c, uint64_t t) { RT_CALL_INDIRECT(c, t); }
static void jump_site(CpuState *c, uint64_t t) { RT_BRANCH_INDIRECT(c, t); }

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

int main(void) {
    enum { N = 100000 };
    const uint64_t base = 0x7000000000ull;
    RtFunction *t = malloc(N * sizeof *t);
    for (int i = 0; i < N; i++) t[i] = (RtFunction){0x1000 + 4ull * (uint64_t)i * 7, i & 1 ? f2 : f1};
    RtFunction dup[1] = {{0x1000, f3}};  /* duplicates t[0] */
    ft_register("main", base, t, N);
    ft_register("dup", base, dup, 1);
    ft_module("main", base, 0x1000000);

    CHECK(ft_lookup(base + 0x1000) == f1);  /* first registration kept */
    CHECK(ft_lookup(base + 0x1000 + 28) == f2);
    CHECK(ft_lookup(base + 0x1000 + 28 * (N - 1)) == f2);
    CHECK(ft_lookup(base + 0x1004) == 0);
    CHECK(ft_lookup(base + 0x1001) == 0);  /* odd: never a function */
    CHECK(ft_lookup(0) == 0);
    CHECK(!ft_is_runtime(base + 0x1000));

    /* Override an existing entry and add a new one: both runtime code. */
    ft_override(base + 0x1000 + 28 * 5, native, "ov");
    ft_override(0x5000000000ull, native, "new");
    CHECK(ft_lookup(base + 0x1000 + 28 * 5) == native && ft_is_runtime(base + 0x1000 + 28 * 5));
    CHECK(ft_lookup(0x5000000000ull) == native && ft_is_runtime(0x5000000000ull));

    CpuState c;
    memset(&c, 0, sizeof c);
    /* Lifted target through a site: cached on first use, then reused. */
    site(&c, base + 0x1000);
    CHECK(last == 1 && c.pc == base + 0x1000);
    site(&c, base + 0x1000 + 28);  /* a second target: the cache keeps its first, still correct */
    CHECK(last == 2);
    site(&c, base + 0x1000);
    CHECK(last == 1);
    /* Runtime entries are never cached and always run with in_runtime raised and counted. */
    counted = 0;
    for (int i = 0; i < 3; i++) { in_runtime_seen = 0; jump_site(&c, 0x5000000000ull); CHECK(last == 9 && in_runtime_seen == 1); }
    CHECK(counted == 3 && self.in_runtime == 0);
    rt_call_indirect(&c, base + 0x1000 + 28 * 5);
    CHECK(last == 9 && c.pc == base + 0x1000 + 28 * 5);
    rt_branch_indirect(&c, base + 0x1000 + 28 * 2);
    CHECK(last == 1);

    /* A missing function is fatal and named. */
    c.x[30] = base + 0x40;
    if (!setjmp(fatal_jmp)) { site(&c, base + 0x2000 + 2 * 4); CHECK(!"no fatal"); }
    CHECK(strcmp(fatal_msg, "call to main+0x2008: no function there (from x30 = main+0x40)") == 0);
    if (!setjmp(fatal_jmp)) { rt_branch_indirect(&c, 0x9000); CHECK(!"no fatal"); }
    CHECK(strcmp(fatal_msg, "jump to 0x9000: no function there (x30 = main+0x40)") == 0);
    /* Once a site has cached an entry the table may not grow (cached pointers would dangle). */
    if (!setjmp(fatal_jmp)) { ft_register("late", base, t, N); CHECK(!"no fatal"); }
    CHECK(strstr(fatal_msg, "cannot grow") != 0);

    printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
