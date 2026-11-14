/* pkginst: install one package file on the console from a payload (D-133, D-138; tools/ps5/install-pkg.sh runs it). One shot: escalates this process as
 * ps5upload's installer daemon does (uid 0, root and jail dir, all caps, the system-install authid), initialises
 * AppInstUtil, then offers the package to sceAppInstUtilInstallByPackage in the URI forms below, ShellCore's authid
 * around each call on firmware below 11, and stops at the first one the system takes. Every answer goes to the klog
 * ("[pkginst] ...").
 *
 * The package path comes from /data/pkg/pkginst.txt (first line, e.g. /data/pkg/mkw-test.pkg): elfldr passes no
 * arguments. AppInstUtil ABI (MetaInfo with its zeroed tail) as ps5upload documents it; no code of that project is
 * used. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <ps5/kernel.h>

typedef struct {
    const char *uri, *ex_uri, *playgo_scenario_id, *content_id, *content_name, *icon_url;
    uint64_t unknown_30, reserved[7];
} meta_t;
_Static_assert(sizeof(meta_t) == 0x70, "meta_t: the zeroed tail the system reads");
typedef struct {
    char content_id[0x30];
    int content_type, content_platform;
} pkg_info_t;
typedef struct {
    char languages[30][8];
    char playgo_scenario_ids[64][3];
    char content_ids[64][0x30];
    unsigned char unknown[6480];
} playgo_t;
int sceAppInstUtilInitialize(void);
int sceAppInstUtilInstallByPackage(meta_t *meta, pkg_info_t *info, playgo_t *playgo);
int sceKernelDebugOutText(int channel, const char *text);

static void say(const char *s) {
    char line[600];
    snprintf(line, sizeof line, "[pkginst] %s\n", s);
    sceKernelDebugOutText(0, line);
}

static int try_uri(const char *uri, int shellcore) {
    static meta_t meta;
    static pkg_info_t info;
    static playgo_t playgo;
    memset(&meta, 0, sizeof meta), memset(&info, 0, sizeof info), memset(&playgo, 0, sizeof playgo);
    meta.uri = uri;
    meta.ex_uri = meta.playgo_scenario_id = meta.content_id = meta.icon_url = "";
    meta.content_name = "MKW port";
    pid_t me = getpid();
    uint64_t held = kernel_get_ucred_authid(me);
    int sw = shellcore && kernel_set_ucred_authid(me, 0x3800000000000010ull) == 0;
    int r = sceAppInstUtilInstallByPackage(&meta, &info, &playgo);
    if (sw) kernel_set_ucred_authid(me, held);
    char msg[400];
    info.content_id[sizeof info.content_id - 1] = 0;
    snprintf(msg, sizeof msg, "%s (ShellCore authid %s): %#x, content %s type %d", uri, sw ? "yes" : "no", (unsigned)r,
             info.content_id, info.content_type);
    say(msg);
    return r;
}

int main(void) {
    char path[300] = "";
    FILE *f = fopen("/data/pkg/pkginst.txt", "r");
    if (!f || !fgets(path, sizeof path, f)) {
        say("no package named in /data/pkg/pkginst.txt");
        return 1;
    }
    fclose(f);
    path[strcspn(path, "\r\n")] = 0;
    pid_t me = getpid();
    int bad = kernel_set_ucred_uid(me, 0) | kernel_set_ucred_ruid(me, 0) | kernel_set_ucred_svuid(me, 0) |
              kernel_set_ucred_rgid(me, 0) | kernel_set_ucred_svgid(me, 0);
    intptr_t root = kernel_get_root_vnode();
    if (root) bad |= kernel_set_proc_rootdir(me, root) | kernel_set_proc_jaildir(me, root);
    bad |= kernel_set_ucred_authid(me, 0x4801000000000013ull);
    uint8_t caps[16], attrs[32] = {0x80};
    memset(caps, 0xff, sizeof caps);
    bad |= kernel_set_ucred_caps(me, caps) | kernel_set_ucred_attrs(me, attrs);
    if (bad) say("the escalation was not complete");
    int r = sceAppInstUtilInitialize();
    char msg[200];
    snprintf(msg, sizeof msg, "sceAppInstUtilInitialize: %#x; package %s; firmware %#x", (unsigned)r, path,
             (unsigned)kernel_get_fw_version());
    say(msg);
    if (r) return 1;
    // The forms tried: the system's own view of /data (/user/data: what 9.00 took, with ShellCore's authid, D-138), the
    // path as a payload sees it, and both as file://
    char user[320], uri[340];
    snprintf(user, sizeof user, "%s%s", strncmp(path, "/data/", 6) ? "" : "/user", path);
    const char *forms[2][1];
    forms[0][0] = user, forms[1][0] = path;
    for (int i = 0; i < 2; i++)
        for (int sc = 1; sc >= 0; sc--)
            if (try_uri(forms[i][0], sc) == 0) return 0;
    for (int i = 0; i < 2; i++) {
        snprintf(uri, sizeof uri, "file://%s", forms[i][0]);
        for (int sc = 1; sc >= 0; sc--)
            if (try_uri(uri, sc) == 0) return 0;
    }
    say("every form was refused");
    return 1;
}
