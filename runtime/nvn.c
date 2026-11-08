#include <stdlib.h>
/* NVN (D-024). The game asks for every NVN function by name. Struct-only functions (builders and
 * state objects) are the SDK's own lifted code; everything that creates GPU objects, touches GPU
 * memory or submits work is native here. Native code reads builders through the SDK's own
 * builder getters (nvn_sdk), so it never depends on their layout.
 *
 * Backend: null. Objects are tracked, memory pools hand back their CPU storage, command buffers
 * record nothing, waits complete at once. This lets the game boot on the Mac; the Vulkan backend
 * replaces the bodies, not the boundary. Any NVN function not listed below is fatal on its first
 * call and names itself. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

#define OBJ_TAG 0x4a424f4c4c554eull  /* "NULLOBJ": marks objects the null backend initialised */

static GuestFn real_bootstrap_loader;
static uint64_t real_get_proc_address;

/* ---- the SDK's own functions, by NVN name ---- */
static uint64_t name_page;
static uint64_t sdk_fn(CpuState *c, const char *name) {
    static struct { char name[64]; uint64_t addr; } cache[256];
    static int n;
    for (int i = 0; i < n; i++) if (strcmp(cache[i].name, name) == 0) return cache[i].addr;
    if (!name_page) name_page = guest_alloc(0x1000);
    snprintf((char *)(uintptr_t)name_page, 0x1000, "%s", name);
    uint64_t a = GCALL(c, real_get_proc_address, 0, name_page);
    if (!a) rt_fatal("nvn: the SDK has no %s", name);
    if (n < 256) { snprintf(cache[n].name, sizeof cache[n].name, "%s", name); cache[n++].addr = a; }
    return a;
}
#define SDK(c, name, ...) GCALL((c), sdk_fn((c), (name)), __VA_ARGS__)

static void ret(CpuState *c, uint64_t v) { c->x[0] = v; }
static void *gptr(uint64_t a) { return (void *)(uintptr_t)a; }

/* ---- device ---- */
/* nvnDeviceInitialize(NVNdevice*, const NVNdeviceBuilder*) -> NVNboolean. The device struct
 * (0x3000 bytes, the game's allocation) is cleared and the fields the SDK's nvnDeviceGetInteger
 * reads are filled. The SDK copies those from a GPU-characteristics block it gets from the graphics
 * server (sdk+0x5bf100); the values below are placeholders, UNVERIFIED, to be replaced by what the
 * game is seen to query and what the PS5 backend needs. */
static void device_initialize(CpuState *c) {
    uint8_t *d = gptr(c->x[0]);
    memset(d, 0, 0x3000);
    struct { int off; uint32_t v; } f[] = {
        {40, 0},        /* property 43 = this << 10 */
        {176, 1},       /* count from the characteristics' unit list */
        {180, 8},       /* per-unit count (property 55 = [176] * [180]) */
        {196, 0x10000}, /* the SDK stores max(value, 0x10000) at 200 */
        {200, 0x10000},
        /* Read by the SDK's texture layout code (sdk+0x5c9800): storage sizes are rounded up to
         * [212] unless the chosen memory kind equals [7584]. The SDK's device init writes the
         * constant 6 to 7584 (sdk+0x5b5244), the same generic kind NvRmGpuDeviceChooseKind answers;
         * 212 comes from the GPU characteristics: 64 KiB assumed, UNVERIFIED. */
        {212, 0x10000},
        {7584, 6},
    };
    for (size_t i = 0; i < sizeof f / sizeof f[0]; i++) memcpy(d + f[i].off, &f[i].v, 4);
    rt_log("nvn: nvnDeviceInitialize (null device)");
    ret(c, 1);
}

/* nvnDeviceGetInteger(device, property, int* out): the SDK's own code (a constant table plus the
 * fields above), logged so the properties the game really uses are known. */
static void device_get_integer(CpuState *c) {
    uint64_t prop = c->x[1], out = c->x[2];
    SDK(c, "nvnDeviceGetInteger", c->x[0], prop, out);
    rt_vlog("nvn: nvnDeviceGetInteger(%llu) = %d", (unsigned long long)prop, *(int32_t *)gptr(out));
}

/* Device settings that only matter to the renderer: recorded nowhere yet (null backend). */
static void accept(CpuState *c) {
    rt_log("nvn: %s accepted", native_name(c->pc));
}

static void ret_true(CpuState *c) { ret(c, 1); }
static void ret_zero(CpuState *c) { ret(c, 0); }
static void ignored(CpuState *c) { (void)c; }

static void device_timestamp_ns(CpuState *c) { ret(c, host_ticks_ns()); }
/* Combined texture/sampler handles: texture id in the low 20 bits, sampler id above (the NVN 1
 * convention; the null backend only needs them unique and decodable). */
static void device_texture_handle(CpuState *c) { ret(c, (c->x[1] & 0xfffff) | (c->x[2] & 0xfff) << 20); }
static void device_single_handle(CpuState *c) { ret(c, c->x[1] & 0xfffff); }
static void device_sampler_handle(CpuState *c) { ret(c, (c->x[1] & 0xfff) << 20); }

/* ---- memory pools ----
 * State is kept where the SDK's own driver keeps it, because game code reads some NVN struct
 * fields inline instead of calling the accessors (seen: default textures). Layout from the SDK's
 * accessors: +16 u32 flags (low 22 bits; bit 0 set = no CPU mapping, Map returns NULL), +24 GPU
 * address (GetBufferAddress), +48 CPU pointer (Map), +56 size (GetSize). The runtime's own tag
 * sits at +0, which no accessor reads. GPU addresses come from a counter (null backend); pools are
 * also listed host-side for GPU -> CPU translation. */
#define POOL_TAG 0x4c4f4f504c4c554eull  /* "NULLPOOL" */
typedef struct { uint64_t tag, unused8; uint32_t flags, pad20; uint64_t gpu, unused32, unused40, storage, size; } Pool;
_Static_assert(__builtin_offsetof(Pool, flags) == 16 && __builtin_offsetof(Pool, gpu) == 24 &&
               __builtin_offsetof(Pool, storage) == 48 && __builtin_offsetof(Pool, size) == 56, "SDK pool layout");
static uint64_t next_gpu = 0x100000000ull;
static struct { uint64_t gpu, size, storage; } pools[4096];
static int npools;

static void pool_initialize(CpuState *c) {  /* (pool, builder) -> bool */
    uint64_t b = c->x[1];
    Pool *p = gptr(c->x[0]);
    memset(p, 0, sizeof *p);
    p->tag = POOL_TAG;
    p->storage = SDK(c, "nvnMemoryPoolBuilderGetMemory", b);
    p->size = SDK(c, "nvnMemoryPoolBuilderGetSize", b);
    p->flags = (uint32_t)SDK(c, "nvnMemoryPoolBuilderGetFlags", b) & 0x3fffff;
    host_sync_lock();
    p->gpu = next_gpu;
    next_gpu += (p->size + 0xffff) & ~0xffffull;
    if (npools < 4096) { pools[npools].gpu = p->gpu; pools[npools].size = p->size; pools[npools++].storage = p->storage; }
    host_sync_unlock();
    rt_vlog("nvn: memory pool 0x%llx bytes at 0x%llx, flags 0x%x -> gpu 0x%llx", (unsigned long long)p->size,
           (unsigned long long)p->storage, p->flags, (unsigned long long)p->gpu);
    ret(c, 1);
}

/* A pool the game never initialised reads as zeros, as the SDK's own getters would; logged the
 * first few times. */
static const Pool zero_pool;
static const Pool *pool(CpuState *c) {
    const Pool *p = gptr(c->x[0]);
    if (p->tag != POOL_TAG) {
        static int warned;
        if (warned++ < 5) rt_log("nvn: %s on an uninitialised pool 0x%llx: zeros", native_name(c->pc), (unsigned long long)c->x[0]);
        return &zero_pool;
    }
    return p;
}
static void pool_map(CpuState *c) { const Pool *p = pool(c); ret(c, p->flags & 1 ? 0 : p->storage); }
static void pool_buffer_address(CpuState *c) { ret(c, pool(c)->gpu); }
static void pool_size(CpuState *c) { ret(c, pool(c)->size); }
static void pool_flags(CpuState *c) { ret(c, pool(c)->flags); }
static void pool_finalize(CpuState *c) { ((Pool *)gptr(c->x[0]))->tag = 0; }

/* ---- queues, syncs, command buffers (null: nothing executes) ---- */
static uint64_t frames;
/* Execution lives in nvn_vk.c (D-029). */
#include "nvn_vk.h"
#include "shaders.h"

static void queue_present(CpuState *c);  /* (queue, window, texture index), below the window code */
static void queue_submit(CpuState *c) {  /* (queue, int count, const NVNcommandHandle*) */
    uint32_t n = (uint32_t)c->x[1];
    uint64_t h[64];
    if (n > 64) n = 64;
    memcpy(h, gptr(c->x[2]), n * 8);
    nvnvk_submit(c, n, h);
}
/* Command buffers: state in the object (every nvnCommandBuffer function is native). Nothing is
 * recorded, so memory handed in is never used: "used" is 0 and "free" is all of it. */
typedef struct { uint64_t tag, cmd_size, ctrl_size, callback, callback_data; uint32_t row_stride, image_stride, recording; void *rec; } Cmd;
static Cmd *cmd(CpuState *c) {
    Cmd *b = gptr(c->x[0]);
    if (b->tag != OBJ_TAG) rt_fatal("nvn: %s on an uninitialised command buffer", native_name(c->pc));
    return b;
}
static void cmd_initialize(CpuState *c) {  /* (cmd, device) -> bool */
    Cmd *b = gptr(c->x[0]);
    memset(b, 0, sizeof *b);
    b->tag = OBJ_TAG;
    ret(c, 1);
}
static void cmd_add_command_memory(CpuState *c) { cmd(c)->cmd_size += c->x[3]; }   /* (cmd, pool, offset, size) */
static void cmd_add_control_memory(CpuState *c) { cmd(c)->ctrl_size += c->x[2]; }   /* (cmd, memory, size) */
static void cmd_set_callback(CpuState *c) { cmd(c)->callback = c->x[1]; }
static void cmd_set_callback_data(CpuState *c) { cmd(c)->callback_data = c->x[1]; }
static void cmd_set_row_stride(CpuState *c) { cmd(c)->row_stride = (uint32_t)c->x[1]; }
static void cmd_set_image_stride(CpuState *c) { cmd(c)->image_stride = (uint32_t)c->x[1]; }
static void *rec(Cmd *b) { if (!b->rec) b->rec = calloc(1, 8); return b->rec; }
static void cmd_begin_recording(CpuState *c) { Cmd *b = cmd(c); b->recording = 1; nvnvk_begin(rec(b)); }
static void cmd_end_recording(CpuState *c) {  /* -> NVNcommandHandle */
    Cmd *b = cmd(c);
    b->recording = 0;
    ret(c, nvnvk_end(rec(b)));
}
/* (cmd, int n, const NVNtexture* const* colors, views, const NVNtexture* depth, depth view) */
static void cmd_set_render_targets(CpuState *c) {
    uint32_t n = (uint32_t)c->x[1];
    uint64_t col[8] = {0};
    if (n > 8) n = 8;
    if (c->x[2]) memcpy(col, gptr(c->x[2]), n * 8);
    nvnvk_targets(rec(cmd(c)), n, col);
}
static void cmd_clear_color(CpuState *c) {  /* (cmd, int index, const float* rgba, int mask) */
    nvnvk_clear(rec(cmd(c)), (uint32_t)c->x[1], gptr(c->x[2]), (uint32_t)c->x[3]);
}
/* (cmd, src, src view, const NVNcopyRegion* src region, dst, dst view, dst region, int flags);
 * NVNcopyRegion = int x, y, z, width, height, depth. */
static void cmd_copy_texture(CpuState *c) {
    if (!c->x[3] || !c->x[6]) return;
    nvnvk_copy(rec(cmd(c)), c->x[1], gptr(c->x[3]), c->x[4], gptr(c->x[6]));
}
static void cmd_call_commands(CpuState *c) {  /* (cmd, int n, const NVNcommandHandle*) */
    const uint64_t *h = gptr(c->x[2]);
    for (uint64_t i = 0; i < c->x[1] && i < 64; i++) nvnvk_call(rec(cmd(c)), h[i]);
}
static void cmd_draw(CpuState *c) { (void)c; nvnvk_count_draw(); }
static void cmd_dispatch(CpuState *c) { (void)c; nvnvk_count_dispatch(); }
static void cmd_command_size(CpuState *c) { ret(c, cmd(c)->cmd_size); }
static void cmd_control_size(CpuState *c) { ret(c, cmd(c)->ctrl_size); }
static void cmd_get_callback(CpuState *c) { ret(c, cmd(c)->callback); }
static void cmd_get_callback_data(CpuState *c) { ret(c, cmd(c)->callback_data); }
static void cmd_row_stride(CpuState *c) { ret(c, cmd(c)->row_stride); }
static void cmd_image_stride(CpuState *c) { ret(c, cmd(c)->image_stride); }
static void cmd_is_recording(CpuState *c) { ret(c, cmd(c)->recording); }

/* ---- objects made from builders ----
 * The object's first 16 bytes hold a tag and a guest copy of the builder it was made from; its
 * getters forward to the SDK's builder getters on that copy ("nvnTextureGetWidth" ->
 * "nvnTextureBuilderGetWidth"), so values come back exactly as the SDK would compute them. */
typedef struct { uint64_t tag, builder; } Obj;

static void obj_from_builder(CpuState *c) {  /* (object, builder) -> bool */
    Obj *o = gptr(c->x[0]);
    o->tag = OBJ_TAG;
    o->builder = guest_alloc(256);
    memcpy(gptr(o->builder), gptr(c->x[1]), 256);  /* builders are under 0x70 bytes (their SetDefaults) */
    ret(c, 1);
}
static Obj *obj(CpuState *c) {
    Obj *o = gptr(c->x[0]);
    if (o->tag != OBJ_TAG) rt_fatal("nvn: %s on an uninitialised object", native_name(c->pc));
    return o;
}
static uint64_t builder_get(CpuState *c, const char *getter) {
    Obj *o = obj(c);
    return SDK(c, getter, o->builder, c->x[1], c->x[2], c->x[3]);
}
static void obj_get_from_builder(CpuState *c) {  /* nvnXGetY -> nvnXBuilderGetY on the copy */
    const char *n = native_name(c->pc), *g = strstr(n, "Get");
    char b[96];
    snprintf(b, sizeof b, "%.*sBuilder%s", (int)(g - n), n, g);
    ret(c, builder_get(c, b));
}
static void obj_finalize(CpuState *c) { ((Obj *)gptr(c->x[0]))->tag = 0; }

/* GPU address of (pool, offset) and its CPU storage. */
static uint64_t pool_gpu(uint64_t pool_obj, uint64_t off) { Pool *p = gptr(pool_obj); return p ? p->gpu + off : 0; }
static uint64_t pool_cpu(uint64_t pool_obj, uint64_t off) { Pool *p = gptr(pool_obj); return p && p->storage ? p->storage + off : 0; }

static void buffer_address(CpuState *c) {
    ret(c, pool_gpu(builder_get(c, "nvnBufferBuilderGetMemoryPool"), builder_get(c, "nvnBufferBuilderGetMemoryOffset")));
}
static void buffer_map(CpuState *c) {
    ret(c, pool_cpu(builder_get(c, "nvnBufferBuilderGetMemoryPool"), builder_get(c, "nvnBufferBuilderGetMemoryOffset")));
}
static void texture_address(CpuState *c) {
    ret(c, pool_gpu(builder_get(c, "nvnTextureBuilderGetMemoryPool"), builder_get(c, "nvnTextureBuilderGetMemoryOffset")));
}
static uint64_t next_debug_id = 1;
static void debug_id(CpuState *c) { ret(c, __atomic_fetch_add(&next_debug_id, 1, __ATOMIC_RELAXED)); }

/* Texture and sampler pools: (pool, memory pool, offset, count) -> bool; state in the object. */
typedef struct { uint64_t tag, mem_pool, offset, count; } DescPool;
static void desc_pool_initialize(CpuState *c) {
    DescPool *p = gptr(c->x[0]);
    p->tag = OBJ_TAG; p->mem_pool = c->x[1]; p->offset = c->x[2]; p->count = (uint32_t)c->x[3];
    ret(c, 1);
}
static void desc_pool_mem_pool(CpuState *c) { ret(c, ((DescPool *)gptr(c->x[0]))->mem_pool); }
static void desc_pool_offset(CpuState *c) { ret(c, ((DescPool *)gptr(c->x[0]))->offset); }
static void desc_pool_size(CpuState *c) { ret(c, ((DescPool *)gptr(c->x[0]))->count); }

/* Programs: shaders are recorded for the shader translator (Phase 3); nothing runs. */
static uint64_t shader_sets;
static void *gpu_cpu(uint64_t gpu, uint64_t size);
static void program_set_shaders(CpuState *c) {  /* (program, count, const NVNshaderData*) -> bool */
    if (++shader_sets % 100 == 1) rt_log("nvn: nvnProgramSetShaders #%llu (%llu stages)", (unsigned long long)shader_sets, (unsigned long long)c->x[1]);
    /* MKW_SHADER_PROBE=n: describe the first n programs' shader data (code address, control section
     * head, and whether a SPIR-V module is inside the control section's first 256 KiB). */
    static long probe = -1;
    if (probe < 0) probe = getenv("MKW_SHADER_PROBE") ? atol(getenv("MKW_SHADER_PROBE")) : 0;
    if ((long)shader_sets <= probe) {
        const uint64_t *sd = gptr(c->x[2]);
        for (uint64_t i = 0; i < c->x[1] && i < 6; i++) {
            uint64_t code = sd[i * 2], ctrl = sd[i * 2 + 1];
            const uint32_t *w = gptr(ctrl);
            long spirv = -1;
            MemRegion m;
            mem_query(ctrl, &m);
            uint64_t lim = m.base + m.size > ctrl ? m.base + m.size - ctrl : 0;
            if (lim > (256u << 10)) lim = 256u << 10;
            for (uint64_t k = 0; k + 4 <= lim; k += 4) if (w[k / 4] == 0x07230203u) { spirv = (long)k; break; }
            if (getenv("MKW_SHADER_DUMP") && shader_sets == (uint64_t)atol(getenv("MKW_SHADER_DUMP")) && lim) {
                char path[256];
                snprintf(path, sizeof path, "%s/shader-%llu-%llu.ctrl", getenv("MKW_SHADER_DUMP_DIR") ? getenv("MKW_SHADER_DUMP_DIR") : ".",
                         (unsigned long long)shader_sets, (unsigned long long)i);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(w, 1, lim > 0x4000 ? 0x4000 : lim, f); fclose(f); }
            }
            rt_log("  shader %llu: code 0x%llx control 0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x; SPIR-V at %ld",
                   (unsigned long long)i, (unsigned long long)code, (unsigned long long)ctrl, w[0], w[1], w[2], w[3], w[4], w[5],
                   w[6], w[7], spirv);
        }
    }
    /* Each stage: its code's CPU address and how far it can be read (to the end of its memory
     * region), for the shader cache's hash (runtime/shaders.c). */
    uint64_t cpu[SHADER_MAX_STAGES] = {0}, lim[SHADER_MAX_STAGES] = {0};
    const uint64_t *sd = gptr(c->x[2]);
    uint32_t n = (uint32_t)(c->x[1] < SHADER_MAX_STAGES ? c->x[1] : SHADER_MAX_STAGES);
    for (uint32_t i = 0; i < n; i++) {
        void *p = gpu_cpu(sd[i * 2], 0x90);
        if (!p) continue;
        MemRegion m;
        cpu[i] = (uint64_t)(uintptr_t)p;
        mem_query(cpu[i], &m);
        lim[i] = m.base + m.size > cpu[i] ? m.base + m.size - cpu[i] : 0;
        if (lim[i] > (4u << 20)) lim[i] = 4u << 20;
    }
    shader_program_set(c->x[0], n, cpu, lim);
    ret(c, 1);
}

static uint64_t programs_built;
static void program_from_builder(CpuState *c) {  /* (program, builder) -> bool */
    uint64_t builder = c->x[1];
    uint64_t n = SDK(c, "nvnProgramBuilderGetShaderCount", builder);
    if (++programs_built % 100 == 1)
        rt_log("nvn: nvnProgramInitializeFromBuilder #%llu (%llu shaders)", (unsigned long long)programs_built, (unsigned long long)n);
    obj_from_builder(c);
}

/* Windows: textures rotate; acquisition always succeeds at once. */
typedef struct { uint64_t tag, builder; uint32_t next, interval, active; } Win;
static void window_initialize(CpuState *c) {
    Win *w = gptr(c->x[0]);
    obj_from_builder(c);
    w->next = 0;
    w->interval = (uint32_t)SDK(c, "nvnWindowBuilderGetPresentInterval", w->builder);
    w->active = (uint32_t)SDK(c, "nvnWindowBuilderGetNumActiveTextures", w->builder);
    rt_log("nvn: window with %llu textures", (unsigned long long)SDK(c, "nvnWindowBuilderGetNumTextures", w->builder));
    ret(c, 1);
}
static void window_acquire(CpuState *c) {  /* (window, sync, int* index) -> NVNwindowAcquireTextureResult */
    Win *w = gptr(c->x[0]);
    uint32_t n = (uint32_t)SDK(c, "nvnWindowBuilderGetNumTextures", w->builder);
    uint32_t active = w->active ? w->active : n;
    *(int32_t *)gptr(c->x[2]) = (int32_t)(w->next++ % (active ? active : 1));
    ret(c, 0);  /* success (NVN 1 value) */
}
static void queue_present(CpuState *c) {  /* (queue, window, int texture index) */
    Win *w = gptr(c->x[1]);
    uint64_t tex = w && w->tag == OBJ_TAG ? SDK(c, "nvnWindowBuilderGetTexture", w->builder, c->x[2]) : 0;
    if (++frames % 120 == 1) rt_log("nvn: present, frame %llu", (unsigned long long)frames);
    nvnvk_present(c, tex);
}
/* An NVN texture's description for the backend, from its builder copy (nvn_vk.h). */
static TexInfo texture_info(CpuState *c, uint64_t tex) {
    TexInfo t = {0};
    Obj *o = gptr(tex);
    if (!o || o->tag != OBJ_TAG) return t;
    uint64_t b = o->builder;
    t.w = (uint32_t)SDK(c, "nvnTextureBuilderGetWidth", b);
    t.h = (uint32_t)SDK(c, "nvnTextureBuilderGetHeight", b);
    t.depth = (uint32_t)SDK(c, "nvnTextureBuilderGetDepth", b);
    t.levels = (uint32_t)SDK(c, "nvnTextureBuilderGetLevels", b);
    t.format = (uint32_t)SDK(c, "nvnTextureBuilderGetFormat", b);
    t.target = (uint32_t)SDK(c, "nvnTextureBuilderGetTarget", b);
    t.samples = (uint32_t)SDK(c, "nvnTextureBuilderGetSamples", b);
    t.flags = (uint32_t)SDK(c, "nvnTextureBuilderGetFlags", b);
    t.stride = (uint32_t)SDK(c, "nvnTextureBuilderGetStride", b);
    /* nvnTextureBuilderGetPackagedTextureLayout writes the value through a pointer and returns
     * whether one is set; the field it reads (+84) is read here directly (nvn_vk.h). */
    uint16_t pl;
    memcpy(&pl, gptr(b + 84), 2);
    t.packaged = (pl & 0xf) != 0;
    t.layout = pl >> 4;
    t.storage = pool_cpu(SDK(c, "nvnTextureBuilderGetMemoryPool", b), SDK(c, "nvnTextureBuilderGetMemoryOffset", b));
    t.storage_size = SDK(c, "nvnTextureBuilderGetStorageSize", b);
    return t;
}
/* nvnTextureWriteTexels(texture, view, const NVNcopyRegion*, const void* data) and the Strided form
 * (..., ptrdiff_t row stride, ptrdiff_t image stride): the CPU writes texels into the texture's
 * memory, laid out as the GPU reads it (block-linear), as NVN does; the backend uploads the image
 * again at its next use. A view (level/layer selection) is not decoded yet: level 0, layer 0
 * (UNVERIFIED for views; logged). */
static void write_texels(CpuState *c, uint64_t row_stride, uint64_t image_stride) {
    uint64_t tex = c->x[0];
    const int32_t *r = gptr(c->x[2]);  /* x, y, z, width, height, depth */
    if (!r || !c->x[3]) return;
    static int view_logged;
    if (c->x[1] && !view_logged++) rt_log("nvn: WriteTexels with a texture view: level 0 / layer 0 assumed");
    TexInfo t = texture_info(c, tex);
    if (nvnvk_write_texels(&t, r, gptr(c->x[3]), row_stride, image_stride) == 0) nvnvk_texture_written(tex);
}
static void texture_write_texels(CpuState *c) { write_texels(c, 0, 0); }
static void texture_write_texels_strided(CpuState *c) { write_texels(c, c->x[4], c->x[5]); }
static void window_get_interval(CpuState *c) { ret(c, ((Win *)gptr(c->x[0]))->interval); }
static void window_set_interval(CpuState *c) { ((Win *)gptr(c->x[0]))->interval = (uint32_t)c->x[1]; }
static void window_get_active(CpuState *c) { Win *w = gptr(c->x[0]); ret(c, w->active ? w->active : SDK(c, "nvnWindowBuilderGetNumTextures", w->builder)); }
static void window_set_active(CpuState *c) { ((Win *)gptr(c->x[0]))->active = (uint32_t)c->x[1]; }

/* GPU address -> CPU pointer through the pool table (0 if not CPU-visible). */
static void *gpu_cpu(uint64_t gpu, uint64_t size) {
    host_sync_lock();
    for (int i = 0; i < npools; i++)
        if (gpu >= pools[i].gpu && gpu + size <= pools[i].gpu + pools[i].size && pools[i].storage) {
            uint64_t a = pools[i].storage + (gpu - pools[i].gpu);
            host_sync_unlock();
            return gptr(a);
        }
    host_sync_unlock();
    return 0;
}
static void *gpu_cpu_or_die(CpuState *c, uint64_t gpu, uint64_t size) {
    void *p = gpu_cpu(gpu, size);
    if (!p) rt_fatal("nvn: %s: GPU address 0x%llx (+0x%llx) is not in a CPU-visible pool", native_name(c->pc),
                     (unsigned long long)gpu, (unsigned long long)size);
    return p;
}

/* Commands whose results the CPU can read: carried out when recorded (null backend). Reports
 * are 16 bytes {u64 value, u64 timestamp} (the NVN 1 counter layout; UNVERIFIED for NVN 2). */
static void cmd_report_counter(CpuState *c) {  /* (cmd, counter type, buffer address) */
    uint64_t *r = gpu_cpu_or_die(c, c->x[2], 16);
    r[0] = 0;
    r[1] = host_ticks_ns();
}
static void cmd_report_value(CpuState *c) {  /* (cmd, uint32 value, buffer address) */
    uint64_t *r = gpu_cpu_or_die(c, c->x[2], 16);
    r[0] = (uint32_t)c->x[1];
    r[1] = host_ticks_ns();
}
static void cmd_copy_buffer(CpuState *c) {  /* (cmd, src address, dst address, size, flags) */
    if (!c->x[3]) return;
    memmove(gpu_cpu_or_die(c, c->x[2], c->x[3]), gpu_cpu_or_die(c, c->x[1], c->x[3]), c->x[3]);
}
static void cmd_clear_buffer(CpuState *c) {  /* (cmd, address, size, uint32 value) */
    uint32_t *d = gpu_cpu_or_die(c, c->x[1], c->x[2]), v = (uint32_t)c->x[3];
    for (uint64_t i = 0; i < c->x[2] / 4; i++) d[i] = v;
}

/* Events: a 32-bit value in a memory pool (builder storage: pool, offset). The null backend
 * applies command-buffer signals when they are recorded, so CPU waits on them complete. Signal
 * modes are the NVN 1 ones (0 write, 1 add): UNVERIFIED for NVN 2. */
static uint32_t *event_word(CpuState *c, uint64_t event) {
    Obj *o = gptr(event);
    if (o->tag != OBJ_TAG) rt_fatal("nvn: %s on an uninitialised event", native_name(c->pc));
    uint64_t pool_obj = SDK(c, "nvnEventBuilderGetMemoryPool", o->builder);
    uint64_t off = SDK(c, "nvnEventBuilderGetMemoryOffset", o->builder);
    uint64_t p = pool_cpu(pool_obj, off);
    if (!p) rt_fatal("nvn: event without CPU-visible storage");
    return gptr(p);
}
static void event_apply(uint32_t *w, uint64_t mode, uint32_t value) {
    if (mode == 1) __atomic_add_fetch(w, value, __ATOMIC_SEQ_CST);
    else __atomic_store_n(w, value, __ATOMIC_SEQ_CST);
}
static void event_get_value(CpuState *c) { ret(c, __atomic_load_n(event_word(c, c->x[0]), __ATOMIC_SEQ_CST)); }
static void event_signal(CpuState *c) {  /* (event, mode, value) */
    event_apply(event_word(c, c->x[0]), c->x[1], (uint32_t)c->x[2]);
}
static void cmd_signal_event(CpuState *c) {  /* (cmd, event, mode, location, flags, value) */
    event_apply(event_word(c, c->x[1]), c->x[2], (uint32_t)c->x[5]);
}

/* SDK builder functions run with their result logged (diagnostics). */
static void sdk_logged(CpuState *c) {
    const char *n = native_name(c->pc);
    uint64_t r = SDK(c, n, c->x[0], c->x[1], c->x[2], c->x[3]);
    static int logged;
    if (logged++ < 60) rt_log("nvn: %s -> 0x%llx (builder format %d, target %d, %dx%d)", n, (unsigned long long)r,
                              *(int32_t *)gptr(c->x[0] + 56), *(int32_t *)gptr(c->x[0] + 32), *(int32_t *)gptr(c->x[0] + 36), *(int32_t *)gptr(c->x[0] + 40));
    ret(c, r);
}

/* ---- the table ---- */
typedef struct { const char *name; GuestFn fn; } NvnNative;
static const NvnNative natives[] = {
    {"nvnDeviceInitialize", device_initialize},
    {"nvnTextureBuilderGetStorageSize", sdk_logged},
    {"nvnTextureBuilderGetStorageAlignment", sdk_logged},
    {"nvnDeviceGetInteger", device_get_integer},
    {"nvnDeviceSetWindowOriginMode", accept},
    {"nvnDeviceSetDepthMode", accept},
    {"nvnDeviceSetDebugLabel", ignored},
    {"nvnDeviceSetIntermediateShaderCache", accept},
    {"nvnDeviceInstallDebugCallback", accept},
    {"nvnDeviceGetCurrentTimestampInNanoseconds", device_timestamp_ns},
    {"nvnDeviceGetTimestampInNanoseconds", ret_zero},
    {"nvnDeviceGetTextureHandle", device_texture_handle},
    {"nvnDeviceGetTexelFetchHandle", device_single_handle},
    {"nvnDeviceGetImageHandle", device_single_handle},
    {"nvnDeviceGetSeparateTextureHandle", device_single_handle},
    {"nvnDeviceGetSeparateSamplerHandle", device_sampler_handle},
    {"nvnDeviceRegisterFastClearColor", ret_true},
    {"nvnDeviceRegisterFastClearColorIndex", ret_true},
    {"nvnDeviceRegisterFastClearColori", ret_true},
    {"nvnDeviceRegisterFastClearColoriIndex", ret_true},
    {"nvnDeviceRegisterFastClearColorui", ret_true},
    {"nvnDeviceRegisterFastClearColoruiIndex", ret_true},
    {"nvnDeviceRegisterFastClearDepth", ret_true},
    {"nvnDeviceRegisterFastClearStencil", ret_true},
    {"nvnDeviceSetAutomaticCheckpointsEnable", ignored},
    {"nvnDeviceSetAutomaticCheckpointsMask", ignored},
    {"nvnDeviceSetAutomaticCheckpointsSamplingInterval", ignored},
    {"nvnDeviceSetAutomaticCheckpointsByDebugGroup", ignored},
    {"nvnDeviceSetCheckpointCallStacksEnable", ignored},
    {"nvnDeviceSetCheckpointMaxCallStacksDepth", ignored},
    {"nvnMemoryPoolInitialize", pool_initialize},
    {"nvnMemoryPoolSetDebugLabel", ignored},
    {"nvnMemoryPoolFinalize", pool_finalize},
    {"nvnMemoryPoolMap", pool_map},
    {"nvnMemoryPoolFlushMappedRange", ignored},
    {"nvnMemoryPoolInvalidateMappedRange", ignored},
    {"nvnMemoryPoolGetBufferAddress", pool_buffer_address},
    {"nvnMemoryPoolMapVirtual", ret_true},
    {"nvnMemoryPoolGetSize", pool_size},
    {"nvnMemoryPoolGetFlags", pool_flags},
    {"nvnQueueInitialize", ret_true},
    {"nvnQueueFinalize", ignored},
    {"nvnQueueSetDebugLabel", ignored},
    {"nvnQueueSubmitCommands", queue_submit},
    {"nvnQueueFlush", ignored},
    {"nvnQueueFinish", ignored},
    {"nvnQueuePresentTexture", queue_present},
    {"nvnQueueGetError", ret_zero},
    {"nvnQueueGetTotalCommandMemoryUsed", ret_zero},
    {"nvnQueueGetTotalControlMemoryUsed", ret_zero},
    {"nvnQueueGetTotalComputeMemoryUsed", ret_zero},
    {"nvnQueueGetTotalRayTracingMemoryUsed", ret_zero},
    {"nvnQueueResetMemoryUsageCounts", ignored},
    {"nvnQueueFenceSync", ignored},
    {"nvnQueueWaitSync", ignored},
    {"nvnSyncInitialize", ret_true},
    {"nvnSyncFinalize", ignored},
    {"nvnSyncSetDebugLabel", ignored},
    {"nvnSyncWait", ret_zero},          /* NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED (NVN 1 value) */
    {"nvnCommandBufferInitialize", cmd_initialize},
    {"nvnCommandBufferAddCommandMemory", cmd_add_command_memory},
    {"nvnCommandBufferAddControlMemory", cmd_add_control_memory},
    {"nvnCommandBufferSetMemoryCallback", cmd_set_callback},
    {"nvnCommandBufferSetMemoryCallbackData", cmd_set_callback_data},
    {"nvnCommandBufferSetCopyRowStride", cmd_set_row_stride},
    {"nvnCommandBufferSetCopyImageStride", cmd_set_image_stride},
    {"nvnCommandBufferBeginRecording", cmd_begin_recording},
    {"nvnCommandBufferGetCommandMemorySize", cmd_command_size},
    {"nvnCommandBufferGetCommandMemoryUsed", ret_zero},
    {"nvnCommandBufferGetCommandMemoryFree", cmd_command_size},
    {"nvnCommandBufferGetControlMemorySize", cmd_control_size},
    {"nvnCommandBufferGetControlMemoryUsed", ret_zero},
    {"nvnCommandBufferGetControlMemoryFree", cmd_control_size},
    {"nvnCommandBufferGetMemoryCallback", cmd_get_callback},
    {"nvnCommandBufferGetMemoryCallbackData", cmd_get_callback_data},
    {"nvnCommandBufferGetCopyRowStride", cmd_row_stride},
    {"nvnCommandBufferGetCopyImageStride", cmd_image_stride},
    {"nvnCommandBufferIsRecording", cmd_is_recording},
    {"nvnEventInitialize", obj_from_builder},
    {"nvnEventFinalize", obj_finalize},
    {"nvnEventGetValue", event_get_value},
    {"nvnEventSignal", event_signal},
    {"nvnCommandBufferSignalEvent", cmd_signal_event},
    {"nvnCommandBufferReportCounter", cmd_report_counter},
    {"nvnCommandBufferReportValue", cmd_report_value},
    {"nvnCommandBufferCopyBufferToBuffer", cmd_copy_buffer},
    {"nvnCommandBufferClearBuffer", cmd_clear_buffer},
    {"nvnSamplerPoolInitialize", desc_pool_initialize},
    {"nvnTexturePoolInitialize", desc_pool_initialize},
    {"nvnSamplerPoolGetMemoryPool", desc_pool_mem_pool},
    {"nvnTexturePoolGetMemoryPool", desc_pool_mem_pool},
    {"nvnSamplerPoolGetMemoryOffset", desc_pool_offset},
    {"nvnTexturePoolGetMemoryOffset", desc_pool_offset},
    {"nvnSamplerPoolGetSize", desc_pool_size},
    {"nvnTexturePoolGetSize", desc_pool_size},
    {"nvnSamplerPoolRegisterSampler", ignored},
    {"nvnSamplerPoolRegisterSamplerBuilder", ignored},
    {"nvnTexturePoolRegisterTexture", ignored},
    {"nvnTexturePoolRegisterImage", ignored},
    {"nvnSamplerPoolSetDebugLabel", ignored}, {"nvnTexturePoolSetDebugLabel", ignored},
    {"nvnSamplerPoolFinalize", ignored}, {"nvnTexturePoolFinalize", ignored},
    {"nvnTextureInitialize", obj_from_builder},
    {"nvnTextureFinalize", obj_finalize},
    {"nvnTextureSetDebugLabel", ignored},
    {"nvnTextureGetTextureAddress", texture_address},
    {"nvnTextureGetDebugID", debug_id},
    {"nvnTextureFlushTexels", ignored},
    {"nvnTextureWriteTexels", texture_write_texels},
    {"nvnTextureWriteTexelsStrided", texture_write_texels_strided},
    {"nvnTextureInvalidateTexels", ignored},
    {"nvnSamplerInitialize", obj_from_builder},
    {"nvnSamplerFinalize", obj_finalize},
    {"nvnSamplerSetDebugLabel", ignored},
    {"nvnSamplerGetDebugID", debug_id},
    {"nvnBufferInitialize", obj_from_builder},
    {"nvnBufferFinalize", obj_finalize},
    {"nvnBufferSetDebugLabel", ignored},
    {"nvnBufferGetAddress", buffer_address},
    {"nvnBufferMap", buffer_map},
    {"nvnBufferFlushMappedRange", ignored},
    {"nvnBufferInvalidateMappedRange", ignored},
    {"nvnBufferGetDebugID", debug_id},
    {"nvnProgramInitialize", ret_true},
    {"nvnProgramInitializeFromBuilder", program_from_builder},
    {"nvnProgramFinalize", ignored},
    {"nvnProgramSetDebugLabel", ignored},
    {"nvnProgramSetShaders", program_set_shaders},
    {"nvnProgramSetShadersExt", program_set_shaders},
    {"nvnProgramSetSampleShading", ignored},
    {"nvnWindowInitialize", window_initialize},
    {"nvnWindowFinalize", obj_finalize},
    {"nvnWindowSetDebugLabel", ignored},
    {"nvnWindowAcquireTexture", window_acquire},
    {"nvnWindowGetPresentInterval", window_get_interval},
    {"nvnWindowSetPresentInterval", window_set_interval},
    {"nvnWindowGetNumActiveTextures", window_get_active},
    {"nvnWindowSetNumActiveTextures", window_set_active},
    {"nvnWindowSetCrop", ignored},
    {"nvnWindowSetHdrDisplayMetadata", ignored},
    {"nvnWindowSetHdrContentMetadata", ignored},
    {"nvnCommandBufferEndRecording", cmd_end_recording},
    {"nvnCommandBufferSetRenderTargets", cmd_set_render_targets},
    {"nvnCommandBufferClearColor", cmd_clear_color},
    {"nvnCommandBufferCopyTextureToTexture", cmd_copy_texture},
    {"nvnCommandBufferCallCommands", cmd_call_commands},
    {0, 0},
};

/* Struct-only families: the lifted SDK implementation is used (setters and getters on the
 * caller's struct; read from their SDK code). */
static const char *const lifted_prefixes[] = {
    "nvnDeviceBuilder", "nvnQueueBuilder", "nvnTextureBuilder", "nvnSamplerBuilder", "nvnBufferBuilder",
    "nvnMemoryPoolBuilder", "nvnWindowBuilder", "nvnBlendState", "nvnChannelMaskState", "nvnColorState",
    "nvnDepthStencilState", "nvnMultisampleState", "nvnPolygonState", "nvnVertexAttribState",
    "nvnVertexStreamState", "nvnTextureView", "nvnProgramBuilder", "nvnEventBuilder", "nvnRayTracing", 0,
};

static void unimplemented(CpuState *c) {
    const char *name = native_name(c->pc);
    rt_backtrace(c);
    rt_fatal("NVN function %s not implemented (from %s)", name ? name : "?", ft_describe(c->x[30]));
}

static uint64_t resolve(CpuState *c, const char *name, uint64_t name_addr) {
    for (int i = 0; natives[i].name; i++)
        if (strcmp(natives[i].name, name) == 0) return native_function(name, natives[i].fn);
    /* Command-buffer recording with nothing to return: nothing to do in the null backend. Getters
     * and anything returning a value stay fatal until written. */
    if (strncmp(name, "nvnCommandBufferDraw", 20) == 0 || strncmp(name, "nvnCommandBufferMultiDraw", 25) == 0)
        return native_function(name, cmd_draw);
    if (strncmp(name, "nvnCommandBufferDispatch", 24) == 0) return native_function(name, cmd_dispatch);
    if (strncmp(name, "nvnCommandBuffer", 16) == 0 && !strstr(name, "Get") && !strstr(name, "Is"))
        return native_function(name, ignored);
    /* Object getters with a builder getter of the same name read the builder copy. */
    static const char *const from_builder[] = {"nvnTextureGet", "nvnSamplerGet", "nvnBufferGet", "nvnWindowGet", "nvnEventGet", 0};
    for (int i = 0; from_builder[i]; i++)
        if (strncmp(name, from_builder[i], strlen(from_builder[i])) == 0) return native_function(name, obj_get_from_builder);
    for (int i = 0; lifted_prefixes[i]; i++)
        if (strncmp(name, lifted_prefixes[i], strlen(lifted_prefixes[i])) == 0) {
            uint64_t real = GCALL(c, real_get_proc_address, 0, name_addr);
            if (real) return real;
        }
    return native_function(name, unimplemented);
}

static void get_proc_address(CpuState *c) {  /* (NVNdevice*, const char* name) -> function pointer */
    const char *name = gptr(c->x[1]);
    uint64_t f = resolve(c, name, c->x[1]);
    rt_log("nvn: %s -> %s", name, module_symbolize(f));
    ret(c, f);
}

static void bootstrap_loader(CpuState *c) {  /* (const char* name) -> function pointer */
    const char *name = gptr(c->x[0]);
    if (!real_get_proc_address) {
        uint64_t s = guest_alloc(64);
        strcpy(gptr(s), "nvnDeviceGetProcAddress");
        real_get_proc_address = GCALLF(c, real_bootstrap_loader, s);
    }
    rt_log("nvn: nvnBootstrapLoader(\"%s\")", name);
    if (strcmp(name, "nvnDeviceGetProcAddress") == 0) ret(c, native_function(name, get_proc_address));
    else ret(c, resolve(c, name, c->x[0]));
}

/* NvRmGpuDeviceChooseKind(device, const attributes*, uint32_t* kind) -> error: the driver layer
 * under NVN, called by the SDK's own texture-layout code (sdk+0x5bee00). Answering it natively
 * lets that code compute storage sizes and alignments as on the console. The kind is the GPU's
 * page "kind" (memory layout/compression class); 0x06 is the generic kind on Ampere-class GPUs
 * (UNVERIFIED for this GPU; only the null backend sees it). */
static void nvrm_choose_kind(CpuState *c) {
    static int logged;
    const uint32_t *a = gptr(c->x[1]);
    if (logged++ < 3) rt_log("nvn: NvRmGpuDeviceChooseKind(attributes %08x %08x %08x %08x %08x %08x)", a[0], a[1], a[2], a[3], a[4], a[5]);
    *(uint32_t *)gptr(c->x[2]) = 0x06;
    ret(c, 0);
}

void nvn_install(void) {
    nvnvk_set_tex_info(texture_info);
    native_override("sdk", "NvRmGpuDeviceChooseKind", nvrm_choose_kind);
    real_bootstrap_loader = ft_lookup(rt_export("sdk", "nvnBootstrapLoader"));
    native_override("sdk", "nvnBootstrapLoader", bootstrap_loader);
}
