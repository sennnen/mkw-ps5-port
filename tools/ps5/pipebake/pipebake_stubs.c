// Stand-ins for the runtime a headless pipeline bake does not run (pipebake.c). No runtime header here: the bake links
// by name, and each stand-in returns what the console's own does not depend on for pipeline creation (the window's
// surface, the texture pool, memory accounting, diagnostics) or is never reached without draws. Ours (D-107).
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { const char *exefs, *romfs, *profile; int boot; double seconds; const char *shot, *gpu; } RtConfig;   // host.h

// ---- the log and the boot's services (core/boot/main.c, cpu/dispatch.c)
void rt_log(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
}
void rt_fatal(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fputs("pipebake: fatal: ", stderr);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
static RtConfig config;
const RtConfig *rt_config(void) { return &config; }
int rt_ab(void) { return 0; }   // no A/B blocks without a world clock

// ---- frame timing (core/diag/perf.c): nothing is timed here
uint64_t perf_begin(void) { return 0; }
void perf_end(int kind, uint64_t t0) { (void)kind, (void)t0; }
void perf_count(int kind) { (void)kind; }

// ---- the window (headless: no surface; every graphics family "presents")
int gfx_window_vk_extensions(const char **out, int cap) { (void)out, (void)cap; return 0; }
int gfx_window_vk_presentable(void *i, void *pd, uint32_t family) { (void)i, (void)pd, (void)family; return 1; }
void gfx_window_release_vk(void) {}

// ---- device services not used by pipeline creation
void rdoc_init(void) {}
void vk_guard_gpu_ok(void) {}
void vk_crumbs_init(void) {}
void vk_crumbs_release(void) {}
void vk_headroom_start(void) {}
void vk_headroom_stop(void) {}
const void *vk_headroom_callbacks(void) { return NULL; }
void vk_tex_pool_start(void) {}
void vk_astc_release(void) {}
int vk_astc_bc7(void) { return 0; }
int vk_astc_native(int f) { (void)f; return 0; }   // no ASTC on the console's GPU (and never a render target)
int vk_tl_on(void) { return 0; }
void vk_mem_class_log(const void *props, const void *mem) { (void)props, (void)mem; }
uint64_t vk_default_mem_limit_mib(uint64_t total) { (void)total; return 0; }
int vmaCreateAllocator(const void *info, void **out) { (void)info; *out = (void *)1; return 0; }
void vmaDestroyAllocator(void *a) { (void)a; }
int vmaCreateBuffer(void *a, const void *bi, const void *ai, void *buf, void *alloc, void *info) {
    (void)a, (void)bi, (void)ai, (void)buf, (void)alloc, (void)info;
    return -1;
}
void vmaDestroyBuffer(void *a, void *b, void *c) { (void)a, (void)b, (void)c; }
// NVN programs are named by key from the records; nothing computes a key from guest code here
void nvn2_program_key(const void *control, const void *code, uint8_t out[32]) {
    (void)control, (void)code, (void)out;
    rt_fatal("nvn2_program_key called");
}

// Dynamic state recording (vk_pipeline.c's per-draw paths): never reached without draws
#define NODRAW(name) void name(void) { rt_fatal(#name " called"); }
NODRAW(rc_vkCmdSetCullMode) NODRAW(rc_vkCmdSetDepthBiasEnable) NODRAW(rc_vkCmdSetDepthCompareOp)
NODRAW(rc_vkCmdSetDepthTestEnable) NODRAW(rc_vkCmdSetDepthWriteEnable) NODRAW(rc_vkCmdSetFrontFace)
NODRAW(rc_vkCmdSetPrimitiveRestartEnable) NODRAW(rc_vkCmdSetPrimitiveTopology) NODRAW(rc_vkCmdSetRasterizerDiscardEnable)
NODRAW(rc_vkCmdSetStencilOp) NODRAW(rc_vkCmdSetStencilTestEnable) NODRAW(rec_blend_enable) NODRAW(rec_blend_equation)
NODRAW(rec_bool) NODRAW(rec_polygon_mode) NODRAW(rec_vertex_input) NODRAW(rec_write_mask)


// The ASTC alpha cache (vk_tex_image.c) is saved at shutdown: no textures here
void vk_tex_alpha_save(void) {}
// Task/mesh draws as compute passes: what the console runs (ps5_sys.c's default MKW_MESH_COMPUTE=1), so the baked
// pipelines are the ones it asks for (vk_mesh_cs.c is not part of the bake)
int vk_mesh_cs_on(void) { return 1; }
