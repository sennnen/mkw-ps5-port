# mkwr: mkw-recomp, the base of the PS5 port (D-054)

`mkwr/` is [adriadam10/mkw-recomp](https://github.com/adriadam10/mkw-recomp) at commit `e3f3b99`
(2026-11-10), MIT (`LICENSE`; the parts it took from others keep their own `LICENSE.*` files).
Copied whole, minus its virtual environment and two launcher screenshots. The user chose it as the
base of the port on 2026-11-10 (D-054): it is a static recompilation of the same Mario Kart World
1.0.0 binary, with NVN2 over Vulkan, that reaches races on RADV.

What this repository adds lives beside upstream's files so updates stay mergeable (all ours, MIT
like the rest of the repository, except volk):

| File | What it is |
|---|---|
| `runtime/platform/ps5.c` | Threads, interruption by signal (SIGUSR2), fibers; every stack from direct memory |
| `runtime/platform/ps5_sync.c` | Time, locks and condition variables: `linux_sync.c` with its futex replaced by condition variables hashed by address |
| `runtime/platform/ps5_mem.c` | Virtual memory over `sceKernelReserveVirtualRange`, direct memory mapped in 64 KiB units on first touch (fault handler, `ps5_mem_touch` for the kernel and the GPU), 4 KiB protections folded onto 16 KiB pages, the crash hook |
| `runtime/platform/ps5_fs.c` | `linux_fs.c` without Linux calls; reads touch their buffer first |
| `runtime/platform/ps5_sys.c` | Process, time, the system language, the console log (klog), start-up paths in `/app0/game` |
| `runtime/platform/ps5_sdl.c`, `runtime/platform/ps5/SDL3/SDL.h` | The part of SDL3 that `input.c` and `audio_mixer.c` use: gamepads over libScePad, the audio stream over libSceAudioOut |
| `runtime/platform/ps5/vulkan/vulkan.h` | Makes every `<vulkan/vulkan.h>` volk's header |
| `runtime/platform/ps5_int.h` | What the PS5 files share |
| `runtime/gfx/nvn/host/gfx_window_ps5.c` | The window back end: the TV through `VK_KHR_display` |
| `runtime/input/input_ps5.c` | No keyboard or mouse |
| `runtime/sdk/swkbd/swkbd_ps5.c` | The software keyboard's front end: the PS5 system keyboard (libSceImeDialog, loaded at first use) with `MKW_PS5_IME=1`, else the starting text as `swkbd_sdl.c` |
| `runtime/ui/launcher/launcher_ps5.c` | No start screen: straight to the game |
| `runtime/third_party/volk/` | [zeux/volk](https://github.com/zeux/volk) at `b8f91c0` (MIT, `LICENSE.md`): Vulkan entry points from RADV's ICD |
| `../tools/ps5/build-mkwr.sh`, `../tools/ps5/deps-mkwr.sh` | The PS5 build and its libraries |
| `../titles/platprobe/` | Console check of the platform layer |

Changes to upstream files are kept small, marked `D-054` or `__PROSPERO__` in the code, and each is
listed here.

| File | Change | Why |
|---|---|---|
| `tools/build/build.py` | `--target ps5`: the payload SDK's clang, `platform/ps5` first on the include path, `VK_NO_PROTOTYPES`, `vk_sync_finish` renamed (RADV, linked into the title, has one), the PS5's sources (no Linux, Win32 or SDL file, no start screen); ninja stops at the objects and writes `link.txt`. Linux and Windows leave the PS5's files out. `mem_total_gb` on macOS | The PS5 build compiles on the Mac and links in the PS5 container |
| `runtime/gfx/vk/device/vk_device.c` | `volkInitializeCustom(vk_icdGetInstanceProcAddr)` before the instance, `volkLoadInstance`/`volkLoadDevice` after | RADV on the PS5 exports only its ICD entry point |
| `runtime/gfx/vk/device/vk_vma.cpp` | `#undef VOLK_HEADER_VERSION` before VMA's implementation | VMA's volk helper names table members that the destroy-counting macros rename; unused |
| `runtime/gfx/vk/mem/vk_mem_log.c` | Imports by default on the PS5, as on Windows (no shadow storage) | No write watch on the PS5: shadows would upload whole pools at every submit; the GPU reads guest memory directly (unified memory) |
| `runtime/gfx/vk/mem/vk_mem_back.c` | `ps5_mem_pin` over a pool before it is imported | Lazy direct memory: the GPU cannot fault pages in, and an imported page must never be given back |
| `runtime/sdk/fs/romfs.c` | A romfs path ending in `.img` is read as one Switch RomFS image (its tables give the index, each entry its offset) | The console already holds the 22 GB RomFS as `romfs.img` (tools/ps5/upload-romfs.sh); loose files would mean sending it again |
| `runtime/core/boot/main.c` | `rt_log_raw` writes to the console log on the PS5 | A title's stderr goes nowhere |
| `runtime/core/boot/boot.c` | A skipped `MKW_SHOTS` frame logs its format once | Shots of a format the writer does not take were skipped silently |
| `runtime/gfx/vk/tex/vk_sparse.c`, `vk_tex_image.c`, `vk_tex_texel.c`, `vk_tex_alias.c`, `exec/vk_exec_view.c`, `vk_exec_rt.c`, `vk_exec_draw.c`, `vk_exec_xfer.c`, `diag/vk_dump.c`, `device/vk.h`, `core/base/cfg.c` | `MKW_SPARSE_SKIP=n` (1 on the PS5, 0 elsewhere): a sparse image with a short side of 4096 or more is made n levels down (`VkTexImage.lskip`, `vk_tex_level`); binds, copies, clears, targets, storage views and texel reads of the levels left out are dropped and counted, sampled views from them start at the first level kept; only images of `MKW_SPARSE_SKIP_MIB` (512) or more storage skip | RADV's PS5 winsys backs every unbound block with a view of one zero block, so MKW's >20 GiB of sparse virtual range hit the 32 GiB mapping limit; one level less is a quarter of it |
| `runtime/gfx/vk/tex/vk_tex_upload.c`, `vk_tex_internal.h`, `core/base/cfg.c` | `MKW_TEX_HASH=n` (1 on the PS5, 0 elsewhere): a texture check that the write watch answers "not tracked" hashes the storage (XXH3) and uploads only when the hash changed; n > 1 hashes at every n-th check; a "texture hash" line every 5 s | No write watch on the PS5: every bound texture was uploaded again at every submit, its ASTC decoded again (run 21: ~750 M texels a frame, 0.09x) |
| `runtime/core/kernel/kernel.c`, `kernel_cores.c`, `kernel_svc.c`, `kernel_int.h`, `core/base/cfg.c` | `MKW_KWAKE_DEFER`, `MKW_KWAKE_CORE`, `MKW_KWAKE_SYNC` (1 on the PS5, 0 elsewhere; "ab" works): signals made under the kernel lock G or an address queue's lock are sent after its release (`wake_signal` into a G-guarded list that `unlock()` sends after the release, `kw_relock` before a wait on G; no thread-locals; `thr_free` keeps a thread's memory while a signal may be on its way); a woken thread that gave its core up goes straight into the core queue, asleep, when no core is free (`wake_to_core`; off with `MKW_ASYNC_PREEMPT=1` and `MKW_CORE_DIAG`); an event signal or a thread exit wakes only the WaitSynchronization waiters it satisfies (`sync_ready`). A "kernel: wakes a second" line every 5 s | Every system call costs ~22 us on the PS5: G was held through each wake's system call, a woken thread with no free core woke only to sleep again, and every event signal woke every WaitSynchronization waiter (D-056) |
| `runtime/gfx/vk/tex/vk_tex_alias.c`, `core/base/cfg.c` | `MKW_TEX_ALIAS_SYNC` (default 0): after a GPU write into a texture whose image has memory of its own, the content is copied into every live compatible image at the same storage address | RADV on the PS5 cannot bind the menu blur targets (+0x200 / +0x400 addresses) into their pool memory; the R11G11B10F and RGBA8 descriptors of one storage went out of step and suspected for the purple and teal menu backdrops, which kept their tint with it (D-059) |
| `runtime/sdk/ov/ov_net.c` | nn::socket initialization (`detail::Initialize(int)` and the public `Initialize` entry points) answered as unavailable | it opens the bsd service over IPC (SVC 0x1F), which the runtime does not serve: choosing Online Play stopped the game (PS5 run 81); now it returns to the title menu (run 82) |
| `runtime/sdk/ov/ov_system.c` | the other nn::err error dialogs (ShowError of an ErrorCode, a variant or with a context, ShowApplicationError, ShowSystemError, ShowErrorViewer) logged and dismissed like ShowError(Result) | Wireless Play showed one after local wireless reported disabled and stopped the game in the applet call (PS5 run 83); it now stays in the menus (run 85) |
| `runtime/core/base/cfg.c` | `PS5_OR`: on the PS5 the settings table defaults FPS to 30, RESOLUTION to 1440, ASYNC_PREEMPT to 2 and PIPE_PREBUILD to 0 | what the console runs well with (D-057, D-059); in the table, the settings menu keeps them editable and mkw.ini overrides them |
| `tools/build/build.py` | `swkbd_sdl` in `PS5_SKIP` | `swkbd_ps5.c` is the PS5's front end |
| `runtime/sdk/ov/ov_system.c` | `GetNickname`: `MKW_NICKNAME`, else on the PS5 the name of the user who started the title (`ps5_user`, `MKW_PS5_USER_NAME=0` keeps "Local"), cut to 10 characters / 32 bytes | the PS5 user's name in the game, as a Switch nickname |
| `runtime/core/kernel/kernel.c`, `kernel_svc.c`, `kernel_int.h`, `core/base/cfg.c` | `MKW_GUEST_HOST_PRIO` (default off): a guest thread of priority 40 or better runs at an above-normal host priority | an A/B for the PS5, where each wake is a costly system call (D-061) |
| `runtime/gfx/vk/device/vk_device.c`, `device/vk.h`, `pipe/vk_pipeline.c`, `pipe/vk_pipe_gpl.c`, `pipe/vk_pipe_keys.c`, `pipe/vk_pipe_internal.h` | `MKW_PIPE_CHECK` (on by default on the PS5, `0` turns it off; `1` elsewhere): `VK_KHR_pipeline_executable_properties` enabled (`has_exec_props`), and each new graphics pipeline (optimised, fast-linked, task/mesh) and compute pipeline is checked for its vertex, mesh or compute executable (`pipe_complete`); one without it is destroyed before anything sees it and taken as a failed build, a fast link's pre-rasterization library is taken out of the cache (`lib_evict`) so it is built again; "vk_pipeline: incomplete pipeline" lines (16, then every 256th). The fast-to-optimised swap stores `info.pipeline` with release order (read unlocked by the draw memo) | RADV returns VK_SUCCESS without a stage whose shader it could not place (`radv_graphics_shaders_create` ignores a NULL `radv_shader_create`); bound, the pipeline faulted in `radv_get_vgt_shader_key` at a draw (run gpc0, third race of a cup, reading 0x199) |
| `runtime/gfx/vk/mem/vk_mem_upload.c`, `platform/platform.h`, `platform/linux_mem.c`, `platform/win32_mem.c` | `plat_mem_emergency()` in the out-of-memory paths (staging, vk_mem_relieve): the PS5 gives back all-zero guest memory at once when its direct pool is short; the others answer 0 | Grand Prix cups ran the PS5's shared 12 GiB pool to 0 MiB free and died on a staging buffer (D-063) |
