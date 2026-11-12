/* kstuffctl: kstuff paused while our title runs, and never left paused when nothing runs (D-112).
 *
 * kstuff (loaded by etaHEN) makes fake-signed titles work by making the kernel's system call tables
 * unreachable: it writes 0xdeb7 into the top two bytes of the sv_table pointer of the native and the
 * PS4 sysentvec, so every system call faults into kstuff's handler (~22-29 us a call on this console
 * instead of ~1 us). "Pausing" kstuff writes the canonical 0xffff back; resuming writes 0xdeb7 again.
 * That is all etaHEN's own toggle does (shellui HookFunctions.cpp pause_resume_kstuff, daemon msg.cpp);
 * etaHEN has no IPC command for it. While paused, a fake-signed title cannot be launched
 * (sceSblACMgrGetFsSandboxType fails 0x80020008), so a pause left behind breaks every later launch.
 *
 * kstuff also writes 0xdeb7 into two crypt singleton pointers when it loads, which a pause never
 * touches: those two marks say whether kstuff is loaded at all. Writing 0xdeb7 into sv_table with no
 * kstuff to catch the faults would take the kernel down, so nothing is written unless both marks read
 * 0xdeb7, and nothing is written over a value that is neither 0xffff nor 0xdeb7.
 * Offsets (firmware 9.00-9.60): sysentvec 0xdba648, PS4 sysentvec 0xdba7c0 (etaHEN msg.cpp and kstuff
 * prosper0gdb/offsets.c agree), crypt_singleton_array 0x2c6da30 (kstuff), from the kernel data base.
 *
 * One command per connection on port 9112 (a leading "kstuff" is accepted and ignored):
 *   status              kstuff's state, the running application, who paused it
 *   pause <TITLEID>     pause, only while <TITLEID> is the running application
 *   resume [reason]     resume now (any pause, ours or not), if kstuff is loaded
 *   auto [on TITLEID[,TITLEID...] [SECONDS] | off]
 *                       auto mode (D-113, off by default): pause by itself once a listed title has been the
 *                       running application for SECONDS (default 12), once per run of it
 *   ping | quit         quit resumes first
 * Once a second the watchdog reads the state: a pause is tied to the application running when it was
 * made or first seen (etaHEN's "pause on open" too) and is undone as soon as that application is gone
 * or another one runs; a pause seen with no application running is undone after 60 s (etaHEN pauses
 * kstuff briefly with nothing running while it injects its toolbox at start).
 * One thread on purpose: the SDK's kernel read/write goes through one shared pipe pair per process.
 * Log: klog lines "[kstuffctl] ..." and /data/mkw-kstuffctl.log. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

#define PORT 9112
#define LOG_PATH "/data/mkw-kstuffctl.log"
#define MARK_ACTIVE 0xdeb7
#define MARK_PAUSED 0xffff
#define IDLE_RESUME_S 60
#define NO_APP 0xffffffffu

uint32_t sceLncUtilGetAppIdOfRunningBigApp(void);
int sceLncUtilGetAppTitleId(uint32_t app_id, char *title_id);
int sceKernelDebugOutText(int channel, const char *text);

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char line[320];
    int n = snprintf(line, sizeof line, "[kstuffctl] ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    strcat(line, "\n");
    sceKernelDebugOutText(0, line);
    FILE *f = fopen(LOG_PATH, "a");
    if (f) {
        time_t t = time(NULL);
        struct tm tm;
        gmtime_r(&t, &tm);
        fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d %s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                tm.tm_min, tm.tm_sec, line);
        fclose(f);
    }
}

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

// ---- kstuff's marks
static intptr_t a_native, a_ps4, a_xts, a_hmac;   // 0: firmware not supported, nothing is read or written
static uint32_t fw;

static void offsets_init(void) {
    fw = kernel_get_fw_version();
    switch (fw & 0xffff0000u) {
    case 0x09000000: case 0x09050000: case 0x09200000: case 0x09400000: case 0x09600000: {
        intptr_t sysentvec = KERNEL_ADDRESS_DATA_BASE + 0xdba648, sysentvec_ps4 = KERNEL_ADDRESS_DATA_BASE + 0xdba7c0;
        intptr_t crypt = KERNEL_ADDRESS_DATA_BASE + 0x2c6da30;
        a_native = sysentvec + 14;              // the top two bytes of sv_table
        a_ps4 = sysentvec_ps4 + 14;
        a_xts = crypt + 11 * 8 + 2 * 8 + 6;     // kstuff's crypt xts and hmac marks
        a_hmac = crypt + 11 * 8 + 9 * 8 + 6;
        break;
    }
    default:
        break;
    }
}

enum kstate { KS_UNSUPPORTED, KS_READ_FAILED, KS_ABSENT, KS_UNKNOWN, KS_ACTIVE, KS_PAUSED, KS_PARTIAL };
static const char *const kstate_name[] = {"unsupported-firmware", "read-failed", "not-loaded", "unknown",
                                          "active", "paused", "partly-paused"};
typedef struct { uint16_t native, ps4, xts, hmac; } marks_t;

static int read_mark(intptr_t a, uint16_t *v) {
    *v = 0;
    return kernel_copyout(a, v, sizeof *v) < 0 ? -1 : 0;
}

static enum kstate kstate_read(marks_t *m) {
    memset(m, 0, sizeof *m);
    if (!a_native) return KS_UNSUPPORTED;
    if (read_mark(a_xts, &m->xts) || read_mark(a_hmac, &m->hmac) || read_mark(a_native, &m->native) ||
        read_mark(a_ps4, &m->ps4))
        return KS_READ_FAILED;
    int ok_n = m->native == MARK_ACTIVE || m->native == MARK_PAUSED, ok_p = m->ps4 == MARK_ACTIVE || m->ps4 == MARK_PAUSED;
    if (m->xts != MARK_ACTIVE || m->hmac != MARK_ACTIVE)
        return m->native == MARK_PAUSED && m->ps4 == MARK_PAUSED ? KS_ABSENT : KS_UNKNOWN;
    if (!ok_n || !ok_p) return KS_UNKNOWN;
    if (m->native == MARK_ACTIVE && m->ps4 == MARK_ACTIVE) return KS_ACTIVE;
    if (m->native == MARK_PAUSED && m->ps4 == MARK_PAUSED) return KS_PAUSED;
    return KS_PARTIAL;
}

// Write one mark and read it back. Only called with kstuff loaded and the old value one of the two marks.
static int write_mark(intptr_t a, uint16_t v) {
    if (kernel_copyin(&v, a, sizeof v) < 0) return -1;
    uint16_t back;
    return read_mark(a, &back) == 0 && back == v ? 0 : -1;
}

// ---- the running application
static uint32_t running_app(char title[16]) {
    title[0] = 0;
    uint32_t id = sceLncUtilGetAppIdOfRunningBigApp();
    if (id == NO_APP || id == 0) return NO_APP;
    char buf[32] = {0};
    if (sceLncUtilGetAppTitleId(id, buf) == 0) snprintf(title, 16, "%.9s", buf);
    return id;
}

// ---- the pause's owner: the application it belongs to
static uint32_t owner_app = NO_APP;
static char owner_title[16];
static int owner_ours;
static double idle_since;   // when a pause with no application running was first seen (0: not now)

static void owner_clear(void) {
    owner_app = NO_APP;
    owner_title[0] = 0;
    owner_ours = 0;
    idle_since = 0;
}

// Resume what is paused. 0: resumed or already active; -1: not done (detail says why).
static int resume_all(const char *reason, char *detail, size_t size) {
    marks_t m;
    enum kstate st = kstate_read(&m);
    if (st == KS_ACTIVE) {
        snprintf(detail, size, "already active");
        owner_clear();
        return 0;
    }
    if (st != KS_PAUSED && st != KS_PARTIAL) {
        snprintf(detail, size, "not touched: state %s (native %#x ps4 %#x marks %#x %#x)", kstate_name[st], m.native,
                 m.ps4, m.xts, m.hmac);
        return -1;
    }
    int bad = 0;
    if (m.native == MARK_PAUSED) bad |= write_mark(a_native, MARK_ACTIVE);
    if (m.ps4 == MARK_PAUSED) bad |= write_mark(a_ps4, MARK_ACTIVE);
    st = kstate_read(&m);
    if (bad || st != KS_ACTIVE) {
        snprintf(detail, size, "resume failed: state %s (native %#x ps4 %#x)", kstate_name[st], m.native, m.ps4);
        say("kstuff resume FAILED (%s): state %s native %#x ps4 %#x", reason, kstate_name[st], m.native, m.ps4);
        return -1;
    }
    say("kstuff resumed: %s", reason);
    snprintf(detail, size, "resumed");
    owner_clear();
    return 0;
}

static int pause_for(const char *title, char *detail, size_t size) {
    char running[16];
    uint32_t app = running_app(running);
    if (app == NO_APP || strncmp(running, title, 9) != 0) {
        snprintf(detail, size, "refused: the running application is %s", app == NO_APP ? "none" : running);
        return -1;
    }
    marks_t m;
    enum kstate st = kstate_read(&m);
    if (st != KS_ACTIVE && st != KS_PAUSED && st != KS_PARTIAL) {
        snprintf(detail, size, "refused: state %s (native %#x ps4 %#x marks %#x %#x)", kstate_name[st], m.native, m.ps4,
                 m.xts, m.hmac);
        return -1;
    }
    int bad = 0;
    if (m.native == MARK_ACTIVE) bad |= write_mark(a_native, MARK_PAUSED);
    if (m.ps4 == MARK_ACTIVE) bad |= write_mark(a_ps4, MARK_PAUSED);
    st = kstate_read(&m);
    if (bad || st != KS_PAUSED) {
        char d2[160];
        resume_all("a pause that did not take", d2, sizeof d2);
        snprintf(detail, size, "pause failed: state %s; %s", kstate_name[st], d2);
        return -1;
    }
    owner_app = app;
    snprintf(owner_title, sizeof owner_title, "%s", running);
    owner_ours = 1;
    idle_since = 0;
    say("kstuff paused for %s (app id %#x)", running, app);
    snprintf(detail, size, "paused for %s (app id %#x)", running, app);
    return 0;
}

// ---- auto mode (D-113): pause by itself once a listed title has run for auto_secs (home-screen launches). Off
// unless asked ("auto on PPSA99203 12", up.sh with MKW_KSTUFF_AUTO=1). One pause per run of the application: once
// any pause was seen for it (auto, run-title.py, etaHEN), a resume, by hand or not, is never undone for that run.
#define AUTO_MAX 4
static int auto_on, auto_n, auto_secs = 12;
static char auto_titles[AUTO_MAX][10];
static uint32_t seen_app = NO_APP, handled_app = NO_APP;   // the application being timed; the one already paused once
static double seen_since;

static int auto_listed(const char *title) {
    for (int i = 0; i < auto_n; i++)
        if (strncmp(auto_titles[i], title, 9) == 0) return 1;
    return 0;
}

static void auto_describe(char *out, size_t size) {
    if (!auto_on) {
        snprintf(out, size, "off");
        return;
    }
    int n = snprintf(out, size, "on(");
    for (int i = 0; i < auto_n && n < (int)size; i++) n += snprintf(out + n, size - (size_t)n, "%s%s", i ? "," : "", auto_titles[i]);
    if (n < (int)size) snprintf(out + n, size - (size_t)n, " after %ds)", auto_secs);
}

// Called by the watchdog with kstuff active.
static void auto_tick(void) {
    char running[16], detail[200];
    uint32_t app = running_app(running);
    if (app == NO_APP) handled_app = NO_APP;   // application ids come round again
    if (app != seen_app) {
        seen_app = app;
        seen_since = now_s();
        if (app != NO_APP && auto_listed(running) && app != handled_app)
            say("auto: %s started (app id %#x): kstuff paused in %d s", running, app, auto_secs);
    }
    if (app == NO_APP || app == handled_app || !auto_listed(running)) return;
    if (now_s() - seen_since < auto_secs) return;
    handled_app = app;   // one try per run, whatever the result
    if (pause_for(running, detail, sizeof detail) == 0) say("auto: %s", detail);
    else say("auto: no pause for %s: %s", running, detail);
}

// ---- the watchdog
static int last_state = -1;

static void watchdog_tick(void) {
    marks_t m;
    enum kstate st = kstate_read(&m);
    if ((int)st != last_state) {
        say("kstuff state: %s (native %#x ps4 %#x marks %#x %#x)", kstate_name[st], m.native, m.ps4, m.xts, m.hmac);
        last_state = (int)st;
    }
    if (st != KS_PAUSED && st != KS_PARTIAL) {
        if (st == KS_ACTIVE) {
            owner_clear();
            if (auto_on) auto_tick();
        }
        return;
    }
    char running[16], detail[200], reason[96];
    uint32_t app = running_app(running);
    if (app != NO_APP) handled_app = app;   // paused during this run (by anyone): auto mode leaves this run alone
    if (owner_app != NO_APP) {
        if (app == owner_app) return;
        if (app == NO_APP)
            snprintf(reason, sizeof reason, "%s is no longer running", owner_title);
        else
            snprintf(reason, sizeof reason, "the running application changed from %s to %s", owner_title, running);
        resume_all(reason, detail, sizeof detail);
        return;
    }
    if (app != NO_APP) {   // paused by someone else (etaHEN's pause on open, its shortcut): tied to this application
        owner_app = app;
        snprintf(owner_title, sizeof owner_title, "%s", running);
        owner_ours = 0;
        idle_since = 0;
        say("kstuff paused by another tool while %s runs: resumed when it closes", running);
        return;
    }
    double t = now_s();
    if (idle_since == 0) {
        idle_since = t;
        say("kstuff paused with no application running: resumed in %d s unless one starts", IDLE_RESUME_S);
    } else if (t - idle_since >= IDLE_RESUME_S) {
        snprintf(reason, sizeof reason, "paused for %d s with no application running", IDLE_RESUME_S);
        resume_all(reason, detail, sizeof detail);
        idle_since = 0;
    }
}

// ---- commands
static void reply(int c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void reply(int c, const char *fmt, ...) {
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    (void)send(c, line, (size_t)n, 0);
}

// Returns 1 to leave.
static int handle(int c, char *line) {
    char *save = NULL, *cmd = strtok_r(line, " \t", &save);
    if (cmd && strcmp(cmd, "kstuff") == 0) cmd = strtok_r(NULL, " \t", &save);
    char *arg = strtok_r(NULL, "", &save);
    while (arg && (*arg == ' ' || *arg == '\t')) arg++;
    char detail[240];
    if (!cmd) {
        reply(c, "err empty");
    } else if (strcmp(cmd, "ping") == 0) {
        reply(c, "ok kstuffctl pid=%d", (int)getpid());
    } else if (strcmp(cmd, "status") == 0) {
        marks_t m;
        enum kstate st = kstate_read(&m);
        char running[16];
        uint32_t app = running_app(running);
        char au[96];
        auto_describe(au, sizeof au);
        reply(c, "ok kstuff %s app=%s owner=%s%s native=%#x ps4=%#x marks=%#x,%#x fw=%#x auto=%s", kstate_name[st],
              app == NO_APP ? "none" : running, owner_app == NO_APP ? "none" : owner_title,
              owner_app == NO_APP ? "" : owner_ours ? "(ours)" : "(external)", m.native, m.ps4, m.xts, m.hmac, fw, au);
    } else if (strcmp(cmd, "auto") == 0) {
        // auto | auto off | auto on TITLE[,TITLE...] [SECONDS]
        char *a2 = NULL, *mode = arg ? strtok_r(arg, " \t", &a2) : NULL;
        char au[96];
        if (mode && strcmp(mode, "off") == 0) {
            auto_on = 0;
            say("auto: off");
        } else if (mode && strcmp(mode, "on") == 0) {
            char *list = strtok_r(NULL, " \t", &a2), *secs = strtok_r(NULL, " \t", &a2);
            char titles[AUTO_MAX][10];
            int n = 0, bad = !list;
            for (char *s3 = NULL, *t = list ? strtok_r(list, ",", &s3) : NULL; t && !bad; t = strtok_r(NULL, ",", &s3)) {
                if (strlen(t) != 9 || n == AUTO_MAX) bad = 1;
                else snprintf(titles[n++], sizeof titles[0], "%s", t);
            }
            long sec = secs ? strtol(secs, NULL, 10) : auto_secs;
            if (bad || n == 0 || sec < 3 || sec > 600) {
                reply(c, "err usage: auto on TITLEID[,TITLEID...] [3-600 seconds] | auto off");
                return 0;
            }
            memcpy(auto_titles, titles, sizeof titles);
            auto_n = n;
            auto_secs = (int)sec;
            auto_on = 1;
            seen_app = NO_APP;   // a listed title already running is timed from now
            auto_describe(au, sizeof au);
            say("auto: %s", au);
        } else if (mode) {
            reply(c, "err usage: auto on TITLEID[,TITLEID...] [3-600 seconds] | auto off");
            return 0;
        }
        auto_describe(au, sizeof au);
        reply(c, "ok kstuff auto %s", au);
    } else if (strcmp(cmd, "pause") == 0) {
        if (!arg || strlen(arg) != 9) reply(c, "err usage: pause <TITLEID>");
        else if (pause_for(arg, detail, sizeof detail) == 0) reply(c, "ok kstuff %s", detail);
        else reply(c, "err kstuff %s", detail);
    } else if (strcmp(cmd, "resume") == 0) {
        char reason[128];
        snprintf(reason, sizeof reason, "%s", arg && *arg ? arg : "asked by hand");
        if (resume_all(reason, detail, sizeof detail) == 0) reply(c, "ok kstuff %s", detail);
        else reply(c, "err kstuff %s", detail);
    } else if (strcmp(cmd, "quit") == 0) {
        marks_t m;
        enum kstate st = kstate_read(&m);
        if (st == KS_PAUSED || st == KS_PARTIAL) resume_all("kstuffctl quitting", detail, sizeof detail);
        reply(c, "ok bye");
        return 1;
    } else {
        reply(c, "err unknown %s (status, pause <TITLEID>, resume [reason], ping, quit)", cmd);
    }
    return 0;
}

static int serve(int c) {
    struct timeval tv = {3, 0};
    (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char line[256];
    size_t used = 0;
    while (used + 1 < sizeof line) {
        ssize_t r = recv(c, line + used, sizeof line - 1 - used, 0);
        if (r <= 0) break;
        used += (size_t)r;
        line[used] = 0;
        if (strchr(line, '\n')) break;
    }
    line[used] = 0;
    char *nl = strpbrk(line, "\r\n");
    if (nl) *nl = 0;
    if (!line[0]) return 0;
    say("command: %s", line);
    return handle(c, line);
}

int main(void) {
    (void)signal(SIGPIPE, SIG_IGN);
    offsets_init();
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        say("socket: %s", strerror(errno));
        return 1;
    }
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PORT);
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) || listen(s, 4)) {
        say("port %d: %s (already running?)", PORT, strerror(errno));
        close(s);
        return 1;
    }
    say("listening on %d, pid %d, firmware %#x%s", PORT, (int)getpid(), fw,
        a_native ? "" : ": firmware not supported, kstuff is never read or written");
    double last_tick = 0;
    for (;;) {
        struct pollfd p = {s, POLLIN, 0};
        int r = poll(&p, 1, 1000);
        if (r > 0 && (p.revents & POLLIN)) {
            int c = accept(s, NULL, NULL);
            if (c >= 0) {
                int leave = serve(c);
                close(c);
                if (leave) break;
            }
        } else if (r < 0 && errno != EINTR) {
            say("poll: %s", strerror(errno));
            break;
        }
        double t = now_s();
        if (t - last_tick >= 1.0) {
            last_tick = t;
            watchdog_tick();
        }
    }
    // Nothing watches a pause once this process is gone: undo it (an abrupt end skips this; up.sh checks).
    char detail[200];
    marks_t m;
    enum kstate st = kstate_read(&m);
    if (st == KS_PAUSED || st == KS_PARTIAL) resume_all("kstuffctl leaving", detail, sizeof detail);
    say("leaving");
    close(s);
    return 0;
}
