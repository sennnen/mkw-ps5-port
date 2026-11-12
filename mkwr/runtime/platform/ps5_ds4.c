// DUALSHOCK 4 on the PS5 (ps5_ds4.h). Ours (D-076). UNVERIFIED on the console: the user has a DS4 to try it with.
//
// The PS5's pad library serves a PS5 title DualSense controllers only (Sony: the DS4 works with PS4 games; no public
// flag in param.json or call is known to change that, see D-076). Two routes, both behind MKW_PS5_DS4:
//
// usb  A DS4 on a USB cable read as a plain HID device through libSceUsbd (the PS4's libusb-like library; loaded when
//      first needed with sceKernelLoadStartModule and sceKernelDlsym, never imported, so a console without it only
//      logs). The calls and their libusb-1.0 signatures are the ones public PS4 homebrew SDKs (OpenOrbis) give; the
//      error codes are 0x802400xx with xx = -libusb error. A thread looks for Sony's DS4 (054c:05c4, 054c:09cc) every 2 s,
//      claims its HID interface (3; the kernel's driver detached first when it holds it), and one thread per pad reads
//      the 64-byte input report 1 from endpoint 0x84. Whether the system lets a title take the interface at all is the
//      open question: the "ds4:" lines say what each call returned.
//      Report 1 (USB), as the DS4's public documentation gives it: sticks at 1-4 (0..255, centre 128, down 255),
//      byte 5 the d-pad hat (low nibble, 8 = none) and Square 0x10, Cross 0x20, Circle 0x40, Triangle 0x80; byte 6 L1 1,
//      R1 2, L2 4, R2 8, Share 0x10, Options 0x20, L3 0x40, R3 0x80; byte 7 PS 1, touchpad click 2; L2 and R2 travel at
//      8 and 9; gyro (x y z, int16) at 13 and the accelerometer at 19 (~8192 a G, ~16 a degree a second: nominal,
//      UNVERIFIED). Output report 5 to endpoint 0x03: flags 0xff, then the small and the large motor, then red, green,
//      blue (byte 4..8).
// pad  Diagnostics only: for a user whose pad never reads connected (a DS4 assigned to a user gives that, or an error,
//      to a PS5 title: UNVERIFIED), log scePadGetControllerInformation's bytes and what scePadOpenExt answers; a handle
//      from it that reads connected is taken instead.
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "cfg.h"
#include "platform.h"
#include "ps5_ds4.h"
#include "ps5_int.h"

int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv, uint32_t flags, void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);
int scePadReadState(int32_t handle, void *data);

int ps5_ds4_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = cfg_get("MKW_PS5_DS4");
        m = !e || !*e || !strcmp(e, "0") ? 0 : !strcmp(e, "usb") ? 1 : !strcmp(e, "pad") ? 2 : 3;
        if (m) {
            char line[128];
            snprintf(line, sizeof line, "ds4: MKW_PS5_DS4=%s: %s%s%s (UNVERIFIED)", e, m & 1 ? "USB HID reader" : "",
                     m == 3 ? " and " : "", m & 2 ? "scePad diagnostics" : "");
            ps5_log(line);
        }
    }
    return m;
}

static void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dlog(const char *fmt, ...) {
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    ps5_log(line);
}

// A module's entry point by name, the module loaded (or found loaded) by its system path; NULL when not there.
static void *sym(const char *const *paths, int *handle, const char *name) {
    if (*handle == 0) {
        *handle = -1;
        for (int i = 0; paths[i] && *handle < 0; i++) {
            int h = sceKernelLoadStartModule(paths[i], 0, NULL, 0, NULL, NULL);
            dlog("ds4: sceKernelLoadStartModule(%s) -> %#x", paths[i], (unsigned)h);
            if (h >= 0) *handle = h;
        }
    }
    void *p = NULL;
    if (*handle < 0 || sceKernelDlsym(*handle, name, &p) != 0) p = NULL;
    if (!p) dlog("ds4: %s not found", name);
    return p;
}

// ---- usb
typedef struct { uint8_t len, type; uint16_t usb; uint8_t cls, sub, proto, max0; uint16_t vid, pid, rel; uint8_t i[3], ncfg; } DevDesc;
static struct {
    int (*init)(void);
    long (*list)(void ***out);
    void (*free_list)(void **list, int unref);
    int (*desc)(void *dev, DevDesc *out);
    uint8_t (*bus)(void *dev);
    uint8_t (*addr)(void *dev);
    int (*open)(void *dev, void **h);
    void (*close)(void *h);
    int (*driver_active)(void *h, int iface);
    int (*detach)(void *h, int iface);
    int (*claim)(void *h, int iface);
    int (*interrupt)(void *h, unsigned char ep, unsigned char *data, int len, int *done, unsigned timeout_ms);
} usbd;

enum { DS4_IFACE = 3, DS4_EP_IN = 0x84, DS4_EP_OUT = 0x03, USBD_TIMEOUT = (int)0x80240007 };

static PlatMutex ds4_lock = PLAT_MUTEX_INIT;
static struct {
    int used, connected;
    uint8_t bus, addr;
    void *h;
    uint8_t rep[64];
    uint64_t at;                     // ns of the last report
    int out_large, out_small, out_rgb, out_pending;
} ds4[DS4_MAX];
static int ds4_n;   // indices used so far

static int usb_load(void) {
    static const char *const paths[] = {"/system/common/lib/libSceUsbd.sprx", "libSceUsbd.sprx", NULL};
    static int h;
    struct { const char *name; void **slot; } t[] = {
        {"sceUsbdInit", (void **)&usbd.init}, {"sceUsbdGetDeviceList", (void **)&usbd.list},
        {"sceUsbdFreeDeviceList", (void **)&usbd.free_list}, {"sceUsbdGetDeviceDescriptor", (void **)&usbd.desc},
        {"sceUsbdGetBusNumber", (void **)&usbd.bus}, {"sceUsbdGetDeviceAddress", (void **)&usbd.addr},
        {"sceUsbdOpen", (void **)&usbd.open}, {"sceUsbdClose", (void **)&usbd.close},
        {"sceUsbdKernelDriverActive", (void **)&usbd.driver_active}, {"sceUsbdDetachKernelDriver", (void **)&usbd.detach},
        {"sceUsbdClaimInterface", (void **)&usbd.claim}, {"sceUsbdInterruptTransfer", (void **)&usbd.interrupt}};
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (!(*t[i].slot = sym(paths, &h, t[i].name))) return 0;
    dlog("ds4: sceUsbdInit -> %#x", (unsigned)usbd.init());
    return 1;
}

static void usb_reader(void *arg) {
    int i = (int)(intptr_t)arg, errors = 0, reads = 0;
    plat_mutex_lock(&ds4_lock);
    void *h = ds4[i].h;
    plat_mutex_unlock(&ds4_lock);
    for (;;) {
        uint8_t buf[64];
        int done = 0, r = usbd.interrupt(h, DS4_EP_IN, buf, sizeof buf, &done, 500);
        if (reads < 3 || (r < 0 && r != USBD_TIMEOUT && r != -7 && errors < 3)) {
            char hex[3 * 16 + 1] = "";
            for (int k = 0; k < 16 && k < done; k++) snprintf(hex + 3 * k, 4, " %02x", buf[k]);
            dlog("ds4: pad %d read %d -> %#x, %d bytes:%s", i, reads, (unsigned)r, done, hex);
        }
        reads++;
        if (r < 0 && r != USBD_TIMEOUT && r != -7) {
            if (++errors < 5) { plat_sleep_ms(20); continue; }
            break;
        }
        errors = 0;
        plat_mutex_lock(&ds4_lock);
        if (r >= 0 && done >= 10 && buf[0] == 0x01) {
            memcpy(ds4[i].rep, buf, sizeof buf);
            ds4[i].at = plat_now_ns();
            ds4[i].connected = 1;
        }
        int send = ds4[i].out_pending;
        uint8_t out[32] = {0x05, 0xff, 0, 0, (uint8_t)ds4[i].out_small, (uint8_t)ds4[i].out_large,
                           (uint8_t)(ds4[i].out_rgb >> 16), (uint8_t)(ds4[i].out_rgb >> 8), (uint8_t)ds4[i].out_rgb};
        ds4[i].out_pending = 0;
        plat_mutex_unlock(&ds4_lock);
        if (send) {
            int sent = 0, w = usbd.interrupt(h, DS4_EP_OUT, out, sizeof out, &sent, 100);
            static int logged;
            if (logged++ < 4) dlog("ds4: pad %d output report -> %#x (%d bytes)", i, (unsigned)w, sent);
        }
    }
    dlog("ds4: pad %d stopped reading (errors): disconnected", i);
    usbd.close(h);
    plat_mutex_lock(&ds4_lock);
    ds4[i].connected = 0, ds4[i].h = NULL, ds4[i].bus = ds4[i].addr = 0;
    plat_mutex_unlock(&ds4_lock);
}

static void usb_try(void *dev, uint8_t bus, uint8_t addr) {
    void *h = NULL;
    int r = usbd.open(dev, &h);
    int act = r == 0 ? usbd.driver_active(h, DS4_IFACE) : -1;
    int det = act == 1 ? usbd.detach(h, DS4_IFACE) : 0;
    int cl = r == 0 ? usbd.claim(h, DS4_IFACE) : -1;
    dlog("ds4: DUALSHOCK 4 on bus %u address %u: open -> %#x, kernel driver active %#x, detach -> %#x, claim interface %d "
         "-> %#x", bus, addr, (unsigned)r, (unsigned)act, (unsigned)det, DS4_IFACE, (unsigned)cl);
    if (r != 0 || cl != 0) {
        if (r == 0) usbd.close(h);
        return;
    }
    plat_mutex_lock(&ds4_lock);
    int i = 0;
    while (i < ds4_n && (ds4[i].h || ds4[i].connected)) i++;   // a pulled pad's index comes back to the next one
    if (i == DS4_MAX) { plat_mutex_unlock(&ds4_lock); usbd.close(h); return; }
    if (i == ds4_n) ds4_n++;
    ds4[i].used = 1, ds4[i].h = h, ds4[i].bus = bus, ds4[i].addr = addr, ds4[i].connected = 0;
    ds4[i].out_rgb = -1, ds4[i].out_pending = 0;
    plat_mutex_unlock(&ds4_lock);
    if (!plat_thread_spawn(usb_reader, (void *)(intptr_t)i, "ds4 usb", 0)) dlog("ds4: cannot start the reader for pad %d", i);
}

static void usb_main(void *arg) {
    (void)arg;
    if (!usb_load()) { ps5_log("ds4: no libSceUsbd: the USB route is off"); return; }
    for (int pass = 0;; pass++) {
        void **list = NULL;
        long n = usbd.list(&list);
        if (pass < 2) dlog("ds4: sceUsbdGetDeviceList -> %ld devices", n);
        for (long k = 0; k < n && list; k++) {
            DevDesc d;
            memset(&d, 0, sizeof d);
            if (usbd.desc(list[k], &d) != 0) continue;
            if (pass == 0) dlog("ds4: USB device %04x:%04x class %u", d.vid, d.pid, d.cls);
            if (d.vid != 0x054c || (d.pid != 0x05c4 && d.pid != 0x09cc)) continue;
            uint8_t bus = usbd.bus(list[k]), addr = usbd.addr(list[k]);
            int have = 0;
            plat_mutex_lock(&ds4_lock);
            for (int i = 0; i < ds4_n; i++) have |= ds4[i].h && ds4[i].bus == bus && ds4[i].addr == addr;
            plat_mutex_unlock(&ds4_lock);
            if (!have) usb_try(list[k], bus, addr);
        }
        if (list) usbd.free_list(list, 1);
        plat_sleep_ms(2000);
    }
}

int ps5_ds4_usb_count(void) {
    if (!(ps5_ds4_mode() & 1)) return 0;
    static int started;
    if (!started) {
        started = 1;
        if (!plat_thread_spawn(usb_main, NULL, "ds4 scan", 0)) ps5_log("ds4: cannot start the USB scan");
    }
    plat_mutex_lock(&ds4_lock);
    int n = ds4_n;
    plat_mutex_unlock(&ds4_lock);
    return n;
}

static int16_t s16(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }

int ps5_ds4_usb_read(int i, uint8_t d[120]) {
    memset(d, 0, 120);
    memset(d + 4, 0x80, 4);
    if (i < 0 || i >= DS4_MAX) return 0;
    uint8_t r[64];
    plat_mutex_lock(&ds4_lock);
    int conn = ds4[i].connected && plat_now_ns() - ds4[i].at < 1000000000ull;
    memcpy(r, ds4[i].rep, sizeof r);
    plat_mutex_unlock(&ds4_lock);
    if (!conn) return 0;
    static const uint32_t hat[8] = {0x10, 0x10 | 0x20, 0x20, 0x20 | 0x40, 0x40, 0x40 | 0x80, 0x80, 0x80 | 0x10};
    uint32_t b = (r[5] & 15) < 8 ? hat[r[5] & 15] : 0;   // up 0x10, right 0x20, down 0x40, left 0x80
    if (r[5] & 0x10) b |= 0x8000;                         // square
    if (r[5] & 0x20) b |= 0x4000;                         // cross
    if (r[5] & 0x40) b |= 0x2000;                         // circle
    if (r[5] & 0x80) b |= 0x1000;                         // triangle
    if (r[6] & 0x01) b |= 0x400;                          // L1
    if (r[6] & 0x02) b |= 0x800;                          // R1
    if (r[6] & 0x04) b |= 0x100;                          // L2
    if (r[6] & 0x08) b |= 0x200;                          // R2
    if (r[6] & 0x20) b |= 0x8;                            // options
    if (r[6] & 0x40) b |= 0x2;                            // L3
    if (r[6] & 0x80) b |= 0x4;                            // R3
    if ((r[6] & 0x10) || (r[7] & 0x02)) b |= 0x100000;    // share or the touchpad's click: Minus, as the touchpad
    memcpy(d, &b, 4);
    memcpy(d + 4, r + 1, 4);
    d[8] = r[8], d[9] = r[9];
    float q[4] = {0, 0, 0, 1}, acc[3], gyro[3];
    for (int k = 0; k < 3; k++) {
        gyro[k] = (float)s16(r + 13 + 2 * k) / 16.0f * 0.0174533f;   // rad/s
        acc[k] = (float)s16(r + 19 + 2 * k) / 8192.0f;              // G
    }
    memcpy(d + 12, q, sizeof q);
    memcpy(d + 28, acc, sizeof acc);
    memcpy(d + 40, gyro, sizeof gyro);
    d[76] = 1;
    uint64_t us = plat_now_ns() / 1000;
    memcpy(d + 80, &us, 8);
    return 1;
}

void ps5_ds4_usb_output(int i, int large, int small, int rgb) {
    if (i < 0 || i >= DS4_MAX) return;
    plat_mutex_lock(&ds4_lock);
    int change = ds4[i].out_large != large || ds4[i].out_small != small || (rgb >= 0 && rgb != ds4[i].out_rgb);
    ds4[i].out_large = large, ds4[i].out_small = small;
    if (rgb >= 0) ds4[i].out_rgb = rgb;
    if (ds4[i].out_rgb < 0) ds4[i].out_rgb = 0;
    ds4[i].out_pending |= change;
    plat_mutex_unlock(&ds4_lock);
}

// ---- pad diagnostics
int32_t ps5_ds4_pad_diagnose(int32_t user, int32_t handle) {
    if (!(ps5_ds4_mode() & 2)) return -1;
    static int32_t done[8];
    static int n;
    for (int i = 0; i < n; i++)
        if (done[i] == user) return -1;
    if (n < 8) done[n++] = user;
    static const char *const paths[] = {"/system/common/lib/libScePad.sprx", "libScePad.sprx", NULL};
    static int h;
    int (*info)(int32_t, void *) = (int (*)(int32_t, void *))sym(paths, &h, "scePadGetControllerInformation");
    int (*open_ext)(int32_t, int32_t, int32_t, const void *) =
        (int (*)(int32_t, int32_t, int32_t, const void *))sym(paths, &h, "scePadOpenExt");
    if (info) {
        uint8_t b[64] = {0};
        int r = info(handle, b);
        char hex[3 * 32 + 1] = "";
        for (int k = 0; k < 32; k++) snprintf(hex + 3 * k, 4, " %02x", b[k]);
        // PS4 layout: touchpad {float density, u16 x, u16 y} at 0, stick dead zones at 8, connection type 10,
        // connected count 11, connected 12, device class (int) 16
        dlog("ds4: user %#x handle %#x scePadGetControllerInformation -> %#x:%s (PS4 layout: type %u, connected %u, "
             "class %d)", (unsigned)user, (unsigned)handle, (unsigned)r, hex, b[10], b[12], (int)(b[16] | b[17] << 8));
    }
    if (!open_ext) return -1;
    for (int type = 0; type <= 2; type += 2) {
        uint8_t param[64] = {0};
        int32_t e = open_ext(user, type, 0, param);
        uint8_t d[512] = {0};
        int rr = e >= 0 ? scePadReadState(e, d) : -1;
        dlog("ds4: user %#x scePadOpenExt(type %d) -> %#x, read -> %#x, connected %u", (unsigned)user, type, (unsigned)e,
             (unsigned)rr, d[76]);
        if (e >= 0 && e != handle && rr == 0 && d[76]) return e;
    }
    return -1;
}
