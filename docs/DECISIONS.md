# Decisions

Append-only. Each entry: what, why, and what would make us revisit it.

## D-001 (2026-11-07) Lifter in C++20, emitting plain C11

The recompiler (`recomp/`) is C++20; its output is C11 with GCC/Clang builtins (`__int128`,
`__atomic_*`, `__builtin_clz`), so the same lifted code builds with Apple Clang for the Mac tests
and with the PS5 SDK's Clang for the console. Every lifted function is `void f(CpuState *c)`, and
guest registers live in the `CpuState` struct in memory. That is slow (every register access is
a load or store through `c`), but the semantics are easy to check. Planned: cache registers in C
locals within a function and write back at calls, branches out and returns, once function
discovery gives us real function bodies. Revisit if compile time on this 8 GB Mac becomes the
bottleneck (see STATE: risks).

## D-002 (2026-11-07) Guest memory: one base offset

Lifted code reaches guest memory as `MEM(a) = a + rt_mem_offset`. One add per access, no page
tables, no fault handling. It needs one contiguous host range covering every guest address the
game uses. Measured on the PS5: a payload can reserve 4 GiB in one `mmap`, a title not even 1
GiB through plain `mmap` (HARDWARE.md). Open question for Phase 1/2: either reserve a large range
through the PS5's own virtual-memory calls, or relocate the game's modules and heap into a
compact guest range at load time (we control the loader, so guest addresses are ours to choose).
Host pages are 16 KiB against the Switch's 4 KiB; guest permission changes finer than 16 KiB
cannot be mirrored and are recorded in the emulation ledger if the game relies on them.

## D-003 (2026-11-07) Calls and returns map to C calls and returns

`BL` to a known function becomes a C call; `RET` becomes `return` after setting `c->pc` to x30.
This assumes callees return to the address in x30 at the call, which compiled C/C++ does. Calls
to unknown targets and `BLR` go through `rt_call_indirect`, the runtime's table of lifted
functions; an address with no lifted function aborts with its address (never a silent
fallback). Tail calls (`B` out of the function) go to `rt_branch_indirect`. Planned: a debug
check after each call that `c->pc` equals the expected return address.

## D-004 (2026-11-07) Pointer authentication is the identity

PAC instructions (`PACIASP`, `AUTIASP`, `RETAA`, `BRAA`, `PACIA`, `XPAC*`, ...) are lifted as no-ops:
signing leaves the pointer unchanged, authentication always succeeds. Lifted code is not exposed
to attackers, and an unsigned pointer authenticates identically on both sides of a sign/auth
pair. Mario Kart World reportedly contains about 115,000 RETAA/RETAB (Eden NX2 notes;
unverified). This diverges from hardware only if the game inspects the upper pointer bits that
PAC would have filled, or depends on an authentication failure: neither expected; to be watched
for in Phase 2. The pair `paciasp`/`autiasp` and `pacia`/`autia` is in the differential tests.

## D-005 (2026-11-07) Exclusive monitor modelled with compare-and-swap

`LDXR` records the address and value; `STXR` succeeds if the monitor is armed for that address
and a compare-exchange against the recorded value succeeds. Unlike hardware, an intervening
store of the *same* value by another thread is not detected (ABA). For the usual lock and
counter loops this is equivalent. Pair exclusives (`LDXP`/`STXP`) and `CASP` are not implemented
yet: they need 16-byte atomics, which the console has (CMPXCHG16B, HARDWARE.md); to be added with
`-mcx16` and a check that the PS5 toolchain inlines them rather than calling libatomic.

## D-006 (2026-11-07) How the lifter is verified

1. **Differential test on the Mac (arm64):** every test snippet runs natively in a MAP_JIT page
   between a prologue and epilogue that load and save the whole register state, and as lifted C
   from the same state; x0–x30 (but x18 and x28), SP, NZCV, all 32 vector registers, a 4 KiB
   memory buffer and the exit point must match. Hand-written cases cover each instruction class;
   random-encoding cases draw words from each implemented integer class.
2. **Decoder oracle:** LLVM's disassembler (`llvm-mc --disassemble`) decides which random words
   are allocated. The run fails if the lifter accepts a word LLVM calls unallocated, and reports
   words LLVM accepts that the lifter rejects.
3. **Console re-run:** the Mac run records golden results; `payloads/liftcheck` compiles the same
   lifted C for the PS5 and checks it reproduces them (rebuilding the guest layout at a new address
   through `rt_mem_offset`).
4. A planted-bug check (two mutations of the lifted output) confirmed the harness catches both.

Native M1 execution is the reference for the instructions it implements; it is ARM hardware,
not an emulator. For instructions the M1 lacks or that differ on the Cortex-A78C, the reference
will be the Arm ARM pseudocode, labelled as such.

## D-007 (2026-11-07) Titles build in a Linux container against PS5_Vulkan's link recipe

GPU access needs a title process with RADV linked in. `tools/ps5/build-title.sh` compiles our
source and links it using PS5_Vulkan's own scripts (`tools/radv-link.sh`, the native app CRT, its
packaging tool and `libc.prx`) from a copy of that repository in a Docker volume. Nothing from it
is copied into this repository. Consequence: our title binaries combine GPL-3.0-or-later code
(PS5_Vulkan, the payload SDK) with MIT code (RADV) and ours: for a personal build that is never
distributed this is fine, but it fixes our licence choice (DEPENDENCIES.md, open question).

## D-008 (2026-11-07) Console traffic through nc and curl

Homebrew Python on this Mac is refused local-network connections (HARDWARE.md). The tools keep
Python for logic and use `nc` (payloads, title control, klog) and `curl` (FTP) for traffic.

## D-009 (2026-11-07) Lifted code may assume x86-64-v3

Measured on the console: AVX2, FMA, F16C, BMI1/2, LZCNT, MOVBE, CMPXCHG16B present; AVX-512 absent.
The PS5 build of lifted code may use `-march=znver2` (or x86-64-v3). Not yet applied: the PS5
toolchain's default target flags are to be checked first.

## D-010 (2026-11-07) Barriers: full fence for now

`DMB`/`DSB` of any kind lift to a sequentially consistent fence (`mfence` on x86). x86's ordering
already provides everything `DMB ISHLD`/`ISHST` need except store-load ordering, so most of these
could become compiler barriers only. Deferred until there is a game to measure; correctness first.

## D-011 (2026-11-07) Analysis tools in Python, outputs outside the repository

The loader and analysis tools (`tools/loader/`) are Python: they run once per dump and are easy to
change while the format is being learnt. Anything derived from the game (decompressed images,
symbol JSON, later lifted C) is written to `MKW_WORK_DIR`; the tools refuse paths inside the
repository. The lifter will get its own C++ loader when it needs one, checked against these.

## D-012 (2026-11-07) Runtime boundary at the `nn::` SDK functions (proposed)

`main` reaches the OS only through 1,289 imported `sdk` functions (BINARY_MAP.md). Implementing
those natively (high-level `nn::os`, `nn::fs`, `nn::hid`, `nn::audio`, ...) avoids lifting and
emulating the SDK's IPC layer and the Horizon services under it, which is what the brief's
"native runtime that implements only what this game calls" asks for. `sdk` itself would then be
lifted only where `main` needs code that is not an OS boundary (libc++, maths, NVN's front end
where useful). To be confirmed with the call graph; recorded now so the alternative (lift `sdk`
whole and emulate services at the IPC level) is argued, not drifted into.

## D-013 (2026-11-07) Phase 1 "services" answered at the SDK-function level

The brief's Phase 1 exit asks for a map of every service the game imports. `main` reaches the OS
only through 1,289 imported SDK functions, all used; under D-012 those are what the runtime
implements, so they are the service map (RUNTIME_SURFACE.md). The Horizon IPC services below them
are recorded as a static superset only. If the user would rather have the exact IPC list (for
example to lift `sdk` and emulate at the IPC level instead), it comes from tracing in Phase 2.

## D-014 (2026-11-07) `subsdk0` (Mono) is not lifted

`main` uses only `nn::ecli::Allocate`/`Deallocate` from it (BINARY_MAP.md); the runtime implements
those two natively. If a call into Mono ever appears at run time, the runtime aborts loudly.

## D-015 (2026-11-07) Floating point: what is modelled

Arm semantics on any IEEE host (recomp/rt/fp.h): NaN propagation order, the positive default NaN,
FPCR.DN, saturating float-to-integer conversion with every rounding variant, fused FMADD family
(`fma`, never contracted elsewhere: lifted code builds with `-ffp-contract=off`), FMAX/FMIN signed
zeros, FMAXNM/FMINNM quiet-NaN rules, conversions between half, single and double with NaN
payloads, FPCR.RMode and FPCR.FZ through the host float unit (D-017), with explicit flushing in the
helpers that return operand bits. Not modelled: FPCR.FZ16 and FPCR.AH (the game sets neither;
BINARY_MAP.md), directed rounding inside the half conversions, and FPSR's cumulative exception
flags (EMULATION_LEDGER). Half-precision arithmetic (FEAT_FP16 data processing) is not lifted yet.

## D-016 (2026-11-07) Float helpers return bit patterns

LLVM leaves the sign and payload of a NaN produced by an arithmetic operation unspecified, and at
-O1 folded `isnan(r) ? arm_nan : r` into `r` (found by the differential tests: `fsqrt` of a NaN
under FPCR.DN returned the input NaN). Every helper therefore returns a `uint32_t`/`uint64_t` bit
pattern and makes its NaN choice on integers; results are stored as bits. Tested at -O1, -O2 and
-O3 on the Mac and -O2 on the PS5.

## D-017 (2026-11-07) The runtime owns the host float mode

`MSR FPCR` updates `c->fpcr` and calls `rt_fpcr_apply`, which sets MXCSR (x86: RC from RMode,
FTZ|DAZ from FZ) or the host FPCR (Arm). The runtime must also apply the guest FPCR when it starts
each guest thread, because a PS5 process starts with FTZ and DAZ on (HARDWARE.md); the initial
guest FPCR is 0 until the Switch 2 value is known. Any host code the runtime runs on a guest thread
(SDK replacements) must not depend on the float mode, or must save and restore it.

## D-018 (2026-11-07) NEON lifted lane by lane through readable C loops

Each NEON instruction becomes a small C block: copy the source registers into typed arrays, loop
over the lanes calling the same scalar helpers as the scalar instructions (so NaN, FZ and
saturation rules are shared), store with `vst` (which clears bits 127:64 for 64-bit forms).
Decoding covers whole Arm encoding classes, checked against LLVM's decoder on random encodings.
Speed is left to the C compiler for now; hand-written SSE/AVX2 paths for hot instructions come
after profiling, behind the same tests. Not lifted: AES/SHA crypto (only in `sdk`'s SSL code),
LDXP/STXP (unused), half-precision vector arithmetic (unused). FRSQRTS is computed as one fused
operation on the halved larger operand so `(3 - a*b) / 2` is rounded once (the obvious
`fma(...) * 0.5` overflowed to infinity in a case the tests found).

## D-019 (2026-11-07) Trap words stay traps

Unallocated encodings inside function ranges (the game's `0xe7ffdefe` after returns) lift to
`rt_unimplemented`, an abort with address and encoding, matching the hardware's undefined
instruction exception. They are not counted as missing lifter work.

## D-020 (2026-11-08) Guest addresses are host addresses (settles D-002)

The runtime implements every call that hands the game an address (module loading, heap, memory
mapping, stacks, thread-local storage, GPU memory pools), so it chooses the guest layout. It
reserves one 16 GiB range with `sceKernelReserveVirtualRange` (the most a title can get,
HARDWARE.md), maps direct memory into it as the game asks, and gives the game the host
addresses themselves. `rt_mem_offset` is then 0 and `MEM(a)` is `a`: no translation on any memory
access. 16 GiB covers the Switch 2's 9 GB game budget with room for alignment and guard gaps.
Risks, to watch for in Phase 2: code that assumes Horizon's address ranges (e.g. checks that a
pointer lies in the heap region the kernel reported; we report our own ranges, so this holds), and
anything relying on 4 KiB page granularity (host pages are 16 KiB). The `MEM()` indirection stays
in the generated code so a non-zero offset remains possible.

## D-021 (2026-11-08) Register caching with calling-convention syncs

Each lifted function keeps the guest registers it uses (x0-x30, SP, NZCV) in C locals and writes
them back to `CpuState` only at sync points. In whole-module builds (`abi_sync`), syncs follow
the AArch64 procedure call standard: at a call, store x0-x8, x18, x19-x30 and SP and reload
x0-x8 and x18; at a return, store x0-x8, x18-x29 and SP; tail calls and indirect jumps use the
call set; NZCV is stored only at full sync points (falling off the end, SVC, traps). The game's
compiled code never relies on x9-x17 or flags across calls. Code that does not follow the
convention (setjmp/longjmp, context switches, C++ exception landing pads) needs runtime support in
any case and will be handled there. The snippet tests run in strict mode (every exit stores every
written register), so they test instruction semantics, not the convention.

Measured on one 1,500-function file (PS5, -O1): uncached 7.30 MB of code; caching with full syncs
10.15 MB (every call stored and reloaded everything); calling-convention syncs 8.68 MB; plus flags
only at full syncs and cold NaN paths 8.07 MB; plus identity guest memory (below) 7.21 MB. The
largest single cost found was not the register file but `rt_mem_offset`, reloaded before every
guest memory access because any guest store might alias it: game builds now define
`RT_MEM_IDENTITY` (guest address = host address, D-020) and compile `MEM(a)` to a plain cast.
Further size work (vector lane code, call overhead) is deferred to performance tuning.

## D-022 (2026-11-08) The game's own rtld does the linking

Instead of a native dynamic linker, the runtime lifts `rtld` like any module and starts the
process the way Horizon does: modules placed contiguously in guest memory (rtld, main, subsdk0,
sdk), regions reported through svcQueryMemory, `rtld`'s entry called with x0 = 0 and x1 = a thread
handle. `rtld` then relocates and links everything exactly as on the console (including lazy
binding of `main`'s PLT) and hands over to `nn::init::Start` with its real callbacks. The runtime
only implements the few SVCs `rtld` uses. Verified on the Mac by `tools/boottest`: every symbol
relocation of main, subsdk0 and sdk matches an independent lookup, and all 266,547 of main's
packed relative relocations land inside the modules.

## D-023 (2026-11-08) Services are native at the IPC boundary (refines D-012)

The whole SDK runs lifted (2026-11-08: its start-up runs on the Mac through `nn::init::Start`, OS
initialisation and the address-space setup, until it connects to `sm:`). Its client code already
speaks to services through IPC messages in the thread's message buffer. So the runtime implements
services natively at that boundary: svcConnectToNamedPort / svcSendSyncRequest are answered by
native service implementations that parse the request and write the reply, for exactly the
services and commands the game uses (every other one is fatal, naming service and command).
This keeps the SDK's own client logic exact (no hand re-creation of its C++ objects), and is still
native code, not a simulated kernel. Hot paths that IPC would make slow or that need host APIs
(NVN2 graphics, audio rendering, HID input) are replaced at the `nn::` / `nvn` function level
(D-012), where that is the better boundary. Message layout: Switch 1 HIPC/CMIF (and TIPC) until
the Switch 2 messages logged at run time say otherwise.

## D-024 (2026-11-08) NVN: native where it reaches the GPU, the SDK's own code where it only fills structs

The game gets the graphics API from `nvnBootstrapLoader` / `nvnDeviceGetProcAddress` (698 names,
logged at run time; 54 of them DLSS) after `nv::SetGraphicsAllocator`, `nv::InitializeGraphics`
and `nn::vi::*` (display, layer, vsync event, native window). The runtime overrides those entry
points (`runtime/gfx.c`) instead of lifting the SDK's NVN driver and the Switch 2 graphics-server
protocol behind it (`nn::gsv::BootWithRemoteMemory`, am's `GetGraphicsSupervisor`), which would be
emulating a GPU at the command level.

Per function: builders and state objects (`nvn*Builder*`, `nvn*State*`) only write the caller's
struct; for those the runtime hands out the SDK's real function (it asks the SDK's own loader),
so the struct layouts are exactly what the SDK's consumers expect. Every function that creates
GPU objects, touches GPU memory or submits work is native, and reads those structs at the layout
the SDK's setters write (read from their code). Native functions get guest addresses from
`runtime/native.c`. First backend: a null one that tracks objects, so the game can boot on the
Mac; then Vulkan on the PS5 (and MoltenVK or a capture path on the Mac if useful).

DLSS has no PS5 equivalent: the native DLSS functions will run a substitute upscaler (to be
decided with captures in Phase 3; recorded in EMULATION_LEDGER as a divergence when built).

## D-025 (2026-11-08) Guest threads follow Horizon's per-core priority scheduling

Guest threads run on host threads, but only one guest thread per guest core executes at a time:
the highest-priority ready thread allowed on that core (`runtime/sched.c`). Threads give their core
up whenever they block and take one back before continuing; a higher-priority ready thread takes
the core at the running thread's next SVC (Horizon preempts at once; lifted code between SVCs is
not interrupted). Affinity masks are honoured, with migration to any free core in the mask.

Evidence that the game depends on it: almost all of its threads are created on core 0, the main
thread is pinned to core 0, and a priority-48 loader thread on core 0 must not overtake the
priority-44 main thread; with free host scheduling the loader ran ahead and crashed, with this
scheduler the boot went from ~30 RomFS reads to ~1,300 before the next stop. Cost: parallelism is
what the game's own affinity choices give (it moves its job workers across cores 2-4), which is
also what the console gives it. `MKW_ONE_CORE=1` serialises everything on core 0 (diagnostics).

## D-026 (2026-11-08) Asynchronous preemption by host signal

D-025 preempted only at the running thread's next SVC. That point can fall inside a game
spinlock's critical section; a higher-priority thread pinned to the same core then spins on the
lock forever (seen with the job workers pinned to cores 1-5). Horizon preempts at once, so the
runtime now does too: when a ready thread outranks the thread running on a core it may use,
`sched.c` sends that thread SIGUSR2; the handler (on the interrupted host thread) gives the core up
and waits for one again, pausing the lifted code where it was. Lifted code holds no runtime locks,
so this is safe there; inside runtime code (`in_runtime`, set during SVCs and native functions)
the signal is ignored and the core is given up at the next SVC. Requests are re-sent every
millisecond until honoured. The handler checks the interrupted host pc lies in the lifted code
(function-table range; preemption is switched off if runtime code is found inside that range).

## D-027 (2026-11-08) Compiler barrier at every loop back-edge of lifted code

The C compiler may keep a value loaded from guest memory in a register across loop iterations
(a data race is undefined in C), and did: the game's spin-waits on other threads' stores compiled
to `b .`. The lifter now emits `RT_LOOP_BARRIER()` (an empty asm with a memory clobber, no
instruction) before every backward branch, including jump tables with a backward case, so each
iteration re-reads memory as the hardware does. Lifter tests and liftcheck unchanged in result.

## D-028 (2026-11-08) Launch state: a preselected user, save data in a host directory

The game is an application that requires a user account at launch; on the console the user is
chosen before it starts and passed as launch parameter kind 2 (PreselectedUser). The runtime
answers PopLaunchParameter(2) once with that storage for its one offline user (layout from
Switchbrew, unverified on Switch 2). Without it the game's player-slot list stays empty and a
module's start-up dereferenced a null pointer (the "loader crash" of earlier sessions).

Save data (fsp-srv 51) is a host directory per save under `rt_save_dir` (default: `save` next to
the exefs; `MKW_SAVE_DIR` overrides), outside the repo, presented through IFileSystem/IFile/
IDirectory (`runtime/services_save.c`). Offline services added on the way, all answering "nothing
there" or dropping data: aoc:u (no add-on content), prepo:u (play reports dropped), friend
play-history key and list-cache queries, acc IManagerForApplication, time:u 200 (network clock not
accurate), hid 214 (vibration dropped), audio renderer time limit and voice drop.

## D-029 (2026-11-08) Graphics backend: NVN recorded on the host, replayed on Vulkan

NVN command buffers are recorded into host-side segments (`runtime/nvn_vk.c`); `EndRecording`
returns a handle naming a segment, `QueueSubmitCommands` replays segments into a Vulkan command
buffer, `QueuePresentTexture` shows the window texture on the screen. The Vulkan core
(`runtime/vk.c`) runs on RADV with VK_KHR_display on VideoOut on the PS5 (3840x2160 at 59.94 Hz)
and headless on MoltenVK on the Mac. Executed so far: render-target selection, colour clears,
texture copies, present; draws and dispatches are counted until the shader translator exists.
Render-target images are approximated as RGBA16F until NVN formats are mapped.

## D-030 (2026-11-08) Per-thread wake-ups instead of one broadcast

Every runtime wake (mutex hand-off, address signal, event, released core) used to broadcast one
condition variable shared by all ~100 guest threads; each woke, took the global lock, found
nothing and slept again. That thundering herd was the dominant cost (Mac ~10 presents/s, PS5
start-up 60-110 s with a stall at one worker phase). Each guest thread now waits on its own
condition variable, and wakes go only to the threads whose state changed (the granted waiter,
the signalled waiters, event waiters, the best ready thread for a released core; the 1 ms
resender wakes ready threads when a core they may use is free). Result: Mac ~68 presents/s;
PS5 start-up ~20 s and the main loop running. Also: a timed wait that is woken while taking its
core back now reports success (it was reported as a timeout, leaving the thread owning a mutex
it believed it lacked), and scheduler fast paths skip the lock when no thread outranks the caller.

## D-031 (2026-11-08) Shader translation: machine code to SPIR-V, strict about what is verified

The game's shaders are GPU machine code (docs/SHADER_ISA.md). They are translated to SPIR-V by
our own decoder and translator (`gfx/shader/`, C++20, no dependencies). The translator is
written from the binaries: the sead reference pairs (machine code next to SPIR-V) and
statistics over all of the game's shader programs. No emulator's shader recompiler is used or
copied.

Rules: (1) each field and opcode in SHADER_ISA.md is labelled verified or unverified; (2) the
translator fails loudly on anything it does not understand, including any set bit outside the
known fields, and by default (strict) also on encodings that are only guessed. A `--lax` mode
accepts the documented guesses, for measuring coverage and experiments. A wrong translation would
show up as a wrong frame far from its cause; a refused one names the instruction. (3) Generated
SPIR-V is plain Vulkan 1.1 / SPIR-V 1.3 (registers as Function variables, uniform blocks as
`uvec4` arrays at binding = bank − 3); optimisation, if needed, comes from the driver or
spirv-opt, not from the translator.

Revisit when: game shaders are verified against frame captures (the reference pairs cover few
opcodes); performance of the generated code matters on the PS5 (then emit SSA directly).

## D-032 (2026-11-08) Textures in the Vulkan backend: real formats, guest contents uploaded on first read

Each NVN texture the GPU touches gets a Vulkan image with the format, type, levels and layers that
`gfx/texture` derives from its NVN format (docs/TEXTURES.md), replacing the RGBA16F stand-in of
D-029 (kept only for formats with no host equivalent, logged). The texture's description is read
from its builder copy; the builder's field offsets were read from the SDK's getters and setters
(runtime/nvn_vk.h). A texture first used as a source (a copy source now, sampled textures once
draws execute) has its guest memory unswizzled from block-linear and uploaded; ASTC is decoded on
the CPU where the host has no ASTC (the PS5). Render targets keep what the GPU draws and are
never read back. `nvnTextureWriteTexels` writes into the texture's memory in its GPU layout, as
the driver does, and marks the image for another upload at its next read. Copies use
vkCmdCopyImage when formats and sizes match, a blit when the host can blit both formats, and are
skipped (logged) otherwise.

Not yet: texture views (level/layer ranges, format reinterpretation), detecting CPU writes that
bypass WriteTexels (the game writing pool memory directly after first use), and sparse textures.
Revisit when draws sample textures: then a view per (texture, view) pair and a staleness check.

## D-033 (2026-11-08) Indirect transfers: one hash table and per-site inline caches

Indirect calls and jumps from lifted code (BLR, BR, PLT stubs) find their target in one
open-addressing hash table (`runtime/functable.c`) holding lifted functions, overrides and native
slots; runtime entries are marked by bit 0 of the key, so one lock-free probe answers which
function and whether it is runtime code. Whole-module game builds define `RT_INLINE_CACHE`: each
call site caches the table entry it first resolved and calls the lifted function directly while
the target equals the entry's key. Only lifted functions are cached; overrides set the runtime bit
so cached sites fall back to the slow path; a filled cache is never rewritten (no cross-core
cache-line traffic on polymorphic sites). The table may not grow once a cache is filled
(checked: fatal). Mac: ~78 -> ~96-108 presents/s (docs/PERF.md). Tracing and statistics
(`MKW_TRACE`, `MKW_INDIRECT_STATS`) disable caching so every transfer is seen. Test:
`runtime-functable`.

## D-034 (2026-11-08) Shaders translated offline, looked up by the hash of their code

The runtime does not link the translator. `nvsh cache` translates every program the RomFS
extractor finds (`nvsh extract`) into one file of SPIR-V plus reflection, sorted by the FNV-1a hash
of the program's header and code up to its closing branch-to-self (format and the hash in plain C:
`gfx/shader/include/nvsh_cache.h`). The runtime (`runtime/shaders.c`) reads the index at start-up
and a program's data on first use; `nvnProgramSetShaders` records each stage's hash and stage
(from the program header) per program object. This keeps the brief's "shaders offline", keeps C++
out of the title, and makes the cache a build product like the lifted C (outside the repository;
on the PS5 at /app0/game/shaders.cache). The cache is built lax (documented unverified encodings
accepted) and records the status per program. Mac, 40 s: 91.5% of the stages the game sets are in
the cache, 68% translated; the 8.5% missing are programs the extractor does not find (to chase:
archives it does not open, or code the game assembles).

## D-035 (2026-11-08) Draw path v1: NVN state recorded by value, replayed with dynamic rendering; opt-in

`runtime/nvn_vk.c` records draw state (program, vertex attribute/stream state, vertex, uniform and
texture bindings, blend/colour/channel-mask/depth-stencil/polygon state as their words, viewport,
scissor, depth range, texture and sampler pools) and draws, and replays them on Vulkan 1.3:
dynamic rendering on the bound targets, one pipeline per (shaders, vertex input, state words,
target formats), one descriptor set per draw (uniform banks from the bound buffers; driver bank 2
synthesised with the bound texture handles at 32 + 8 x slot, inferred from where shaders read their
handles; textures through the texture pool registrations), and uniform, vertex and index data
copied into a per-submit staging buffer. State layouts come from the SDK's setters (nvn_vk.h);
enum values are NVN 1's, consistent with every default the SDK writes (UNVERIFIED otherwise).
Viewports keep NVN's memory layout: lower-left origin as given, upper-left flipped (negative
height); NEAR_IS_MINUS_W depth uses VK_EXT_depth_clip_control where present.

Draws execute only with `MKW_DRAWS=1` or `game/draws.txt`: today almost every scene draw needs a
shader the translator cannot do yet, so frames stay black while costing speed (Mac ~36 presents/s
with draws, ~105 without). With draws off, draw state is not recorded at all.

Two things learnt on the way: (1) the game treats a command buffer whose memory-used getters
return 0 as empty and never calls it, so with draws on the getters report a nominal non-zero
amount; with that, about half the runs stall at the same point (a priority-30 thread spinning on
core 1 for good, starving a ready thread pinned there): open, so the nominal amount is reported
only with draws on. (2) `nvnDeviceGetTimestampInNanoseconds` must keep returning 0: returning the
recorded timestamps made the game see "GPU time" and run ~30% slower (Mac 102 -> 72 presents/s).

## D-036 (2026-11-09) What the first frames needed: layouts and conventions established from the game

Each was found by isolating one draw (frame and target dumps, debug fragment shaders, a hand-edited
SPIR-V override) and checked against the game's own data:
- **GOB order** (textures): the Switch 2 swaps two bits of the Tegra X1 GOB: `(x/16)&1` at 64 and
  `(y/2)&1` at 32 (TEXTURES.md rule 1; all 120 orders scored on uncompressed textures).
- **TEX operands**: the value list (layer, coordinates, LOD, depth reference) is split, the first
  ceil(n/2) values in Ra, Ra+1 and the rest in Rb, Rb+1 (bit 60 set); with bit 60 clear the
  coordinates fill Ra..Ra+3. 2D samples put x in Ra and y in Rb (23,797 TEX with Rb != Ra+1).
- **Constant bank 1** is the data after a program's code, aligned to 256 bytes (compiler constants,
  e.g. BRX jump tables of code offsets).
- **nvnProgramSetShadersExt** entries are 24 bytes; **BindProgram** replaces the stages in its mask.
- Vertex-stage outputs start at (0, 0, 0, 1) (a full-screen pass writes position x, y only).
- **UpdateUniformBuffer** writes inline in the command stream (applied in replay order).
- **Texture views** registered with pool entries carry swizzles (a BC4 mask is exposed as
  (ONE, ONE, ONE, R)) and level ranges; MoltenVK needs its portability features enabled for them.
- Uniform ALU ops always have bit 91 set; op 0x083 is UP2UR; F2I has a second 32-bit encoding.

## D-037 (2026-11-09) Texture memory on the PS5: only what draws sample, BC3 instead of RGBA8, freed with the texture

The first PS5 runs with draws ran out of memory within a minute. Now: images are made (and
uploaded) only for textures that an executing draw samples (the pre-pass tracks programs and
bindings like replay); ASTC, which the PS5 cannot sample, is decoded on the CPU and re-encoded to
BC3 (`nvtex_encode_bc3`: a quarter of RGBA8's size; textures over 4096 texels start at the first
mip that fits); sparse textures (flag 0x20) and single images over 256 MB are not made (the
stand-in is sampled); an image is released at nvnTextureFinalize. Result: the PS5 runs the full
4-minute limit with draws on (2,400 presents, ~826k draws executed). Revisit: a proper sparse
texture path; BC7 instead of BC3 for quality; a memory budget across all images.

## D-038 (2026-11-09) Global-memory loads are storage-buffer reads

`LDG Rd, [Ra + URb + imm]` in the game's shaders reads storage buffers bound with
nvnCommandBufferBindStorageBuffer: URb is loaded by `ULDC.64` from driver bank 0 at
`0x510 + 16 i`, the table of storage-buffer slot i (established by matching the offsets the shaders
load, 0x520 in 5,121 programs, against the slots the game binds per stage). The translator follows
the base register back to that load (within the block, else a whole-program rule) and emits a
read from a StorageBuffer of uints at binding 96 + i (`ssbo_mask` in the reflection; cache format
version 2); the renderer binds the slot's range copied into the staging buffer. Lax coverage
60.3% -> 67.4% of programs, all valid SPIR-V. Stores (STG, 2,053 in the game) and atomics are
not translated yet; address arithmetic on the base beyond an added offset is refused.

## D-039 (2026-11-09) Memory pools are Vulkan buffers over the game's own memory; indirect draws

Uniform, storage, vertex and index data used to be copied into a staging buffer at every draw.
Now every NVN memory pool is imported as a VkBuffer with VK_EXT_external_memory_host when the
device has it (MoltenVK: host pointer alignment 16384; the PS5's RADV lists the extension,
UNVERIFIED that the import works there), and bindings point straight into the pool buffer, so GPU
writes (compute, transform feedback later) and CPU writes are seen by later draws without copies.
UpdateUniformBuffer becomes vkCmdUpdateBuffer plus a memory barrier. Pools that cannot be imported
(unaligned, or no extension) fall back to the staging copies. NVN's indirect argument layouts
equal Vulkan's, so DrawArraysIndirect, DrawElementsIndirect and MultiDrawElementsIndirectCount
map directly (drawIndirectCount is enabled). None execute yet: the scene after the loading screen
fills its indirect arguments with compute shaders, which are next. `MKW_COMPUTE_PROBE=1` dumps
compute programs' NVN control sections (magic 0x98761234, code size at +0x40, workgroup size at
+0x58).

## D-040 (2026-11-09) Compute shaders: headerless programs, a per-program bank-0 table, spec constants

The scene after the loading screen is GPU-driven: ~80k compute dispatches a minute fill the buffers
that indirect draws read. Compute is now translated and executed:
- **Programs**: compute code has no 0x80-byte header; `parse_compute_program` reads from byte 0
  (`NVSH_STAGE_COMPUTE`). The runtime recognises a header by its first word's fixed fields and
  otherwise reads the NVN control section (magic 0x98761234): +0x58/+0x5c/+0x60 workgroup size,
  +0x64 shared memory bytes, bytes +0xb1 uniform-buffer count, +0xb2 storage-buffer count, +0xb3
  texture count, +0xb6 image count, +0xba bank-0 table size (192 of 193 programs fit exactly).
- **Bank 0 in compute** is a per-program table: 16-byte header (group counts at +4/+8/+0xc,
  UNVERIFIED), 16-byte (address, size) entries for the uniform buffers then the storage buffers,
  8-byte texture handles, 8-byte image handles. The translator maps ULDC.64 of entry i to the
  storage buffer at binding 96 + i; the runtime maps entries to bound buffers by the counts and fills
  the table (indirect dispatch: group counts copied on the GPU from the arguments).
- **Graphics** shaders also read uniform-buffer addresses from bank 0 at 0x100 + 16 i (verified on the
  three most-blocked vertex shaders: c[0][0x160] with bank 9 = buffer 6): slot 16 + i, binding 112 + i.
- **Base tracking** is a forward dataflow over blocks (ULDC base, UIADD3 + constant), replacing the
  per-block/whole-program rule; IADD3 carry-out/.X now translate (64-bit address arithmetic).
- **New instructions** (all UNVERIFIED readings of the game's code, documented in the translator):
  S2R (thread / workgroup / lane ids, lower-lane mask), LDS/STS (Ra scale x4/x8/x16 at 78..79),
  STG, SULD/SUST (storage images, dimension at 61..63), BAR, MEMBAR, ERRBAR, PLOP3 (table bits
  64..66 + 72..76).
- **Runtime**: compute pipelines keyed by (program, workgroup size, shared size) with
  specialization constants 0..3; full memory barriers around each dispatch; images registered with
  nvnTexturePoolRegisterImage (they share the texture pool); texture/sampler pools persist across
  submits (a compute command buffer used a pool set by an earlier one); images get STORAGE usage
  where the format allows.
Result (Mac, 75 s): 115 of 194 compute programs translate; ~47k dispatches and ~16k indirect draws
execute per run; the 2048x1152 scene buffer shows the sky and terrain. Not yet: atomics (ATOMG,
RED), SHFL/VOTE (needs subgroup size 32), barriers inside the dispatcher loop are only safe in
uniform control flow, storage images assume float formats, mesh shaders (DrawMeshTasks, ~63k a
minute) are not executed.

## D-041 (2026-11-09) Atomics, subgroup operations and register-pair addresses in the translator

The compute programs that fill the GPU-driven scene's buffers count and compact with atomics and
warp-level code; some fragment shaders reduce depth ranges with atomics. Established from the
game's code (field surveys over the corpus, then the code around each sample; all UNVERIFIED,
encodings in SHADER_ISA.md "Atomics, subgroup operations and 64-bit addresses"):
- **ATOMG / RED** on storage buffers: operation 87..89 (0 ADD, 1 MIN, 2 MAX: the only ones used),
  32-bit only, uniform base (bit 91) or a 64-bit register pair. SPIR-V `OpAtomicIAdd / UMin / UMax`
  (Device scope, relaxed); the slot is marked written. MIN / MAX are unsigned (values seen are
  non-negative).
- **64-bit register-pair addresses** (LDG / STG form 1, ATOMG form 1, RED without a uniform base):
  every pair the game builds is a bank-0 buffer-table entry plus an offset (IADD3 / LEA with carry,
  then IADD3.X / IMAD.X of the high word), sometimes under a guard the access repeats. The base
  dataflow (D-040) now also tracks general registers (low word / high word of slot i, with an
  optional guard) and uniform registers with a register offset; the access offset is
  `Rlo - c[0][entry]`, exact whatever the carries. Pairs that do not trace (path-dependent bases)
  are refused.
- **Subgroup operations**: SHFL (IDX / UP / BFLY with clamp and segment mask, PTX semantics) as
  `OpGroupNonUniformShuffle` with a computed lane, VOTE / VOTEU ballots, MATCH.ALL (64-bit) as
  `OpGroupNonUniformAllEqual`, REDUX sum / max, UBREV / UFLO.SH for leader election. All assume
  32-lane subgroups: the reflection note `NVSH_NOTE_SUBGROUP` (1 << 6) is set by these and by lane
  id / lane masks, so the runtime can require a subgroup size of 32 (VK_EXT_subgroup_size_control;
  RDNA2 runs wave32, UNVERIFIED for the PS5 driver; Apple GPUs are 32 wide). Fragment shaders that
  shuffle need subgroup operations in the fragment stage; fragment atomics need
  `fragmentStoresAndAtomics`.
- Also decoded: IMAD.X, LEA carry-out, LEA.HI.SX32 (bit 73: the rounding step of signed division by
  2^k; first blocker of 283 programs), IMAD.HI, UIMAD.WIDE, ULEA, S2UR (workgroup id), UMOV from a
  uniform register, ULDC with a uniform index register (op 0x0bb), HADD2.F32 -RZ, B.Hx (half to
  float), F2FP.F16.F32.PACK_AB (float to packed halves), FLO / POPC of a uniform register,
  WARPSYNC 0xffffffff.
- Refused, not seen in the game: other atomic operations and sizes, SHFL mode 2, a VOTE predicate
  result (only in programs with unsupported half-precision code; ALL vs ANY not established),
  REDUX other than sum / max, MATCH with a mask result.

Limitation kept: subgroup operations inside the dispatcher loop (programs with branches) see the
lanes that reach the same block in the same loop iteration; the game emits them where lanes have
reconverged (after BSYNC), which the loop does not guarantee for divergent paths.

Result (lax, all modules spirv-val valid, frozen corpus snapshot of 10,765 programs): 9,738 -> 10,238
programs; compute 124 -> 185 of 226 (123 -> 184 of the 195 known at the start).

## D-042 (2026-11-09) Uniform guards, PLOP3 bit 67, sub-word I2F, local memory, texture offsets

A second batch of translator work for the title screen's lighting passes, merged with D-041 (one
register-pair address dataflow: D-041's; where both sessions decoded the same instruction, D-041's
handler was kept). Corpus readings, all UNVERIFIED (SHADER_ISA.md, "batch of 2026-11-09"):
- **Uniform-datapath instructions (ops 0x080..0x0bf) are guarded by uniform predicates**, and
  PLOP3 bit 67 makes its third input a uniform predicate. Both change how already translated
  programs read predicates (the guard of a ULDC was last written by UISETP 7,012 times, by FSETP 92;
  PLOP3 bit 67 copies UPn into Pk right after ULOP3 / UISETP set UPn).
- **I2F (0x106) converts an 8- or 16-bit part** of its source (size 84..85, part 60..61, unsigned);
  the first version read bit 84 as "signed" and converted all 32 bits. 32-bit conversions are I2FP.
- **Constant registers**: a separate forward dataflow (`rconst_step`) finds registers holding a
  known constant (MOV / IMAD.MOV / IADD3 of immediates); TEX texel offsets (bit 76), which SPIR-V
  sampling takes only as constants (`ConstOffset`), come from it.
- **Local memory** (LDL / STL): a Function array sized from SPH word 1; out-of-range indices are
  clamped.
- Also: UPLOP3, sub-word LDC (U8/U16) and LDS (U16), STG.U16 (atomic AND/OR on the word), IABS
  with constant / uniform operands, SHF form 2 (immediate high word), BREAK, point-sprite header
  bits (byte 0x3b).
Result with D-041 (lax, frozen corpus of 10,765 programs): 10,238 (D-041 alone) / 10,448 (this
batch alone) -> 10,621 merged, all modules spirv-val valid, no program lost.

## D-043 (2026-11-10) Renderer speed: frames in flight, cached descriptors, fewer barriers

Every NVN queue submit used to be replayed into one Vulkan command buffer and waited for
(`vk_submit_wait`), and every image creation and texture upload made a submit of its own and
waited too: the CPU and the GPU never ran at the same time. Now (runtime/vk.c, runtime/nvn_vk.c):

- **Frames in flight.** Work is recorded into the current frame's command buffers; each NVN
  submit is handed to the GPU at once without a wait (`vk_kick`), and the frame ends at present
  (`vk_frame_end`, with a fence on its last command buffer; a queue runs its submissions in
  order, so that fence covers the kicked ones). A frame's slot (command pool, fence, staging
  buffer, descriptor pools, acquire semaphore) is reused only after its fence has signalled.
  Vulkan objects released meanwhile (texture images and views at nvnTextureFinalize, upload
  buffers) are destroyed when the frame that was open at their release is known complete
  (`vk_defer`). Image creation, clears and uploads are recorded into the frame ahead of the draws
  that use them, with a barrier first so a re-upload comes after earlier frames' reads.
  `MKW_FRAMES_IN_FLIGHT` (`game/frames.txt` holding the number; default 3 on the Mac, 2 on the
  PS5; **1 = wait at every submit, the behaviour before D-043**). The PS5 present acquires with a
  per-frame semaphore, signals a per-swapchain-image one and is no longer waited for
  (UNVERIFIED on the console).
- **Where the CPU must see GPU results, it waits.** nvnQueueFenceSync records the frame that
  completes the work so far, nvnSyncWait waits for that frame (ending it first if it is still
  being recorded; the game is still told "already signalled", whatever the timeout), and
  nvnQueueFinish waits for everything: the game's own pacing protects its buffers as on the
  console. Replay's own CPU reads of guest memory (staging copies of ranges that cannot be bound
  in place, the indirect-count fallback) wait for the queue when they overlap a range that GPU
  work submitted earlier writes (compute and fragment stores, UpdateUniformBuffer: a set of
  address intervals kept by replay). A CPU write into an imported pool during replay
  (UpdateUniformBuffer that cannot be done on the GPU) waits first. Frame dumps wait.
- **Finalized resources, in one place.** nvnMemoryPoolFinalize (`nvnvk_pool_destroyed`) waits for
  the last frame that bound the pool's buffer (each pool remembers it; the frame being recorded
  is ended first) before the buffer is destroyed, because the game may reuse the memory and
  nvn.c stops translating the pool's addresses at once (D-049). Pools not bound lately, or never
  imported, cost nothing. Textures need no wait: their Vulkan objects are destroyed when the
  frame completes, and their texels were copied at upload. NVN buffers have no Vulkan object of
  their own.
- **Uniform buffers are copied at replay** (a snapshot per submit, as the GPU saw them when every
  submit waited), except ranges that pending GPU work writes, which are bound in place in GPU
  order (D-039). Reason: our GPU may run later relative to the game than the console's, and
  another NVN 2 title rewrites uniform blocks right after its submit (REFERENCES.md; UNVERIFIED
  for this game). Vertex, index, storage and indirect data stay bound in place: there the game's
  syncs are relied on. `MKW_UBO_IN_PLACE=1` (`game/uboinplace.txt`) binds uniform ranges in place
  too (D-039 alone).
- **GPU failure reports name the submit that failed.** A failure now shows up later, at a wait
  or a submit that has nothing to do with the failing work, so the CPU cannot know by itself which
  submit it was. The GPU therefore marks its own progress in a small host-visible buffer
  (`vkCmdUpdateBuffer` of a few words): each submit's number when its commands start and again
  when they have finished (after a full barrier, so everything before the mark is complete when
  it is written), and the number of each dispatch before it starts. Each submit's summary (the
  last dispatch of each compute entry with what it was given, D-049; entries not run; last draw;
  mesh draws with their entries, D-045) is kept until its frame is known complete. When the
  device is first reported lost, the report reads the marks: the submit that started and did not
  finish is named and its summary printed, with the last dispatch the GPU started in it. If the
  marks show no submit running, or there are none, the submits still in flight are printed,
  oldest first. `MKW_GPU_MARKS` / `game/gpumarks.txt`: 0 none, 1 submits (the Mac's default: each
  mark is a blit pass there), 2 and dispatches (default elsewhere), 3 and every mesh draw, which
  ends and reopens rendering around each one (diagnostics only, slow: a mark cannot be written
  inside rendering). UNVERIFIED on the PS5: that RADV's command processor writes a mark only
  after the barrier before it has waited for the earlier work (it is what its barrier flushes are
  for), and that the buffer still reads after a loss. On the Mac the report was produced with
  `MKW_FAKE_GPU_LOSS` only, which reads the marks of a healthy GPU in mid-frame.
- **Mesh draws (D-045)** take their uniform buffers as other draws do, note the storage buffers
  they write, and reset the cache of what the command buffer has bound (the mesh path binds for
  itself).
- **Upload memory.** Upload buffers used to be freed at once; now they live until their frame
  completes, so the GPU is waited for whenever more than 128 MB of them are outstanding (the PS5
  is short of memory, D-037).
- **Per-draw work**: descriptor sets are cached by content per frame (layout and every
  descriptor's handles, offsets and ranges, compared in full), and the small constant blocks that
  made every draw's descriptors unique (bank 1 constants, the bank 2 texture-handle table, zero
  banks) are shared within a submit, so equal draws bind one set; binds and dynamic state equal to
  what the command buffer has bound are not recorded again; the pipeline lookup checks the last
  key first and hashes 32-bit words; layouts, samplers and texture images are found by hash, the
  pool of an address by bisection (linear searches before); format features are asked once; the
  staging dedup table starts a new generation per submit instead of a 400 KB memset.
- **Barriers**: a full memory barrier right after another (nothing recorded between) is left out
  (consecutive dispatches had two), and the end of rendering, clears and copies use one global
  memory barrier instead of one image barrier per target (images stay in GENERAL). Stage and
  access masks stay ALL_COMMANDS / MEMORY: narrower masks need resource tracking (open).

The log says where the time goes every 120 presents ("CPU over the last N presents": wall time,
recording, vkQueueSubmit, pipeline compiles, waits for the GPU, acquire and present) and every
600 what waited (syncs, CPU reads, pool finalizes, upload bursts). Measurements: docs/PERF.md.
Revisit: if the console shows the game waiting on the frame being recorded in the main loop,
overlap needs finer syncs (per submit rather than per frame); narrower barriers; pipelines
compiled off the replay thread (the Mac's remaining stalls).

## D-044 (2026-11-09) Controllers: every PS5 pad is a Pro Controller at the nn::hid function level

What the game uses (main's imports and a logged run): `SetSupportedNpadIdType` with ids 0-7 and
0x20 (handheld), `SetSupportedNpadStyleSet(0x1f)` (full key, handheld, joy-dual, joy-left,
joy-right), `SetNpadJoyHoldType(1)`, then per frame `GetNpadStyleSet` and
`GetNpadStates(NpadFullKeyState*, 16, id)` (it asks for the whole 16-state history), the six-axis
sensor of the full-key pad (`GetSixAxisSensorHandles` / `StartSixAxisSensor` /
`GetSixAxisSensorStates`, 16 states), and vibration through the SDK's VibrationPlayer / Mixer /
Target / Writer, which ends in IHidServer command 214 with two X buffers (handles, 16-byte
`VibrationValue`s). It never reads hid shared memory itself: every read goes through those SDK
functions, which the runtime overrides (D-023), so no shared-memory layout is needed.

Decisions:
- **Each host pad is a full-key (Pro Controller) npad**: slot i = npad id i = player i + 1; npad 0
  is always connected (so the game never waits for a controller), other slots only while a pad is
  there. No handheld, joy-con or GameCube styles are ever reported.
- **States are sampled, not made per call**: at most every 4 ms the runtime takes a sample of
  every npad into a 16-entry history with increasing sampling numbers; `GetNpadStates` returns the
  newest `count` of them. This is what a game that walks the history to find presses between
  frames expects. Stick-direction bits (16-23) are set past half deflection (UNVERIFIED threshold).
- **Six-axis**: the 96-byte state (size checked in the SDK) in Switch 1 field order; acceleration,
  angular velocity and the orientation matrix from the DualSense, the angle integrated from the
  angular velocity. Axis frames and units both ways UNVERIFIED (logged raw on the console first).
- **Vibration**: the left Pro Controller actuator's stronger band drives the DualSense's left
  (large) motor, the right one the right (small) motor, through `scePadSetVibration`, only when
  a value changes. HD-rumble frequencies are dropped (PS5_NATIVE.md: haptics later).
- **PS5 (platform/ps5)**: `scePadOpen` per logged-in user, the launching user's pad as player 1;
  buttons by meaning (Cross = A) unless the system's confirm button is Circle or
  `MKW_BUTTON_LAYOUT=position|meaning` says otherwise; touchpad click (and Create, if a title ever
  sees it) = Minus; L2/R2 = ZL/ZR from the digital bit or past a quarter of the analog travel;
  sticks with a 10% radial dead zone, rescaled. Prototypes and layouts are declared locally
  (the payload SDK has the libraries, not the headers), UNVERIFIED until the console logs them.
- **System language and nickname**: am GetDesiredLanguage = `MKW_LANGUAGE`, else the PS5 system
  language mapped onto the game's 17 (ja, en-US/GB, fr/fr-CA, de, it, es/es-419, nl, pt/pt-BR, ru,
  ko, zh-Hans/zh-Hant; others fall back to English), else en-GB. The acc nickname is
  `MKW_USER_NAME`, else the launching PS5 user's name, else "Player", cut to 10 characters / 31
  bytes (the Switch 1 limit, UNVERIFIED on Switch 2).
- **Scripted input on any host** (`MKW_INPUT_SCRIPT`, or `input.txt` next to the exefs on the
  console): events at seconds (`t=`) or presented frames (`f=`) press/release buttons or set
  sticks on player 1, for automated runs past the title screen. The Mac stays headless (no
  keyboard input).

## D-045 (2026-11-10) Mesh-shader draws: task and mesh programs on VK_EXT_mesh_shader

The game calls DrawMeshTasks 78,545 times before its title screen is up and nothing drew them
(they fell into a counter). Now the whole path exists; it has not run on a GPU yet, because
MoltenVK has no mesh shaders and the console was not available to this session.

**What the programs are** (SHADER_ISA.md "Mesh and task programs" has the encodings). Task and
mesh programs carry vertex- or tess-eval-type headers; the stage, workgroup size, payload size,
vertex / primitive limits and primitive type are in the NVN control section. They exchange data
through two instructions (0x123 load, 0x127 store) on a stage memory with regions for vertex and
per-primitive outputs, primitive index bytes, the primitive count and the task payload. Which
generic components a mesh writes per primitive is named by a second 0x80-byte header after its
code, found through the control section. The game uses DrawMeshTasks(first = 0, count = 1) only;
the indirect and 3D variants are counted and logged, not drawn.

**Translator.** Stages task (6) and mesh (7) join vertex, fragment and compute: 24 of the 24
programs of the game translate (lax; every reading is UNVERIFIED) and pass spirv-val for Vulkan
1.3. Modules are SPIR-V 1.4 with SPV_EXT_mesh_shader; the tool validates 1.4 modules for
Vulkan 1.3 and the rest as before. The cache format is unchanged (version 3): `mesh_info` takes
a reserved word, zero in older caches, and an older cache simply has no SPIR-V for these programs.

**Decisions.**
- *The program stays a function; `main` does what Vulkan needs around it.* NVIDIA's code writes
  outputs into stage memory in any order and the primitive count last; VK_EXT_mesh_shader wants
  SetMeshOutputsEXT first. So the stage memory is workgroup memory and main copies it out after a
  barrier. Costs shared memory (24,580 bytes for the largest mesh seen up to the title screen,
  256 vertices and 192 primitives; the specification's minimum for maxMeshSharedMemorySize is
  28,672) and a copy; a direct mapping would need the count before the writes.
- *Per-primitive outputs are linked at run time, not translated.* The header that names them is
  not part of the code the cache is keyed by, so the translator declares 16 scalar placeholders
  and runtime/mesh_link.c moves them to their (location, component) per pipeline and marks the
  fragment inputs PerPrimitiveEXT (a copy of the fragment module, raised to SPIR-V 1.4). The
  first version of this session guessed them from "fragment inputs the mesh does not write";
  the header replaced the guess. More than 16 per-primitive components, or system values there,
  are refused (the game's maximum is 13, generics only).
- *Counts are clamped.* A task launches at most one mesh workgroup per thread (true of every task
  of the game: the count is a POPC of a ballot), indices are clamped to the vertex limit, counts
  to the primitive limit, memory indices to their arrays: a wrong reading must not hang the GPU.
- *Workgroup size through the WorkgroupSize built-in*, as compute does: LocalSizeId needs the
  maintenance4 feature, which the runtime does not enable.
- *32-lane subgroups* are required for task and mesh stages where the device allows it (D-041).
  Where it does not, a workgroup of at most 32 threads still runs (its lanes are the same in a
  wider subgroup: UNVERIFIED); larger ones are refused.
- *One descriptor set for three stages*: mesh bindings as the vertex stage's, fragment + 128,
  task + 256, read from the bindings of NVN stages 7, 1 and 6. Task and mesh programs get the
  bound storage-buffer ranges in bank 0 (0x670 / 0x770 + 16 i: address, size), as compute
  programs do; the fragment stage keeps do_draw's zeros.
- *nvn_vk.c is shared with other sessions*, so the mesh path is one new section plus small hooks:
  `pipeline_for` became `pipeline_make(key, layout, mesh)` (the draw-state half is shared, the
  stages differ) and the descriptor writes are a copy of do_draw's rather than a refactoring of it.
  Folding the two together is worth doing once the path is known to work.
- *Switches for the console*: `nomesh.txt` / MKW_NO_MESH (extension not enabled: exactly the old
  behaviour), `skipmesh.txt` / MKW_SKIP_MESH (mesh cache entries, -1 all), MKW_MESH_LOG,
  MKW_MESH_PROBE, and on a device without mesh shaders MKW_MESH_DRYRUN, which links every program
  combination as a pipeline would and writes the modules out for spirv-val.

**Not done.** `first` other than 0 (refused, counted); indirect and 3D mesh draws; points and
lines; per-primitive system values (layer, viewport, culling); storage-buffer writes from task
and mesh stages are not followed by a memory barrier before later reads (inside a render pass);
rasterizer discard is still dropped for all draws (D-049).

### D-045, after the first console runs (2026-11-10): empty mesh workgroups

**What the console showed.** The device has mesh and task shaders (256 vertices, 256 primitives,
28,672 bytes shared, 16,384 payload) and the three program combinations of the loading scene draw
(8,871 mesh draws without a failure). When the title scene starts, the GPU stops for seconds
("Killing Shell UI since HP3D has timed out") and the next wait returns device-lost. Skipping the
eight mesh entries the title scene adds (skipmesh.txt) avoids it; skipping any proper subset the
lead tried does not, so at least two of them stop the GPU independently.

**What stops.** The kernel's dump at the hang (in the console log, before the kill) lists the
geometry engine, the shader exporter, primitive assembly and the graphics command processor as
busy, the scan converter and the compute command processor as idle. So it is the geometry stage
of a graphics job: not a compute dispatch, not a task shader (they run as compute), not fragment
load. The mesh modules of these draws have no loop except the two bounded copy loops of our own
`main` (checked in the linked modules), their task and fragment modules none: no shader of ours
can run long. The draws are quads splatted into the five layers of 128x128 arrays (wave
particles, 934, 170, 8 and 2 records in a traced Mac frame); their inputs are consistent with
our reading (record counts match the workgroup counts the game passes: 30 = ceil(934 / 32),
6 = ceil(170 / 32)).

**The likely cause** (UNVERIFIED until a console run confirms it): a mesh workgroup that outputs
**no primitive**. The task-less quad meshes test every record against the layer's rectangle and
their threads leave when it is outside; a workgroup none of whose 32 records is inside writes no
primitive count. Evaluated by hand on a Mac frame's dumped buffers for mesh 3468 (its test read
from its code; the comparison directions taken as a square-overlaps-rectangle test): of 30
workgroups 30, 30, 21, 21 and 11 are empty in layers 0 to 4, whose rectangles come out as 512,
1024, 2048, 4096 and 8192 units wide. The loading scene's meshes
are launched by tasks for things already found visible, or draw every record, so they (almost)
never come out empty. AMD's first NGG hardware hangs when a geometry-stage shader exports no
primitive; Mesa works around it on that hardware only ("GPU hang with 100% culling on GFX10": it
always exports one degenerate triangle), and the PS5's GPU is of that generation while its driver
presents it as a later one, for which the remedy is off (REFERENCES.md).

**The fix.** The translated mesh `main` never sets a primitive count of 0: an empty workgroup
outputs one degenerate triangle (indices 0, 0, 0, vertex 0 at (0, 0, 0, 1)), written by thread 0.
It costs nothing visible. The shader cache has to be rebuilt.

**Diagnostics added.** What every mesh draw is given (the first words of the uniform buffers its
task and mesh programs read, their storage buffers) is captured when the draw is replayed, as
D-049 does for dispatches: `meshlog.txt` prints it for the first draw of each program
combination, `MKW_FRAME_TRACE` for every mesh draw of a frame, executed or not, with the draw
state (`MKW_MESH_DUMP=<dir>` writes the buffers out; `MKW_FRAME_TRACE_N` traces several frames;
the trace lists the vertex, task and mesh stages' textures too), and D-043's failure report
prints it for the last mesh draw of each combination of a reported submit and for the draw its
marks name. (A first version of this branch had its own failure report for losses noticed
outside a submit's wait; D-043's report, merged since, covers that and replaced it.) The one
attributed failure of the first console runs named a submit without mesh draws, the one after
the wave draws: the loss was reported one wait late.

**Found on the way, not changed.** (1) The game passes DrawMeshTasks workgroup counts above 1
(6 and 30 here); `first` is still always 0. (2) **Render-target views are dropped**:
nvnCommandBufferSetRenderTargets' view arguments (layer of an array or cube) are not recorded, so
the five wave passes, and every other pass that renders into a layer (three-layer shadow maps,
cube arrays), all draw into layer 0, and a clear of one layer clears them all. Wrong pictures,
not a hang; it needs its own change in nvn.c / nvn_vk.c (target layer in OP_TARGETS, a view per
layer, clears of one layer). (3) The depth-stencil state word of the five task-fed wave draws
reads as 0x75b64548 on the Mac (tests off, so harmless here): that state object is probably not
the layout BindDepthStencilState assumes.

## D-046 (2026-11-09) Remaining shader blockers; shader interfaces follow the pipeline state; float rules

Third translator batch, plus the first places where a translated module is adjusted to the
pipeline it is used in. Corpus readings are UNVERIFIED (SHADER_ISA.md, "batch of D-046").

**Instructions** (lax, corpus of 10,765 programs: 10,621 -> 10,697 on its own; 10,721 merged
with D-045's task and mesh programs, where main alone has 10,645; all spirv-val valid, no program
lost against either): FSWZADD (op 0x022, the quad derivative step), ISETP.EX (high word of a 64-bit
compare), EXIT with a predicate operand (a second condition), TLD4 per-texel offsets (four gathers
with constant offsets), TLD.MS (bit 78: one sample of a multisampled texture; new reflection flag
`NVSH_TEXF_MULTISAMPLE`), TEX bit 79 (results as packed halves), IPA form 2 (attribute address
plus a uniform register), HSETP2 (op 0x034), op 0x19f (an atomic add on a storage image, by
analogy with RED; reflection flag `NVSH_TEXF_ATOMIC`, the image is declared R32ui and the runtime
skips the dispatch unless the bound texture is R32_UINT). The dataflows now take RET's successors to be the
instructions after the CALLs (the game calls as `MOV Rx, <return address>; CALL`), which let 7
compute programs trace their storage buffers.

**Integer vertex attributes: the module is retyped per pipeline, by the runtime.** The machine
code loads attributes as raw words (ALD) and the hardware fills them by the NVN attribute format:
floats for float, normalized and int-to-float formats, the integer itself for integer formats
(R8UI ... RGBA32I). The translator cannot know the format, so it keeps declaring `vec4` inputs
and bitcasting every load; for a pipeline whose attribute formats are integer ones the runtime
makes a variant of the vertex module with those inputs as `uvec4` / `ivec4`
(`gfx/shader/include/nvsh_vinput.h`, a fixed-size in-place patch relying on the exact shape the
translator emits; `runtime/nvn_vinput.c` caches variants by entry and masks). Rejected: giving
integer formats a float-compatible Vulkan format (the shader would get converted values, not the
words the code expects: the game's skinning shaders index bone matrices with them); deciding the
type in the translator from how the program uses the value (the same program is drawn with
different formats). Float inputs fed by integer formats are undefined in Vulkan whatever the
driver tolerates, so this matters on the PS5 as well as for MoltenVK's refusal.

**Inputs without a vertex attribute become the constant (0, 0, 0, 1), in the same variant.** The
larger class of refused pipelines on the Mac was not the type mismatch but "Vertex attribute ...
is missing from the vertex descriptor": the program reads a generic input at a location where
the NVN state enables no attribute (197 pipelines refused that way in the first 601 presents
of a Mac run, against 19 for the type mismatch). In Vulkan such a read is undefined (RADV gives
whatever the driver leaves there); on the console it is taken to be the disabled-attribute
constant (0, 0, 0, 1) (UNVERIFIED: the convention NVN shares with OpenGL, and the same default
the other port reports for unwritten outputs). The variant turns those inputs into Private
variables with that initialiser (`nvsh_vinput_defaults`, which changes the module's size; the
translator declares the pointer types and the constant it needs).

**What the other NVN 2 port's notes say about shader maths, checked against this translator and
corpus** (their findings are UNVERIFIED for this title; each line says what was checked):
- *Registers and predicates read before a write are 0*: already so (every register, uniform
  register and predicate is a Function variable with a zero / false initialiser, which covers
  every path). Local memory (LDL / STL) had no initialiser: now zero. Compute shared memory
  cannot be initialised in SPIR-V; left.
- *Integer bit patterns, NaN and infinity through float operations (AMD)*: registers are `uint`
  and integer instructions never bitcast, so the only integer-through-float path inside a module
  was FSEL (33,349 in 4,957 programs, 27,663 without any modifier: plain moves), which now selects
  raw words with sign-bit operations for negate / abs. Across stages, varyings and attributes
  stay `vec4` (the two stages are translated apart and must agree). Every module now declares
  `SignedZeroInfNanPreserve` for 32-bit floats; the runtime removes it where the device lacks
  `shaderSignedZeroInfNanPreserveFloat32` (`nvsh_float_controls.h`; `MKW_NO_FLOAT_PRESERVE`
  removes it everywhere). FMNMX was already NMin / NMax; saturate (bit 77, 108,753 in 8,343
  programs) was FClamp, undefined for NaN, and is now NMin(NMax(x, 0), 1).
- *Fragment outputs the shader never writes keep the target's value*: the translator already
  declares and stores only the targets and components the program header lists (1,871 of 7,022
  fragment programs list only some components of a target, 91 skip a target, 45 list none), but
  the pipeline's write mask came from the NVN state alone, so the rest received undefined data.
  The runtime now clears the write-mask bits the fragment shader does not write, from the
  reflection's output masks (no cache format change).
- *The provoking vertex is the last*: 532 of 7,022 fragment programs have flat inputs (1,485
  components). The runtime enables VK_EXT_provoking_vertex where the device has it and builds
  every pipeline with the last-vertex mode (`MKW_PROVOKING_FIRST` keeps Vulkan's default).
  MoltenVK does not have the extension, so on the Mac nothing changes and this is untested there.
- *Unwritten vertex outputs read (0, 0, 0, 1)*: generic vertex outputs now start with that
  value. An input the vertex shader does not declare at all is still undefined (not handled).

The shader cache format stays version 3; the cache must be rebuilt (`nvsh cache`) for any of the
translator changes, and every already translated program's module changes (execution mode,
FSEL, saturate, output initialisers).

Result on the Mac (MoltenVK, draws on, own cache, `MVK_CONFIG_LOG_LEVEL=1`; the run before is
main at 11f4b91 with its cache): refused graphics pipelines in the first 601 presents 216 (197
missing attribute, 19 type mismatch) -> 0, MoltenVK errors 281 (150 s, 721 presents) -> 0 (320 s,
601 presents: more draws execute, so frames take longer), draws skipped as untranslated at
present 601 42,106 -> 0, compute dispatches skipped as untranslated 253 -> 0. The loading
screen's still frames (presents 1, 121, 241) differ from before in about 1,600 of 3.7 million
pixels by at most 2 / 255, the same pixels in every run; with `MKW_NO_FLOAT_PRESERVE=1` they are
identical to before, so that difference is the float-controls mode alone (Metal compiles those
shaders without fast math) and every other change leaves the loading screen bit for bit. Later
frames differ between any two runs because the map scrolls with wall-clock time. At present 601
(black before) a sun flare is now drawn in the top right corner; whether it belongs there is not
known. Again after the merge with D-043 (frames in flight), 300 s each: main at 1e64d34 with its
cache 3,481 presents, 8,192 pipelines, 723 refused, 437,622 draws and 3,152 dispatches skipped as
untranslated; this branch with its own cache 1,681 presents, 3,328 pipelines, none refused, no
MoltenVK error, nothing skipped as untranslated (every draw now executes, so the Mac needs about
twice the time per present). MoltenVK
reports the float-controls property and has no VK_EXT_provoking_vertex, so the provoking-vertex
path is untested; nothing here has run on the PS5.
## D-047 (2026-11-10) Sound: a native audio renderer under the SDK's nn::audio, mixed on a host thread

What the game uses (logged runs to the title screen; every structure in docs/AUDIO.md): one
`IAudioRenderer` (48 kHz, 240-sample frames, 96 voices, 11 submixes, 16 effects, 96 splitters,
revision `REV?`), no audout. Voices are mono 48 kHz, DSP ADPCM for effects and for streamed music
(one 14,336-sample block per wave buffer) and PCM16 for four voices the game feeds continuously;
everything is routed through splitters into six-buffer submixes; two aux effects hand submixes to
the game's own processing and back; one I3DL2 reverb; one capture effect; one six-input device
sink. On the console the audio server turns that description into DSP commands every 5 ms. The
SDK's client code (which builds the description) stays, as with every other service (D-023).

Decisions:
- **The server side is native code** (`runtime/audio_renderer.c`): RequestUpdate only copies the
  parameters into the renderer's own state and returns the voice feedback (played samples, consumed
  wave buffers), pool and effect states and the frame count. **One host thread renders** a
  240-sample frame at a time: per voice decode (PCM16, DSP ADPCM with per-buffer contexts and
  loops; PCM8/32/float written but not exercised), four-point cubic sample-rate conversion, the
  two voice biquads, then into its splitter destinations (or its mix) with volumes ramped across
  the frame; mixes deepest-first, effects, then into their destinations; the final mix through the
  device sink to stereo. The renderer's system event is signalled after each frame, as the console
  does, so the game's sound thread runs at the device's pace. Game threads never mix.
- **Floats on the 16-bit scale** throughout (aux buffers exchange s32 on that scale with the game).
- **Aux and capture effects are real** (rings in the game's memory, with the DSP-side counters the
  SDK's own `WriteAuxBufferDsp` / `ReadAuxBufferDsp` keep), because the game's processing sits in
  the signal path of two submixes. **I3DL2 reverb, reverb, delay, limiter, compressor pass
  through** for now; the reverb submix only gets a few percent of each voice. Not done either:
  depop, voice drop, circular-buffer sinks.
- **The game is told the output is stereo** (as before). It still puts some sound in the rear
  buffers of the final mix, so six sink inputs are folded down with the Switch 1 default
  coefficients (UNVERIFIED for Switch 2).
- **Host output** (`host_audio_open` / `host_audio_output`, rt.h): the host says how many frames
  one call takes and blocks until the device took them; that paces the mixer. PS5: one
  `sceAudioOut` main port, 48 kHz 16-bit stereo, 256-frame grains (PS4 signatures and constants,
  the SDK has stubs but no headers: UNVERIFIED, every first call logged, and a guard keeps the
  mixer at real time if the calls fail or do not block). Mac: no device; the thread paces itself
  by the clock and `MKW_AUDIO_WAV=<file>` records the mix (CoreAudio playback was left out: the
  WAV is the evidence, and a headless run should not make noise). `MKW_NO_AUDIO=1` or
  `game/noaudio.txt` keeps the device closed without a rebuild; the renderer still runs, because
  the game waits on its voices' progress.
- **Known ground truth for later exactness**: the game's SDK contains the console's DSP code
  itself (`nn::audio::dsp::CommandListProcessor` and 150 more symbols: data sources, resampler,
  biquads, mix ramps, depop, every effect, the 6-to-2 down-mix, the true-peak limiter). The
  biquad's sign convention and the aux ring counters were taken from there; the resampler tables,
  reverbs and down-mix coefficients can be.

Result (Mac, no draws, 2026-11-10; details and method in docs/AUDIO.md, "Evidence"): the WAV of a
105-second run holds about 25 s of pitched material while the game loads, a short
loud vocal-like cue, then continuous music from two stream voices to the end. Judged from
spectrograms (partials, note onsets), spectral flatness (0.01-0.10; white noise 0.56), tuning (45%
of the strongest spectral peaks within 10 cents of equal temperament; noise 20%) and the absence
of seams at the 240-sample frame and 14,336-sample block boundaries; nobody has listened to it on
speakers yet. Levels are what the data says: the music peaks at -20 dBFS (UNVERIFIED that the
console is that quiet). The mixer costs 1-3.5% of one Mac core. Nothing has run on the PS5.

## D-048 (2026-11-09) Guest memory ends below 2^39 (the intermittent RomFS start-up crash)

About one Mac run in 4-10 stopped early with `romfs: short read ... into 0xd87a3d40` (EFAULT): the
IStorage::Read output buffer arrived without its high address bits. Horizon's address space is
39 bits, and the game's HIPC buffer descriptors (A/B/W and X: low word plus address bits 32..35
and 36..38; RomFS reads use a B descriptor) carry address bits 0..38 only. The runtime decodes
them correctly; the game's own code drops bit 39 and above when it builds them, so a buffer at
0x80d87a3d40 reached fsp-srv as 0xd87a3d40. Our guest range was sometimes above 2^39: the Mac's
host_reserve tried fixed hints and then took whatever `mmap` gave. On the Mac (arm64) the kernel
keeps 0x1000000000..0x7000000000 permanently reserved and ignores lower hints, so every hint
returned the lowest free 16 GiB at or above 0x7000000000, and libmalloc reserves ~24 GiB at a
random place in that window plus scattered 4 MiB regions: the range then often started at
0x72..0x7d00000000 and its upper part (stack and mapping regions, base + 13 GiB and up) crossed
2^39. Whether a run crashed depended on that base and on where the game's (randomly seeded)
allocations put the buffer.

Evidence: of 11 baseline runs the one that failed had its reservation at 0x7d36400000, the
highest (the others 0x7000000000..0x79be000000); with the base forced to 0x7d00000000, 1 of 3 runs
failed the same way; forced to 0x7fc0000000 (all but the code region above 2^39), 3 of 3 crash at
the first RomFS read (buffer 0x8003600a80 written at 0x3600a80). In fresh processes no 16 GiB gap
below 2^39 exists 15 times in 300 (mmap's placement matched an explicit first-fit search of the
VM map every time).

Decision: guest memory lies below `GUEST_ADDR_LIMIT` (2^39, rt.h) on every host, and mem_init
refuses a range ending above it, so the condition can no longer corrupt addresses silently. Mac:
one mmap at the hint 0x7000000000; when the range it returns does not fit, the process execs
itself again (`MKW_RESERVE_RESTARTS` counts, at most 8), which redraws libmalloc's placement.
PS5: the 0x8000000000 hint is dropped (hints 0x1000000000..0x6000000000), and a range the kernel
placed elsewhere that does not fit is given back with munmap (UNVERIFIED on the console; the
console has honoured 0x1000000000, HARDWARE.md, so the PS5 crash reported earlier, UNVERIFIED,
would have needed that hint refused). Unchanged: the memory map reports free space up to 2^47
above our range (Horizon would report it inaccessible above 2^39).

## D-049 (2026-11-09) The PS5 GPU loss was a full pool table; stencil values, blend colour; what the game's dropped calls are

**The GPU loss.** `vkWaitForFences` returned device-lost on the PS5 a few hundred frames in, always
in a submit with compute dispatches. Skipping entries by list (`skipcs.txt`) pointed at four
compute programs but never at one. The per-submit dispatch trace (below) showed the cause was not
a shader: the uniform buffers of compute entry 964 were "in no pool". nvn.c kept a list of memory
pools for GPU-to-CPU address translation with **4,096 slots that were never given back**; the game
creates and finalizes pools all the time, the PS5 run passed 4,096, and from then on buffers in
new pools were either unreadable or, through the "4 GiB lower" rule, read from an unrelated pool.
Entry 964 loops up to a count in its first uniform buffer (24 on the Mac); with another pool's
bytes there it loops for billions of iterations and indexes far outside its 48 KiB of shared
memory. The list is now a sorted array without a size limit, searched by bisection, and a
finalized pool leaves it. The Vulkan-side pool table (slots reused) went from 4,096 to 16,384 live
pools and says so when full.

**Diagnostics kept.** On a GPU failure the log lists the last dispatch of every compute entry of
the failing submit: group counts (indirect ones as the CPU sees them), workgroup and shared sizes,
the first four uniform buffers with their first words (taken from an UpdateUniformBuffer of the
same submit where there is one) and their pool, the storage buffers, and the entries the submit
did not run. `MKW_CS_TRACE=<entry>,...` logs the same for the first dispatches of chosen entries
without a failure (taken before the pipeline is made, so it works where the Mac cannot run them).

**What the game calls that the recorder dropped** (native call counts of a Mac run to the title
screen): DrawMeshTasks 78,545 (mesh shaders: D-045); SetBlendColor 331,037; SetDepthClamp and
SetPolygonOffsetClamp 322,432 each; Barrier 125,026; SetPrimitiveRestart 61,864;
ShadingRateImagePalette 56,780; SetStencilRef 33,200; SetStencilValueMask and SetStencilMask
17,542 each; BindMultisampleState 16,600; SetRasterizerDiscard, SetDepthBounds and
SetConservativeRasterEnable 15,658 each; WaitEvent 15,373; SetPointSize 10,229;
SetRenderEnableConditional 9,526 and SetRenderEnable 9,524; SetLineWidth 9,287;
PushGraphicsConstants 942. No deferred binds, Downsample, Resolve or texture-to-buffer copies.

- **Stencil reference, compare mask and write mask** (per face) and the **blend colour** are now
  recorded and set as dynamic state; before, the reference was always 0 and the blend colour
  (0, 0, 0, 0). Arguments as in NVN 1 (faces bit 0 front, bit 1 back; `const float rgba[4]`):
  UNVERIFIED for NVN 2.
- **Conditional rendering needs nothing yet**: every one of 7,325 calls in a run was mode 1 with
  the two 64-bit words holding 1 and 0, written by the CPU, so "draw when different" always draws.
  ReportCounter is only called with type 0 (13,257 times). Counted and logged; if a run ever shows
  another mode or equal words, it has to be implemented (the comparison happens when the command
  runs on the GPU). Mode numbering as in NVN 1: UNVERIFIED.
- Still dropped, in the order they are likely to matter: depth clamp and polygon offset clamp
  (pipeline state), rasterizer discard, depth bounds, PushGraphicsConstants (meaning unknown),
  multisample state, point size, line width.

## D-050 (2026-11-09) The PS5 commits the game's heap on first touch

With the GPU loss gone (D-049) the PS5 ran its 330 s, and the log showed the next limit:
`vkAllocateMemory` failed once ~2,020 images held ~2,065 MB, after which 745,853 draws sampled
the stand-in texture because their image "was not made". The PS5 gives one title 12,224 MiB of
direct memory for everything (HARDWARE.md). The game calls `svcSetHeapSize(0x1dae00000)`
(7,598 MiB) at start and the runtime committed and zeroed all of it at once; with modules, lifted
code, thread stacks and staging that left about 2 GiB for the GPU. On the Mac, where the kernel
hands pages out on first touch, the whole process (heap, modules, runtime) had touched about
4.3 GiB when it reached the title screen without draws (`vmmap --summary`: dirty + swapped).

Decision: on the PS5 the heap is registered as a lazy range (`host_commit_lazy`): direct memory is
allocated and mapped 2 MiB at a time by the fault handler when our own code first touches a page
(`on_crash` -> `lazy_fault`; a real fault is still reported: a second fault at the same address
with the memory present is not retried). The kernel does not fault on our behalf, it returns
EFAULT, and the GPU needs real pages, so memory is made real before it is handed over
(`host_touch`): file reads into guest buffers (`host_read_at`, the save-data read) and pool
imports (`vpool_import`). Other hosts keep their behaviour (`host_commit_lazy` = `host_commit`).
`MKW_EAGER_HEAP=1` or `game/eagerheap.txt` restores the old behaviour. The log says how much heap
has been touched every 512 MiB.

Not done: the alias region (MapPhysicalMemory) and code/data regions are still committed at once;
a texture memory budget (drop the top mip of large sampled textures when memory is short, BC1 for
ASTC without alpha) if the freed memory is still not enough.
EFAULT cases not covered would show as short reads or failed calls with guest buffers: none seen
in the first run (see STATE.md for the measured numbers).

## D-051 (2026-11-10) Sparse textures: ordinary images from the first mip level that fits, filled by the game's own copies

**What the game does** (all from its own calls, logged by `runtime/nvn_sparse.c`; Mac runs to the
title screen; the Switch 2 itself was not measured):

- *Which textures.* 30 live textures carry flag 0x20 at the title screen, about 150 more are
  made and finalized on the way (512x512 R8 / R16 / RG16 / RGTC1 with packaged layouts 0x304 and
  0x403): four `RGBA_ASTC_8x8_SRGB` and two `BPTC_UFLOAT` 8192x8192 arrays of 68 layers and 12
  levels (two sets of ASTC, BC6H, ASTC), `RGBA8SN` arrays of 2 layers (one 6144x6144, five
  3072x3072, four 1536x1536), `DEPTH16` arrays 512x512 x 101 and 256x256 x 401, four `RG16` and two
  `R16` 8192x8192, four `R8` 16384x16384, two `R8SN` 512x512. 21.6 GiB of virtual range in all.
- *Tile layout.* `nvnTextureGetSparseTileLayout` (about 110 calls a run) answers four ints: tiled levels,
  tile width, height and depth in texels, i.e. NVN 1's NVNtextureSparseTileLayout. A tile is one
  64 KiB block of the block-linear layout; the rule (sdk+0x59c2e0) is in docs/TEXTURES.md and
  `nvtex_desc_pick_sparse`. For every sparse texture the game made, our model gives the SDK's
  four values and the SDK's storage size (`model agrees` in the log; ASTC 8x8 512x512 with 5 tiled
  levels, BC6H 256x256 with 6, RGBA8 / RG16 128x128, R16 / D16 256x128, R8 256x256, BC4 512x256).
- *Pools and requests.* The textures sit in virtual pools (flags 0x2a1); `nvnMemoryPoolMapVirtual`
  (9,184 map and 81 unmap requests in 200 s) maps 64 KiB pages of physical pools (flags 0x18c:
  CPU-mapped, no direct GPU use). The 40-byte request is NVN 1's (pool, physical offset, virtual
  offset, size, then an int that is 256 in the requests logged, meaning UNVERIFIED): read that
  way, the pages mapped per level are exact tile counts of the model (256, 64 and 16 tiles a layer
  for levels 0 to 2 of the ASTC arrays, 1,024 / 256 / 64 for BC6H, and so on).
- *What is mapped.* At start-up: both depth arrays whole, layer 0 of every RGBA8SN array, levels
  3 and up (1024x1024 down) of all 68 layers of the six big arrays, and all levels of 5 layers of
  the second set; loading the title scene adds levels 0 to 2 of 4 layers of the first set and
  windows of the RG16 / R16 / R8 textures (64 tiles a level at most). At the title screen 34,075
  of 345,556 pages are mapped: 2.1 GiB of 21.6 GiB; per texture 7.4 to 9 % of the big arrays,
  3.5 % of RG16 8192x8192, 1.6 % of R8 16384x16384, 50 % of the RGBA8SN arrays, all of the depth
  arrays.
- *Where the texels come from.* **Not through the mapped pages.** Every mapped page read as zeros
  whenever it was looked at (when mapped, and again every few frames for 200 s), and none of the
  123,255 `nvnMemoryPoolFlushMappedRange` calls touched one. The data arrives on the GPU:
  `nvnCommandBufferCopyTextureToTexture`, 2,301 calls into the six big arrays before the title
  screen, one per mip level (the destination view's level) and layer (the region's z), from
  ordinary textures: first every level of a blank 8192x8192 texture into the layers, then each
  streamed texture's levels into the top-left corner of the matching levels (regions like 180x511
  into level 3). The depth arrays and the 6144x6144 RGBA8SN array are render targets. Nothing
  wrote the RG16 / R16 / R8 textures before the title screen (no copy, never a render target, no
  storage image binding reached): their pages hold zeros there.
- *How they are sampled.* The world's fragment programs (e.g. d6a0d46973020959) take the level of
  detail from `TMML` queries on 2D textures and sample the arrays with an explicit LOD and an
  integer layer; there is no indirection texture, a layer is one streamed texture. Most programs
  bind the arrays through 2D bindings (the translator's reflection): those sample layer 0 (see
  "open").

**Decision.** A sparse texture gets an ordinary Vulkan image that starts at the first mip level
whose whole chain fits a budget (128 MB an image, 1,536 MB for all; `MKW_SPARSE_BUDGET` /
`game/sparse.txt`), whole when it fits (as before D-051). The game's copies are replayed with
their level and layer, copies into left-out levels are dropped, and views and samplers are shifted
by the levels left out (explicit LODs through the sampler's bias). The page table is still
followed per texture (which tiles are mapped, and a look at the mapped pages: if the CPU ever
writes texels there, the tile or mip tail is uploaded, after a map, a flush or a slow sweep), but
up to the title screen that path uploads nothing. `MKW_NO_SPARSE=1` / `game/nosparse.txt`
restores the old behaviour (sparse textures over 128 MB are not made).

Why not the alternatives: (a) host sparse images: MoltenVK has none; the PS5's driver reports
sparse binding and 2D/3D residency (docs/hardware/vulkan-capdump.md), but whether binding works
there is UNVERIFIED and cannot be tried without the console, so nothing depends on it; `vk.c`
logs the features and the block sizes of the formats concerned for the next step. It would keep
full resolution near the camera at the memory of what is mapped (about 2.9 GB for the six
arrays at the title screen, 1.9 GB of it ASTC re-encoded as BC3) instead of 1/4 to 1/8 of the
resolution in 0.55 GB. (b) An atlas of mapped tiles needs an
indirection the game's shaders do not have. (c), chosen, degrades evenly and never allocates more
than the budget.

With frames in flight (D-043): the transparent-black fill of a new compressed image and any tile
upload are recorded into the current frame behind the image's creation, each from an upload
buffer of its own that is released when that frame completes (`vk_defer`; the GPU is waited for
when more than 64 MB of them are outstanding); the copies are part of the replay as before; the
images and their views, layer views included, are released by nvn_vk.c when their frame
completes. Nothing in the sparse path waits for the GPU otherwise.

Also changed, because the copies need it: `CopyTextureToTexture` honours the views' levels and
the regions' z as the layer for every texture (it copied level 0, layer 0 only), rounds
compressed regions to blocks, and texture views with a layer range get their own image views
(any number per image).

Result (Mac, 200 s runs to the title screen and beyond, 2,041 presents): the six arrays have
images (ASTC from level 2, 2048x2048, BC6H from level 3: 91 MB each; with ASTC as BC3, the PS5's
path, all from level 3: 91 MB each); 2,238 of the 2,301 copies are replayed, 63 belong to
left-out levels; the 512-texel level read back from the GPU shows the streamed texture atlases;
530,522 draws sample a sparse image; 71,923 draws still sample the stand-in, all of them the
RG16 8192x8192 textures whose console content at that point is zeros as far as the calls show.
Before (same build, `MKW_NO_SPARSE=1`): see STATE.md.

Open / UNVERIFIED: everything on the PS5 (the path is the same code; RADV's handling of
partial-block copy regions; memory); what later scenes do (CPU-written tiles, unmapping at scale,
the RG16 / R16 / R8 clip maps and the 6144x6144 RGBA8SN target, which need the texture whole:
341 to 384 MB each, so they keep the stand-in and their draws are skipped); programs that sample
the arrays through 2D bindings read layer 0 (translator: is the array bit of those TEX
instructions missed?); implicit-LOD samples of an image without its top levels come out sharper
than asked.

## D-052 (2026-11-10) Where the PS5's time goes: the sync lock; the pool list gets its own lock

First console numbers with D-043's counters, title screen: 120 presents took 57 s; 43.9 s of that
inside submits, 31.8 s of it recording (225 us per executed draw or dispatch, 141,151 of them),
0.2 s in vkQueueSubmit, 11 ms waiting for the GPU. The Mac records a draw in 13-18 us. So the
console is CPU-bound in our own replay, not GPU-bound.

The sampling profiler (`game/profile.txt`; every 2 ms the host pc of each thread holding a guest
core; addresses resolved offline against the linked ELF, which is loaded at 0x400000: the report
prints the address of `sched_profile_report` for that) gave, of 65,873 samples in 180 s: 47% in
`sync_svc` (36% in two 16-byte buckets that are the call sites of `host_sync_lock` in
WaitForAddress and SignalToAddress), 8% `host_log`, 4% `host_ticks_ns`, 3% `kobj_svc`, and
almost nothing in nvn_vk.c or the driver. Read: the game's threads queue for the runtime's one
sync lock, and the render thread, whose replay took the same lock for every pool lookup
(`nvn_gpu_cpu`, the 4 GiB rule's two `in_pool` calls: several per draw), spent its recording time
waiting in that queue, where the sampler does not see it as running.

Decision: the pool list in nvn.c has its own spin lock, held for a bisection or an append and
never across a call (`pools_lock`). The Vulkan-side pool creation is called outside it.

Open (measured next): how much of the 225 us this removes; the sync lock itself (one pthread
mutex for every arbitration, address wait, event, scheduler decision of ~100 threads) is the
next suspect for the game threads' own speed; `host_log` at 8% says logging on the console is
expensive (klog): periodic diagnostics should stay rare there.

## D-053 (2026-11-10) Push constants as constant banks 24-31; conditional rendering and counter reports in replay order

Found by reading the other Mario Kart World ports (REFERENCES.md, "Other Mario Kart World ports"),
after weeks of a black world behind the title logo.

- **PushGraphicsConstants** (`cmd, slot, offset, size, data`; bytes, at most 256, below 4 nothing;
  per kartnative's reading of sdk+0x5d34b0) is recorded as `OP_PUSH` and kept in the replay state as
  eight 256-byte blocks; a program's constant bank 24 + k reads block k (a shared constant block,
  `blk_get` kind 5). In our corpus exactly five programs read bank 24 (entries 445, 1088, 2720, 9599,
  10590: agl's SMAA, which at render scale 1.0 writes the scene into the final target); they read
  zeros before. Mac run: the game pushes {1/2048, 1/1152, 2048, 1152} into slot 0 (376 calls by
  present 961). The deferred form (data read at submit) is not implemented: MKW does not call it.
- **Conditional rendering**: `SetRenderEnableConditional(mode, addr)` and `SetRenderEnable(b)` are
  recorded (`OP_RCOND`) and evaluated when the replay reaches them, from the 64-bit words at addr and
  addr + 16 (mode 0 draws if equal, 1 if not equal: NVN1's numbering, which the driver's encoding of
  the compute and copy forms confirms in kartnative's notes); while off, draws, mesh draws and
  colour / depth clears are skipped. Unreadable words draw. `MKW_NO_RCOND=1` / `game/norcond.txt`
  draws everything, as before.
- **ReportCounter** with draws on is written at replay (`OP_REPORT`: {0, time}), not at record time:
  MKW clears its scene target under `RENDER_IF_NOT_EQUAL(rec)` and reports a timestamp into rec
  after each clear; a report written at record time made the conditions see it too early, and a
  command buffer submitted again never wrote it again. Without draws the old record-time write stays.
  The type MKW uses is 0x10 (TIMESTAMP_TOP); D-049's statistics masked it to 0.
- Mac run to present 961: 5,227 conditions evaluated, 2,052 switched drawing off (all of them before
  clears: no draw was skipped), and the title scene's sun flare appears for the first time (frame
  901). Console result: STATE.md.

## D-054 (2026-11-10) The port is rebased on mkw-recomp

The user chose to base the PS5 port on mkw-recomp (MIT; REFERENCES.md, "Other Mario Kart World
ports") after our own renderer regressed to a black scene: mkw-recomp is a static recompilation of
the same 1.0.0 binary that reaches races on RADV, the PS5's driver. It lives in `mkwr/` at upstream
`e3f3b99` with its licence files (`mkwr/UPSTREAM.md` lists every change we make to its files);
CLAUDE.md's rule on code from other projects now says this.

What carries over from our own work: the PS5 console loop and title packaging (`tools/ps5/`), the
host layer's console knowledge (direct memory, scePad, sceAudioOut, signals, the RADV display
swapchain), and the findings in DECISIONS / REFERENCES. Our lifter, runtime and translator stay in
the repository for reference until the new path runs, then go.

Measured before starting (2026-11-10):
- mkw-recomp's generator runs on our dump on the Mac: 864 MB of C in 2.4 min (main 183,406
  functions, sdk 46,255, subsdk0 7,141; 0 unsupported traps). Its shader extractor finds the same
  11,561 stages it reports.
- **The PS5 takes mkw-recomp's whole address layout** (vmprobe2): reservations held at once at the
  exact addresses: the module window at 0x7000000000 (72 MiB), its kernel (0x7010000000, 256 MiB)
  and host-function (0x7020000000) windows, a 14 GiB low block at 0x240000000, a 64 GiB alias region
  at 0x1000000000, then 40 more 1 GiB ranges. HARDWARE.md's "one 16 GiB reservation at a time" was a
  misreading (hints below 0x240000000 and around 0x600000000-0xf00000000 land elsewhere or fail).
- Vulkan: their code calls `vk*` directly; the PS5's RADV exports only `vk_icdGetInstanceProcAddr`,
  so the calls go through volk (MIT) set up from it.
- Their shader pipeline needs CUDA 12.8's `nvdisasm` (x86-64 Linux, fetched by `sm86/spec/spec.py`,
  never shipped), run here in an x86-64 container under emulation, and `glslc` (shaderc, Homebrew).

## D-055 (2026-11-10) mkw-recomp on the PS5: the platform layer, the build, the first runs

How the port of D-054 is put together (file by file in `mkwr/UPSTREAM.md`):
- **Platform layer** (`mkwr/runtime/platform/ps5*.c`), mkw-recomp's `platform.h` on the console:
  linux_sync.c's lock words with the futex replaced by condition variables hashed by address;
  threads, signal interruption (SIGUSR2) and the fiber switch from linux.c; every stack in direct
  memory. Memory: each range is a `sceKernelReserveVirtualRange` reservation at the exact address
  (hint without the fixed flag, answer checked, as vmprobe2 measured); direct memory is mapped in
  64 KiB units the first time a unit is touched (the fault handler backs the 2 MiB around a fault;
  `ps5_mem_touch` before the kernel or the GPU sees memory, since they get EFAULT or a GPU fault
  instead of a CPU fault); a backed unit stays backed (decommit zeroes it). The game's 4 KiB
  protections fold onto 16 KiB host pages: a host page takes the most permissive of its four, so a
  finer protection lets more through, never less. Every mapping keeps GPU read/write. No write
  watch (`plat_mem_written` says untracked) and no writes through the protection
  (`plat_mem_poke` fails: no read traps).
- **Console check first** (`titles/platprobe`, PPSA99205): lazy memory through the fault handler
  (16 MiB first touched in 2 ms), decommit/recommit zeroes, a write to a read-only page reaching the
  fault hook once, a 4 KiB protection leaving its 16 KiB neighbour writable, `pread` into lazy
  memory, 64 MiB of recursion on a 256 MiB lazy stack, 1000 fiber round trips, 100 of 100 signal
  stops (137 us each), 4 x 100,000 locked increments, a condition-variable wake: all pass. The
  title thread may run on CPUs 0x1fff (13 CPUs); 418 MiB of flexible memory free at start.
- **SDL**: input.c and audio_mixer.c keep their SDL3 calls; `platform/ps5/SDL3/SDL.h` declares
  the part they use and `ps5_sdl.c` implements it over libScePad (the DualSense reports its
  PlayStation labels, so the glyph code picks PS icons) and libSceAudioOut (48 kHz S16 grains,
  as D-047). The window is the TV through `VK_KHR_display` (`gfx_window_ps5.c`); no keyboard,
  mouse or start screen. Vulkan goes through volk from RADV's ICD entry point.
- **Build**: `mkwr/tools/build/build.py --target ps5` compiles on the Mac with the payload SDK's
  clang (the 864 MB of generated C in ~75 min at two jobs; zero failures) and writes the object
  list; `tools/ps5/build-mkwr.sh` links in the PS5 container with RADV, libc++ and zstd/xxHash/
  Opus/libvpx built for the console (`tools/ps5/deps-mkwr.sh`), and signs: a 244 MB eboot. Only
  one name clashed with the statically linked RADV (`vk_sync_finish`, renamed by a define).
  The title keeps PPSA99203, so `game/exefs` and `game/romfs.img` stay on the console:
  mkw-recomp's RomFS reads loose files, so it gained an image mode (the Switch RomFS tables give
  its index). Paths live in `/app0/game` (`plat_exe_path` says `/app0/game/mkw`); the log goes to
  klog with each line tagged `[mkw]`; `game/env.txt` sets settings before main.
- **Shaders**: mkw-recomp's SM86 spec built under x86-64 emulation came out corrupted: every
  9,989-byte piece of nvdisasm's text ends in a terminator byte that is 0 natively but 0x40 ('@',
  a byte of qemu's addresses) in 249 of 452 pieces, which `strings()` kept as stray '@'.
  `spec.py` now clears the last byte of every largest-size copy (a no-op on a native capture);
  the parser then reports only its one known self-repaired item. With that spec, 11,561 of 11,561
  programs translate to valid SPIR-V on the Mac (4 jobs, ~1 h), 340 MiB of .spv/.res.json.
- Console findings: `lstat` always fails in a title while `stat` works (the file layer falls
  back); `mkdir` over an existing folder gives EEXIST but the kind check needed `stat`; the C heap
  is the flexible memory (~270 MiB already used by the time the RomFS loads), so large host tables
  go to `plat_mem_alloc` (direct memory).
- First runs (no shaders): the guest address space, Vulkan 1.4 on RADV NAVI21, the 4K display
  swapchain, the three modules, `nnMain`, the RomFS image (205,781 files), the DualSense, audio
  output and the frame loop all run: 240 s without a crash at ~6 fps with nothing drawn.
- First frames (runs 6-17): with the shaders installed the game draws; the world-map loading screen
  comes out right at 1920x1080 (presents 100-300). Native mesh shaders again stop the GPU long
  enough that the console kills its Shell UI and suspends the title (D-045's NGG hang): task/mesh go
  through mkw-recomp's compute form (`MKW_MESH_COMPUTE=1`). Decommit now gives whole 64 KiB units
  back (their mapping replaced by a fixed reservation, the direct memory released; checked in
  platprobe) and zeroes partial ones in batches; GPU-imported pools are pinned (`ps5_mem_pin`) and
  only they are mapped for the GPU. A futex-stand-in guard keeps interruptions out of its bucket
  lock. The remaining wall is a mapping refusal (ENOMEM) at ~8-9 GiB allocated: STATE.md.
- The refusal's cause (runs 17-18): RADV's PS5 winsys maps each unbound piece of a sparse resource
  to one shared 2 MiB zero block (`radv_ps5_vrange_unbind`, in the PS5_Mesa source of the build
  container), and the game's sparse textures span >20 GiB of virtual range. A plain title maps all
  12 GiB in any pattern (platprobe: 64 KiB or 16 MiB pieces, 131,072 unmergeable mappings, two views
  each, GPU-visible), so the cap is on what those views add. `MKW_SPARSE_IMAGES=0` removes the
  refusals (run 18: 300 s, no crash; whole images then run the GPU heap out: 45 failed creations).

## D-056 (2026-11-11) From the loading screen to a race: memory limit, texture uploads, system call cost

- **The 32 GiB mapping limit.** A PS5 process may map at most 32 GiB in all (its RLIMIT_DATA; one block
  could be viewed 16,358 x 2 MiB). RADV's sparse resources view a zero block under every unbound piece, and
  MKW's sparse textures span >20 GiB, so mappings were refused past the loading screen. Big sparse images
  (short side >= 4096) now skip their top mip level on the PS5 (`MKW_SPARSE_SKIP`, vk_sparse.c and the
  level-translating paths; mkwr/UPSTREAM.md): their views shrink fourfold. Accepted cost: those textures
  are one level coarser, and shaders doing texel math on them see half the size (unverified on screen).
- **Textures re-uploaded every submit.** Without a write watch every bound texture counted as written at
  every submit and was deswizzled and ASTC-decoded again (56 G texels in minutes). Untracked texture
  storage is now hashed (XXH3) and uploaded only when it changed (`MKW_TEX_HASH`, default 1 on the PS5).
  A write watch by page protection was built (ps5_mem.c, platprobe passes 54 checks) but stays off: a
  write fault costs ~170 us on this console.
- **System calls cost ~22 us** on this console (getpid, clock_gettime, sched_yield alike; platprobe), likely
  the jailbreak's kernel patches (unverified). So: the clock reads the TSC (anchored to CLOCK_MONOTONIC);
  the futex is the kernel's `_umtx_op` WAIT_UINT_PRIVATE / WAKE_PRIVATE (the condition-variable emulation
  took 61% of the CPU); locks spin up to 30 us before sleeping; condition variables count their waiters and
  skip wakes with none; audio is paced by the clock; `MKW_ASYNC_PREEMPT=2` (no owner interruption every
  millisecond). A thread blocked in `_umtx_op` costs no CPU (platprobe).
- **Emulated thread-locals** (-femulated-tls) are allocated with malloc on first access: every thread-local
  a signal or fault handler reads is touched when the thread registers (the profiler's SIGPROF otherwise
  corrupted the heap: two runs crashed in a resource load).
- `lstat` fails in titles, `mkdir` answers oddly, dladdr finds nothing in titles (the stack report and the
  profiler take the title's text range from sceKernelQueryMemoryProtection), FTP cannot delete files the
  title wrote.

## D-057 (2026-11-11) The console's settings become defaults; the profiler stays off in normal runs

- The settings every good run used (MESH_COMPUTE=1, PIPE_PREBUILD=0, VRAM_HEADROOM=0, ASYNC_PREEMPT=2, FPS=30,
  SPARSE_MIB=1536, GPU_MEM_LIMIT=6144) are the PS5 build's defaults (`ps5_defaults` in ps5_sys.c, set with
  overwrite off after env.txt), so a title without env.txt runs the way we test it. A locked 30 fps: with auto
  the game flipped between 60 and 30 and ran in slow motion; at 30 it holds ~0.9x of game speed in races.
- The SIGPROF profiler (`MKW_PS5_PROF`) is for profiling runs only: the third early-menu crash in a resource
  relocation (run 39) again ran with it on. The stack report thread now logs the system-call cost, futex calls a
  second and the process's user/kernel CPU split, which is enough to watch the speed work without signals.
- Measured with it: ~22 us a system call in the game too; ~11 000 futex waits and wakes a second in a race.
  The remedy that needs no code (pausing kstuff while the title runs, an etaHEN setting) changes the console's
  persistent configuration, so it waits for the user's OK.

## D-058 (2026-11-11) Fewer wake system calls, fresh memory cleared before it is mapped, VS Race as the test

- **Kernel wakes** (helper work, kernel.c / kernel_cores.c / kernel_svc.c, mkwr/UPSTREAM.md): signals made under the
  kernel lock G go out after G is released (`MKW_KWAKE_DEFER`), a woken thread that gave its core up is queued for a
  core by its waker instead of waking to find none (`MKW_KWAKE_CORE`), and an event signal wakes only the
  WaitSynchronization waiters it satisfies (`MKW_KWAKE_SYNC`). On by default on the PS5 only. Futex calls in the
  menus fell from ~11 000 to ~6 500 a second; races still make ~12 000 (more threads at work).
- **The early-menu crash** (Relocate on NULL, 3 of ~25 runs): `back()` mapped fresh direct memory read-write at its
  place and cleared it afterwards, so another thread's writes into the same 2 MiB block in between were wiped (all
  three crashes: a resource header at +0x1f2000 of a block). Fresh memory is now cleared through a 2 MiB window and
  then mapped (`MKW_PS5_ZERO_WINDOW=0` restores the old way); the fault handler keeps errno.
- **Level skip only for the huge arrays**: `MKW_SPARSE_SKIP_MIB` (512): a single 8192x8192 texture the game draws into
  keeps its levels (no more dropped render targets). Keeping the 1450 MiB BC7 arrays whole too hits the mapping limit.
- **VS Race is the standard test**: Smart Steering is locked off in Time Trials; VS Race lets it on, so the scripted
  driver finishes laps among 23 CPU racers (heavier, closer to real play). It needs MKW_GPU_MEM_LIMIT=5120.
- **DualSense**: light bar by default (red), adaptive triggers only with MKW_PS5_TRIGGERS=1 (struct layout from
  memory of public reverse-engineered headers: UNVERIFIED).

## D-059 (2026-11-11) Resolution, the direct-memory and mapping budgets, the menu backdrop tint

- **The game renders at its own 2560x1440 by default on the PS5** (`MKW_RESOLUTION=1440` in ps5_defaults). The output
  patch took the window's 1080 lines before the 4K display was opened, so the game drew 1080p into a 3840x2160
  swapchain. 2160 holds full speed in Free Roam but leaves VS races and Knockout Tour short of direct memory.
- **Budgets measured** (MKW_PS5_STATS, MKW_PS5_MAP_PROBE): the guest backs 4.8-6.1 GiB, the GPU uses its whole budget
  (~4.5 GiB at MKW_GPU_MEM_LIMIT 5120), the title heap 0.5-0.7 GiB, all from the 12 GiB direct pool; Knockout Tour
  and the menus after it run it dry (a malloc fails). Mappings: 11.4 GiB of sparse images stay alive (eight
  4096x4096x68 arrays after the level skip and some 8192/16384 layers, each zero-mapped whole by RADV), leaving
  1.3-6 GiB of the 32 GiB. A 64 KiB fault granularity (MKW_PS5_FAULT_KB) saved ~300 MiB at twice the boot time: kept
  at 2 MiB. Fixing either budget for good needs RADV's sparse residency without zero views (unbound pages unmapped,
  which needs a GPU fault policy we cannot test unattended) or less guest memory.
- **Menu backdrop tint**: the blurred backdrop is drawn through 640x360 targets at +0x200/+0x400 addresses that RADV
  cannot bind into their pool memory (64 KiB alignment), so the R11G11B10F and RGBA8 descriptors of one storage get
  images of their own. Keeping them in step after each GPU write (`MKW_TEX_ALIAS_SYNC=1`) did not change the tint,
  so it stays off; the tint changed with MKW_PHYS_CHUNK=64 (raw sharing of compressed images). Whether the purple/teal
  look is the game's own styling is UNVERIFIED: it needs a Switch 2 capture of the mode-select menu.
- **The stack report and screenshots are diagnostics with a cost**: SIGUSR1 to every thread and a full-size PNG each
  cost ~25% of the speed for a moment; normal runs use MKW_PS5_STATS only.

## D-060 (2026-11-11) Defaults the settings menu can change; a smaller GPU budget for long sessions

- The PS5 defaults of keys the settings menu shows (FPS, RESOLUTION, ASYNC_PREEMPT, PIPE_PREBUILD) live in cfg.c's
  table (`PS5_OR`), not the environment: set through setenv they greyed out those menu rows and beat mkw.ini (review).
  Keys the menu does not show keep their PS5 defaults in ps5_sys.c. MKW_TEX_HASH=8 joined them (at 1 the title idled
  at 0.3-0.6x).
- MKW_GPU_MEM_LIMIT 4608 by default: the guest's memory grows through a long Free Roam session (6.5 GiB at ~17 min)
  and the shared 12 GiB direct pool ran dry with 5120. Accepted cost: more texture trims on heavy courses.
- Online Play and Wireless Play no longer stop the game (nn::socket initialization answered unavailable; every
  nn::err dialog dismissed).

## D-061 (2026-11-11) Fresh-profile harness, the zero-unit reclaimer, PS5 user names, no frame generation

- **Harness** (`tools/ps5/harness.sh`): each scripted run gets a new profile directory (`MKW_PROFILE_DIR`) and a new
  screenshot directory, because the game saves its menu cursors (scripts went astray) and FTP can neither overwrite
  nor delete what the title wrote. A fresh save has Smart Steering on and Auto-Accelerate off; the first boot plays an
  opening event (~35 s). Fresh profiles needed `plat_fs_link` to stop calling `link()`, which titles do not have.
- **Zero-unit reclaimer** (ps5_mem.c, `MKW_PS5_ZERO_RECLAIM`, default every 10 s below 1 GiB of free direct memory):
  a backed, unpinned, read-write 64 KiB unit that held only zeroes at two passes in a row is made read-only under
  back_lock, checked again and released; a thread touching it meanwhile waits in the fault handler and retries;
  file reads and writes retry once after EFAULT. Always on, it only churned (the game re-touches the units: 0.96x);
  under pressure it gave back 1.9 GiB in a Knockout Tour and the mode now lasts (run h4: three rallies, 12 min).
- **PS5 user**: the starting PS5 user's name is the game's nickname (sceUserServiceGetUserName; MKW only asks for one
  account and a nickname); pads follow the login order. The PS5 system keyboard (libSceImeDialog, loaded at first use)
  replaces the Switch one behind `MKW_PS5_IME=1`, off until seen working (its parameter layout is the PS4 one).
- **120 Hz / VRR**: the user wants rendered frames only (no frame generation). MKW's simulation steps at a fixed 60 Hz
  (present interval 1 or 2 ticks), so 120 distinct frames would need the game's physics stepped at 120 Hz; a 120 Hz
  output mode (param.json attribute3 0x80040 + `MKW_PS5_REFRESH=120`) only repeats frames, and VRR does not help a
  game that slows down when a frame is late.

## D-062 (2026-11-11) What limits 60 fps

- Sweep on one course at MKW_FPS=60 (logs/sweep60.txt): baseline 32-35 fps; MKW_PS5_CV_SPIN_US 150/400,
  MKW_SPIN_HANDOFF_US=300, the MKW_KWAKE_* switches off, MKW_GUEST_HOST_PRIO=1, MKW_CORE_NUM_GATE=1: all 32-38 fps;
  MKW_REPLAY_PAR=1: 37-39 fps (0.62x game speed); 720p with it: the same. The 60 fps profile (p60) has no host thread
  near a full core (replay 46%, its chunk threads 3 x 21%, guest_main 29%) and the guest threads 85% in system calls:
  a chain of hand-offs per frame, each a costly system call on this console. Pausing kstuff would tell how much of it
  is the jailbreak's tax; that change to etaHEN's config was refused by the session's safety check and waits for the
  user.

## D-063 (2026-11-11) Out-of-memory crashes in Grand Prix

- Grand Prix cups ran the 12 GiB pool to 0 MiB free: RADV then creates pipelines whose shader allocation failed
  (VK_SUCCESS, a NULL shader; binding it crashed in radv_get_vgt_shader_key), staging buffers of 54-89 MB were
  refused, and the GPU was lost once. Fixes: new pipelines are checked for a vertex, mesh or compute stage
  (`MKW_PIPE_CHECK`, PS5 default; a bad one is dropped, the draw skipped); `plat_mem_emergency()` runs a zero reclaim
  pass when an allocation fails with the pool short; uploads go through at most 32 MiB of staging, big levels in bands
  of block rows (`MKW_STAGING_MAX_MIB`); fresh backing reuses reclaimed holes (`MKW_PS5_HOLE_FILL`). Off by default:
  `MKW_PS5_SWAP` (cold texture storage written to a file and given back under pressure) and `MKW_ASTC_BC1_BIG`.

## D-064 (2026-11-11) Helpers' PS5 features

- DualSense (ps5_sdl.c): per-player light bar, two-motor vibration mode, gyro sign check (`MKW_PS5_GYRO_INVERT`),
  `MKW_PS5_TRIGGER_ACCEL=1` (R2 accelerate, L2 brake; off: the Switch layout stays), adaptive triggers only with it
  (layout UNVERIFIED), two-finger tap opens the port's menu, neutral input while the system owns the pad,
  reconnects, Cross/Circle swap when the system says Circle confirms.
- System (ps5_sysevent.c): the PS button / home screen / rest mode become the game's focus changes (the race pauses,
  audio fades, pending save commits finish), ON_RESUME after rest mode, language mapping completed, controller-applet
  wait for more pads (`MKW_PS5_PAD_WAIT`). Saves stay files (no libSceSaveData in the SDK stubs).
- Settings menu on the PS5: hold the touchpad 1 s (or Options + touchpad, or a two-finger tap); PS look; desktop-only
  rows hidden; DualSense rows added. Home-screen art (icon0, pic0/pic1, save icon) made from the user's dump at build
  time into $MKW_WORK_DIR/mkwr/art (tools/ps5/make-art.sh), never in the repo.
- Packaging (tools/ps5/make-pkg.sh, docs/PS5_PKG.md): a ShadowMountPlus exFAT image of the title (split: the big
  romfs and shaders stay in /data/mkw/game), with a packaged mode in ps5_sys.c. A real Sony .pkg needs LibProsperoPkg,
  debug package keys and Oodle: not on this machine, needs the user.

## D-065 (2026-11-11) Graphics findings

- The menu backdrop tint is R11G11B10F bits displayed through an RGBA8 image (a simulation reproduces both
  palettes). A finalized slot now follows only a live texture of its own format and size (`MKW_SLOT_FOLLOW`), which
  removed every such case from the log but not the tint (run i1): the cause is elsewhere, frame dump taken (d1).
- SMAA is a no-op: NVN2 PushGraphicsConstants is dropped, so the SMAA passes' texel metrics read zero.
- FSR 1 runs (2560x1440 to 3840x2160); its intermediates are now rgb10 (63 MiB instead of 127). 16x anisotropy by
  default on the PS5. No VK_KHR_fragment_shading_rate on this driver; checkerboard is not feasible through the
  translation layer; ray tracing would need effects the game does not have.
- 60 fps switches from the recording work, all off pending A/B: `MKW_SUBMIT_CATCHUP=prev` (a submit waits for the
  previous one, not itself), `MKW_DYN_DIFF`, `MKW_REC_SPIN_US`, `MKW_REPLAY_LAZY`, `MKW_SLOT_DONE`,
  `MKW_REPLAY_PAR_SENDER`.

## D-066 (2026-11-11) Audio, save data, submit catch-up, SMAA

- Audio: the game mixes 6 channels when told the device has 6; the PS5 opens an 8-channel float port (stereo
  fallback; the system downmixes), adaptive prefill up to 80 ms, latency trim above 60 ms, no system-call sleeps in
  the output thread, ramped volume steps (focus fades). Console run i2: 5.1 open, 0 late grains over 4 minutes.
- PS5 save data (libSceSaveData loaded at first use, Mount2/Mount3 layouts from reading shadPS4 and AnyPS5, GPL, no
  code copied) behind MKW_PS5_SAVEDATA, off until tried: it migrates by copying and leaves the old files alone.
- MKW_SUBMIT_CATCHUP=prev is the PS5 default: a submit waits for the previous one, so the game builds the next part
  while one is replayed: 42-44 fps at a 60 fps target (=0: 42-47; with MKW_DYN_DIFF: worse; with REPLAY_LAZY +
  SLOT_DONE + DYN_DIFF + TEX_HASH=32 the boot hung once: those stay off).
- SMAA: NVN2 PushGraphicsConstants now record an op whose bytes bind as constant bank 24 for later draws
  (MKW_PUSH_CONSTANTS, default on); the log shows SMAA's metrics 1/2560 1/1440 2560 1440.

## D-067 (2026-11-11) Swap file, depth write-out off, targeted dumps

- PS5 swap (`MKW_PS5_SWAP`, off): cold guest units are written to /data/mkw/swap.bin in 16 MiB batches, only while
  less than 1 GiB of the direct pool is free and at most 128 MiB a pass; no file I/O under the backing lock. Run sw1
  (Grand Prix cup 0): no crash through three races with 1.1 GiB paged out, but 0.65x: the console's /data writes
  ran at ~2 MiB/s and page-in at ~0.8 MiB/s. Without swap the same cup dies in race 4 at 0 free (gpe0). Being reworked.
- `MKW_DEPTH_EXPAND` (depth tiles written out after clears) is off by default: the backdrop tint it was meant to cure
  is not a depth-compression problem (`MKW_DEPTH_HTILE=0` left the tint as it was).
- `MKW_DUMP_PASSES=a-b,c,...` dumps only the listed passes of the dumped frame (dump d2: kart select, 162 files).

## D-068 (2026-11-11) DualSense pictures in the controller guide

- The pause menu's "how to drive" picture is a texture per controller style: romfs `Layout/GuideController_00..09`
  (1263x660 ASTC 4x4 sRGB, one level; 00/01 handheld, 02/03 Joy-Con grip, 04-07 one Joy-Con sideways with a wheel,
  08/09 Pro Controller; even: stick steering, odd: tilt). The PS5 port reports a Pro Controller, so 08/09 showed.
  No other controller pictures in the romfs textures: the manuals (ManualTechnic/FreeRun/Rule) are game scenes, the
  button prompts are the PicFont sheet (already redrawn, ui/glyphs/glyphs.c), KeyAssign has no textures.
- `tools/ps5/pad_art.py` (ours) draws a DualSense in the game's style from its own geometry (numpy signed distances,
  in mkwr's uv environment): grey gradient body with a 3.5 px black outline, darker centre, touchpad and light bars,
  PlayStation face symbols as plain outlines, no PS logo; L1/R1, the left stick and the A button in #F4B71F with 3 px
  callouts to white tags (75 % black border). Only colours and sizes were read off the game's picture, as numbers.
  Four pictures: stick or tilt steering x A on Cross or Circle. ASTC 4x4 by macOS ImageIO (`sips`; it writes rows
  bottom-up, so it is fed the picture flipped). Checked on the Mac with the runtime's own code: its deswizzle of
  GuideController_08 gives the hash the table expects, and its ASTC decoder reads our file upright (53 dB vs the PNG).
- Runtime (`ui/glyphs/pad_art.c`): the upload path hands it level 0 as linear blocks before any decode
  (vk_tex_upload.c); a 1263x660 4x4 texture whose FNV-1a matches 00-03/08/09 gets our blocks from
  `<exe dir>/padart/<kind>_<face>.astc` (game/padart/ in the title, put there by build-mkwr.sh; make-pkg.sh packs it).
  04-07 stay the game's. The face follows the button A is bound to (its label; before a pad is open, the console's
  enter button). Such textures skip the precomputed-BC7 shortcut (MKW_TEXPRE). `MKW_PS5_PAD_ART=0` turns it off
  (default on on the PS5, off elsewhere). The picture is chosen at upload: changing the enter button setting while
  the texture is loaded shows the old one until the game loads it again.
- Run pad1: the pause dialog showed our picture (GuideController_08, A on Cross). The game writes its labels ("Use
  item", "Drift", "Steer", "Accelerate") at fixed places beside the tags, so every tag now has the original's centre
  and outer size to the pixel (L/R [451,542)/[722,813) x [60,125), A circle 80 across at 965 or 1049, y 315; stick icon
  [256,337) x [277,355); tilt arrows [285,356) and [907,978) x [225,531)); the body is narrowed (x 0.95) to sit
  between them like the Pro Controller's, and the callouts leave the tags level as the game's, turning 45 degrees
  outside the body to reach the DualSense's lower stick and its face button.

## D-069 (2026-11-11) Upstream's translator fixes merged, shaders translated again

- Ten upstream commits after `e3f3b99` are in `mkwr/` (list in `mkwr/UPSTREAM.md`); `sm86/translate` is upstream's
  head but for the `"omap"` of the reflection. guillo1990's sparse-destroy fix was already in our base (`ddf45ba`).
- All 11 561 programs translate and pass spirv-val; 6 360 of the 11 587 `.spv` changed against the set on the
  console (2 724 fragment, 3 546 vertex, 68 compute, 11 mesh, 11 compute forms of task/mesh) and every fragment
  `.res.json` (the new `"omap"`). The old set stays in `$MKW_WORK_DIR/mkwr/spirv.prev` until the new one is seen
  working. 73 changed `.spv` kept their size: `upload-spirv.sh` skips those, their names are in
  `$MKW_WORK_DIR/mkwr/spirv-samesize.txt`.
- What the old shaders drew wrong in the title and menu frames (read from the GLSL of the programs in the menu
  dump, UNVERIFIED on the console): the 640x360 depth downsample wrote an intermediate value as depth (S4: the depth
  register follows four registers a colour target; 46 programs), and the passes after it sample that depth; the
  eight-target program that fills the 64x64 probe cube wrote targets 1 to 7 with shifted channels (S4, 117 programs
  in all); 4 590 programs multiplied without the .D2/.M2 scale (S1); 3 546 vertex programs now start their position
  at (0, 0, 0, 1). The programs that draw the menu backdrop itself (the layout
  shaders, the 640x360 blur) are unchanged, and the pass that fills the 960x540 RGBA8 capture is in no dump yet.
- `MKW_WMASK_OMAP` (ours, default on): components a fragment shader does not write are left out of the colour write
  mask. Upstream leaves them undefined; `MKW_WMASK_OMAP=0` is the A/B if a target loses content it had before.

## D-070 (2026-11-11) The first real play session: the crash was the direct pool run dry, the hitches were saves

Session play1 (the user, 11 min: menus, Free Roam, then a Grand Prix; by accident with the harness settings gl1:
MKW_GPU_MEM_LIMIT=3840, MKW_SHOTS every 1500 frames, an input script). Only `mkw.log` exists (no klog, so no
`platform:` lines); what follows is read from it, from runs gpe0 and h4 (klog) and from the binary. Nothing below
was run on the console yet: every fix is UNVERIFIED there.

- **The crash is the pool run dry** (D-063's failure, not a new bug). "access violation at host 42ce22 reading
  0x868b07c8e0": host 42ce22 is `thaw_fault` (memory.c:311) reading its `trapped[]` table, lazy memory of ours; run
  gpe0 died at the same instruction right after four "out of direct memory" lines. The guest was in
  `memcpy(0x33c3f6200, 0x1191401400, 0x555e00)` at main+0x1d2b54 (a resource copied into a fresh heap block, on a
  loading thread, 80 s after the first race of the cup ended); the copy reached unit 0x33c8e0000, the fault handler could not back it, passed
  the fault to the hooks, and the hook's own table faulted with nothing to back it either. Reclaimed zero units are
  not involved: the address is the table's, not a pointer the game read.
- **What the fault handler does now** (ps5_mem.c): a block that cannot be backed is retried as the one unit touched
  (a block is 32 units and stopped at the first that failed); then the thread waits up to `MKW_PS5_OOM_WAIT_MS`
  (3000) while the reclaimer runs passes at once and `plat_mem_short()` reads 2, at which the texture cache gives
  back released and idle textures at every present (`vk_texture_pressure`); at level 1 (under 256 MiB free in all at
  the reclaimer's census) released textures alone go, 32 MiB a present (they held 502 MiB in play1). A fault still
  not served is reported as "out of memory (the PS5's direct memory is used up...)" and is no longer passed to the
  hooks. This buys time and an honest message; the cure stays less memory (D-067's swap, or giving back what the
  game's own heaps hold free: its heaps are its own code in main, `nn::mem`/`nn::lmem` are barely imported).
  Whether freed GPU images reach the direct pool at once is UNVERIFIED.
- **Hitch 1, the pipeline cache save**: `vk_pipeline_autosave` wrote the whole cache every 20 s while new pipelines
  kept coming. In play1 a 0.3-1.9 s frame sits on 18 of the saves from the Grand Prix on (frames 5808, 6334, 6933,
  7529, 8118, 8702, ... 16653: 580-599 frames apart, the saves' log lines right before them); half of them stop the
  replay thread, half a thread of the game, one the present. Run h4 shows the same (3640-4923), run 95 (Free Roam,
  memory to spare) does not: which part stalls (the driver's cache lock while every object is copied, the buffer of
  the cache's size, the file) is not known, so the save now logs its size and three times. Fix: `MKW_PIPE_DELTA=1`
  (PS5 default, vk_pipe_delta.c): a pipeline is asked for from the main cache with
  FAIL_ON_PIPELINE_COMPILE_REQUIRED and compiled into a small delta cache only on a miss; a save appends the delta's
  data to `pipeline-cache.bin.delta`, merges it into the main cache and starts a new one; the next start merges the
  file's records, and writes the main file whole once the delta file passes 32 MiB (at that start, while the game
  loads). RADV answers the flag from the lookup alone and does not hash it (read in PS5_Mesa). It turns itself off
  when none of the first 256 creations is answered from a loaded cache. `MKW_PIPE_SAVE_S` sets the interval (20).
- **Hitch 2, reclaim passes on the replay thread**: `vk_mem_relieve` ran `plat_mem_emergency` at every GPU
  allocation that hit the budget; with under 512 MiB free each was a whole zero-reclaim pass on the thread that
  needed the image: 10 of gpe0's 32 logged ones took 410-746 ms (the others 15-105 ms). It now asks the reclaimer's
  thread (`plat_mem_relief`, at most a pass every 5 s); the staging path keeps its synchronous last resort.
- **Hitch 3, one pipeline worker**: a machine under 16 GB gets one worker, and the PS5 reports 12: 94 of 461
  waiting draws built their libraries themselves, and the first frame of the race spent 441 ms of its 964 in
  pipeline builds (some twenty draws, ~20 ms each, one after the other). PS5 defaults now `MKW_PIPE_WORKERS=3`
  with `MKW_PIPE_LOW_MAX=1` (new): one worker at most on optimised builds, whose memory was the reason for the
  single worker, two free for what draws wait for.
- **Not hitches**: the texture hash (0.5-0.7 s per 5 s report, ~4 ms a frame on the replay thread, steady;
  `MKW_TEX_HASH=16` is the A/B); `pool_fini` waits (80-260 a minute, ~25 ms each, not in the frame times). The test
  settings cost: screenshots ~0.5 s each (frames 2400 + 1500 k), and the 3840 MiB GPU budget 32+ trims of 7-99 ms.
  Left: ASTC bursts at scene loads (frame 2829: 525 ms; h4 5474: 773 ms) and `MKW_PIPE_PREBUILD` (23 549 records;
  not looked into beyond its size).
- The frame-time report now also says, for the frames over 50 ms of each minute, which part was the largest
  (pipeline build, astc, other texture upload, replay, fence/present wait, none of these): the worst five alone hid
  the other 20-48 a minute.
- Upstream 60961f0 (a false function start, "no function at guest pc") is another failure and is not merged here:
  it needs the game code generated and compiled again.

## D-071 (2026-11-11) Host frame step for 60 fps at full speed, mini-map switch (not console-tested)

- **Why the game slows at 60**: its frame object's update (main+0x3a9e28) stores an interval of 1 or 2 vsyncs a
  frame at [obj+0x214] and the game clock (main+0x33e6ae8) steps by it. `MKW_FPS=60` writes the mode word
  [obj+0x210] = 1, so every frame counts 1/60 s: 43 real frames a second are 0.72x (logs u60a-u60e: 0.62-0.78x).
  With mode 0 the game picks the interval itself, and the code (main+0x3a9ec8..0x3a9f68, read on our main.img) is a
  debt controller: acc [obj+0x218] += measured [obj+0x128] - interval; clamp +-4 vsyncs (float 1/15 at
  main+0x2973aec); interval = acc / vsync + 1 within 1..2 (vsync = tick frequency [main+0x33dcff0] x the float 1/60
  at main+0x2973a14); a flag [obj+0x224] gives 1 once. Its measure is the CPU time to the end of calc, raised to the
  last GPU timestamp (main+0x13e174), not the frame's real length. The mode word is written only at construction as
  far as the instruction scan shows (the game's value is 0 in every log).
- **`MKW_FRAME_STEP`** (cfg row, live, default 0 until a console run; only with `MKW_FPS=60`; game.c, through the
  existing vtable hook, no generated code): the mode word stays the game's 0 and only acc is written before the
  game's function. `1`: the host's debt (real time between the calls minus the steps handed out, capped at
  `MKW_FRAME_STEP_DEBT`=6 vsyncs, the rest of a stall dropped) picks the step, and acc is set so that the game's own
  division stores it (checked with a float32 model of the code for every case: bad 0). `game`: acc takes the whole
  frame's time [obj+0xe8] in place of the measure, which is Eglantine's patch of the load at main+0x3a9f0c without
  touching the code, and the game's controller decides. A mode the game fixes itself is left and held as it says.
  The present then holds every frame one vsync whatever interval the game set on the window (`frame_step_hold`,
  nvn_api_obj.c): a late frame goes out at once, as at `MKW_FPS=60` before. Model of 23 ms frames with a 150 ms
  hitch every 250: 42 fps at 0.992x (host) and 0.986x (game).
- Chosen between the two: the host's step is the default meaning of `1` because the cap and the clock are ours (the
  turbo, a pause) and the log says when the game stored something else; `game` is the cheaper to trust (the game's
  own code path on the console) and stays as the second switch. Both leave [obj+0x128] alone: other code may read it.
- Eglantine's third patch (the game's own wait for a second vblank when [obj+0x88] >= 2, `b.lo` at main+0x25ec5f8)
  is not needed if that field stays below 2, which 42-44 fps at `MKW_FPS=60` implies; the first frame-step line logs
  it, and `MKW_FRAME_STEP_VBLANKS=1` writes it back to 1 if it is ever 2.
- **`MKW_MINIMAP_3D=0`** (cfg row, live, Graphics tab; default 1, unchanged): patch set `minimap`, one site
  (main+0x523508 `str w8,[x19,#0x424]` -> `str wzr`), the mini-map's view kept flat. The generator was run again
  into a second folder: only `main_0055.c` (one line), `patches.h` and the manifest differ, so those three files were
  copied into `$MKW_WORK_DIR/mkwr/generated` and one chunk recompiled. A full `gen.py` run takes 82 s here and
  rewrites nothing else.
- Timestamp reports per submission segment (nxnative 3304d6a): not taken, see REFERENCES.md.
- UNVERIFIED on the console: everything above except the addresses. A/B: `tools/ps5/harness.sh fs0
  tools/ps5/race-vs-fresh.txt 420 MKW_FPS=60 MKW_REPLAY_PAR=1`, then `fs1` with `MKW_FRAME_STEP=1`, `fs2` with
  `MKW_FRAME_STEP=game`, `fs3` with `MKW_FRAME_STEP=1 MKW_MINIMAP_3D=0`; read `game: speed`, `game: frame step` and
  `frametime: 60 s` in logs/mkwr-fsN.txt.

## D-072 (2026-11-11) Run sh1: pieces written without waiting, the main pass skips again while a pipeline builds

Run sh1 (the D-070 build, a new shader set, so ~1 900 pipelines compiled in the run): `MKW_PIPE_DELTA` works on the
console (pieces of 0.2-3.8 MiB, 483-538 creations answered from the 46.5 MiB main cache, no turn-off).

- **The save was never on the replay or render thread**: it runs on the "pipe autosave" thread, the 512 ms "waiting
  for running builds" of its first version was that thread asleep, and the only lock a creation shares with it is
  the driver's on the main cache during the merge (0.0-0.8 ms). Taking the data and writing the file cost ~64 ms a
  MiB there (which of the two is not known: the line now has both). The save now does not wait at all: the delta is
  swapped and merged at once, and written when its last build has ended, at a later 500 ms tick; nothing a build adds
  late is lost to the file any more.
- **Why a new pipeline stopped the replay** (vk_exec_draw.c `prepare_draw`): a draw whose pipeline is pending is
  skipped only when its pass's targets were rendered in the previous frame; otherwise it counts as one-shot and waits
  up to 30 s for its two stage libraries and the fast link, and the fast link cannot exist before the libraries are
  compiled (5-35 ms each on a cold driver cache, 1.4-6.3 s for the largest). Our own `MKW_PIPE_SKIP_FRESH` (D-065)
  made the main scene pass one-shot in every frame of sh1: its 2560x1440 colour target had no record ("seen 0/0" in
  frames 873-1907) beside a depth buffer of the previous frame, so each new pipeline in it waited (frame 1349: 8
  draws, 180 ms; frame 330: one draw, 1.4 s). Whether that target is a new image each frame or loses its record to
  a collision in the direct-mapped table is not known; the new log line says which.
- **Fix** (`MKW_PIPE_SKIP_SHAPE`, default 1, vk_exec_rt.c): a pass is also known by its shape (colour formats,
  extents, levels, layers and the depth image). When the fresh rule would make a draw wait and a pass of the same
  shape ended in the previous frame, the draw is skipped until its pipeline is ready, as upstream does. The menu
  backdrop's capture has no such pass the frame before and still waits. Not changed: the first frame of a scene
  (no target of the previous frame at all) still waits for each of its pipelines one after the other; with a warm
  cache that is 1-2 ms a draw (play1: 350 waits, 1.8 ms on average), with new shaders seconds (sh1 frames 114, 187,
  2094). UNVERIFIED on the console.

## D-073 (2026-11-11) The controller guide's DualSense redrawn as vector art (previews; still off)

The user judged D-068's picture "absolutely horrible" and wants it accurate. The mechanism (D-068) is unchanged; the
drawing is new and `MKW_PS5_PAD_ART` stays off until the user has seen the previews.

- **Generator**: `tools/ps5/pad_art.swift` replaces `pad_art.py` (deleted). Core Graphics paths (cubic Beziers) drawn
  at 4x and averaged down in premultiplied space, then grain (sigma 2.1 on the greys, as the game's body has), straight
  alpha and the colours bled 6 px into the transparent pixels (the game's picture has them so; ImageIO keeps them in
  the PNG and in the ASTC blocks). `build-mkwr.sh` compiles it with the Mac's `swiftc` (6 s) and runs it (1 s) when it
  is newer than the pictures; ASTC 4x4 by `sips` as before, rows flipped (53.9 dB against the PNG, decoded by `sips`).
- **The DualSense**: a CFI-ZCT1 from the front in millimetres (160 x 106) at 3.2 px/mm, true proportions (D-068's was
  narrowed to 0.95), from knowledge of its shape, not from a photo or Sony's art (UNVERIFIED against a real pad by
  measurement): the shell's silhouette with grips that turn inwards, the touchpad across the top (66 mm, narrower at
  the bottom), the light bars as light slits beside it, the black centre piece under the touchpad around both sticks
  and down the inner faces of the grips, Create/Options as leaning pills, four separate d-pad keys pointing at the
  centre in a cross-shaped well, face buttons with the four symbols as line figures, sticks with rim and dish, the PS
  button as a plain round button (no logo), the mute button, the speaker holes, L1/R1 above the shoulders.
- **Look**: the game's, read off GuideController_08 as numbers: 3.3 px black silhouette, 1.5 px inner lines, 1.8 px
  button outlines, dark buttons (68 to 58) with symbols at 176, #F4B71F for the called-out controls (no outline on the
  lit face button and stick, a thin black symbol, as the game's A), 3 px callouts with hard edges, white tags with 4 px
  of black at 75 %. The body is light (210 to 142) over the near-black centre (66 to 40), as the game draws the Joy-Con
  grip two-tone: it reads at once as the white DualSense. The game's own grey (140 to 78) is `--body 140,78`; both are
  in the previews.
- **Tags** where the game's are, to the pixel (D-068's numbers), since the game writes its labels beside them: shoulder
  tags say L1/R1 (the pad's names; our own heavy letters as paths, no font), the face tag has a heavy cross or ring,
  the stick icon and the tilt arrows are redrawn. The face buttons' centre is on the A tag's row, so the callout to
  Circle is one level line as the game's; to Cross and to the left stick (which on a DualSense is below the d-pad the
  tag's row runs through) the callout turns 45 degrees once, the one departure from the game's straight lines.
- **Previews** (game-derived, outside the repository): `$MKW_WORK_DIR/mkwr/padart/v3-compare.png` (the game's 08/09
  beside the four pictures and the grey alternative) and `v3-ingame.png` (the pause dialog of run pad1 at 1440p with
  the old picture painted out and ours at the game's place and scale, 0.34 of the texture at 960 wide, estimated from
  the labels; the first run's own frame below it).
- The title is built with it (game/padart/). UNVERIFIED on the console. To judge it there: `MKW_PS5_PAD_ART=1`, pause a
  race.


## D-074 (2026-11-12) The guide's DualSense traced from an MIT drawing (v4 previews; still off)

The user rejected D-073's pad ("proportions arent right, its bad, use internet one and modify or something"). The
mechanism (D-068) and the look (D-073) stay; the shape now comes from an existing accurate drawing.

- **Source**: the DualSense skin of e7d/gamepad-viewer (MIT; URL, commit and sha256 in docs/REFERENCES.md, licence in
  `tools/ps5/LICENSE.gamepad-viewer`). Chosen over the Wikimedia Commons photos (perspective, skins, CC BY-SA) and
  over SVG Repo icons (too simplified): it is a flat front view with the parts as separate sprites placed by its CSS,
  so places and sizes read off exactly. It is PNG, not SVG, so it is traced. The download stays outside the repo
  (`$MKW_WORK_DIR/padart-src/gamepad-viewer-dualsense/`), is only read as data, and no pixel of it is in our pictures.
- **Tracing**: `tools/ps5/pad_trace.py` (ours; numpy from mkwr's uv environment) follows the outlines of the
  silhouette, the seam of the black centre piece, the touchpad, a bumper and a d-pad key on the anti-aliased coverage,
  makes them symmetric, fits cubic Beziers (0.3 px) and prints them in millimetres (silhouette = 160 mm) with the
  places of the sticks, face buttons, Create/Options, speaker holes and mute button from the sprites and template.css;
  the output goes between the TRACED markers of `pad_art.swift`. Rerunning it reproduces the tables in the file exactly.
- **Check**: our picture with nothing called out (`--bare`), scaled onto the reference: silhouette IoU 0.976, the
  black centre piece (|x| < 30 mm) 0.928, mean row-width difference 2.2 mm; touchpad, sticks, d-pad, face buttons,
  Create/Options and speaker holes lie on the reference's (`$MKW_WORK_DIR/mkwr/padart/v4-overlay.png`).
- **Look changes**: the game's dark buttons with light symbols on the light shell too (light buttons, as the white
  pad's own, read worse against the game's pictures; `--light-buttons` keeps them for comparison); small light
  arrows on the d-pad keys as the game's d-pad has. PS button plain (no logo). Callouts: L1/R1 and Circle are
  straight as the game's; Cross and the left stick sit below the tag row (the d-pad is on the row between the stick
  icon and the stick), so their callouts leave the tag level and turn 45 degrees once.
- **Previews** (game-derived, outside the repository): `$MKW_WORK_DIR/mkwr/padart/v4-compare.png`, `v4-ingame.png`,
  `v4-overlay.png`. `MKW_PS5_PAD_ART` stays off until the user approves them; UNVERIFIED on the console.

## D-075 (2026-11-12) Performance pass: texture hash backoff, GPU completion polling, GPU-budget trims, honest counters

Looked at from five angles (build flags, threads, the render path, memory, everything else) on logs fs0-fs3 (VS race,
MKW_FPS=60), d72a (Grand Prix, 30 fps), p60 (profile) and the code. Ranked by measured or argued gain:
- **Memory-pressure stalls on the replay thread (hitches at 30 fps)**: `vk_mem_relieve` (an image or staging buffer
  that finds its GPU heap at MKW_GPU_MEM_LIMIT: trim, send the open uploads, wait for the whole GPU) took 60-123 ms
  each, 17 times in fs3's race and at least 32 in d72a's Grand Prix (its log stopped at 32). Fix
  `MKW_GPU_TRIM_MIB` (PS5 256, else 0; vk_tex_evict.c): each present checks the capped heaps' allocated bytes; within
  256 MiB of the cap, released textures idle for 64 submissions go (32 MiB a present), within 64 MiB idle mirrored
  ones too, on the present thread, so the replay thread seldom meets a full heap. The OOM line now carries a count.
- **Texture hashing on the replay thread (~4 ms of a 60 fps frame)**: 8.5-10 GiB per 5 s hashed in 0.7-0.8 s, done
  before the first chunk of MKW_REPLAY_PAR (serial), for storage that was unchanged in 99.9% of hashes (fs3).
  Fix `MKW_TEX_HASH_MAX` (PS5 64, else = MKW_TEX_HASH, i.e. off) and `MKW_TEX_HASH_MS` (250): an unchanged texture
  is hashed at every n, 2n, 4n ... up to every 64th check, but at least every 250 ms once n checks passed; a change
  resets it. A CPU write to a long-unchanged texture can show ~250 ms late (WriteTexels still uploads at once).
- **GPU completion latency**: RADV's PS5 winsys waits by spinning 1.5 ms and then sleeping 1 ms at a time
  (radv_ps5_winsys.c `radv_ps5_queue_wait_seq`), and the fence waiter then sleeps on a condition variable (futex
  wake ~22 us, blocking wait ~70 us here). With MKW_SUBMIT_CATCHUP=prev each of the ~8 submits a frame waits for the
  GPU of the one before. Fix `MKW_GPU_POLL_US` (PS5 200, else 0 = vkWaitSemaphores): the completion thread polls the
  timeline itself (vkGetSemaphoreCounterValue, no system call), spinning while a thread waits in fence_wait,
  sleeping 200 us between polls otherwise; a 5 s stall goes back to vkWaitSemaphores (lost-device report). And
  `MKW_GPU_SPIN_US` (PS5 2000, else 0): fence_wait spins on the done value before it sleeps (order unchanged: done
  moves after the value's side effects). New line `vk: GPU fence waits a second` (count, mean wait, spun/slept).
- **The profile misled**: p60's "guest threads 88% in system calls" came from the sampler's weighting: a sample weighs
  the thread's CPU time since its previous sample, and a thread that ran and then blocked is sampled asleep in the
  futex, so the CPU it used elsewhere was charged to the futex call. Samples in a system library of a thread that used
  less than half the wall time since its previous sample are now keyed apart (`asleep@`, prof+ `b`; tools/ps5/prof.py
  lists them separately). Re-profile before trusting "CPU in system calls"; the real split is unknown.
- **Build flags: not the obvious miss.** The generated code is `-O1 -march=x86-64-v3` (AVX2, which Zen 2 has; the
  memory ops are plain loads/stores, flags local, no per-access checks); runtime `-O2`. -O2 for the lifted code would
  cost a ~25 min rebuild for an unknown share: the lifted code's share of the CPU is not known until the corrected
  profile. Not changed. xxHash is built with AVX2; the hash runs at ~12 GiB/s (memory-bound).
- **Not problems**: logging (~250 KB in 7 min, one sceKernelDebugOutText per line); clock reads (already the TSC);
  the log of the 60 s stats. The kernel's wakes (16-17 k futex waits and wakes a second, 31 k voluntary switches a
  second, now printed as rates) stay the main suspect for 60 fps, as a chain of hand-offs, not as CPU: no thread is
  near a full core. Run crit1 (MKW_CRIT with tools/run/crit_path.py) is the measurement that names the chain.
- Counters added: `frametime: mean per frame` (replay, pipeline, texture, astc, fence, drain, pacing per average
  frame, not just the worst ones); `platform: runtime yields/sleeps a second`, nanosleep 100 us / 1 ms and
  sched_yield real cost; voluntary/involuntary switches a second; `vk: texture hash ... checks left to the backoff`.
- **Run crit1** (MKW_CRIT frames 5000-5300 of a VS race at MKW_FPS=60, MKW_REPLAY_PAR=1, MKW_FRAME_STEP=1, the build
  before these changes; tools/run/crit_path.py): mean interval 28.4 ms, of which on the critical path 16.8 ms are
  host calls, 9.6 ms guest code running, 1.0 ms waiting for a virtual core and 0.8 ms wake latency. So the kernel's
  wake storm is NOT what limits 60 fps. The host time is one call: `nvnQueueSubmitCommands` on the game's four
  render workers (0x105e-0x1061), ~8 ms a call, ~16 ms a frame on the path: MKW_SUBMIT_CATCHUP=prev waiting for the
  replay and GPU of the submit before. The present thread adds 3.2 ms (QueuePresentTexture 1.6, its own wait 1.7). The
  frame is therefore paced by the replay (+ GPU) of the previous submit: replay speed is the lever (the hash backoff
  takes ~4 ms of it; the texture checks also run under the texture lock that the chunk threads share). Earlier
  catch-up=0 gave the same fps (D-066): the replay is the slowest stage either way.
- Diagnostic fix: `kern_core_away` set the host call's site (wobj) after recording the state change, so MKW_CRIT's
  host intervals carried the previous wait's object; the site is now set first.
- UNVERIFIED on the console: all of the above. A/B runs in the hand-over (pf0 baseline with the three switches off,
  pf1 all on, at 60 and 30 fps).

## D-076 (2026-11-12) Local multiplayer on the PS5: the controller applet waits, fake pads, DUALSHOCK 4 routes

- **What blocked co-op** (play session 1, `logs/play1/mkw.log`): Multiplayer works through
  `nn::hid::ShowControllerSupport` with exactly the player count chosen ("asks for 2-2 players"). Our applet answered
  at once with the players that already had a pad; with one DualSense that was "0 players", which the game takes as the
  applet closed: back to the title menu, so Multiplayer looked disabled. The wait for more pads existed
  (`MKW_PS5_PAD_WAIT`, D-064) but was off by default. On the PS5 a second controller is a second user's pad: the
  system asks "who is using this controller" when it is turned on (a user or a guest), and ps5_sdl.c opens that user's
  pad within a second (login order = player order). Nothing else was missing: npad ids 0-7, style sets, states and
  vibration per player were already there (ov_input.c, input.c players 2-8).
- **The applet now waits like the Switch's** (ov_input.c): `MKW_PAD_WAIT` seconds (PS5 default 300, elsewhere 0;
  `MKW_PS5_PAD_WAIT` is still read), until enough controllers are there or player 1 presses B (back). Meanwhile the
  game reads no input (input_block), a banner shows who has joined (menu_banner: a centred ImGui panel drawn on each
  present; UNVERIFIED whether the game keeps presenting while its thread waits in the applet) and the PS5 shows a
  system notification (`sceKernelSendNotificationRequest`, as payloads send it; UNVERIFIED that a title may;
  `MKW_PS5_NOTIFY=0` off). The players' PS5 user names are logged ("hid: player N is the PS5 user ...") and shown in
  the banner.
- **Fake pads** (input.c, ps5_sdl.c): `MKW_PAD_FAKE=N` (the old `MKW_VIRTUAL_PADS` too) adds N virtual pads, players
  2.. (never player 1, so they add players even with no DualSense on). The PS5's SDL shim had no virtual pads (and
  input.c stopped the game when one could not be attached): now slots 4-7 after the four users' slots. Script lines
  `p2 ...` or `P2: ...` press for player 2; `MKW_INPUT_SCRIPT2..4` are whole scripts for players 2-4;
  `MKW_PAD_FAKE_MIRROR=1` copies player 1's pad and script presses to the virtual pads. `tools/ps5/race-mp2.txt`:
  Multiplayer, 2 players, Grand Prix, from a fresh profile (the screens after the applet are guessed: UNVERIFIED).
- **DUALSHOCK 4** (`MKW_PS5_DS4`, off by default, everything UNVERIFIED; ps5_ds4.c): Sony's line is that the DS4
  works with PS4 games only; no param.json bit or pad call that lifts this is documented (psdevwiki's param.json page
  lists none for controllers; web searches found no homebrew that does it). Two routes: `usb` reads a DS4 on a USB
  cable as a raw HID device through libSceUsbd (loaded at run time, libusb-like calls as OpenOrbis gives them; report
  1 converted to the ScePadData layout the rest already reads; rumble and light bar through output report 5); whether
  the system lets a title claim the pad's HID interface is the open question, the `ds4:` lines say. `pad` logs what
  scePad says about a user's pad that never reads connected (controller information, scePadOpenExt types 0 and 2) and
  takes a handle from scePadOpenExt that reads connected. `MKW_PS5_DS4=1` both. Bluetooth DS4 through a payload
  (etaHEN plugin feeding scePadVirtualDevice*) is a later option if both fail.
- Not done: the other players' names in the game (the game asks the account service for one user only; local
  players 2-4 are not accounts in our account service), account icons (follow-up: sceUserService has no icon call in
  the stubs; the avatar would come from the profile cache files).

## D-077 (2026-11-12) Packed store for idle guest memory (`MKW_PS5_CRAM`, off until a console run)

- The problem: a Grand Prix runs the 12 GiB direct pool dry in race 4 (d70a "out of memory"; d72a "nvn: command copy
  allocation" with the title heap at 782 MiB and 690 libc fallbacks; gpe0). Guest memory grows to 6.1-6.3 GiB beside
  the GPU budget (4608 MiB) and the title heap. Measured dead ends: the swap file (D-067: ~1.5 MiB/s writes under
  load, 0.42x), a 3840 MiB GPU budget (survives, 0.70x from texture trims), the zero-unit reclaimer alone.
- `MKW_PS5_CRAM=1`: the swap's machinery (cold units, stamps, faults, page_in's windows, no I/O under back_lock) with
  memory in place of the file. A unit is packed with zstd (level 1) into 4 KiB slots of 64 KiB chunks of direct
  memory, at most 12 slots (48 KiB) or it is marked "does not pack" until written; its backing is released and a
  touch unpacks it: page_in through a private window with no lock held, or the fault block's fill under the lock.
  The fault handler unpacks with zstd contexts made at the start in memory backed then (one per window plus one for
  the lock holder): no allocation, no lock but back_lock. Each stored unit carries its hash (XXH3), checked on load.
- What is packed: the texture cache's cold storage (as D-064) and **idle memory**: every pass hashes each backed
  read-write guest unit; one unchanged for `MKW_PS5_CRAM_IDLE_S` (60) is write-protected and made cold by the
  reclaimer (a write faults and opens it, as for textures), then packed in the same pass. A unit that comes back needs
  twice the quiet time (five returns: never again); the memory chosen a pass halves when more than a quarter came back
  within the period and doubles under a sixteenth (4 MiB to `MKW_PS5_SWAP_PASS_MIB`). From twice the reclaimer's mark
  down a pass only hashes, so idle memory is known when memory gets short. Packing only while less than
  `MKW_PS5_SWAP_BELOW_MIB` (1024) is free.
- Never packed: units the GPU imported (ps5_mem_pin: the only guest memory mapped for the GPU, gpu_of), watched
  units, untracked memory (our stacks, tables, the title heap). EglantinePS5 (REFERENCES) saw GPU reads corrupted
  until GPU-reachable slots were skipped; here the GPU cannot reach a packed unit at all, and a pin pages it in first.
  The kernel answers EFAULT instead of faulting: ps5_fs.c touches and retries (ps5_mem_touch pages in and opens);
  a kernel futex wait (_umtx_op) on a word in a packed unit returns EFAULT, a spurious wake for its callers (the lock
  code loops; UNVERIFIED for every caller).
- The store's search for room is bounded (the chunk used last, 128 chunks from a moving cursor, a list of the empty
  chunks, then the lowest unbacked chunk), so a 2 GiB store does not hold back_lock for a scan of 32 768 chunks.
- Fixed beside it: decommit pages in and opens a partly decommitted end unit under one lock hold (a pass between
  could pack it again and the clear would miss it).
- `platform: mem:` every `MKW_PS5_MEM_LINE` seconds (30; 0 off; also without the store): the pool's free memory and
  largest block, guest memory backed (GPU-imported part), packed units and what they take (ratio, store size,
  page-ins a second), our lazy memory, the title heap, RADV's live buffers (radv_ps5_allocated_bytes, weak), the rest.
  With the store, `platform: cram:` and `platform: cram, more:` after each pass that changed something.
- Host test `tests/ps5_mem/run.sh [plain|asan|tsan] [seconds] [small]`: ps5_mem.c built for the Mac over a model of
  the console's memory calls (a file as direct memory, poisoned on release, junk when fresh; 16 KiB pages as here);
  4 workers own pages of a 192 MiB guest range (read, write, kernel pread/pwrite with the EFAULT retry, decommit),
  2 readers and the texture cache's calls on shared read-only textures, a GPU pin over packed units, passes every
  20 ms beside the module's own thread, invariants of the maps and the store under back_lock. 20 s runs: ~9 700 units
  packed and paged in, 0 errors plain, under ASan+UBSan, under TSan (suppressions in tsan.supp: the maps' lock-free
  hint reads by design, the log counters); a 4 MiB store that runs full passes too. Mutations it catches: no stamp
  check at commit, no unpack in page_in, the kernel's touch not opening cold units. UNVERIFIED on the console: the
  pack and unpack speed, the ratio of real guest memory (EglantinePS5 reports ~27 % with LZ4), whether idle memory is
  enough, the extra CPU of hashing (~6 GiB a pass, ~0.4 s of the reclaimer's thread, estimated).
- Console runs (title built 2026-11-12): cr0 `tools/ps5/harness.sh cr0 <gp-cup0 script> 1300 MKW_UNLOCK_ALL=1`
  (baseline with the memory line), cr1 the same with `MKW_PS5_CRAM=1`. Read `platform: mem:`, `platform: cram`,
  `zero reclaim ... packed`, `out of direct memory`, the speed lines.
- **Runs cr1, cr2 (2026-11-12): the boot stopped at a course load** (SequenceSetup, frame 157/161) with nothing
  packed. Not the store: a lock cycle in the graphics code that the store's texture calls (on with it) made happen
  every time. cr2's stack report (symbols from a near build, offsets shifted): the replay held the queue lock and
  waited for the sparse lock (vk_sync.c -> vk_sparse_order with binds), nvnSyncWait's write-back held the upload lock
  and waited for the queue lock (vk_upload_flush), the present thread waited for the queue lock, and a guest thread in
  texture creation waited for the upload lock (slot_get takes it under the sparse lock). Order sparse -> upload ->
  queue now everywhere: vk_sync.c takes the sparse lock (vk_sparse_lock) before the queue lock around vk_sparse_order,
  which no longer locks itself. `MKW_PS5_CRAM_TEX=0` leaves the texture cache's cold calls off under the store (idle
  memory is still packed). Runs to make: cr3 (`MKW_PS5_CRAM=1`), and a run without it to check the order change.
- **Runs cr3, gq4-gq7 (2026-11-12, with the lock fix): the store carries a Grand Prix.** cr3 (cup 0): four races,
  results and a second cup's first race, 0.948x mean (Grand Prix runs without it: d70a 0.977, d72a 0.899), 1207 MiB
  packed into 275 MiB, 57 185 loads (longest 10.4 ms), 0 bad loads; gq5 0.967, gq6 four races, gq4 0.897 over two;
  gq7 (cup 7) died in race 4 only on the diagnostic screenshot's 33 MB malloc (now not fatal in boot.c).
  - Why a 33 MB malloc failed with "free >601 (largest 288)": `free >N` is a lower bound (the census stops after 512
    blocks: the pool is in many small pieces, the 64 KiB holes left by the zero reclaimer and the store), and the
    largest block was measured up to 30 s before; meanwhile the GPU took large blocks (12 "out of memory for an
    image" trims, 22-41 MB each). The title heap (the SDK's dlmalloc) grows by one contiguous direct allocation per
    segment and its fallback, libc's heap in flexible memory (~177 MiB free), cannot serve 33 MB. The heap has no
    out-of-memory hook we could tie to the packer (ps5platform/heap.h), unlike the guest's faults (MKW_PS5_OOM_WAIT_MS).
    The holes serve only guest units and store chunks (hole filling), never a GPU image or a heap segment.
  - "did not pack": cold units whose zstd output exceeds 48 KiB, ~470 MiB at a time in gq7, almost all texture
    storage the texture cache made cold: the game's ASTC/BC data, already compressed. They cannot be dropped and read
    again (nothing records which file and offset filled a guest unit). "MiB did not pack" in the cram line counts
    attempts since the start, not memory.
  - The memory chosen as idle stayed at the 4 MiB floor a pass (more than a quarter came back each period); most of
    what is packed is cold texture storage. Page-ins 50-80 a second at ~0.13 ms of unpacking each (1794 ms for 13 794
    loads in gq7) plus a fault each: ~1-2 % of a core, and the races ran at the speed of runs without the store; the
    churn comes mostly from textures read again (uploads after GPU trims evict images).
  - GPU driver 4.4-4.7 GiB (radv_ps5_allocated_bytes: VMA blocks plus RADV's descriptor, command and shader memory)
    against MKW_GPU_MEM_LIMIT 4608 (the VMA heaps): the budget is full in race 4.
  - Default: **`MKW_PS5_CRAM=1` on the console** (ps5_sys.c ps5_defaults; `MKW_PS5_CRAM=0` off). It does nothing until
    the largest free block is under 2 GiB (hashing only) and packs only while the pool is short, so runs with memory
    to spare are unchanged except the texture cache's cold calls. Packing starts at 1536 MiB of total free memory with
    the store (`MKW_PS5_SWAP_BELOW_MIB`, was 1024), to keep more of the pool free when race 4 comes. Built 2026-11-12,
    not yet run with these defaults: runs cr4 (Grand Prix), ko1 (Knockout Tour), fr1 (Free Roam 25 min) in STATE.
- PS5_Mesa update (not done): upstream `0f86253f674` is 22 commits past our pinned `7b59ef27c1b` (REFERENCES: memory
  fixes `53cc83ff82b`, `249fe49d2d8`, `f5610fe2709`). Steps: fetch it in `$PS5_MESA_DIR` (two local commits sit on
  top of our pin there, Zink and the broker overlay: check they are not needed for RADV), set `mesa_revision` in
  PS5_Vulkan's `tools/build-radv.sh`, copy the fork into the volume again (container-setup.sh's first docker run),
  `bash tools/build-radv.sh release` in the container (incremental: only changed files recompile), then
  `tools/ps5/build-mkwr.sh --link-only` and a console boot and Grand Prix run.

## D-079 (2026-11-12) Gameplay video: MKW_VIDEO streams JPEG frames and audio to the Mac (not console-tested)

The user wants gameplay videos to show friends. `MKW_SHOTS` stalls ~0.5 s a picture, and the console's storage takes
only ~1.5 MiB/s during play, so the video goes over the network as MJPEG instead of to disk.
- `MKW_VIDEO=<fps>[:<width>]` (`gfx/vk/diag/vk_video.c`, hooks: two calls in `gfx_present.c`, one in `seqwatch.c`,
  one in `ps5_sdl.c`'s audio thread). A present that starts a new tick of the video clock (rounded, at most one a tick)
  blits the finished swapchain image (after FSR and the menu overlay) down on the GPU (halving blits while the ratio
  is over two, 3840x2160 -> 1920x1080 -> 1280x720) and copies it into a slot of a host-visible ring (default 4 slots,
  `MKW_VIDEO_RING`), in the present's own submission: no wait. When a later present has waited for that fence (two
  presents on) the slot goes to a writer thread at the lowest priority, which JPEG-encodes it (`vk_jpeg.c`, ours: 4:2:0,
  standard tables, float AAN DCT; 3.2 ms for 1280x720 on this Mac, PSNR 40 dB at quality 85 against ffmpeg's decode,
  `tests/vk_jpeg/run.sh`) and sends it. No free slot: the frame is dropped and counted; the stream repeats the frame
  before at that tick, so the video keeps real time and the game never waits for the recording.
- Out: `MKW_VIDEO_OUT=tcp:<ip>:<port>` (BSD sockets from libkernel; SO_NOSIGPIPE; reconnect tries every 2 s) or a file
  path, kept in memory up to `MKW_VIDEO_MEM_MB` (160) and written when the range ends. Range: `MKW_VIDEO_FRAMES=a-b`
  (presents) or `<Node>+<s0>-<s1>` (seconds after a sequence node first starts; needs MKW_SEQ_WATCH=1), e.g.
  `ReadyRace+0-60`. `MKW_VIDEO_Q` (80). `MKW_VIDEO_AUDIO=1`: the PS5 audio thread copies each mixed grain (5.1 folded
  to stereo, S16 48 kHz) into a 512-grain ring the writer drains; stamps are sample indices, so lost grains become
  silence; the first grain's time against tick 0 aligns it (the ~40 ms the audio thread runs ahead is not corrected:
  `video_demux.py --audio-offset-ms`).
- Stream: header "MKWV" v1, then {type, bytes, stamp} packets (frame, audio, audio start, end with the statistics).
  `tools/ps5/record-video.sh NAME SCRIPT SECONDS [KEY=VALUE...]` listens with nc (Python sockets are blocked here),
  runs harness.sh with `MKW_VIDEO_OUT=tcp:<this Mac>:5600`, then `video_demux.py` makes `logs/video/NAME.mp4` (H.264
  CRF 18, AAC). Tested on the Mac: a synthetic stream with dropped ticks and a lost grain through nc and the demuxer.
- Homebrew's ffmpeg 8.1 no longer started (x265 had moved on): upgraded to 9.0.2.
- The code went into git inside commit 6524df8 ("STATE: rendering consistency"): another helper committed while
  these files were staged (one shared index). Numbered D-079 afterwards: D-078 was taken at the same time.
- UNVERIFIED on the console: that the title may open a TCP connection to the Mac (and that the Mac's firewall lets
  nc take it), whether the readback ring is host-cached memory (the log says; uncached reads would make the encoder
  slow), the encode time on the PS5's cores (estimated 6-10 ms a 720p frame), the effect on the game's frame rate,
  the audio's sync.

## D-078 (2026-11-12) Rendering consistency: CPU-rewritten textures hashed every check, UI ASTC kept RGBA8, short pipeline waits

The user after play session 1: text renders wrong now and then, "inconsistent". Looked at the leads in order:
- **Glyph caches went stale (the likely cause).** The game draws text from glyph caches the CPU fills while it runs
  (nn::font's scalable font: `ScalableFontEngine` in the binary), and no PS5 log has a single WriteTexels: the CPU
  writes the texture storage directly. Without a write watch (PS5) only the storage hash sees that, and since D-054 it
  ran at every 8th check (MKW_TEX_HASH=8; one check per submit a texture is bound in, so ~1 a frame), since D-075 with
  a backoff to every 64th check or 250 ms. A glyph written for a new menu therefore showed up to ~8 frames (~270 ms)
  late, longer with the backoff: missing or wrong characters for a moment, depending on when the hash came round.
  Fix `MKW_TEX_HASH_EXACT_KIB` (PS5 8192, else 0; vk_tex_upload.c): a texture whose hash changes after its first
  upload, or one with linear (pitch) storage, of at most 8 MiB, is hashed at every check from then on, the interval and
  the backoff no longer apply to it. The first change of a texture still waits for its interval. Log: "hashed at every
  check from now on" (first 32 textures, with format and size) and the texture-hash line's CPU-rewritten checks, MiB
  and uploads (the cost: ~0.08 ms per MiB hashed at ~12 GiB/s).
- **UI pictures as mode-6 BC7 / BC1.** ASTC textures of 256x256 or more are re-encoded as BC7 mode 6 only (one line
  through RGBA per 4x4 block) or BC1 (four colours on a line). UI art (fill, outline and transparent border in one
  block) cannot be held on one line. `MKW_ASTC_UI_RGBA=<K texels>` (PS5 1024, else 0; vk_tex_image.c): a 2D ASTC
  texture of one level (the layout's pictures; world textures have levels) of at most 1024 K texels stays RGBA8. Costs
  4x the memory of BC7 for those: the log line gives their count and MiB (UNVERIFIED how much: watch Grand Prix memory).
- **Draws skipped while their pipeline builds.** `MKW_PIPE_WAIT_MS` (PS5 3, else 0; vk_exec_draw.c): such a draw
  waits for its pipeline from a budget of 3 ms a frame per replay thread before it is skipped; with a warm driver
  cache the libraries take 0.1-0.3 ms (gq4), so new text or panels show in their first frame. A line every 5 s with
  the waits and skips.
- **Uniforms read after the game moved on (upstream's #61, labels swapping for a frame).** Uniform ranges are copied
  where the replay starts recording a submission (vk_usnap.c), not at the submit; with MKW_SUBMIT_CATCHUP=prev the
  game builds the next submit meanwhile. Not changed: run tx1 measures it (`MKW_USNAP_CMP=1`: ranges changed between
  submit and recording). If menus show changes, `MKW_USNAP_AT_SUBMIT=1` closes it (0.3-1 ms of the game's thread per
  submission). Vertex data is not snapshotted at all; the game's own syncs guard its rings.
- Screenshots of sh1, d72a, pad1 (title intro, menus, race) show no visible text fault at 960 px; the attract scene with
  CPU karts is in no shot set. The D-069 shaders are on the console since sh1.
- UNVERIFIED on the console: all of it. Runs: tx1 (new defaults + MKW_USNAP_CMP=1, shots 600-3000:60) against tx0
  (the three switches off).

## D-080 (2026-11-12) RADV at PS5_Mesa 0f86253f674; quiet settings; home-screen metadata

- RADV rebuilt at PS5_Mesa `0f86253f674c425052948eb3cb116c81e646a734` (was `7b59ef27c1b`, 22 commits: large buffers
  backed by several direct-memory ranges, a freed buffer keeps its memory until the GPU ran what was submitted before,
  a cached pipeline that lost a stage is a miss, the mesh scratch ring at 128 MiB). Steps: fast-forward the fork,
  `mesa_revision` in PS5_Vulkan's `tools/build-radv.sh`, rsync into the volume, `build-radv.sh release` (2 min: only
  the changed files), `build-mkwr.sh --link-only`. The previous archive is kept in the volume as
  `.deps/native/radv-release.7b59`. Run mp1: boots, a two-player Grand Prix reaches race 2 (the pipeline cache starts
  empty: "written by another device or driver").
- Test runs and the play settings (`tools/ps5/env-play.txt`, what game/env.txt holds between tests) carry
  `MKW_RUMBLE_STRENGTH=0`, `MKW_RUMBLE_TRIGGERS=0`, `MKW_PS5_TRIGGERS=0`: the console runs unattended at night.
  `MKW_RUMBLE=0` (no vibration devices) is not usable: the game then stalls at SequenceSetup (run gq4, first try).
- The home screen showed a placeholder: `/user/appmeta/PPSA99203` held the icon of 2026-11-08 and no pic0/pic1.
  The title's icon0/pic0/pic1 and param.json (titleName "Mario Kart World") were copied there over FTP (the old
  files are in $MKW_WORK_DIR/console-backup). The name in the system's database changes only on a new registration.
- Local multiplayer (D-076) seen working with a fake second pad: run mp1, split screen, both players racing.
- Open: Grand Prix cup 4 hangs loading its first course on the build of 2026-11-11 evening (run gq4: speed 0.08x,
  then no frames, CPU idle; a pre-rasterization library took 5.5 s just before).

## D-081 (2026-11-12) One-command PS5 package builder (`build-ps5-pkg.sh`, `tools/pkgbuilder/`)

The user wants the whole pipeline as a simple script for a private GitHub repository: a dump in any form in, a PS5
package out. Decided:
- **Entry point** `./build-ps5-pkg.sh [DUMP...] [--out DIR] [--layout split|full] [--format pkg|ffpkg|exfat]` (thin
  wrapper) over `tools/pkgbuilder/build.sh`, which runs the existing scripts in order rather than re-implementing them:
  dump, pydeps (`uv sync` in mkwr), generate (`recomp/gen.py`), spec (`sm86/spec/spec.py` in `python:3.14-slim` under
  x86-64 emulation, D-055), shaders (`extract.py` + `translate.py`), container (`container-setup.sh`), deps
  (`deps-mkwr.sh`, VMA 3.4.0, Vulkan-Headers 1.4.357), art (`make-art.sh`), title (`build-mkwr.sh`), pkgtools
  (`setup-pkgtool.sh`), package (`make-pkg.sh`), and data (`--with-data`: `romfs.img` + `spirv/` for `/data/mkw/game`).
  Default `--format pkg --layout split`; pkg + full stays refused (make-pkg.sh).
- **Dump forms, by magic bytes** (`tools/pkgbuilder/dump.py`, stdlib Python): decrypted folders (OunceCake's
  `<label>/exefs` + `romfs`, any depth to 3, `base` before `update`), an ExeFS folder of loose NSOs, RomFS images
  (extracted by our own reader of the Switch RomFS tables), ExeFS PFS0, zip/tar(.gz/.bz2/.xz/.zst)/7z (7z needs 7zz).
  NSP/XCI/NCA are encrypted: no decryptor or key is in the repository; the user may point `MKW_HACTOOL`
  (hactool/hactoolnet) and `MKW_KEYS` (their own prod.keys) at them; the NSP's PFS0 is unpacked here, each NCA run
  through the tool. UNVERIFIED for Switch 2 containers (key set, NCA layout); the tested route is OunceCake's dump.
- **Version check** = mkw-recomp's: `exefs/main` NSO build id `9e244438c3d8ef1c...`, RomFS at least 95 % of 205,660
  files. The dump's identity (build ids of main/sdk/subsdk0/rtld, main.npdm's sha256, RomFS file count) keys the
  stages. A dump already shaped `<root>/base/{exefs,romfs}` is used in place, so `MKW_DUMP_DIR` and every path the
  existing objects were built with stay the same (build.py's glue and ninja commands unchanged: no full recompile);
  other forms become links in `<work>/pkgbuilder/dump/base`. `tools/ps5/env.sh` now lets `MKW_DUMP_DIR`/`MKW_WORK_DIR`
  from the environment win over `config/local.env`.
- **Caching**: a key per stage in `<work>/pkgbuilder/stamps` (dump id + a content hash of the scripts the stage runs);
  output made before the builder is adopted once (`--force STAGE` redoes, `--skip STAGE` takes it as is). The title is
  up to date when `ninja -n` has no work, no runtime file is newer than `build.ninja`, and the eboot is newer than every
  object, library, art file and build script. Logs `<work>/pkgbuilder/logs/NN-stage.log`; own lock
  `<work>/pkgbuilder/lock`; `MKW_BUILD_LOCK` = a lock directory shared with other builds, taken around building stages.
  `--doctor`, `--dry-run`, `--clean` (builder state), `--clean all --yes` (every stage's output; lists without --yes).
- **Repository hygiene**: `tools/pkgbuilder/check-clean.sh` fails on anything git would take that looks game-derived or
  secret (size > 2 MiB, container/key/asset/package extensions, romfs/exefs/spirv/generated folders, NSO/PFS0/NPDM/
  NCA/XCI/RomFS/SELF/ELF magic in binaries, mkw-recomp's lifted-C marker, key lines, private keys); .gitignore gained
  keys files, romfs images, game asset formats, packages/images, decryption tools, `*.log`. Docs: `docs/BUILD.md`,
  README section. The builder is a local tool: a dump never goes to GitHub.
- Tested 2026-11-12 (Mac, nothing on the console): `--doctor`; `--dry-run` (3 s); a real run with everything cached
  (`--skip title`: the title was being rebuilt by another session) made the split `.pkg` in 18 s (96 MiB, verified and
  extracted again by make-pkg.sh) and a second run found every stage up to date; `tools/pkgbuilder/test_detect.py`:
  16 synthetic cases (folder, OunceCake base+update, cache, wrong build id, short RomFS, zip, tar.gz, zip path escape,
  ExeFS PFS0, romfs.img made by `build/tools/romfstest` and extracted back identical, NSP/XCI/NCA without a tool, NSP
  through a stand-in tool, junk, missing path); check-clean on the tree (0 problems) and on planted files (4 of 4
  caught). Not run: generate, spec, shaders, container, deps, title, pkgtools as fresh runs (hours; up to date here),
  `--with-data`, real NSP/XCI/NCA decryption.
- First full run, estimated from the earlier runs: ~3.5-4 h (container/RADV ~1-1.5 h, compile ~75 min, shaders ~1 h,
  the rest ~30 min); ~5 GB in the work dir (+0.7 GB of objects in `mkwr/build`, ignored) and ~8 GB in Colima's VM,
  +23 GB for `--with-data` or an image/container dump.

## D-082 (2026-11-12) The game's GPU meter gets real GPU times (`MKW_GPU_TIMESTAMPS`), its resolution controller logged, a cheap GPU profile (`MKW_GPU_PROFILE`) (not console-tested)

What the game measures (read on our 1.0.0 `main.img` with `tools/analisis/disasm.py`; addresses in `game.c`):
- **A GPU meter** (object `*[*GOT main+0x32f83b8]`, update `main+0x773c`, once a frame from the scene loops
  `main+0x18fc80`/`0x1cd220`/`0xe32ba0`): reads two counter reports of a query set (a ring of three, so results two
  frames old) with `nvnDeviceGetTimestampInNanoseconds` (its proc slot `main+0x3304430`; the only other readers are the
  helper `main+0x7a84` and the frame object's `main+0x13e174`) and stores GPU us = (end - begin) x 0.001 and the percent
  of 16666.67 us (`main+0x297410c`, a 60 Hz frame whatever the mode), with averages and slopes. Readers: the controller
  below, `main+0x4a13c0` (percent - 20 ...: a level of detail) and `main+0x25ea98c` (the largest percent).
- **A controller** (`*[*GOT main+0x32f83b0] + 0x58`, `main+0x36390`, called by `main+0x4520` once a frame): per
  instance (0x588 bytes) a scale `[+0x28]` moved by (target `[ctl+0x24]` - percent) x 0.01 x a gain, held in
  [floor `[+0x2c]`, 1.0]; `[ctl+0x1c]` bit 0 enables it; listeners take the scale. That the scale is the 3D resolution
  is UNVERIFIED (the listeners were not followed); the RomFS config (`GamePerformanceGraphicsConfigGParam`) has
  `ResolutionLowFor3D` 1080, `ResolutionMiddleFor3D` 1440, `...Screen` 1080/1440 (+ ForDiv/ForDiv4 for split screen),
  and `romfs_res.c` measured the scene at 65 % of For3D in races of 31/10 (then the reports carried the fence's time).
- **What we returned**: reports are written at the submit with the CPU time (`MKW_REPORT_AT_SUBMIT`) and every report
  of a fence is moved by the same amount to its completion (`MKW_REPORT_GPU_END`), so two reports in one submit differ
  by microseconds and in two submits by the CPU gap between the submit calls: the meter read a nearly idle GPU, the
  scale sat at its top, and the game never lowered the resolution (before 06/11 the fence's time made it read a GPU
  always over budget: the 65 %).
- **Now** (`MKW_GPU_TIMESTAMPS`, PS5 default 1, else 0, "ab"; `vk_exec_xfer.c`): each timestamp report also writes a
  Vulkan timestamp query at its place in the replay (TIMESTAMP_TOP 0x10 at the top of the pipe, others ALL_COMMANDS),
  and its fence's callback writes the GPU time in the game's clock. Clock alignment without an extension: a query read
  at its fence's completion was written before that moment, so (host now - GPU time) bounds the offset from above; the
  least over the last 0.5-1 s is the offset (+ the completion thread's latency, ~0.1-0.2 ms at best); differences
  between reports are the GPU's own. `MKW_REPLAY_PAR`: a chunk recorded again writes the query slots the first
  recording took (its callbacks are already queued). An unwritten query falls back to the old move. Line every 30 s:
  `vk: counter reports in 30 s: N with the GPU's time, ...; GPU clock against the host's moved X us`.
  Chosen over CPU-side completion times (cheaper, no queries) because those cannot separate reports within one submit,
  which is where the meter's two reports sit; over VK_EXT_calibrated_timestamps because its support in the PS5 RADV
  winsys is UNVERIFIED and it would still need the host clock mapped to the game's.
- **Semantics to keep in mind**: on our GPU a frame's work is spread over several submissions with idle gaps while the
  replay records (CPU), and the meter measures span, not busy time, as the console does. If the replay is the limit,
  the meter still reads a long frame and the game lowers the resolution without gaining fps. The GPU profile's sum
  (busy) against the dynres line's GPU ms (span) tells which; a "busy clock" variant is the follow-up if needed.
- **The resolution overlay**: `romfs_res.c` set every *For3D* field to lines / 0.65 (the floor above taken as fixed);
  with real timestamps the scale moves up to 1.0, so For3D is now the requested lines when `MKW_GPU_TIMESTAMPS` is 1
  (cache folder suffix `-gt`). On the PS5 the overlay is never written ("romfs.img/... missing: the game's own
  resolution": the RomFS is an image), so there the game's own 1080/1440 apply and `MKW_RESOLUTION` only sizes the
  output (patch set `output`); `MKW_DETAIL_DISTANCE` has no effect on the PS5 either. The output patch does not touch
  the controller. FSR (`vk_fsr.c`) reads the window's crop rectangle each present, so it follows a crop the game sets;
  MKW (UNVERIFIED) upscales the 3D itself before the UI, so FSR's input stays the output size. Note: runs pf0-pf2 had
  `MKW_RESOLUTION 2160` (the console's mkw.ini): the output and the screen-space passes were 3840x2160, FSR unused.
- **`dynres:` line** (`MKW_DYNRES_LOG`, default 1; `game.c`, read from guest memory on the game thread, pointers
  checked with `mem_query` once a second): scale mean/min/max and floor, the meter's GPU ms a frame (mean, max), the
  percent and the target, controller and meter flags/states, every 5 s.

GPU profile (`MKW_GPU_PROFILE=1`, `diag/vk_gpuprof.c`): two ALL_COMMANDS timestamps around each render pass (barrier
in front included), dispatch, task/mesh-as-compute step, copy/clear, ASTC decode and the present's scaling; works with
`MKW_REPLAY_PAR` (atomic slot pairs, records read at the present once their fence is done; a first recording that was
never submitted is dropped). Groups: shadow (no colour, layered or square >= 1024), depth, full (>= 3/4 of the largest
coloured pass, named in the line), half (>= 1/5), small, compute, mesh, copy, astc, present. Line every 5 s:
`gpu: ms a frame (count a frame): shadow x (n), ...; sum S`. `MKW_PASS_TIMING` stays (serial, by pass size).

From the code alone (UNVERIFIED until the profile runs):
- **Mesh as compute** (`op_draw_mesh_cs`): each DrawMeshTasks ends the render pass, then a full barrier, the task
  dispatch, a barrier, the compaction dispatch, a barrier, the mesh dispatch (indirect), a barrier, and the pass is
  begun again (attachments loaded); a mesh draw without a task program draws all 192 indices of every workgroup,
  degenerate ones included. Scratch stays in VRAM (no CPU round trip; ~75 MB a race frame upper bound, meshn1). So
  ~4 GPU drains and a pass break per mesh draw: at ~20-50 us each, 30 mesh draws a frame would be 2-6 ms. The profile's
  `mesh` count and ms give the real number.
- **Every pass, dispatch and copy starts with an ALL_COMMANDS -> ALL_COMMANDS memory barrier** (`barrier_to`): the GPU
  drains at each of ~137 passes a race frame (rt-y2) and nothing overlaps; the largest structural cost candidate.
- **FSR**: EASU + RCAS at 3840x2160 into RGBA16F/A2B10G10R10 intermediates, then a blit: three 4K passes a present
  (only when the output is smaller than the swapchain). RCAS could write the swapchain directly; `MKW_SHARPNESS=0`
  drops RCAS. SMAA is the game's own pass (not ours), so SMAA + FSR is not doubled AA.
- **`MKW_ANISO` 16 on the PS5** (at least 16x on every sampler, the game's own lower settings overridden): an A/B
  candidate (`MKW_ANISO=game`). Depth write-outs after clears: 0 in pf1 ("0 written out"). MSAA: none seen.
- **ASTC**: ~50-70 M texels/s decoded on the GPU through a race (pf1), plus BC1/BC7 re-encoding: `astc` in the profile.

Runs (the user's): gt0/gt1 = `MKW_GPU_TIMESTAMPS=0/1` with `MKW_GPU_PROFILE=1` at MKW_FPS=60 (+ REPLAY_PAR, FRAME_STEP)
and one at the PS5 default 30 fps; read `dynres:`, `gpu:`, `vk: counter reports`, `game: speed`, fps.

## D-083 (2026-11-12) Console results of the night: a full Grand Prix with the packed store; 60 fps mode at full speed

- **MKW_PS5_CRAM=1 (D-077) carried a whole Grand Prix** (run cr3, cup 0, 1300 s): four races, the results, and the first
  race of a second cup, no FATAL, speed 0.947 over 236 samples. At the end 1207 MiB of guest memory sat in 275 MiB
  (ratio 0.23), 5065 MiB packed in 14.6 s in all, 3574 MiB brought back in 7.3 s over 57 185 loads (longest 10.4 ms),
  0 bad loads; free memory went as low as ~205 MiB. Without it the same cup dies in race 4 (gpe0, d70a, d72a). It
  needed the lock-order fix of 08b888b (sparse -> upload -> queue): with the store on, the boot deadlocked at
  SequenceSetup in cr1 and cr2. Still off by default until the cup sweep (gq5-gq7, gq4) has run with it.
- 60 fps mode (MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1) holds 0.996-0.998x at 41-48 fps (pf1, pf2, pr1-pr3)
  with D-075's fixes; at 0.72x before the frame step. The output size does not matter: 2160, 1080 and 720 lines
  give the same fps (pr1, pr2), and the GPU does 3-4 ms of work a frame (gt1's profile). The limit is the replay.
- `MKW_GPU_PROFILE=1` itself costs heavily (gt0, gt1, gt30: 24 fps, 0.81x): a diagnostic only.
- The console's mkw.ini held resolution = 2160 all along (tex_quality half, aniso 8, minimap_3d 0): the runs
  without MKW_RESOLUTION in env.txt rendered a 3840x2160 output.
- Video capture (D-079) works: run race1, 60 s at 1280x720, 30 fps with audio, 14 of 1745 frames dropped, 7.9 ms to
  encode a frame, the game at 1.00x meanwhile.
- `MKW_USNAP_AT_SUBMIT=1` (pr3): no "changed between the submit and the recording" lines and no fps cost; tx1 had
  1904 such lines.

## D-084 (2026-11-12) Replay performance at 60 fps: measuring where a frame's replay goes (census, fence-wait split)

Starting point (pf1/pf2/pr1/pr2/gt1/crit1): at `MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1` the race renders 41-48 fps at
0.998x speed whatever the output size; the GPU works 3-4 ms a frame; crit1's critical path is 9.6 ms guest code and
16.8 ms of the render workers inside nvnQueueSubmitCommands waiting (MKW_SUBMIT_CATCHUP=prev) for the previous submit's
replay and GPU. So the replay (CPU) paces the frame. Instruments added first (no behaviour change):
- **`MKW_REPLAY_CENSUS=1`** (default 0; `diag/vk_census.c`): every vkCmd* the runtime makes passes the recorder's
  rc_*/rec_* wrappers, which now count it per thread by packet op (`OWNED_N`); vk_sync.c counts vkQueueSubmit(2) and
  the time in it, parts sent, command buffers begun, driver timeline queries outside the completion thread, fence
  waits; on the PS5 the line adds RADV's own split of its submits (`radv_ps5_submit_times`, weak: the cache flush of the
  words, sceAgcDriverSubmitDcb, the kick thread's sceAgcSuspendPoint). Two lines every 5 s, per frame.
- **The fence-wait line splits each wait** (always on, vk_sync.c): a ring by value of when its recording began, when its
  last part was queued and when the completion thread saw it done cuts a wait into "replay busy with earlier items",
  "recording its submission", "queued to seen done" (GPU + completion latency) and "waking".
- Note: RADV's PS5 winsys prints its submission window (claim/copy/flush/agc/suspend ms) to stderr every 10 s, which
  reaches neither our log nor klog.
Runs m0-m4 (the user's): m0 census; m1 + `MKW_TRACE=perf MKW_TRACE_TL=300 MKW_LOCK_PROF=1`; m2 `MKW_PS5_PROF=200`; m3 as
m1 with `MKW_SUBMIT_CATCHUP=0`; m4 `MKW_TRACE=perf,draw` (serial: time per op class and per draw stage).

**Measured (runs m0-m4, n0-n3, VS race at MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1, 2160p output):**
- A race frame is 5 submits: one of 1 700-2 600 draws and four small ones (0 draws; one costs 0.5-2 ms). ~29 000 vkCmd*
  a frame (~14 a draw: push-descriptor template 1.07, index buffer 1.06, the dynamic-state set ~0.8 of draws), 10-12
  vkQueueSubmit2 a frame costing 2.8-3.4 ms in the call (~0.29 ms each; RADV's flush + sceAgcDriverSubmitDcb ~0.13 of it),
  3 parts sent, 16 command buffers begun, ~40 driver timeline queries.
- The game's fence waits (catchup=prev): 2.1-2.8 a frame, 15-19 ms a frame in all; a wait is ~0.1-1 ms replay busy
  with earlier items, 3.4-4.6 ms recording its submission, 2.0-2.9 ms from its last part queued to seen done (GPU tail,
  the RADV kick thread's sceAgcSuspendPoint, ~0.3 ms each and 3.3-4.3 ms a frame on that thread, the completion
  thread's callbacks: m1's timeline has reached -> released at 0.9-1.1 ms a frame), waking 0.02 ms.
- The replay thread a frame (m1, TRACE=perf): idle ~5 ms, submits 21-23 ms, presents ~1 ms. With
  MKW_SUBMIT_CATCHUP=0 (m3) the frame rate is the same (39 fps under TRACE=perf): the replay is the limit either way.
- CPU (m2, profiler): chunk threads 67% of a core in all, replay thread 42%, completion 19%, recorder 10%, submit and
  present 7% each, against ~6 cores of the guest's threads (much of it spinning: 17 000 sched_yield a second at 29 us).
  Per frame: ~17 ms CPU in chunks + ~10 ms on the replay thread: ~12-13 us of CPU a draw in a chunk (n0 census), ~8.6
  us of our own a draw serially (m4, MKW_TRACE=draw; RADV's part then on the recorder): resources 4.5 (textures 2.05,
  c0/support 0.6, uniform blocks 0.5), feedback 0.8, pipeline bind and state 0.7, vertex buffers 0.5.
- tex_lock (m1, MKW_LOCK_PROF, offsets: `exe+` minus 0x400000 on the PS5 for llvm-pie.elf): ~140 ms a second of waits
  from the chunk threads' texture checks and pass-end GPU-written marks, about the 136 ms a second the storage hash
  took under it (8.5 GiB per 5 s, 1.7 GiB of it D-078's every-check textures).
- **What bounds the big submit's recording: the plan's balance, not the CPU in all.** n0: ~6 chunks of 4.3 ms on
  average (24-27 ms of CPU, ~7 ms over the four recording threads), but the longest chunk takes 11-12 ms and sets the
  span (12-14 ms). The plan never cut where the colour targets change and the depth image stays, so the passes over
  the main depth buffer went into ~700-draw chunks (the in-pass cut at twice the chunk size).
- MKW_TEX_HASH_UNLOCK + MKW_TEX_WRITTEN_MEMO: chunks 10-15% shorter (n0 against n1: 3.7-4.3 against 4.9-5.1 ms, 11.2-12.6
  against 12.5-13.6 us a draw); frame rate within noise (n2 41.1/41.2 against m0 40.0/41.1 fps in the race windows): the
  longest chunk still bounds. MKW_TEX_HASH_MS=1000 (n3): hashing 3.5-3.8 instead of 8.5 GiB per 5 s, fps within noise.
- Third build (runs p0-p4, race windows in fps): p0 new defaults 39.1/42.3/45.7; p1 `MKW_REPLAY_PAR_SAMEDEPTH=0`
  41.1/42.4/46.5; p2 `MKW_REPLAY_PRIO=normal` 38.3/41.0/45.5; p3 5 chunk threads + 256-draw chunks 42.0/46.1/48.3;
  p4 `MKW_SUBMIT_CATCHUP=queued` 41.2/43.2/46.3 (its 16 shots: no dark trees or cacti seen in the ones looked at). The
  longest chunk still held 450-680 draws of one pass (the in-pass cut at twice the chunk size): in-pass cuts now at
  one chunk size on the PS5 (`MKW_REPLAY_PAR_INPASS_X`, 1; GPU cost of a pass end/begin is small on a GPU busy ~5 ms of
  a 24 ms frame), 5 chunk threads and 256-draw chunks are the PS5 defaults (from p3).
- Completion callbacks (p0 census): ~66 a frame, 1.05 ms a frame before the waiters were released, of it 0.95 ms in
  ~42 vkGetQueryPoolResults (~23 us each in RADV's PS5 build: UNVERIFIED why; radv_GetQueryPoolResults computes an
  absolute timeout with os_time_get_nano per query, a clock read, before it reads the slot). `MKW_CB_LATE` (PS5 1): the
  timestamp moves (only with MKW_REPORT_AT_SUBMIT, whose reports hold the submit's CPU time meanwhile; D-082's meter reads
  them two frames later), the uniform-snapshot arena frees and the perf timestamp reads run after the release.
- The coordinator's reading: at 59.94 Hz FIFO a frame shows for 16.7 or 33.3 ms; ~23% late frames give ~46 fps, so
  the mean moves only when frames cross 16.7 ms. New lines: `frametime:   frames by ms` (1 ms bins 10-39 of the
  game's present intervals, and the share within 16.75 ms); with MKW_TRACE_TL the timeline is also split into frames
  within and over 16.7 ms (from the first submit: last submit, replay span and CPU, last queue submit, GPU, release).
- **Fourth build, same-build A/B** (q0b against q3, race windows, fps): new defaults 40.4/48.3/52.1 against the old
  chunking and callbacks (384 draws, 3 threads, in-pass cut at 2x, no MKW_CB_LATE) 38.8/41.2/45.5: +5-7 fps in the later
  windows. The big submit's chunks span 7.6 ms (was 10.5-14), its longest chunk 6.4 ms (221 draws at ~29 us a draw:
  still the bound; 8.5 chunks of 195 draws, 14.8 us a draw on average). A wait: recording its submission 1.3 ms (was
  3.1-4.5), queued to seen done 1.4 ms (was 2.1-2.9). Replay thread a frame: idle 5.6-6.2, submits 13-14.3 ms (were 19-23).
- **Critical path at the fourth build** (crit-q1/q2, frames 5000-5300, MKW_TRACE=sched, `crit_path.py --sites
  q.elf --base 400000`): q1 (prev) 28.8 ms a frame: guest code running 15.2, host calls 9.8 (nvnQueueSubmitCommands
  8.2 over the render workers and the present thread, nvnQueuePresentTexture 1.5), waiting for a virtual core 2.6, wake
  latency 1.0. q2 (`MKW_SUBMIT_CATCHUP=queued`) 24.9 ms: run 14.9, host 7.1, core 1.7, wake 1.1. So under tracing the
  guest's own code is now the larger half of the path; queued takes ~4 ms off it (the GPU tail of the previous submit).
- Not changed, for later: `MKW_SUBMIT_CATCHUP=queued` as the default (needs a visual check over a long race: p4's
  shots showed nothing wrong); read traps on the PS5 (plat_mem_poke through a second mapping of the unit's direct
  memory, as ps5_mem.c's clearing windows map it) would allow MKW_EARLY_READ=3 there and drop the catch-up for the
  precise wait Linux uses: the structural step to overlap the guest's frame with the replay; the generated code is
  built at -O1 (build.py GEN_FLAGS), and guest code is ~15 ms of the path.
- RADV (PS5_Mesa, read-only here; to report): radv_GetQueryPoolResults ~23 us a call (an os_time clock read per query);
  vkQueueSubmit2 ~0.29 ms a call of which flush + sceAgcDriverSubmitDcb ~0.13 (radv_ps5_cs_submit and radv_ps5_submit
  read os_time_get_nano ~7 times a submit; the timeline semaphores are vk_sync_timeline emulation over binary syncs in
  DEFERRED submit mode); every submit waits for the kick thread's sceAgcSuspendPoint (~0.3 ms) before the GPU starts it;
  the winsys's submission statistics go to stderr, which reaches no log on the console.
- Build-5 runs r0-r4 and the design write-up `docs/PERF_60.md`: the game's present intervals in a race are mostly
  16-19 ms with a hump at 22-25 (only 18-44% within 16.75 ms); `MKW_REPLAY_PAR_DEPTH=0` (r1), `CATCHUP=queued` (r2),
  `PRIO=normal` (r3) within noise. The user saw meshes flashing on the TV during r2 (queued): with registrations
  applied at once (`MKW_REG_QUEUED` 0) and vertex data never versioned, queued must not become a default. r4
  (`MKW_HOST_TIME=1`): the nvn* recording front end ~3.7 ms a frame over the guest threads. The deep cost named there:
  ~27 000 kernel wakes, 36 000 futex calls and 18 000 sched_yield a second at ~22-29 us each with kstuff. r5
  (`MKW_PS5_PROF=500 MKW_PS5_PROF_WALL=1`) died at boot (rt_dispatch at a bad pc under SIGPROF).
- `MKW_REPLAY_PAR_COST=1` (off; vk_exec_par.c cost_learn): the walk weighs draws by what the draws at that place of
  the big submission cost the last times (buckets of 64 draws), so chunks are cut by expected time. Not run yet.
- **Merged by hand from mkw-recomp (MIT): PR #141**, the MKW_REPLAY_PAR command-pool race: the replay thread wrote
  the part's end timestamp into the last chunk and ended every chunk while the chunk threads recorded their next
  chunks from the same pools, and send_ready ended a chunk before recording it again. Each chunk thread now ends its
  own command buffer (chunk_record); the end timestamp goes into a command buffer from the replay thread's pool
  (claim_slot), submitted after the chunks. A prime suspect for the flashing meshes (more threads and smaller chunks
  since build 4). **PR #129**: cached_shader keeps a miss (no prepared SPIR-V) instead of hashing the program at every
  draw. Built, not run on the console.

## D-085 (2026-11-12) Depth bias in D24 steps, uniform snapshot at the submit, upstream diagnostics, what makes meshes flash

- **Depth bias** (`MKW_DEPTH_BIAS_D24`, PS5 1, else 0; vk_device.c, vk_rec.c, vk_exec_cb.c): NVN DEPTH24 (0x33) and
  DEPTH24_STENCIL8 (0x35) are held as D32_SFLOAT(_S8) (vk_formats.c), where RADV makes a bias unit 2^(e-23) of the
  primitive's depth exponent (PA_SU_POLY_OFFSET_DB_IS_FLOAT_FMT) instead of D24's fixed 2^-24. With
  `VK_EXT_depth_bias_control` (RADV: depthBiasControl, forced UNORM = 24 bits, depthBiasExact) a draw into such a
  target sets its bias through vkCmdSetDepthBias2EXT with the forced-UNORM representation; the recorder's SetDepthBias
  packet carries it; a pass of the other kind sets the bias again. D16 is D16_UNORM already; DEPTH32F keeps the plain
  command. The game clears depth to 1.0 (standard Z, the "depth clears" lines), so in a perspective scene the float
  unit equals the D24 unit wherever depth >= 0.5; the difference is near the camera and in orthographic shadow maps if
  they are D24 (bias halved per halving of depth: acne, decals fighting the road). A log line says whether it is on.
  Idea from echora `9817462` (GPL, read only, no code). UNVERIFIED on the console.
- **MKW_USNAP_AT_SUBMIT=1 is the PS5 default.** Run tx1 (MKW_USNAP_CMP=1) found 1-2 uniform ranges (12-29 bytes of a
  0x2960-byte block) rewritten between the submit and the recording in 1 904 of ~8 500 frames; pr3 with the take at
  the submit had none at the same fps. Cost: the take moves to the game's thread, 0.18-0.3 ms a submission (pr3: 371 KiB
  copied per submission). To measure again: `MKW_USNAP_AT_SUBMIT=0 MKW_USNAP_CMP=1`. Upstream's #61 is read by its
  maintainer as *vertex* data rewritten "when the game is told the GPU is done"; vertices are not snapshotted, and our
  syncs are released on the GPU's timeline value (one value per submission, signalled only by its last part, in queue
  order: Hookshot's e0dbf40 case does not apply), so that part of #61 stays open.
- **Upstream merged by hand** (mkwr/UPSTREAM.md): PR #80 (`MKW_DUMP_DRAWS`, `MKW_DUMP_DRAWS_RECT`, `MKW_RTSTATS`; with
  `MKW_REPLAY_PAR=1` chunk threads end passes too, so use `MKW_RTSTATS` with `MKW_REPLAY_PAR=0`), `18c7c34` (time in
  vkQueueBindSparse), `649bab1` (ASTC regions over the decoder's 32 MiB chunk cut into bands; complementary to our
  per-upload banding; slow vkAllocateMemory logged). Not #141/#129 (the replay helper's, D-084).
- **What can make meshes flash for single frames with our defaults**, ranked from the code and the logs:
  1. `MKW_SUBMIT_CATCHUP=queued` (on in run r2, 06:56-07:02, when the user saw it): submit N returns once N-1 is
     *queued*, so the game reads N-1's GPU results (visibility, occlusion counts, GPU-written buffers) before they
     exist: the dark-trees/cacti class of D-066. It also starts writing N+1's CPU-side texture storage while N's
     texture checks run. Keep `prev`; the videos fl0 (prev) / fl1 (queued) decide.
  2. Texture storage is read at record time, not at the submit: a per-frame CPU texture rewritten right after its
     submit (upstream's note: terrain height tiles, 68x68 RGBA16) can be uploaded with the next frame's data.
     Small under `prev` (N's checks start before submit N returns), real under `queued`. A fix would be a hash/copy at
     the submit for the CPU-rewritten (D-078 "exact") textures; not done.
  3. The hash interval/backoff (D-075): a CPU-rewritten texture's first change, and any of one over 8 MiB, waits up to
     8 checks / 250 ms (stale content, not a one-frame flash).
  4. Not the pipeline skips: runs r1-r3, fl0, fl1 skipped 47-85 draws in the whole run while 2 300-2 800 draws waited
     for their pipeline and got it (0 waits ran out; MKW_PIPE_WAIT_MS lines); pre-rasterization libraries averaged
     0.14-0.21 ms (the driver's cache is warm even with our cache empty). A skipped draw cannot use a fast link
     instead: pending means its stage libraries are not compiled yet, which the fast link needs.
  5. Depth bias (above): shimmering of decals and shadows, not whole meshes.

## D-086 (2026-11-12) The hand-off path on a system-call diet: adaptive spin, guest yields without sched_yield, batched wakes

Accounting (docs/PERF_60.md section f; r0/r4 stats, q2 sched lines and crit-q2.bin, m1/m2): a race second makes ~18 000
futex waits (~13 a frame by locks, the rest condition-variable sleeps of guest threads in `wait_woken`/`core_take_gated`
and of the replay's threads), ~17 500 futex wakes (the kernel's deferred signals that found a sleeper; ~19 a frame by
locks), 12 000-17 000 sched_yield and ~1 000 nanosleep, at 22-29 us each: ~2 cores of kernel time. The yields are,
by elimination over every `plat_yield`/`plat_sleep_ns` caller, mostly the guest's own SleepThread(0) (SVC 0x0B) that
no waiting thread takes the core for (the spin gate's hand-offs are 0, the recorder's drains and the window acquire
negligible, the present thread's early-frame wait at most ~1 700 a second): inferred, UNVERIFIED until the new caller
line. The ~500 WaitForAddress waits a frame are the game's own; ~190 waits a frame for a virtual core are ours; what
makes them cost is that ~65% end in a sleep (the 15 us spin catches 35%), paying a wait call, the waker's wake call and
~70 us until the woken thread runs. G is not the problem (~13 lock sleeps a frame).
Changes (each a switch; PS5 defaults on, elsewhere off or unchanged):
- **`MKW_PS5_SPIN`** (default `adaptive`; `fixed` = the 15 us spin alone), `MKW_PS5_SPIN_MAX_US` (200),
  `MKW_PS5_SPINNERS` (4), ps5_sync.c: a waiter spins for a window of its own per condition variable (4 slots a thread),
  doubled when it slept but a spin of up to the maximum would have caught the signal (time spun plus time asleep minus
  ~70 us of wake latency), halved when not or on a timeout; beyond the 15 us floor at most 4 threads spin at once. A
  replay of crit-q2's waits: ~64% caught at ~19 ms of spinning a frame (now 35% at ~9 ms). The signaller already skips
  its wake when no thread sleeps (D-055's counted sleepers): that is the "spinning flag".
- **`MKW_YIELD_SPIN_US`** (PS5 2, elsewhere 0), kernel_svc.c: a guest yield that gives no core away spins 2 us instead
  of sched_yield; a thread yielding in a loop (<100 us apart) still makes a real sched_yield once a millisecond. The yield
  takes G only when some thread waits for a core (a racy look, as rt_spin_gate's). Horizon semantics kept: the core goes
  to a waiter of equal or better priority as before, and on the Switch a yield with nobody to run returns at once.
- **`MKW_PS5_NWAKE`** (now 0, see the runs), ps5_sync.c, kernel.c: `plat_cond_signal_many` (new in platform.h; a loop elsewhere): the
  signals deferred under one lock hold (kw_unlock_flush, SignalToAddress's wakes) go out in one umtx NWAKE_PRIVATE (21)
  call when two or more find sleepers. NWAKE wakes every waiter of each word: the threads' own condition variables have
  one; a shared one wakes spuriously, which waiters tolerate. A self-test at the start (a thread asleep on a word must
  wake) turns it on; an error return turns it off for good. That the PS5 kernel has the op is UNVERIFIED until the line.
- Stats every 5 s (game.c, next to `game: speed`): `platform: system calls a frame` (futex wait/wake with the locks'
  share and NWAKE, sched_yield, nanosleep; CPU user/kernel cores), `platform: cond waits a frame` (caught in the floor
  and longer, slept, timed out, kept from spinning by the cap, cores spinning, mean window), `platform: sched_yield a
  frame by caller` (exe+ addresses), `kernel: guest yields a second` (gave the core, spun, sched_yield; deferred sends
  with 2+ signals).
- Host test `tests/ps5_sync/` (run.sh plain|asan|tsan): ps5_sync.c on the Mac over a model of _umtx_op (Darwin's
  __ulock_wait/__ulock_wake): a relay ring under one lock with per-thread condition variables and signals after the
  unlock (the kernel's shape, timed waits mixed in), a fan-out with batched wakes, window growth to catch 60 us
  hand-offs and shrink back at 2 ms, the spinner cap, the NWAKE self-test. Clean under TSan (suppressed: two existing
  lazy settings, use_umtx and lp_on) and ASan; a deliberately dropped batched wake fails it (watchdog).
Not done: a direct core hand-off (wake_to_core grants or queues already; the cost was the signal), a timer for the
guest's sleeps (already spun under 120 us), the present thread's yield loop (gfx/vk), RADV's yields.
Risks: CPU (bounded by the cap and the windows; the stats line shows the spinning cores), a yield loop waiting on a
host thread starved of CPUs (a real yield each millisecond), NWAKE on this kernel (self-tested). Runs sys1 (defaults),
sys0 (`MKW_PS5_SPIN=fixed MKW_YIELD_SPIN_US=0 MKW_PS5_NWAKE=0`), sys2 (`MKW_PS5_SPIN_MAX_US=400 MKW_PS5_SPINNERS=6`):
same build (eaf98ae's changes in all three), VS race at `MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1`:

| | sys0 (off) | sys1 (defaults) | sys2 (400 us, 6 spinners) |
|---|---|---|---|
| race fps (median of 5 s windows) | 49.9 | **55.8** | 53.6 |
| frames within 16.75 ms (race windows) | 23 / 6 / 26% | **43 / 61 / 68%** | 38 / 44 / 67% |
| futex wait a frame (locks) | 382 (12) | 251 (12) | 206 (13) |
| futex wake a frame (locks) | 371 (17) | 241 (17) | 197 (18) |
| sched_yield a frame | 358 | 6 | 5.5 |
| cond waits a frame: caught in 15 us / longer / slept | 197 / 0 / 372 | 206 / 86 / 241 | 215 / 116 / 195 |
| spinning cores, mean window | 0.3, 15 us | 0.9, 45 us | 1.4, 85 us |
| CPU cores user / kernel | 4.5 / 2.1 | 5.7 / 1.4 | 6.2 / 1.3 |

Game speed 0.996 / 0.999 / 0.991, no fatal. The yields' callers confirm the accounting: with the diet off 361 a frame
come from kern_svc (the guest's SVC 0x0B; `kernel: guest yields` 17 900 a second by sched_yield), 0.3 from the rest;
on, the guest makes ~43 000 yields a second (its polling loops turn faster), 200 of them real sched_yields (the 1 ms
rule), and the present thread's `wait_until` 0.3-0.6 a frame. NWAKE passed its self-test on the console (a sleeper woke
in 0.09 ms) but never had work: 0 of ~28 000 deferred sends a second carried two signals, so its default is now 0
(MKW_PS5_NWAKE=1 turns it on). A wider spin (sys2) traded 0.5 core for 45 fewer sleeps a frame and no gain: the
defaults stay 200 us and 4 spinners. Kernel time fell 0.7 core, user time rose 1.2 (0.6 spinning, the rest the guest's
faster loops and more frames).

## D-087 (2026-11-12) Console results of the morning: 57-58 fps, the soak runs

- The system-call diet (D-086) on the console: 60 fps mode renders 57.0 / 58.4 / 56.7 fps (three 60 s race windows,
  1% low 29) at 0.999x (run sys1); the same build with it off 48.8 / 53.3 / 54.6 (sys0). sched_yield 361 -> 11 a
  frame, futex waits 394 -> 256.
- Soak runs on that build with `MKW_PS5_CRAM=1` as the default (356a27c: the entry had been left inside a comment):
  Knockout Tour 25 min, 0 fatal, 0.977x, free memory down to ~356 MiB (ko1); Free Roam 26.7 min, 0 fatal, 0.999x,
  2475 MiB packed into 639 (fr1; runs 92 and 94 died at 17-25 min). The Grand Prix run (cr4) held 0.996x but its kart
  never drove: the script's Auto-Accelerate step had missed and it only tapped A (as in gq4); `race-gp.txt` now holds
  A between presses. Rerun as cr5.
- Flicker: 40 s of race captured at 60 fps show no whole-frame one-frame flashes with the defaults before and after
  PR #141's fix (fl0, fl2: tools' frame differencing). What the user saw at 07:00 ran `MKW_SUBMIT_CATCHUP=queued` (r2):
  that switch stays off.
- The controller guide's DualSense (v4, game grey, D-074) is on by default and seen on the pause screen (pad2).
- `MKW_GEN_OPT=-O2` (build.py): the generated code at -O2 builds in 9 min (eboot +1.5 MiB); console A/B pending.

## D-088 (2026-11-12) Pool finalize without the replay drain and the GPU idle wait (MKW_POOL_FINI_WAIT)

From crit-s1 and perf-s1 (PERF_60.md section h). The critical path with the D-086 diet is 22.96 ms under tracing (run
11.2, host 8.85 of which the submit catch-up 7.0 and the present 1.75, virtual-core waits 1.56, wake latency 0.66).
The 40-440 ms replay spikes are memory pressure (a 2.5 s zero-reclaim/store pass with failed physical-chunk allocations
around perf-s1's worst frames; out-of-memory reliefs of 1.5-27 ms), not the replay's work. The pool finalize waits
(~10 ms each, 25-30 a minute in a race, feeding the frames over 33 ms) drained the whole replay queue and idled the GPU
for every imported pool, though by NVN's rule nothing queued or in flight names a pool the game finalizes.
- `MKW_POOL_FINI_WAIT` (vk_memory.c; PS5 default 0, elsewhere 1 = as before): an imported pool that is not placed
  finalizes at once: out of the pool index now, its images through the deferred destruction, its VkBuffer and imported
  memory destroyed once the issued submissions and the one being recorded are done (`mirror_retire` via
  `vk_completion_add(vk_sync_issued() + 1)`). The PS5's imports are the guest's pinned pages (ps5_mem_pin: they stay
  backed), so the buffer outliving the finalize holds nothing the guest needs. Placed pools keep the wait
  (placed_release gives the guest its pages back and must finish before the game writes them).
- Check: `vk: replay queue at frame N: pool_fini ... 0 waited`; no "resolved in a pool finalized with the replay still
  queued" lines (a queued replay that still named the pool binds nothing and is logged: the existing guard).
- Risk: a draw missing for a frame if the game ever freed a pool its queued work uses; `MKW_POOL_FINI_WAIT=1` restores
  the wait. Built, not run. Verification run pf1 (defaults).

## D-089 (2026-11-12) Output modes for the 120 Hz / VRR TV (docs/OUTPUT_MODES.md)

- Today's 59.94 Hz path is FIFO at flip rate 0 (RADV offers FIFO only; `MKW_VK_PRESENT=mailbox` falls back), and our
  pacing never holds a late frame past the first vblank after its blit: the 4% two-vsync frames are work over 16.7 ms.
- param.json: our RADV (PS5_Mesa 0f86253f674) tests attribute3 **0x40**; D-061's 0x80040 carries 0x80000, which
  PS5_Mesa found turns the system's VRR off. Build option `MKW_PARAM_120HZ=1|vrr|<n>` (0x40, 0x40040, a value) in
  build-mkwr.sh; titles/mkw/param.json stays 0. The meaning of the bits and whether VideoOut grants mode 15 to 0x40
  without 0x80000 are UNVERIFIED.
- RADV configures 119.88 Hz when it lists the modes, so a listed 119.88 Hz mode means the output is at 120 whichever
  mode is taken; `gfx: output ...` and `gfx: output mode ...` lines say which case ran.
- 120 Hz FIFO: `sceVideoOutSetFlipRate(1)` by default (`MKW_PS5_FLIP_RATE`), so a frame carrying a 16.7 ms step never
  shows for one 8.3 ms vblank; the step keeps the debt rule; a 40 fps cadence (rate 2) is rejected for fixed-step
  content (a permanent 1/2-step alternation).
- VRR (`MKW_PS5_REFRESH=vrr`): content pacing (`MKW_PRESENT_PACE=content`): the present holds each frame for the steps
  it advanced and the step rounds the debt at half a vsync (`MKW_FRAME_STEP_AT`), so shown intervals follow content
  time; flip rate 0. Default paths unchanged (the 60 Hz grid, threshold 1 vsync).
- Every 60 s a `present:` line of host present intervals (1 ms bins and ~16.7/~25/~33.3 shares; `MKW_PRESENT_LOG=0`).


## D-090 (2026-11-12) Memory work off the other threads' backs: a fair, paced reclaimer; GPU budget trimmed to the deficit

From perf-s1, sys1, pfin1, ko1, cr5, fr1 and the code (PERF_60.md section i).
- **Why a pass stalled the replay for hundreds of ms.** perf-s1's 62-440 ms frames (6541-6548; one submission's chunks
  387 ms) sit inside a 2 472 ms pass that gave back 487 MiB of zero units: ~7 800 units, each protected, re-checked,
  reserved and released under back_lock (three VM calls, ~270 us a unit; the hash work of a pass is ~300 ms alone).
  back_lock is a spin lock taken in the fault handler: a waiter spun 256 pauses, then looped on sched_yield (~25 us a
  call with kstuff) and got the lock only if it was free at that instant; the pass let it go for a few hundred ns
  between units, so a fault (on a unit being released, a packed unit, a fresh unit's backing, a cold unit's write) could
  wait for most of the pass. And the reclaimer ran at the default priority, below the replay threads and the game's
  high-priority threads: preempted while holding the lock, it waited for a core those waiters held by yielding (a
  priority inversion; PS5 scheduling semantics UNVERIFIED). The pass also ran whenever the largest free block was under
  1024 MiB: perf-s1 made one every 10 s (280-420 ms of hashing each) for 20 minutes with 1.5-1.7 GiB free in all;
  ko1/cr5 passes have a median of 550 ms.
- **Changes** (ps5_mem.c; PS5 defaults, each with a switch):
  - waiters are counted; a pass gives the lock up between steps until nobody waits (`MKW_PS5_PASS_FAIR`, 1; at most
    2 ms a step); a waiter sleeps 20 us at a time after 64 yields (`MKW_PS5_BACK_NAP`, 1), freeing its core;
  - the reclaimer thread runs at the replay's level (`MKW_PS5_RECLAIM_PRIO=above`; normal, highest, below) and is
    paced: `MKW_PS5_PASS_DUTY` 50% in `MKW_PS5_PASS_SLICE_US` 1000 slices (real sleeps; not while a game thread waits
    for memory; `plat_mem_emergency`'s synchronous pass is neither paced nor hashes);
  - zero units go in runs of up to `MKW_PS5_ZERO_RUN` 16 (one protection, one reservation, a release per contiguous
    piece of direct memory; 1 = a unit at a time);
  - the marks are on the free memory in all (`MKW_PS5_RECLAIM_GATE=total`; `largest` as before): zero units given back
    below 1024 MiB, packing what is missing below 1536 (as D-077 meant), hashing below 2048;
  - packing ahead: below `MKW_PS5_CRAM_HIGH_MIB` 2048 the store packs `MKW_PS5_CRAM_RATE_MIB` 4 MiB/s in a step every
    2 s, and the passes choose idle memory at that rate, instead of bursts of up to 128 MiB at the low mark;
  - new line every 5 s, `platform: mem stalls in 5.0 s`: other threads' waits for back_lock (count, ms, longest), the
    fault handler's time (count, ms, longest; faults on units a pass held), the passes' wall time, lock time, paced and
    given-way time; the `zero reclaim` line carries the lock, pacing and give-way figures of its pass.
- **The GPU heap at its cap.** The cap (`MKW_GPU_MEM_LIMIT` 4608) splits 1536 MiB host heap / 3072 MiB device-local
  heap; images and physical pool chunks need the device-local one, which sat within 256 MiB of its cap for all 8 192
  presents of perf-s1 (heap1 3060/3072 at frame 6450, 958 render targets 1.5 GiB, ASTC 1 GiB, 479 MiB released).
  The game's dynamic resolution (D-082 made it move: scale 0.65-1.0 in races) makes render targets at each new size
  (the reliefs were for 22-44 MB images); the old sizes are released within frames, but the present's trim gave back
  only released entries idle for 64 submissions, 32 MiB a present, so the replay's threads met the cap (vk_mem_relieve:
  trim, send the uploads, wait for the whole GPU, 1.5-27 ms; 28+ in perf-s1, 29 in pfin1) and physical chunks were
  refused (123 in perf-s1, 90 in pfin1, 60 in a row once): a refused chunk is not retried at once, it stays without
  memory and its virtual pages resolve as unmapped until a later request: missing GPU data, not only time.
  - vk_tex_evict.c: a present gives back what is missing to the margin (at least 32 MiB, at most 512 MiB and 256
    entries), released entries idle for `MKW_GPU_TRIM_IDLE` (PS5 16, ~3 frames; elsewhere 64) submissions. The image
    path already destroys released entries of any age when it fails, so this moves the same frees earlier, off the
    replay's threads (the present thread; tex_lock by trylock as before).
  - vk_mem_back.c: a refused chunk makes the next present a level-2 one (released and idle mirrored textures, at least
    twice the refused bytes); its log line is limited (8, then powers of two, with the count).
  - New line every 5 s, `vk: GPU memory in 5.0 s`: reliefs on the replay's threads (count, ms, longest), presents
    after a refused chunk, the presents' frees, the least room a capped heap had.
  - **Not done: a budget that moves between the GPU and the guest.** perf-s1 had 1.5 GiB of the direct pool free while
    the GPU heap was full, but ko1 went down to 356 MiB free and only the store carried it: GPU memory given while the
    pool is roomy can only be taken back if it is released or idle, and live render targets are neither. A bigger
    `MKW_GPU_MEM_LIMIT` is the simple experiment once the trims are measured (5120 with the store on).
- Host test (tests/ps5_mem): never-written zero units given back in runs while the workers read and write them, the
  packing-ahead step, paced passes; the longest single operation is reported and fails the test over 2 s. 20 s runs
  pass plain, small store, ASan+UBSan and TSan (two test-only suppressions: main moves the marks once).
- Risks: the reclaimer above the game's normal threads takes a core for up to a slice (1 ms) at a time; packing ahead
  packs memory earlier (more page-ins if the idle choice is wrong; the quota still halves when a quarter comes back);
  at 16-submission idleness a released render target the game takes back after 3+ frames is made again (its content
  from storage), as the failing image path already did. Built; console runs pending.

## D-091 (2026-11-12) GPU timestamps off by default: the game's dynamic resolution was lowering the picture

- Since D-082 (`MKW_GPU_TIMESTAMPS=1` on the PS5) the game's GPU meter read real times, but they are the frame's
  span, not the GPU's busy time: 9-10 ms a frame with peaks of 33-52 ms whenever the replay was behind, while the GPU
  itself works 3-4 ms a frame (D-083). The game's controller answered by lowering its scale: `dynres: scale 0.715
  (0.650-0.856)`, `0.786`, `0.769` in a 60 fps race (pfin1), 0.9 in a Grand Prix (cr5). That is a softer 3D picture
  for nothing (the frame rate does not depend on the output size: pr1, pr2), and every change of scale creates render
  targets of a new size, which is what ran the device-local heap into its cap (D-090: reliefs of 22-44 MB images).
- The user's rule is that settings must not cost quality. Default 0 everywhere: the meter reads an idle GPU as before
  D-082 and the scale stays at 1.0. `MKW_GPU_TIMESTAMPS=1` remains for a console where the GPU is the limit.

## D-092 (2026-11-12) MKW_VIDEO: a send queue and sender thread, so a slow socket no longer holds the readback ring

Runs title1 (title-screen attract scene, CATCHUP=prev) and fl1 (race, MKW_SUBMIT_CATCHUP=queued) captured ~1 frame in
22 ("ring full"); races race1/fl0/fl2 captured ~all. Why, from the logs and the clips (no console run):
- Not the GPU side. A slot is marked READY in `vk_video_fence_done`, right after each present's `vkWaitForFences`
  on its fence slot (the fence of two presents ago), and the present path is the same in every scene. Presents in
  range matched the ticks (2101 presents, 2072 ticks), so there are no doubled or skipped presents.
- The writer sent each frame itself, blocking in `send()`. The clips show it: title1.mp4 has 92 distinct pictures.
  The first 7 are on consecutive ticks (the 4 slots plus those freed during the first sends). After that the gaps are
  9 to 35 ticks (~0.75 s), one picture at a time. A writer slow to wake would have emptied all READY slots at once
  (runs of 4 consecutive ticks); a writer stuck in send frees one slot per send, and that slot is refilled by the next
  tick. Throughput was ~0.2 MB/s (title1 13.4 MB in 70 s, fl1 9.7 MB in 40 s) against 3.7-5.3 MB/s in the races. fl1
  ran between fl0 and fl2 on the same network and build, so the network did not change. The likely cause: `send()`
  of a 90-150 KB frame blocks several times on a socket buffer that drains piece by piece, and each time the thread
  has to be scheduled again at the lowest priority (750). In scenes where more higher-priority threads are runnable
  (the attract scene; the queued catch-up), that takes a long time. Encoding took 8 ms a frame in every run, so the
  thread ran normally once it had the CPU. UNVERIFIED: the socket buffer size the console grants (now logged).
- Fix: the writer (now below normal, `MKW_VIDEO_PRIO=lowest|below|normal`) encodes into a byte queue
  (`MKW_VIDEO_SENDBUF_MB`, 16). A sender thread at above-normal priority (it uses little CPU and is mostly asleep in
  send) hands the queue to the socket, and asks for a 4 MB send buffer. When the queue is full the packet is dropped
  and counted as "dropped (network behind)", so the ring is always emptied. New log figures: ready-to-encode latency
  (mean and max), network MB/s, the longest send() call, the queue's peak, and the send buffer size granted at
  connect. Together these show whether a future shortfall comes from the CPU, the network or the ring.
- The ordering question (can the title scene show a frame before its rendering is done?): I found no fault in the
  present path. The blit's `vkQueueSubmit2` takes the queue lock, which first flushes the parts the submit thread is
  still holding (`vk_sync_parts_flush`), so the frame's work always comes before the blit on the one graphics queue.
  The present job is handed over only after the replay thread has run that frame's submits in order. The video's
  copy is taken in the same submission as the blit, after it, so the video shows exactly what was on screen. The 93
  title1 frames look right. The user's title-screen glitches therefore look like a rendering problem in that scene,
  not presentation; the next title clip will show them in motion. No switch added.

## D-093 (2026-11-12) Dropping the submit catch-up: read watches for read-backs, a detector for late input reads, snapshots where it finds changes

- The catch-up (`prev`, ~7 ms of a 23 ms traced frame) protects two different things: the game's reads of GPU output
  (read-backs) and the replay's late reads of the game's inputs (vertex, index, storage, indirect, copy sources, the
  CPU-rewritten textures), plus registration order (`MKW_REG_QUEUED`, complete, off). Read traps (`MKW_EARLY_READ=3`)
  cover only read-backs. Write traps on inputs were rejected: a race frame binds 68-113 MiB of vertex ranges and GiBs of
  storage ranges (dr1's traffic census), a PS5 fault costs ~120-170 us and an mprotect 25-60 us, and the GPU reads
  imported memory in place, so a trapped writer can only wait (the catch-up again). Inputs that really change get a
  per-submit copy instead, once a detector names them (docs/PERF_60.md (j)).
- Built (step 1): access watches on the PS5 without `plat_mem_poke` (`plat_mem_watch_page`: 16 KiB blocks; ps5_mem.c
  checks that a no-access protection was taken; `mem_watch_init`); memory_early.c watches and releases whole blocks,
  filler pages neither counted nor waited for; event words as a destination kind (`MKW_EARLY_READ_EVENTS`, PS5 1);
  `MKW_EARLY_READ` PS5 default 0. `MKW_LATE_READ_CMP=<MiB>` (diag/vk_late_cmp.c): input chunks hashed at the submit and
  at the fence, GPU writes told apart, CPU-rewritten textures hashed at the submit and compared at the recording;
  census of distinct MiB per submission by kind. tests/ps5_mem: a 16 KiB block faults once and the hook opens it.
- Defaults unchanged. UNVERIFIED on the console: all of it, including whether a CPU-none, GPU-read-write mprotect is
  taken on pinned memory. Runs lr1 (catch-up 0 with EARLY_READ=3, REG_QUEUED=1 and the detector), lr2 (the same without
  the detector, fps and a video), lr0 (defaults with the detector) decide step 2.
- Host test note: one asan run of tests/ps5_mem reported a failed kernel write (EFAULT retries ran out under asan's
  slowness); the runs before and after passed; the watch check is before the worker threads start.

## D-094 (2026-11-12) GPU-rendered content kept through the trims; released content as an alias source; a hash on take-back

Run title2 (the attract scene, 30 fps, video): single wrong frames at camera cuts. Frame 2100 shows a terrain
polygon stretched across the road; 2105 a white sky and a grey scene; 2135 a dark sky with a large grid-textured
polygon over it. In the same scene the presents' trims gave back 2 225 released textures (1 076 MiB) by present 256,
and a capped heap got as low as 6 MiB of room.
- What "released" means: the game finalized the NVN texture object. Its entry and image are kept for a re-use; when
  the game initializes the same descriptor at the same memory again (entry_of) the entry is taken back with its image.
  On the console the content lives in the memory and survives any number of finalize/initialize rounds. Here it lives
  in the VkImage when the image has memory of its own and the GPU rendered it (render targets RADV cannot bind into
  their pool: the log's "cannot alias its pool memory" 2560x1440 R11G11B10F/RGBA8, 960x540, 640x360; or a mirrored
  texture rendered since its last write-back). Destroyed and made again, such a texture starts cleared to zero
  (GPU-only storage) or from storage the GPU never wrote (mirrored). If the game samples it before rendering it again,
  that shows for one frame. A view's own buffers coming back after a camera cut are such a case. The D-090 trims
  (released entries idle for 16 submissions given back at each present) made it frequent.
- Fix (vk_tex_evict.c, vk_tex_image.c, vk_tex_alias.c): `tex_unique_gpu` (own memory, GPU-written, not mirrored or
  not written back).
  - The present trims keep such entries until they have been idle for `MKW_GPU_TRIM_KEEP_GPU` submissions
    (default 4800, ~20 s at 30 fps; 0 = as before).
  - Every other give-back path (level-2 trims, an image allocation that fails) takes the entries that can be made
    again exactly first (`rel_give_back`).
  - A new texture at an address with no live entry takes a released entry's GPU content as its alias source
    (formats alias_compatible allows, so not R11G11B10F<->RGBA8) before that entry goes. Before, released entries
    there were destroyed first and the new image started empty.
  - Log lines: "lost GPU content: texture ... made again N submissions after its image was given back" counts the
    remaining losses; the 5 s GPU-memory line adds how often a trim kept such an entry.
- Also: a released mirrored entry taken back hashes its storage at its next check (`hash_now`), whatever MKW_TEX_HASH's
  interval and backoff say. While released, its memory may have received another texture's data (the world streams in
  at camera cuts), and the old image would have been shown for up to 8 checks / 250 ms.
- Not the cause, from title2: the linear RGBA16F 4-8 x 98-153 textures (bone palettes, D-078 "exact") had 0-27 changes per
  5 s; pipeline waits all satisfied.
- UNVERIFIED on the console. Memory: the kept entries stay counted against MKW_GPU_MEM_LIMIT until the image path
  needs them (then they go last), so more vk_mem_relieve waits are possible (the 5 s line's "reliefs").
- **Runs lr0-lr2** (PERF_60.md (j), results and analysis): catch-up off with `MKW_EARLY_READ=3` and
  `MKW_REG_QUEUED=1`: 0 early reads and 0 waits (only event words were ever watched), 0 input chunks changed between the
  submit and the fence (vertex ~13 MiB, storage ~23.5 MiB a submission; the same under `prev`), 0 one-frame flashes on
  lr2's video; the late-read lines are CPU-rewritten textures changing between the submit and the recording identically
  under `prev` (an 8 MiB R8 linear texture 4 times a race: an existing, small hazard). Frame rate unchanged (lr2
  54.9/58.4/56.9 against dr1 52.5/57.8/56.9): the guests' fence waits fell from ~500 to 21 ms a second, but the frames
  are held to the vsync by the frame step and the tail (frames over 25/50 ms) is the replay's, in both modes. Defaults
  stay `prev`; the relaxed combination is proven clean and kept as a switch set.
- The replay thread waits in `vk_present_drain` before each queued texture release (~15 a frame), through the present
  thread's pacing wait and flip: 2.3-6.6 ms a frame of "drain" in the frame split. `MKW_RELEASE_DRAIN=blit` (default
  "flip", as before; vk_backend.c): it waits until the pending blit is submitted only; the release marks the entry and
  its image goes through deferred destruction after the blit's fence. Built, not run.

## D-095 (2026-11-12) The display's vblank clock and a vblank-locked present (MKW_PRESENT_PACE=vblank)

- The free 60.000 Hz grid's phase against the 59.94 Hz vblanks is the slack of every frame the pacing held; it
  drifts through 0..16.7 ms every ~16.7 s, so a few ms of lateness cost a vblank part of the time (corrects D-089).
  The doubled vblanks over time cannot fall below 59.94 minus the frames made (5.7% at rd0's 56.7 fps).
- gfx_window_ps5.c: a "vblank" thread reads VideoOut's vblank count and the flip on screen once a vblank (handle found
  by probing 0..63 with GetFlipStatus; a PS5_Mesa patch `tools/ps5/patches/ps5_mesa-videoout-handle.patch` adds
  `wsi_videoout_handle()` for a build with `-DMKW_RADV_VIDEOOUT_HANDLE`, not applied: the title's link refuses an
  unresolved weak symbol); vblank times from polls every 32nd vblank, period measured. A `display:` line each minute:
  vblanks each flip stayed on screen (1/2/3/4+) and whether that matched its frame's steps (even / held longer /
  shorter). Off with `MKW_DISPLAY_LOG=0`. The vblank status layout (count in word 0) is the PS4 one: UNVERIFIED,
  checked at start.
- `MKW_PRESENT_PACE=vblank` (default off): targets on the display's vblanks one hold apart, released
  `MKW_PACE_SLACK_MS` (auto: margin + p95 lateness, 2..12 ms, ±2 ms a minute; start 6) before; a frame that cannot make
  its vblank (`MKW_PACE_MARGIN_MS`, default 1, UNVERIFIED) moves every later target by what it lost. FIFO outputs only
  (59.94 and 119.88 Hz); under VRR the content pacing of D-089 stays.
- Two runs asked: dv0 (today's settings: the display truth), dv1 (`MKW_PRESENT_PACE=vblank`).

## D-096 (2026-11-12) dv0/dv1 read: the clock's start-up fixed, dv1 was the grid, MKW_PRESENT_PACE=fifo

- The vblank clock did not start in dv0/dv1: the start-up poll gave up after 4 ms, under one vblank. Now 40 ms. RADV's
  handle (0x4e100000) and the vblank status call worked.
- With no clock `MKW_PRESENT_PACE=vblank` falls back to the 60 Hz grid with no side effect: dv1 ran the same pacing as
  dv0; their gain over rd0 is not D-095 (its default path is unchanged in effect). The rebuilt RADV emptied the
  pipeline cache, and the dv runs had half rd0's page faults: the likely cause, UNVERIFIED.
- `MKW_PRESENT_PACE=fifo` added (no host slot; RADV's FIFO back-pressure paces). The default stays the grid until a
  run shows fifo or vblank better on the `display:` lines.
- Runs asked: dv2 (default), dv3 (`MKW_PRESENT_PACE=fifo`).

## D-097 (2026-11-12) The vblank thread's stall (uninitialised residual) fixed; dv4 voided

- dv2-dv4 had no `display:` line: an uninitialised residual wrapped the vblank thread's wake-up ~2^63 ns ahead after
  its first vblank, and the grid it published carried the garbage, so dv4's vblank lock ran on a meaningless phase
  and its "could not make their vblank" count says nothing. Fixed (initialised residuals, sleeps capped at 50 ms,
  offsets over a vblank restart the baseline, a stall reported by the present thread's minute line).
- Defaults unchanged: the 60 Hz grid. dv2 (grid) and dv3 (fifo) at 57-58 fps with the warm pipeline cache: no pacing
  mode changes the rate. Run asked: dv5 (default) for the first `display:` lines.


## D-098 (2026-11-12) Console results of the afternoon

- **The title scene's garbage frames** (the user's report from the title2 clip: single frames with a white sky, a
  grid pattern in the sky, stretched polygons across the road) came from the present trims giving back released
  textures whose image alone held GPU-rendered content. With the trims off the same scene had no such frame (title3);
  with D-094's fix and the trims on, none either (title4: every flagged group opened at full size; the flags there
  were repeated frames where the recorder dropped 136 frames to the network). The frame-differencing script alone is
  not proof: flagged frames must be looked at.
- **What the display shows** (D-095 to D-097, run dv5, default grid pacing, a 24-racer race in 60 fps mode at
  57-58 fps): a frame is on screen for one vblank 94.8-98.2% of the time, two 1.5-4.7%, three 0.1-0.4%; held
  longer than the game time it advanced 1.4-4.1%. That is near the floor for the frames made. `MKW_PRESENT_PACE=fifo`
  (dv3) and `=vblank` (dv6, the first valid run of the lock) are no better: the grid stays the default at 59.94 Hz.
  The lock and the display clock need RADV's `wsi_videoout_handle()` (PS5_Mesa branch mkw-videoout-handle,
  cc0d2bd7994; `MKW_RT_DEFS` in build-mkwr.sh).
- **Changes that measured no gain**: the submit catch-up dropped (lr2, D-093), `MKW_RELEASE_DRAIN=blit` (rd1), the
  pool finalize without a wait (pfin1, D-088: kept, harmless), the generated code at -O2 (o2a, o2b).
- **A false lead to remember**: runs dv0 and dv1 showed 59-59.9 fps. They were not the same scene: with the pipeline
  cache rejected after the RADV rebuild the boot timing changed, the script's presses landed elsewhere, and the
  "race" began at 39 s instead of ~70 s and never reached its results. Empty cache (pc1, pc3), invalid cache (pcb1,
  pcb2) and no display thread (dv7, dv8) all give 57-58. Compare runs only after checking ReadyRace (~70 s) and
  the results (~238 s).
- `MKW_GPU_TIMESTAMPS` off (D-091) also removed the memory pressure of a race: 2.3 GiB free, no reclaim passes, no
  reliefs (dr1).

## D-099 (2026-11-12) The late frames are our own log lines: the PS5 log written by a thread of its own (MKW_PS5_LOG_ASYNC)

- **Finding** (docs/PERF_60.md (l), from tl1, dv5, perf-s1 and klog.txt): a log line costs the thread that writes it
  ~40-46 us a byte (~6-8 ms a line) on the PS5, because `sceKernelDebugOutText` returns only when the line is out
  (the console log never carried more than ~12 KB/s; that it is a serial console behind it is UNVERIFIED). Evidence:
  tl1's 107-118 ms frames with 7-10 ms of replay fall on the 5 s tick (5467, 6195, 6448, 6674 on the tick's frame,
  the rest within calibration error) where `MKW_REPLAY_CENSUS` writes 12 lines (~2.25 KB) on the replay thread: +92 ms;
  perf-s1's frames 9001/10801/12601/14401 (~195 ms) follow the 27-28 lines (~3.8 KB) `MKW_TRACE=perf` writes every
  1800th frame: +176 ms. dv5's race logs ~63 KB a minute, ~2.8 s of stalls a minute at that price, almost all on
  threads the frame waits for (replay thread, present path, game main thread, guest kernel, render workers), from ~10
  sources on 5 s clocks of their own plus the ASTC progress line: ~120-200 stalls of 4-40 ms a minute against 110-150
  frames a minute over 25 ms. D-075's "logging is not a problem" counted bytes, not the cost to the thread.
- **Not the cause**: the texture hash's deadlines (texture upload 0-13.6 ms in the worst frames, 0.03-0.08 ms a frame),
  the pipeline-cache piece writer, the reclaimer (no passes), the stats thread.
- **Change** (ps5_sys.c; main.c, dispatch.c, ps5_mem.c, perf.c): `MKW_PS5_LOG_ASYNC` (PS5 default 1; 0 = every line
  on its caller's thread as before). Lines are copied into a 1 MiB ring under a spin lock; the "ps5 log" thread (below
  normal, polling every 5 ms so callers never pay a wake) writes the console log line by line and mkw.log in one write
  per batch. A full ring makes the caller wait (no line lost, counted); a line from a signal handler on a thread inside
  the ring goes out at once; `plat_exit`, `rt_fatal` (`rt_log_flush`) and a fatal signal flush the ring first, so the
  crash report and `done` still reach the harness after everything queued.
- **New figures**: `platform: log writer in 60 s` (console log lines, KiB, ms, us a byte, longest call; file writes;
  ring peak; waits for room; lines written by their own thread) and `log lines` (ms, all threads' time writing log
  lines since the previous present) on the `frametime: worst frame` and `mean per frame` lines.
- **Runs lg1 (defaults) and lg0 (`MKW_PS5_LOG_ASYNC=0`), same build and scene** (PERF_60.md (l)): the console log
  costs 22-30 us a byte (longest call 15-46 ms), the file 0.2-1.0 s a minute (longest write 3-6 ms); in lg0 worst
  frames carry 47-80 ms of `log lines`, in lg1 none. Frames over 25 ms a race minute 144/125/66/95 against
  227/154/116; fps 53.7/55.0/57.3/57.3 against 51.9/54.4/58.5, within noise. The stalls moved frames from 25-40 ms
  into 17-25 ms, which still miss their vblank: the log lines were a structured slice of the tail, not the fps gap.
  Kept on (default 1): it removes the stalls and keeps diagnostic runs (census, `MKW_TRACE=perf`) from making their
  own 90-180 ms frames. What is left: the body (frames 1-8 ms over a vblank: pipeline throughput) and the replay
  spikes (40-200 ms, 8-16 a minute, no log/pipeline/upload time); next counters in PERF_60.md (l).
- Fix after lg0: `plat_log_spent_ns` read sums the minute line resets (lg0's `log lines` mean underflowed); now a
  total of its own, callers only (built, not run).

## D-100 (2026-11-12) A quiet log level for play (MKW_LOG); the profiler's stall mode for the replay spikes

- **Quiet by default on the PS5** (`MKW_LOG`, ps5_sys.c): even on the writer thread (D-099) the console log costs ~25 us
  a byte, 1.7-2 s of a thread a race minute at the old volume, and a system call a line. `quiet` (the default) does not
  write the periodic diagnostics (the 5 s stats lines, the ASTC progress line, census, timeline, `perf:`, the minute
  `present:`/`display:` histograms, the frametime block except its first line, and the like: the table `quiet_drop`);
  errors, warnings, one-off events and `frametime: 60 s` (one status line a minute) stay. `MKW_LOG=verbose` writes
  everything as before; tools/ps5/harness.sh writes `MKW_LOG=verbose` into env.txt (its summaries and our analyses
  read the periodic lines); a KEY=VALUE argument overrides it. Dropped at the sink, so both the console log and mkw.log
  follow the level.
- **What is left after D-099** (lg1, PERF_60.md (m)): the worst frames are all "replay" (40-220 ms, `log lines` 0, no
  pipeline or upload time) and no longer fall on the 5 s tick; the fps loss is mostly frames 1-8 ms over a vblank. The
  logs cannot say where the replay thread is in those 40-200 ms. **Stall mode of the PS5 profiler**
  (`MKW_PS5_PROF=<hz> MKW_PS5_PROF_STALL_MS=<ms>`, ps5.c): a tick samples only while the replay's current recording
  (vk_sync_submit, perf.c `perf_stall_since`) has run that long, and only the threads named by `MKW_PS5_PROF_THREADS`
  (default in this mode: "vk ": replay, chunk threads, submit, completion, present; no guest thread is signalled: r5's
  crash was SIGPROF in guest code). Wall samples; `prof: stall mode:` per report (ticks, recordings sampled, longest);
  tools/ps5/prof.py resolves it against the build's llvm-pie.elf (RADV is linked in, so its functions resolve too).

## D-101 (2026-11-12) Reusing a repeating frame's translated commands: measure first (MKW_REUSE_CENSUS), then per-draw reuse on the chunk threads

- **Analysis** (docs/PERF_60.md (n)): the big submission's recording is 24-35 ms of chunk CPU a frame, ~12 us a draw, of
  which ~8.6 us is our own per-draw work (m4) and ~3 us the driver and contention. Upstream's PC measurements: 87.5 % of a
  race frame's draws repeat the frame *two* before at the NVN level without uniform addresses, 96-98 % of descriptor sets
  repeat with uniform buffers dynamic, MKW_REUSE took -4.3 ms of a 19 ms serial replay. Of the options: (a) per-draw reuse
  saves our part (~10 ms of chunk CPU a frame expected, ~2.5-3.5 ms of span) and is the one worth building; (b) reusing a
  pass's command buffer is blocked by the pushed descriptors' per-submission uniform copy offsets and by whole-pass
  repetition being rare, and saves only the driver's part beyond (a); (c) descriptor sets by contents measured slower
  upstream (0.38 -> 0.8 us a draw); (d) the repeated dynamic state (~14 000 of ~30 000 commands a frame) is what
  `MKW_DYN_DIFF=1` (built, chunk-safe by the code) leaves out: 1-2 ms of chunk CPU expected, a run decides.
- **Built: `MKW_REUSE_CENSUS=1`** (default 0; gfx/vk/device/vk_rec_census.c, hooks in vk_exec.c, vk_exec_par.c,
  vk_exec_bind.c, vk_exec_draw.c, vk_rec.c): per draw, its NVN run and the Vulkan state it is made with, strict and loose,
  and its command run; every 16th large submission compared with the two before at the same place and anywhere; the
  loose NVN run's prediction of the loose Vulkan state and the parts that differ; commands repeating the bound value per
  command; the driver's ns per command (1 in 8 timed); prepare_draw's stages over every recording thread. `rcn:` lines
  every 5 s; costs ~1 us a draw.
- **Built: local packets** (vk_rec.c `rec_local_begin`/`rec_local_end`, `OWNED` in vk_rec_int.h): a thread records its
  own command buffer through the recorder's packet encoding, each packet made at once on that thread. Used by the census
  on the chunk threads, and the capture path per-draw reuse needs there (upstream's capture reads the ring, serial only).
  Off: one thread-local load per vkCmd. MKW_REUSE's ring checks now use `OWNED_RING` (unchanged behaviour).
- **Not built yet, by design:** the per-draw reuse itself. It waits for the census (gate: loose Vulkan state repeating for
  >= 70 % of draws, the NVN run predicting it for >= 95 %, our stages >= 60 % of chunk CPU), then comes with
  `MKW_REUSE_CHECK=1` (every hit also recorded normally and its strict Vulkan state hash compared) and a video before any
  default. Design in PERF_60.md (n).
- Runs asked: rc1 `MKW_REUSE_CENSUS=1`, rc2 `MKW_REUSE_CENSUS=1 MKW_DYN_DIFF=1`. UNVERIFIED on the console: all of it.

## D-102 (2026-11-12) Pipelines shipped with the title: a console's cache as a seed, the warm-up in the background

The user's idea: precompile every rendering pipeline with the build so it ships in the .pkg. The SPIR-V already is
(11 561 programs); the GPU pipelines are compiled by RADV at first use and kept in `pipeline-cache.bin`, which is
dropped at every driver change ("written by another device or driver; starting empty"), after which a session hitches
while ~2 000 pipelines compile. Done (built, NOT run on the console):

- **The seed** (`vk_pipeline.c cache_load`, `vk_pipe_delta.c pipe_records_load`): when the own cache is missing,
  empty or another driver's, the title takes `pipeline-cache.seed.bin` from `MKW_PIPE_SEED` (a folder; `0` off), else
  `/app0/game` on the PS5 (a packaged title too), else the cache's folder. Its records (the delta format) must all
  carry this driver's header (vendor, device, cache UUID) or none is used. Not written whole at that start (a whole
  save copies the cache under the driver's lock, D-070): the seed is taken again at each start until the own pieces are
  compacted into an own main file. The keys (`.keys`), use history (`.use`) and unions (`.vsouts`) are taken when the
  console has none of its own. New line at every start: `vk_pipeline: driver pipeline cache UUID ...`.
- **The UUID is deterministic already**: PS5_Vulkan's `build-radv.sh` passes `-Dradv-build-id=<mesa revision>`, and
  `radv_device_get_cache_uuid` hashes those 20 bytes with BLAKE3 (no LLVM): cc0d2bd7994 gives
  `0f98d10307665cda6711b0f22de4bcb9` (computed by `tools/ps5/pipeline-seed-tool.c`; UNVERIFIED until the console logs
  it). vendor 0x1002, device 0 (the PS5 winsys). So a seed is valid for every console with the same RADV build, and the
  builder can tell a stale one from the revision it links (`pipeline-seed.sh check`: the archive's PROVENANCE.txt in the
  build volume). No PS5_Mesa patch needed for this.
- **Vertex output unions kept across runs** (`vk_pipe_layout.c`, `pipeline-vsouts.bin`): with stage-independent
  layouts a vertex shader declares the union of the inputs of every fragment shader met with it; that union was built
  from what a run had met so far, so the module, and the cache key, changed with the order of play (with the boot
  prebuild off, as on the PS5). A vertex program met first in a run now starts from its saved union. Without this a
  seed from one console's history would miss on another's.
- **Use history** (`pipeline-keys.use`, 16 runs): the records each run used, in first-use order (record indices: the key
  file is append-only; a warmed pipeline counts at its first lookup).
- **`MKW_PIPE_WARM`** (PS5 default 1; `all`; `bake`; `0`): the boot prebuild stalled the PS5's boot (23 549 records),
  so it is off there. The warm builds records while the game runs: most used (recent runs weigh more), then first-use
  order, `MKW_PIPE_WARM_MAX` 4000; a draw's first use of a record brings the 48 that followed it in its earlier run to
  the front (a course's pipelines come together; the per-course order the user asked about: the records carry no course,
  seqwatch is off in play and its nodes do not name courses, so co-occurrence stands in). Jobs go to the pool's low
  queue as prebuild jobs: below normal priority, at most `MKW_PIPE_LOW_MAX` (PS5 1) worker, two queued at most, a draw
  that needs one takes it over (promote), `MKW_PIPE_WARM_MS` (4) ms of build time per 16.7 ms. Why it cannot stall a
  frame (by construction, UNVERIFIED): no warm work runs on the replay, render or present threads; the feeder holds
  P.lock only for queue bookkeeping and the layout lookup (as a draw's own miss does); shader files are read without the
  lock; the two workers that draws' libraries need are never taken; the boot does not wait for any of it (the plan is a
  sort of the history). What can still cost: CPU and memory bandwidth of one low-priority worker, and the GPU memory of
  up to 4000 extra pipelines (a session builds ~2 600 anyway).
- **`MKW_PIPE_WARM=bake`** (the tour's last run): every record, its stage libraries too, built on the warm thread and
  the pipelines dropped: the cache gets each with the final unions.
- **Tools**: `tools/ps5/harvest-pipelines.sh` (FTP pull, `--from`, `--packaged`; refuses another RADV's cache),
  `tools/ps5/pipeline-seed.sh rev|uuid|check|stage`, `tools/ps5/harvest-tour.sh` (every cup of `race-gp.txt` with the
  `#CUP` presses, KO, Free Roam, VS, 2 players, pause, then the bake and the harvest: ~7 h). `build-mkwr.sh` stages a
  current seed into the title folder's `game/`, `make-pkg.sh` into the image (`--pipelines DIR`, `--no-pipelines`),
  the builder has a `pipelines` stage (informational) and the package key follows the seed. `check-clean.sh` and
  `.gitignore` keep cache files out of git.
- **Offline compile (step 3): not done; feasible with work, plan.** What the console checks: the header (vendor 0x1002,
  device 0, the UUID above: reproducible on Linux with the same `-Dradv-build-id`), then per entry RADV's key, which
  hashes `device->cache_hash` = BLAKE3(pointer size, ac_compiler_info, compiler_info.hw, compiler_info.key) with the
  pipeline's SPIR-V, layout and state. So the host must describe exactly the PS5's GPU (`radv_ps5_describe_gpu`:
  NAVI21's identity with GFX1013's traits, no flat scratch, emulated strict vertex order, no legacy GS) and create
  the device with the same features and extensions as `vk_device.c` does on the console. `RADV_FORCE_FAMILY` / the null
  winsys are gone from this Mesa (`AMD_FORCE_FAMILY` "has been removed. Please use AMDGPU drm-shim"), and drm-shim's
  navi21 is a different radeon_info, so a different `cache_hash`: zero hits. Needed: (1) a PS5_Mesa patch giving the
  PS5 winsys an offline mode for a Linux host build (the description is pure data but for
  `radv_ps5_memory_pool_bytes`; buffers from malloc for shader uploads, no submission), built with the same build id;
  (2) a Linux CLI from our pipeline code (`vk_pipe_*`, `gfx_shader` loader, SPIR-V patches) that runs the bake over
  the keys, the unions and `spirv/` and writes the seed; (3) a check on the console: a run with a fresh cache path and
  the offline seed must show "compiled" near 0 in its `cache piece` lines. Risks: host-dependent compiler output (none
  known: both x86-64), features the console enables that the host build would not report.

## D-103 (2026-11-12) ASTC textures baked at build time (`MKW_TEX_BAKED`), storage checks of baked images by a sample (`MKW_TEX_BAKED_STATIC`)

The user asked for everything rendering does at run time to be made by the build script. For textures: the GPU's ASTC
decode and BC7/BC1 encode at upload (bursts at loads) done once on the Mac, and the knowledge that the RomFS's textures
do not change. Plan, numbers and format: `docs/TEXTURE_BAKE.md`. Built and checked on the Mac; **not run on the console**.

- **What MKW_TEXPRE was** (`vk_texpre.c`, off): the runtime records ASTC storage it uploads (`texpre/src`), `mkw
  --texpre` encodes those with bc7enc, keyed by the XXH3 of the storage; BC7 only, one file per texture, only what a
  session met, and slower than the GPU in the menus (3 088 against 1 543 ms, 31/10). It stays as it was; the bake
  replaces its purpose.
- **Enumeration** (`tools/ps5/bake-textures.sh scan`, 12 s): 88 718 textures in 58 331 BNTX (`.bntx.zs`, SARC
  archives, the BNTX inside `Effect/` and `Font/`); 57 073 distinct ASTC, 37.2 G texels, 10.5 GiB; every layout equal
  to the runtime's `nvn_tex_layout` (0 differ). Kinds as `create_tex` picks them with the PS5's defaults (the rules
  moved to `vk_texbake.h`, `texbake_kind`, shared): RGBA8 under 256x256 34 582, RGBA8 UI 1 987, BC7 5 808 (22.3 G
  texels), BC1 14 696 (14.0 G). Baked: 30.7 GiB raw, **~11-16.5 GiB with zstd (plan 16)**.
- **Baker** (`tools/ps5/bake-textures.c`, `bake-textures-bc.cpp`; built by `bake-textures.sh` with the runtime's
  `nvn_tex.c`, `tex_deswizzle.c`, `tex_astc.c` and bc7enc): the runtime's deswizzle and ASTC decoder (bit-exact with the
  GPU's), then per block the better (squared error against the decoded texels) of the offline encoder (bc7enc, modes 1,
  5, 6, 7, uber 4; BC1 ours) and a C port of the runtime's GPU encoder: never worse than today's, per block. zstd 12
  frames of whole block rows (at most 2 MiB) per region, one pack with a sorted index (`texbake.pak`). Incremental
  (`.done`, index rewritten every minute), parallel inside a texture (8 threads, ~300 MB). Measured 11-19 M texels/s:
  a full bake ~1-1.5 h. `verify` reads a pack back as the runtime does. Builder stage `textures` (`--with-textures`,
  keyed by the baker's sources, resumes, clones the pack to `out/data/`).
- **Quality** (`--psnr`, per texture against the ASTC decode, all levels): `Stage_FirstCircuit` + `Layout/`: BC7 47.65 dB
  baked against 43.93 for the runtime's encoder (+3.7 mean, +0.14 least), BC1 39.49 against 39.14 (+0.35, +0.03 least);
  worst baked 30.69 dB (a BC1 "Mix" map; runtime 30.43); 1 % sample: worst 25.90 (BC1 baked light; runtime 25.63); 0
  textures worse than the runtime anywhere. Memory: the same kinds as today, so the same. RGBA8 as BC7 was measured
  and rejected: `Layout/`'s 4 183 RGBA8 textures would average 42.3 dB as offline BC7, 458 reach 50 dB, worst 14.9.
- **Runtime** (`vk_texbake.c`): `MKW_TEX_BAKED=1` (texbake.pak beside the RomFS image, the built-in RomFS path, the
  executable or its `game/`) or `=<file>`; off by default. At an ASTC upload (GPU decoder path, not the pad-art
  pictures, not `MKW_ASTC=check`) the storage hash refresh just took is looked up (binary search); an entry of the same
  format, size, levels, layers and kind is read in chunks of whole frames of at most `MKW_STAGING_MAX_MIB`, decoded
  into staging (4 threads for chunks of 4 MiB or more) and copied: no `vk_astc_record`. Misses and failures take the
  GPU path. Logs: the pack at first use, hits at 1, 2, 4..., a 5-s line (hits, MiB, ms, misses, other shape, failed,
  sample checks), the first 16 misses with shape and hash.
- **Part B** (`MKW_TEX_BAKED_STATIC`, default 1 with the bake): from the code the CPU rewrites glyph caches and
  generated maps, never RomFS ASTC; what can change a baked image's storage is another texture loaded into the same
  memory. No hook on the NVN texture object's re-initialisation in our scope, so the due checks stay (same cadence)
  but hash a 4 KiB sample (64 x 64 bytes spread) instead of the storage; equal counts as unchanged ("checks skipped as
  baked-static" in `vk: texture hash:`), different runs the full hash. Checked on the whole RomFS: 230 of the 57 073
  share shape and sample with another texture of other content; the bake flags them and they keep the full hash.
  WriteTexels, take-backs (D-094) and the CPU-rewritten set (D-078) always hash fully.
- Title built (`logs/build-tex.txt`). A trial pack (`Stage_FirstCircuit` + all of `Layout/`: 4 473 textures, 433 MiB)
  is at `$MKW_WORK_DIR/texbake/trial/texbake.pak`. The full bake was **not** run: ~16 GiB and this Mac has under 2 GiB
  free.
- **Console check (for the user)**: (1) the title from `tools/ps5/build-mkwr.sh` as usual; (2) the trial pack next to
  the console's `romfs.img`: `curl -T "$MKW_WORK_DIR/texbake/trial/texbake.pak"
  ftp://$PS5_HOST:2121/data/homebrew/PPSA99203/game/texbake.pak` (development title; `/data/mkw/game/` for the
  package); (3) `tools/ps5/harness.sh tb0 tools/ps5/race-gp.txt 600 MKW_TEX_BAKED=0 MKW_GPU_PROFILE=1
  MKW_SHOTS=1800-36000:1800` and the same as `tb1` with `MKW_TEX_BAKED=1`. Pass: `vk: baked textures: 4473 in ...`,
  `uploads from the bake so far` climbing in the menus and on the course, the 5-s lines with hits and few "not in it"
  on the `Stage_FirstCircuit` course (if race-gp.txt reaches it; else the menus), the `gpu: ms a frame` astc group lower than tb0's at the loads, `checks skipped as
  baked-static` in the texture hash lines, the same pictures (shots) as tb0, no `does not fit` or `failed` lines. Then
  the full bake when the Mac has ~17 GiB free, and `MKW_TEX_BAKED=1` as the PS5 default after a run with it.
- **rc1/rc2 read (same entry, later the same day; PERF_60.md (n) results):** draw positions move (1 600-2 650 draws a big
  submission), so repetition is as multisets: NVN runs 83-90 % equal to the frame two before, the loose Vulkan state 57-76 %,
  the emitted command runs 5-13 % (so (b) is out). Our own work is 80-85 % of the chunk CPU; the driver 171-181 ns a call.
  51-58 % of the commands repeat the bound value. **`MKW_DYN_DIFF` PS5 default 1** (vk_exec_draw.c): rc2 made 12 000
  commands a frame instead of 22 000-34 000, pipeline bind and state 1.0-1.1 us a draw instead of 1.8-2.2, +0.8-1.2 fps.
  **Per-draw reuse not built**: the repetition gate is met in about half the windows, prediction was not measurable as
  designed, and what a hit can skip, against the per-submission work it keeps and the key and validation it adds, comes to
  ~3 ms of chunk CPU a frame (~0.7 ms of span): too little for a mechanism that flashes a mesh when a check misses. Next:
  the texture lock contention (0.3-1.5 us a draw on the chunk threads) and the first-binding checks.

## D-104 (2026-11-12) A clean repository: decrypted dumps only, a stronger guard, the title name from the owner's side

The user asked for a build pipeline that holds nothing a rights holder could claim ("not that I'm releasing it but it's a
good practice"): our code and licensed code only, everything from the game made on the owner's machine from the owner's
copy. Audit and record: `docs/CLEAN_REPO.md` (an engineering record, not legal advice).

- **The builder takes decrypted dumps only.** `tools/pkgbuilder/dump.py` no longer unpacks NSP/XCI/NCA through a
  user-supplied hactool (`MKW_HACTOOL`) with the user's keys (`MKW_KEYS`): it recognises those containers (and NSZ/XCZ)
  and stops with "provide a decrypted dump", nothing run, no keys read. The doctor no longer lists the two variables;
  BUILD.md, README.md, DEPENDENCIES.md follow. Why: decrypting (or orchestrating it) is the sensitive part of the
  pipeline, and the owner's tested route never needed it. Tests: `test_detect.py` 16/16 (the four containers refused).
- **Guard**: `tools/pkgbuilder/check-clean.sh [tree|staged|history]` (logic in `check_clean.py`): hard findings (game
  containers and asset formats by extension and magic, SPIR-V, ASTC/KTX/DDS, ELF/Mach-O/PE/SELF, SQLite, packages,
  lifted C, key lines, private keys, certificates, tokens, forbidden names and folders) and soft ones (any binary,
  > 2 MiB, pictures > 32 KiB, fonts and media, SPIR-V embedded as text) that only `tools/pkgbuilder/clean-allow.txt`
  can allow; a warning on dense hex tables. `tools/install-hooks.sh` (pre-commit on staged content; not installed in
  this clone yet: other work was being committed), `tools/ci-clean.sh` (tree + history + dump tests). Checked on planted
  files (NSO magic, a key line, a 40 KB PNG, a KTX header: all refused) in a scratch clone.
- **History**: all refs, 2 182 blob/path pairs: nothing game-derived or sensitive ever committed; the only binary is the
  Roboto font. No rewrite needed.
- **Title name**: `titles/mkw/param.json` holds a neutral default ("Native Port"); `tools/pkgbuilder/title_name.py`
  gives `MKW_TITLE_NAME` (config/local.env, set on this Mac to the game's name so the package is unchanged), else the
  first title of a `*.nacp` in the dump (layout UNVERIFIED for Switch 2), else the default; `build-mkwr.sh` writes it
  into the title's copy. A change of the name rebuilds nothing by itself: `--force title`.
- **Docs**: the jailbreak entry and the dumping route (REFERENCES.md, a line of BUILD.md and of BINARY_MAP.md) moved to
  `docs/private/CONSOLE_AND_DUMP.md` (gitignored; not versioned: keep a backup). DEPENDENCIES.md gains the vendored
  pieces it lacked (h1k421's nvn.h, deko3d, FSR 1, Roboto, DocumentSASS/nvsass, the save editor's item ids,
  gamepad-viewer). GPL check: our tree against the local clones of EglantinePS5, Hookshot, echora and eden-nx2 notes:
  no copied code (the overlaps are MIT/zlib sources both took from the same origin).
- **Left to the user** (CLEAN_REPO.md, "Judgement calls"): patch-site instruction words, the 1 370 item ids of
  `unlock_ids.c`, the NVN2 driver answers of `nvn2_devinfo.inc`, import name lists, internal node and texture names and
  hashes, the game's name in documents and identifiers, console operational notes still in tracked docs, the fPKG and
  fake-signing tools the scripts fetch and run, tag-only pins of some library downloads.

## D-105 (2026-11-12) Texture leases: a draw's first binding of a slot in a submission without the texture lock (MKW_TEX_LEASE)

- **What the lock guarded on the draw path** (vk_exec_bind.c tex_info, vk_tex_slots.c vk_texture_by_id_locked): memo hits
  (5-6 a draw) were already lock-free; the lock was taken for a slot's first binding in a submission on each recording
  thread (0.4-0.8 a draw, unless another chunk had checked it: `vk_texture_checked`) and for memo misses (0.1-0.5 a draw).
  That first lookup (a) re-resolves the slot when its address's entries changed, (b) runs the entry's freshness check
  (`make_fresh_snap`: nothing for render targets and other never-uploaded storage; on the PS5 untracked storage counts a
  check towards its hash interval, MKW_TEX_HASH/_MAX/_MS, hashing and uploading only when due), (c) stamps the entry in use
  for this submission (`seen`: evictions and destroy_idle keep such an entry for the submission). rc1: 0.3-1.5 us a draw
  waiting for the lock.
- **Change** (PS5 default on, `MKW_TEX_LEASE=0` the old path; vk_tex_slots.c "texture leases"): a first lookup whose check
  did nothing grants the slot a lease of k submissions (32 for never-uploaded entries; for untracked storage the checks
  left before the hash is due by count, at most 32, and only until it is due by time). A leased first binding skips the
  lock. **Invariant**: a leased binding gets exactly what the locked lookup would have given: the same image and view (the
  descriptor memo's own validation, unchanged), a freshness check that would have done nothing, and the in-use stamp.
  Ensured by: the lease ends at a registration of the slot (cleared), at any change of its address's entries (agen: created,
  dropped, released, taken back), at anything that makes the next check do work (`tex_lease_drop`: an upload, WriteTexels,
  D-094's take-back hash, D-078's exact set), at the hash's due time; the skipped checks are counted at the grant, so the
  next hash comes at the same binding as before or earlier; `seen_until` covers the lease and every eviction and
  destroy_idle treats a covered entry as in use (destroy waits for the submission being recorded). D-103's baked-static
  sample runs only when a hash is due: unchanged. Guard mode (`MKW_GPU_GUARD`) grants no lease.
- **`MKW_TEX_BIND_CHECK=N`**: leases are granted without counting ahead; for N presented frames from the first leased
  binding, every leased binding also takes the locked lookup (which must upload nothing: an upload means a missed
  invalidation) and resolves its descriptor again (which must equal the memo's); after N frames leases go unused. Lines
  `vk: texture leases in the last N frames` (leased, checked, uploaded while leased, other descriptor) and `vk: texture bind
  check over`. Memory: two 8 MiB tables per slot id.
- Not done (measured small or not cheap): c0 (0.7 us a draw: refilled per draw because the base instance is in it) and
  the uniform blocks (0.9 us: a snapshot lookup per block); the memo misses after re-registrations (each recording
  thread misses once per re-registered slot).
- UNVERIFIED on the console. Runs asked: tbc (`MKW_TEX_BIND_CHECK=20000`, the whole run checked), tl1 (default,
  `MKW_REUSE_CENSUS=1`, 60 fps video), tl0 (`MKW_TEX_LEASE=0 MKW_REUSE_CENSUS=1`).

## D-106 (2026-11-12) One install: the full layout as one fake package, the shaders in one file, the title's first start

The user: load it on any PS5 and it just works. Decided (built and tested on the Mac, NOT run on the console):
- **One fPKG carries everything** (`./build-ps5-pkg.sh --format pkg --layout full [--out DRIVE]`, ~23.5 GB): eboot,
  sce_sys, exefs, `romfs.img`, `spirv.pak`, the pipeline seed (D-102) and with `--with-textures` `texbake.pak` (D-103;
  the builder's textures stage now runs before the package). Nothing stopped it in the fpkg crate: its inner image
  covers far more (its own notes: a 234 GiB build; retail games played from its Kraken layout on 5.10, UNVERIFIED by
  us), PFS has no 4 GiB file limit, it streams. What stopped it was ours: make-pkg.sh's refusal, the staged copy and the
  full extraction in the check, the Mac's disk. A second package (additional content) or a first-boot copy from USB
  were not taken: no working DLC route for fake packages known, and a drive at every install.
- **No second copy on the Mac**: a `.pkg` is staged as symbolic links (fpkg_build follows them); `romfs.img` is
  written once from the dump to `--romfs-cache` (default `<out>/romfs.img`, reused while the dump is unchanged) or given
  with `--romfs-img`; the check extracts with `tree_extract` but every `game/` file over 16 MiB goes through a named
  pipe into `shasum`. Kraken level `fast` for the full layout (balanced: 3.7x the CPU for 2 % less on a stand-in).
  ~45 GB at `--out`: the Mac has ~26 GiB free, so an external drive. Tested with a 20 MB stand-in RomFS.
- **`spirv.pak`** (`tools/ps5/pack-spirv.py`, stdlib Python 3.14+ zstd; `gfx/nvn/host/gfx_spirv_pack.c`): the 23 149
  files the title reads of the translator's 57 859 (`.spv`, `.res.json`, `.cs.spv`; `.glsl`/`.done`/`.result` are by-
  products) in one file: 32-byte header, zstd frames with checksums, a sorted 56-byte index read once, entries read with
  pread from any thread. 359 MB into 93 MB in 40 s. The runtime takes it when `MKW_SPIRV` names a `.pak`, or when no
  `spirv/` is beside the executable; a packaged title's default is `spirv.pak` in the package, then in the data folder,
  then `spirv/`. The folder title (its `spirv/`) is unchanged.
- **Second title id for tests**: `--title-id PPSA99204` (make-pkg.sh and the builder) rewrites param.json in the
  package (titleId, contentId, conceptId, name + " (pkg)"), data folder `/data/mkw/PPSA99204`, so the installed package
  and the ShadowMountPlus folder title PPSA99203 coexist and the package never writes where the user's saves are.
- **The title's first start** (ps5_sys.c, packaged titles only): the data folder is made and a file written to it;
  when that fails, `/download0/mkw/game` (UNVERIFIED that an installed fPKG's sandbox sees `/data` or has
  `/download0`); the working directory and `TMPDIR` follow it. `ps5_data_gate` (main.c, before the boot) checks
  exefs, romfs.img, the shaders and the folder and, when anything is missing, shows a panel on black (the menu's banner,
  `gfx_present.c` draws it without a game image) and a notification, checks again every 2 s and starts once all is
  there. Saves and settings are outside `/app0`, so an update keeps them.
- **Write audit** (docs/PS5_PKG.md): every write goes through `plat_exe_path` (the data folder), `MKW_PROFILE_DIR`,
  `TMPDIR`, the working directory or `/data/mkw/swap.bin` (off); the one read that missed the package, the pad guide
  pictures, now falls back to `/app0/game/padart`.
- Console test plan (docs/PS5_PKG.md, "the safe console test"): A, the 95 MiB split package as PPSA99204 with an
  `env.txt` that points it read-only at the folder title's romfs.img and spirv/; B, the full package from an external
  drive. Back: delete the PPSA99204 title; PPSA99203 is never touched.

## D-107 (2026-11-12) The pipeline cache seed baked offline: the title's pipeline code against RADV's PS5 host model

The user's decision on D-102's step 3: "load it on any PS5 and it instantly works", so the seed comes out of the build
with no console in the loop. Done; baked and checked here on made-up pipelines, NOT yet on the console.

- **No null winsys needed: PS5_Mesa already has a host model.** `winsys/ps5/radv_ps5_platform.c` without
  `__PROSPERO__` is PS5_Vulkan's host model (its host CTS runs on it): the same `radv_ps5_describe_gpu` (pure data:
  NAVI21's identity, GFX1013's traits, no flat scratch, emulated strict vertex order, no legacy GS), anonymous memory
  for buffers, nothing executed, every pipeline compiled. Nothing in the description is read from the console at run
  time except the memory pool's size (the model says 12 GiB), which sizes heaps and is not in any cache key; no probe
  run is needed. `tools/ps5/build-radv-host.sh` builds it in the build container (Linux aarch64) from the volume's
  source tree at the title's revision, with the release options of PS5_Vulkan's `build-radv.sh` and the same
  `-Dradv-build-id`, into `/work/mkw-build/radv-host-<arch>` (~30 min once; Meson wants libdrm's headers on Linux, put
  into that throwaway container only).
- **The patch** (`tools/ps5/patches/ps5_mesa-host-model-portable.patch`): three x86 instructions in code the host model
  shares with the console (CLFLUSHOPT/MFENCE in `radv_ps5_cpu_flush`, PAUSE in two spin loops) become a fence and a
  compiler barrier on a non-x86 host. The x86-64 code is unchanged, so the build id stays the revision: the host build
  applies it to its own copy of the tree, and the console's RADV does not need it (apply it to mkw-videoout-handle only
  if that branch should build on such a host).
- **pipebake** (`tools/ps5/pipebake`, built and run by `tools/ps5/bake-pipelines.sh`): the title's own files, compiled
  as they are with `-D__PROSPERO__` (the console's defaults in cfg.c, vk_device.c and the pipeline code):
  `gfx/vk/pipe/*`, `vk_device.c`, `vk_caps.c`, `gfx_shader.c` (and the spirv.pak reader), `gfx_spirv_io/img.c`,
  `vk_formats.c`, `cfg.c`, volk, the Linux platform's files and fs/sync/sys; `vk_format_numeric`, `rt_knob` and
  `rt_sha256` taken from their files by name at build time, ps5_sys.c's `ps5_defaults` read from it. Stand-ins only
  for what a headless bake does not run (window, texture pool, VMA, diagnostics; `pipebake_stubs.c`) and the threads
  of `platform/linux.c` (x86-64 crash handlers beside them; `pipebake_platform.c`). It creates the device as the title
  does (the log's `vk:`/`vk caps:` lines are the console's, line for line), takes the keys as a seed, and runs
  `MKW_PIPE_WARM=bake`: first the vertex output unions over every record (saved and shipped as `.vsouts`, so the
  console's vertex modules are the bake's), then every record's stage libraries and optimised pipeline, and the
  compute records; the cache is written whole and packed.
- **Compute pipelines** are recorded now too (`KeyRec.pad` 1, the program in `vs`; same file format and version: an
  older reader drops such a record as a stage mismatch) and baked; integer-image variants and mesh-as-compute forms are
  not (their record could not make them again): the harvested console cache's records, when the same RADV made them,
  follow the baked ones in the seed.
- **When the seed's cache is taken, its unions replace the console's own** (`pipe_cache_seeded`): the console's own
  unions grew with its play and would give other modules than the bake's.
- **Keys: decided, they are a build input made once per game version by playing.** Which pipelines exist is the
  game's run-time combination of material shaders with pass targets and render state; it cannot be listed from the
  game's files. The keys name game shaders and their state, so they are game-derived and stay out of the repository:
  `<work>/mkwr/pipeline-keys/pipeline-cache.seed.{keys,use,vsouts}`, kept by `harvest-pipelines.sh` (with the console's
  cache as `pipeline-cache.harvest.bin`). With them every build bakes its seed without a console (a RADV update, a new
  translator), and a package built from them starts on any PS5 with its pipelines compiled. A first-ever build needs
  one harvest (a play session or `harvest-tour.sh`); without keys the stage ships a current harvested seed or none.
- **Builder**: the `pipelines` stage runs `bake-pipelines.sh` (cached on RADV revision, shader set, keys and the
  pipeline code: `bake_key` in the seed's .txt; `--status` for the plan); a failed bake leaves the seed there was.
  `--test N` bakes N made-up pipelines (first N vertex and fragment programs, one RGBA8 target) into `pipelines.test`.
- **Measured here** (`--test 200`): 200 pipelines baked in 9 s on the container's 2 cores (46 ms each: libraries
  13 + 10 ms, the optimised pipeline the rest), 1 359 cache objects, 3.1 MiB, UUID `0f98d10307665cda6711b0f22de4bcb9`
  as computed; two bakes identical object for object (`pipeline-seed-tool compare`: no address or time in any key).
  A console's ~30 000 records: ~25 min.
- **What only the console can say (UNVERIFIED):** that its keys are the bake's (a fresh cache path with the baked seed:
  `cache piece` lines with "compiled so far" near 0), and whether the code inside is the console's own bit for bit:
  `pipeline-seed-tool compare <harvested seed> <baked seed>` counts the keys in both and how many hold the same bytes.
  The keys hash inputs only, so the console uses every baked entry either way; the code could differ where Mesa folds
  constants with the host's floating point (aarch64 clang here, prospero-clang x86-64 there: contraction). If
  compare shows differences, `MKW_BAKE_PLATFORM=linux/amd64` builds and bakes on x86-64 (emulated; Colima's Rosetta
  would make it fast; that is the user's VM setting).
- **Build-time tools in the throwaway container**: libdrm, libzstd headers (apt, per run); libelf and SPIRV-Tools from the
  image (RADV's ELF loader; SPIR-V disassembly for debug prints only). Nothing of them ships.

## D-108 (2026-11-12) The replay's long recordings are a texture-lock convoy (st3); the queue lock's waits attributed

- st3 (profiler stall mode with call chains, MKW_LOCK_PROF=1, MKW_TEX_LEASE on; PERF_60.md (n)): during recordings of
  20 ms or more the chunk threads are idle (no chunk left to take) or asleep on tex_lock at their next binding
  (`sampled_sub`, `bind_resources`, `vk_exec_target_view`); the replay waits for its chunks in `send_ready`. tex_lock is
  held by a chunk thread checking a texture (`refresh`: XXH3 of the storage, the upload, `ps5_mem_cold_begin`'s
  mprotect, ~0.35 ms a hold that made someone sleep) or in `sampled_sub`. Threads asleep on tex_lock: ~8-10 s a race
  minute, 1.5-1.7 s of it the game's own `vk_texture_register`. The fix belongs to the texture-lock work (lookup and
  check outside the lock, per-entry state): handed to it, not changed here.
- The queue lock (`g_ql`): 2.8-6.2 s of waits a race minute, unattributed (the profiler named the wrapper).
  `plat_rmutex_lock_from` (common.c, every OS) and `vk_queue_lock` passing its caller: the next MKW_LOCK_PROF run names
  the waiters and holders. No behaviour change.

## D-109 (2026-11-12) Ground "fighting" in motion: CPU-rewritten textures taken at the submit, a stale-texture detector; the texture lock's checks moved before the chunks

- The user sees two contents in turn on the road and the ground, only while moving fast. Candidates weighed from the
  code (docs/PERF_60.md (o)): the late read of CPU-rewritten storage (D-093 found it under `prev` too), staleness from
  the hash interval for a texture's first change and for anything over 8 MiB, the streamed 8192x8192x68 ground arrays
  whose top level the PS5 leaves out (`MKW_SPARSE_SKIP=1`: writes to it dropped, levels shifted by one), anisotropy;
  a temporal pass one frame off is not supported by anything in the code (SMAA 1x). D-105's leases are sound for this:
  an exact texture never gets one, and a lease only covers checks the interval would skip.
- `MKW_TEX_AT_SUBMIT=<KiB>` (PS5 1024, elsewhere 0; vk_tex_atsubmit.c): D-078's set hashed at each submit and copied when
  changed; the replay uploads from the copy at or before the submission it records. `MKW_TEX_AT_SUBMIT=0`: as before.
- `MKW_TEX_STALE_CMP=1` (measurement): checks that skip the hash hash anyway; per texture, what the interval showed late
  and by how many submissions, with format, size and pass. Leases off meanwhile.
- `MKW_TEX_PRECHECK` (PS5 1, elsewhere 0; =2 verified): D-108's convoy: before a parallel submission's chunks start, the
  replay thread checks every slot the submission binds, so the chunks' first bindings need no lock and no check.
- Built, UNVERIFIED on the console. Runs: a detector run with video, an eyes-on A/B, the check-mode run, st4.
- **pc2, tx2, st4 read; revised.** pc2: the pre-check is correct. tx2: 0 stale checks, 0 late uploads, 0 input changes,
  1 texture change in the race: the CPU-written texture classes are not the ground fighting; the streamed sparse arrays
  (top level left out) and filtering remain, for eyes. st4: 45-52 fps against st3's 57: the pre-check removed the chunks'
  convoy but put 2.8 ms of serial lookups a big submission on the replay thread and made the game's registrations wait
  2.1 s a period. Now: `MKW_TEX_PRECHECK` default 0 (kept for its verify mode); `MKW_TEX_HASH_UNLOCK` PS5 16 KiB (was 256)
  with the cold-begin mprotect inside the unlocked window; `MKW_TEX_AT_SUBMIT` only for textures changed in the last
  ~1 800 submissions (it cost 0.08-0.23 ms a submit for almost no copies). Old behaviour: `MKW_TEX_AT_SUBMIT=0
  MKW_TEX_HASH_UNLOCK=256`. Not done: per-entry locks, `vk_texture_register` off the draw path's lock, g_ql.

## D-110 (2026-11-12) Black 3D after a play session: compute programs loaded by pipeline-key records without their control section

Run title5 (build 6d5dfdf): every 3D draw of the race black, HUD, minimap and menus fine, after a home-screen session
had saved its pipeline files; bk1 (the same build, a fresh cache folder that took the harvested seed) drew correctly.

- **Cause.** D-107 recorded compute pipelines in pipeline-keys.bin (`KeyRec.pad` 1). The home-screen session added 156
  of them and its use history put them between the race's graphics records. In title5 the warm-up's look-ahead
  (`warm_hot`) brought 31 of them forward ("31 brought forward by a use") and `warm_shaders` loaded each program by
  its id (`gfx_shader_load_input`) before looking at the record's kind. `prepared_load` without the NVN control
  section leaves a compute program's `cs_table` (its constant buffer table) unset, and the shader cache then handed
  that copy to the game's own `prepared_get` for the race's compute passes: their constant buffers bound wrong,
  the 3D world black. bk1's seed keys were harvested before D-107 and hold no compute record.
- **Not the cause, checked on the Mac with the exact files** (`$MKW_WORK_DIR/bad-pipeline-cache`): the driver cache.
  Keys found twice (main file and pieces) differ only in struct padding (bytes 60-63 and 644 of RADV's serialised
  shader: `radv_shader_binary` between `config` and `info`); and pipebake (D-107) baking title5's warm set (1 954
  records by the same use history, the loaded unions only: `--env MKW_PIPE_WARM_MAX=1954,MKW_PIPE_BAKE_UNIONS=0`)
  made 7 696 cache objects of which 7 350 have keys in the console's cache, 7 323 identical byte for byte apart from
  padding (the rest: pipeline objects naming shaders built from slightly other unions). That also confirms D-107: the
  host model makes the console's keys and code. Nor the unions: the console's 130 696-byte file is 21 locations at the
  widest, and the 740 vertex programs it shares with the harvested file have the same unions.
- **Fix.** `prepared_load` refuses a compute program asked for without its control section (logged); the warm-up
  skips compute records before loading anything and never brings one forward, and drops a record whose shaders are not
  a vertex and a fragment program (logged); compute pipelines are no longer recorded (old records stay in the files,
  ignored). The offline bake no longer bakes compute pipelines (it built them from the same control-less programs).
- **Kept from the first reading** (harmless, never seen to act: widest union 21): a union never adds RADV's locations
  30/31 (the PS5's vertex-order tags), a union over `MKW_VS_OUTS_MAX` (24) locations gives the pair its own inputs, a
  pair self-check logs an unwritten fragment input, and the widest union is logged at start
  (`tools/ps5/pipeline-seed.sh vsouts FILE` reads a unions file).

## D-111 (2026-11-12) The queue lock orders, a second lock sends (MKW_QUEUE_SPLIT); registrations queued by default

- st4's lock report: the submit thread held g_ql ~3.7 s a minute while sending the replay's parts, and the replay waited
  ~3.6 s a minute on it (`vk_sync_submit`, `vk_sync_split_with`) only to take its place in queue order. `MKW_QUEUE_SPLIT`
  (PS5 1; =2 order checks): g_ql orders (ring slot, sparse order values), g_vkq guards VkQueue calls; the parts ring is
  single producer / single consumer; the submit thread sends under g_vkq alone; the replay takes only g_ql unless a sparse
  bind is pending; the submission's last part goes through the ring; the present, the blit and upload batches drop g_ql
  before their queue call (vk_queue_order_done). docs/PERF_60.md (p).
- `MKW_REG_QUEUED` PS5 default 1 (registrations applied by the replay between submissions; the game's threads no longer
  wait on tex_lock to register); registrations queue without waking an idle replay thread.
- Built, UNVERIFIED on the console. Back: `MKW_QUEUE_SPLIT=0 MKW_REG_QUEUED=0`.

## D-112 (2026-11-12) kstuff paused while our title runs, by our own payload (kstuffctl), never left paused without it

System calls cost ~22-29 us with kstuff active and 0.92 us paused (home-screen launch with etaHEN's
`pause_kstuff_on_open=1`); but etaHEN pauses only for home-screen launches, and when our tools killed the title while
it was paused etaHEN's `enable_kstuff_on_close` did not run: every later fake-signed launch failed with 0x80020008
(`sceSblACMgrGetFsSandboxType`, klog) until etaHEN was re-injected.

- **How the pause works** (read in LightningMods/etaHEN `main`: shellui `HookFunctions.cpp` `pause_resume_kstuff`,
  daemon `msg.cpp`; EchoStretch/kstuff `ps5-kstuff/main.c`, `prosper0gdb/offsets.c`): kstuff writes 0xdeb7 into the top
  two bytes of `sv_table` in the native and the PS4 `sysentvec` (kernel data + 0xdba648 / 0xdba7c0 on 9.00-9.60, both
  sources agree), so every system call faults into kstuff. Pausing writes 0xffff back, resuming 0xdeb7: a two-byte
  kernel write. etaHEN has no IPC command for it (0x9000010, seen in its log, is `BREW_TESTKIT_CHECK`); its toggle
  lives in the ShellUI toolbox (menu, shortcut, `kstuff_pause_thread` after `LaunchApp`). `enable_kstuff_on_close` is
  not in the public source. etaHEN also pauses kstuff itself while it injects its toolbox at start.
- **Decision**: our own payload `payloads/kstuffctl` (port 9112, written for this repo; ps5vkctl is GPL code of another
  project and blocks for seconds in launch/kill, so the watchdog lives apart). It writes only with kstuff loaded: kstuff
  also marks two crypt singleton pointers with 0xdeb7 (crypt_singleton_array 0x2c6da30 + 0x6e / + 0xa6), which a pause
  never touches; with those marks absent, or a value other than 0xffff/0xdeb7, nothing is written (0xdeb7 with no
  kstuff would bring the kernel down). `pause <TITLE>` acts only while TITLE is the running application; a watchdog
  (1 s) ties every pause, ours or etaHEN's, to the application running when it was made or first seen, and resumes as
  soon as that application is gone or another runs; a pause with nothing running is resumed after 60 s (etaHEN's own
  start-up pause). `quit` and the end of the process resume. One thread: the SDK's kernel read/write shares one pipe
  pair per process.
- `MKW_KSTUFF_PAUSE=1` (default off until a console test): up.sh loads kstuffctl and resumes a pause it finds with no
  application running; run-title.py resumes before every launch and kill and on every way out (finally, SIGTERM,
  SIGHUP), and pauses once the title logs `boot: guest starts` (`--kstuff-ready`); harness.sh's exit trap resumes too.
  Home-screen launches: etaHEN's own `pause_kstuff_on_open` (the user's setting); kstuffctl's watchdog does the resume.
- Built, UNVERIFIED on the console. Offsets are for firmware 9.00-9.60 only; other firmware: read and write nothing.

## D-113 (2026-11-12) D-112 verified on the console; kstuffctl's auto mode for home-screen launches

- **D-112 on the console** (runs kz1-kz4): `kstuff status` read `active ... marks=0xdeb7,0xdeb7 fw=0x9000045` (the
  loaded check holds for etaHEN 2.5B's kstuff). kz1 (60 fps race, `MKW_KSTUFF_PAUSE=1`): "kstuff paused for PPSA99203
  (app id 0x2018)", a system call 22.10 us at start then 0.87 / 0.80 / 0.80 us, kernel CPU 0.43-0.49 cores (~1.4
  before), 59.5-59.8 fps, 1% low 39-44, 99.3-99.6% of frames one vblank; resumed at the end. kz2, kz4: launches work.
  kz3: tools killed with SIGKILL, kstuff stayed paused while the title ran; closing it through ps5vkctl gave "kstuff
  resumed: PPSA99203 is no longer running" within a second. (Kill test tools by PID: `pkill -9 -f harness.sh` also
  kills the shell whose own command line holds that text.)
- **Auto mode**: `auto on TITLE[,TITLE...] [SECONDS]` / `auto off` (off when kstuffctl starts; up to 4 titles,
  3-600 s, default 12): once a listed title has been the running application for SECONDS, kstuffctl pauses kstuff
  through the same `pause` path (every D-112 rule holds: kstuff's marks, the running title, the watchdog's resume when
  the application is gone). One try per run of the application: once any pause was seen during a run (auto,
  run-title.py, etaHEN), a resume during that run is never undone by auto mode. 12 s: after the modules are loaded
  (the user's etaHEN pause at 10 s worked). up.sh: `MKW_KSTUFF_AUTO=1` loads kstuffctl and turns auto on
  (`MKW_KSTUFF_AUTO_TITLES`, default PPSA99203; `MKW_KSTUFF_AUTO_SECS`, default 12), `=0` turns it off, unset leaves
  it. `status` shows `auto=`. Logic checked on the Mac with the kernel and launcher calls stubbed; auto mode
  UNVERIFIED on the console. etaHEN's `pause_kstuff_on_open` is no longer needed for our title.

## D-114: the pipeline seed ships; baked textures stay off (2026-11-12)

- sd1 (empty cache dir, the offline seed in game/): 17 pipelines compiled out of 2027 creations, no pipeline-build
  frames over 50 ms. The seed goes into the package (`spirv.pak` + seed) as planned.
- tb1 (`MKW_TEX_BAKED=1`): every lookup hit and the picture is right, but the race got worse (1% low 17-27 fps
  against 34-44; frames over 25 ms 2-4x). Baked uploads are synchronous pread + zstd of BC7/RGBA8 (2-4x the bytes of
  the ASTC) on the uploading thread, and a race re-uploads 100-600 MiB of streamed textures every 5 s; the GPU ASTC
  decode costs 0.02-0.06 ms a frame. So `MKW_TEX_BAKED` stays 0 and the package builder keeps `--with-textures`
  optional (off). Revisit only with the work moved off the replay path and decoded results cached in RAM.

## D-115: uploads staged without the texture lock (MKW_TEX_UP_UNLOCK, PS5 1) (2026-11-12)

- st5 (lock profiler on the D-111 build): tex_lock holds after the unlocked hash in `refresh` (~3 s a run) were the
  upload's deswizzle and staging allocation. The upload now copies the storage into its own staging buffer in the same
  unlocked window and records only the GPU decode under the lock (rules and checks in PERF_60 (q)).
- u1/u0 A/B on one build: holds in `refresh` halved, lock-path stall samples in long recordings -39%, frames over 25 ms
  -26%; frame-rate differences within run-to-run variance. On by default on the PS5; `MKW_TEX_UP_UNLOCK=0` is the old way.
- Correction of what I told the user: the texture lock is no longer behind most of the remaining 40-200 ms frames.
  In long recordings the chunk threads mostly wait for one long chunk (u1: lock paths ~8% of stall samples). The many
  short first-binding checks still cost ~24 s of spinning a run, spread over the chunk threads.
- Test-run lesson: in the Bash tool's zsh an unquoted variable holding several KEY=VALUE settings is one argument; the
  first u1/u0 pair ran without them (MKW_REPLAY_PAR missing, ~50 fps) and was thrown away.

## D-116: the slow frames are streamed textures met by one chunk; the ASTC alpha decision cached by content (2026-11-12)

- New diagnosis `MKW_SLOW_REC_MS` (off by default): per slow recording, per chunk, CPU vs lock vs condition waits and
  texture work. It showed the slow frames' long chunk doing texture creation and storage checks for textures the game
  streams in, with the other chunk threads idle.
- `MKW_ASTC_ALPHA_CACHE` (default 1): the BC1/BC7 decision keyed by the storage's XXH3, size and block size; exact for
  identical bytes. ac1 vs sl3: alpha decode time in a race -80%, slow recordings -31%, laps 2-3 1% low +4-6 fps.
- Next: persist and seed the cache (lap 1), then spread a chunk's texture work.
- (D-116, later) The alpha cache is kept in `astc-alpha.bin` beside the pipeline cache (ac2/ac3: race misses ~550 ->
  ~121). Lap 1's slow frames remain: texture creation and first uploads, the next target.

## D-117: the alpha cache seeded from the texture bake; streamed textures' first uploads staged without the lock (2026-11-12)

- `astc-alpha.seed.bin` from texbake.pak's index (tools/ps5/alpha-seed.py, staged by build-mkwr.sh; content-derived,
  never committed): 0 alpha decodes in a race on a fresh cache, verified against the console's own answers (0 differ).
- The no-hash upload path of `refresh` stages outside tex_lock like D-115's.
- Tried and left off by default (measured worse or equal): `MKW_TEX_PREPASS` (new slots prepared by all threads
  before the chunks: entry creation is serial under tex_lock, so it delayed every chunk) and `MKW_UPLOAD_SEAL`.
- Result (q0/q2): race at 59.8-59.9 fps, 1% low 51-58, 3-12 frames a minute over 25 ms (was 16-39, 1% low 38-48).

## D-118: the sparse lock off the recording path; the race start's hitches located (2026-11-13)

- `vk_sparse_written` only for captures or `MKW_SPARSE_WRITTEN=1`; `vk_sparse_is` lock-free; `MKW_SPARSE_BINDER`
  (PS5 1) issues the mapping binds on their own thread in calls of at most 32 blocks. sp1: the chunks' sp_lock waits
  (12-20 ms) are gone.
- The race start: ~7 frames of the game's own loading on the pre-race screen, one ~81 ms frame at the start of the
  fade-in from black, a ~0.25 s run of 25-44 ms frames 1.4 s into the intro. Three ways of making the course's textures
  earlier (pre-pass always, after bursts, idle-thread warming) did not help; warming read unmapped storage and crashed,
  and is removed. `MKW_TEX_PREPASS=1` (bursts) stays as a switch, default 0.

## D-119: runs that reused a profile name are void; the harness refuses them (2026-11-13)

- FTP cannot delete what the title wrote, so a run name used before brings back that run's save: the game skips its
  first-boot sequence and the scripted menu inputs pick another course. u1/u0 (D-115), q0-q2 (D-117) and r1/r2 did
  that. Corrections: D-117's "1% low 51-58, 3-12 frames over 25 ms" were another course; on the usual course the final
  defaults are fin1-fin3 (laps 1% low 43-51, 7-25 frames a minute over 25 ms), within the spread of pp0. The seed's own
  effect (no alpha decodes) is measured directly and stands; the pre-pass verdict stands on pp1 against pp0.
- tools/ps5/harness.sh now stops when profile-<name> already exists on the console.
- (D-119) `MKW_TEX_UP_RAW` (BCn copies staged outside tex_lock) measured on four valid runs: no difference, default 0.
  The race intro's hitches (one ~80-120 ms frame at the fade-in, ~10 frames of 25-45 ms in the flyover) stay: four
  ways of moving the course's first-use work (pre-pass always, after bursts, idle warming, unlocked plain copies) did
  not reduce them.

## D-120: the replay threads' CPU from call chains; lock fast paths (2026-11-13)

- Profile with chains (stall mode at 1 ms) instead of the flat one (whose `__emutls_get_address` was a symbolizer
  artefact). Kept: vk_mem_count only while reportable (-5.6 s a race), pipeline hits and checked texture slots under shared
  locks (spinning -47%), thread-local pointers read once per function. Measured and off by default: MKW_UPLOAD_SEND_FREE.
- Frame-time spikes unchanged within the spread: they are bursts of first-use texture work, not the steady costs.

## D-121: textures of the game's files checked by a sample (MKW_TEX_ROMFS_STATIC, PS5 1) (2026-11-13)

- tex-known.bin (tools/ps5/alpha-seed.py from texbake.pak's index; content-derived, staged, never committed): a texture
  whose storage matches one and whose sample no other shares is checked by D-103's 4 KiB sample. Hashing -25%.

## D-122: the late lap frames are the replay's first-use texture bursts; four more ways of spreading them measured (2026-11-13)

- New: the 25-50 ms frames' cause line, and hash/fill/upload parts in the slow log. Measured, none better, all off by
  default: smaller chunks after a burst (MKW_REPLAY_PAR_BURST_DRAWS), the burst pre-pass with entries made without
  tex_lock (create_tex_dry). The user declined texture pop-in (a placeholder for a frame or two), the one remaining
  design that removes the bursts from the frame.
- Laps on the usual course: 59.7-59.9 fps, 1% low 44-50, 13-22 frames a minute over 25 ms (11-18 of them the replay),
  99.6-99.9% of frames one vblank on the display.

## D-123: the stutter as the screen shows it; pacing modes re-measured, the grid stays (2026-11-13)

- `display:` lines: laps 0.0-0.2% of frames shown for two vblanks (2-7 a minute), the race-start minute 0.6-0.9%. The
  vblank lock (auto slack or 12 ms) and FIFO queueing are no better (lva, lvb, lvc, ffa).

## D-124: first uploads and due checks of streamed textures on upload workers (MKW_TEX_UPJOB, PS5 1) (2026-11-13)

- Three `vk upjob` threads (MKW_TEX_UPJOB_THREADS) take a texture's first upload, a taken-back or write-watched
  texture's upload, and the due hash check of an uploaded texture (check jobs: hash unlocked, upload again only if it
  changed) off the recording threads. A part joins the workers (`vk_tex_upjobs_wait`) before it is sent, so the GPU
  never samples a texture whose upload is still queued: no visual change. Eligible: 16 KiB or more, recording or unlocked
  context, not cold, not GPU-written, not watched.
- Measured (ujc/ujd, 2x2 with fresh names): lap frames over 25 ms 14-23 a minute either way, the display 99.1-100% one
  vblank either way: within run-to-run noise. Slow recordings (MKW_SLOW_REC_MS) 60-83 a race before, 37 after (rla3).
  Kept on: less work on the recording threads, no loss.
- Correction to D-122: the record said the user declined texture pop-in. The user does not remember declining it; it
  came from a button answer. The user's rule now: any approach that works and looks good, pop-in included.

## D-125: the late frame's anatomy (MKW_REPLAY_LATE_MS) and inline uploads by site (2026-11-13)

- `MKW_REPLAY_LATE_MS=<ms>` logs, for each frame the replay finishes late, the replay thread's idle time, its
  submissions (the longest one's recording time), releases and register work. In the laps each late frame has one
  submission recording 21-57 ms, about the lag: idle, releases and registers are negligible.
- With MKW_SLOW_REC_MS, a 5-second line counts uploads still made inline on a recording thread by refresh's site (no
  hash, the submit's copy, after a hash) and their time: the next routing target.
- Measured, no gain, left off: the release drain by blit (rdb/rdc, 2x2: lap late presents 43-55 either way).

## D-126: 4K at 120 Hz with VRR on the user's TV, chosen automatically (2026-11-13)

- The new TV (4K, 120 Hz, VRR) listed only 59.94 Hz modes with attribute3 0x40040 in both param.json copies (`/app0`
  and `/user/appmeta`, the latter updated by hand). VideoOut answered mode 15 supported (1) and configured it (0); the
  output then idled at 44-48 Hz before the first flip: VRR's floor. RADV's WSI measures the period right after the
  configure, saw 20.8 ms, judged "the display stayed at 60 Hz" and restored mode 1.
- PS5_Mesa `75d6eec06e4` (local, `tools/ps5/patches/ps5_mesa-videoout-vrr-idle.patch`): with attribute3 0x40000 a
  period of 17.5-25 ms after the configure is VRR idling and 119.88 Hz is kept. RADV rebuilt with its build id kept
  at `cc0d2bd7994` (PS5_Vulkan `build-radv.sh` `radv_build_id`, written to PROVENANCE as `build id:`; only the WSI
  changed), so pipeline caches and the seed stay valid; `pipeline-seed.sh` reads the build id.
- `MKW_PS5_REFRESH=auto` (the default now): 119.88 Hz listed and the idle rate under 90 Hz → vrr; 119.88 Hz at a fixed
  rate → 120 (FIFO, flip rate 1); else 60. `MKW_PARAM_120HZ` defaults to vrr (0x40040).
- VRR is paced by the 60 Hz grid. Content pacing (vr1) locked the game at 30 fps: a two-step frame was held 33 ms, the
  next started late, took two steps again. Grid under VRR (vr2, au1): 59.5-60.0 fps, laps 99.6-99.8% one refresh,
  late frames shown at ~25 ms instead of 33.3; the measured refresh period drifts 16.54-16.61 ms with the frame
  rate: VRR active. The 120 Hz FIFO path (a fixed 120 Hz TV) is not tested: this TV has VRR.
- Stutter (D-125's counter, inl2): every upload left on the recording threads is the re-upload after a hash found a
  change, 150-1350 per 5 s, 20-80 ms; the slow chunks' time is mostly tex_lock waits.
- HDR not done: PS5_Mesa's WSI offers SRGB_NONLINEAR only; another homebrew reports VideoOut HDR from 10-bit buffers
  (pixel format 0x8100070422000000, UNVERIFIED) and the game asks nn::vi::QueryDisplayHdrStatus (not overridden).

## D-127: D-126 was wrong: the TV stayed at 4K60 (2026-11-13)

- The user watched the TV: each launch with attribute3 0x40040 blanked the HDMI signal and came back at 4K 60 Hz; no
  120 Hz, no VRR. D-126's evidence was the vblank counter (44-48 Hz before the first flip, 16.54-16.61 ms periods),
  which is what a re-syncing 60 Hz link also gives; nothing read the console's own output status or the TV.
- Undone: param attribute3 back to 0 on the console (`/app0` and `/user/appmeta` copies) and as the build default.
  Kept, harmless at 60 Hz: `MKW_PS5_REFRESH=auto` (no 119.88 Hz mode listed → 60), VRR grid pacing, the WSI patch.
- Rule: an output mode is verified by the TV's own readout and `sceVideoOutGetResolutionStatus`, never by vblank
  timing alone.

## D-128: D-127 was wrong, D-126 stands: VideoOut reports 4K at 119.88 Hz (2026-11-13)

- `display: VideoOut says` (sceVideoOutGetResolutionStatus every 10 s, read-only): with attribute3 0x40040 (rs1)
  3840x2160, refresh code 13 for the whole race; with 0 (rs0) code 3. In the PS4 codes 13 is 119.88 Hz and 3 is
  59.94 Hz; the PS5's numbers match that split (word 6, 60.0 in both, is not the rate). The vblank period in play
  follows the frames (16.54-16.61 ms; a fixed 119.88 Hz output would give 8.34): VRR at the game's 60 fps.
- The TV's "60" is VRR following 60 fps; the blank at launch is the switch to the 120 Hz mode, as retail titles do.
  The game simulates at 60 fps: 120 Hz output does not make 120 fps.
- Restored: attribute3 0x40040 on the console and as the build default. The TV's own VRR indicator is not yet
  confirmed by the user (UNVERIFIED by eye).

## D-129: fixed 4K 120 Hz seen on the TV; VRR shows as 60 Hz there (2026-11-13)

- attribute3 0x40 alone with `MKW_PS5_REFRESH=120` (fh120a): RADV keeps 119.88 Hz (vblank 8.34 ms), VideoOut code
  13, the user's TV reads 120 Hz. Frames: 98.7-99.5% shown 2 vblanks (16.7 ms), late ones 3 (25 ms); 58.8-59.4 fps.
- With 0x40040 (VRR) the same TV read "60 Hz, 60 fps": the refresh follows the game's 60 fps (vblanks 16.5-16.6 ms,
  idle 48 Hz). Both modes show a late frame sooner than 60 Hz FIFO (25 ms or its own time, against 33.3).
- The run name check: fx1 existed, the harness refused it and an old log was read by mistake; the fresh name fh120a
  is the run.

## D-130: HDR10 output (MKW_HDR=1; off by default until the user has looked) (2026-11-13)

- The game asks `nn::vi::QueryDisplayHdrStatus` and `QueryDisplayHdrPaperWhite` every frame (frame manager, main
  0x700226ce40). Overridden (ov_gfx.c): HDR on when `MKW_HDR=1` and the swapchain is HDR10; peak
  `MKW_HDR_PEAK_NITS` (1000), paper white `MKW_HDR_PAPER_WHITE` (203). The game then sends HDR metadata (203, 1000)
  and writes PQ into its window, which stays RGBA8 (NVN format 37): on an SDR swapchain it looked washed out.
- PS5_Mesa WSI (local, `tools/ps5/patches/ps5_mesa-videoout-vrr-hdr.patch`, six commits from `cc0d2bd7994`): surface
  format A2B10G10R10_UNORM_PACK32 in HDR10_ST2084; the set is registered SDR then changed in place to VideoOut pixel
  format 0x8100070422000000 (`sceVideoOutSubmitChangeBufferAttribute2`); messages kept for `wsi_videoout_messages()`.
  Our present picks that format under MKW_HDR and falls back to SDR when refused.
- VideoOut refused every 10-bit format (0x80290003: registered or changed, six codes tried) until param.json
  `attribute` carried 0x62000000, the HDR-capable title flags the Kodi PS5 port and ProsperoLight declare (GPL
  projects: the flag and call order learnt, no code taken). Now a build default (`MKW_PARAM_HDR`, 1).
- `sceVideoOutGetOutputStatus` reads 2, 1, 0x0d in play (HDR output, flag, 119.88 Hz). hdr9a: HDR10 swapchain, game
  HDR on, 58.9-59.4 fps. The picture is not yet judged by the user (UNVERIFIED by eye).
- A newer module SDK (0x08000001) stopped the title from launching (hdr6a): kept at 0x02000009.

## D-131: HDR follows the console (MKW_HDR=auto, the default); the peak from the user's HDR calibration (2026-11-13)

- The user (hdr9a, MKW_HDR=1): "not washed"; no new HDR badge, as the PS5 menus already run HDR on that TV
  ("RGB (HDR)").
- `MKW_HDR` unset or auto: an HDR10 swapchain when `sceVideoOutGetOutputStatus` says the output is HDR now (word 0 2,
  word 1 bit 0); 1 forces it, 0 SDR. Seen: TV attached with HDR on 2, 1; HDMI cable out 2, 2 (SDR chosen, nd2).
- The game's peak: `sceSystemServiceGetHdrToneMapLuminance` (three floats, PS4 layout): the user's calibration reads
  4135.4, 4135.4, 0.008 nits (nd3): peak 4135 (the game clamps to its own cap). `MKW_HDR_PEAK_NITS` overrides;
  paper white stays 203 (`MKW_HDR_PAPER_WHITE`).
- The game runs with the HDMI cable out (nd1-nd3): runs can go on with no display.

## D-132: who holds tex_lock long, and the batch send taken out of the locked commit (2026-11-14)

- `MKW_SLOW_REC_MS` now logs tex_lock holds over 1 ms every 5 s by taker (the function that took the outermost lock;
  for vk_texture_lock its caller) and the longest timed part inside (upload by path, create, alpha, write-back, a
  locked hash). lk2a-lk4a: most hold time was storage_hash's re-lock followed by the upload's commit (387 holds, 931 ms
  a race, max 115 ms), then image creation (vk_texture_get, max 70-111 ms, the course load), write_back_small (max
  16-25 ms).
- A slow commit (lk5a) was all the batch send at 64 MiB (`vk_upload_flush_over`: 5-44 ms waiting for the queue's lock)
  under tex_lock. Not sent there any more when the committer holds tex_lock (`MKW_TEX_COMMIT_SEND=1` restores it); the
  batch goes out with the part's send. lk6a: the longest commit hold 38 -> 9 ms. A/B, laps over 25 ms a minute:
  new 13-25 (4 races, mean 19.3, 1% low ~45.7), old 14-28 (3 races, mean 23.0, 1% low ~44.2). Kept.
- Cold storage (MKW_PS5_SWAP units) was never handed to the upload workers: its uploads ran in pieces under tex_lock
  (57 holds, max 45 ms, lk7a). Now queued (`MKW_TEX_UPJOB_COLD=1`) with its cold stamp left uncommitted (cold_id 0:
  hashed in full at the next check). lk8a: 77-481 such uploads per 5 s on the workers, locked pieces 57 -> 16. A/B
  (cla/clb): laps over 25 ms 20.8 against 20.3 a minute: no gain; off by default (it also keeps units from paging).
  The workers' commits still hold tex_lock (ASTC decode recording 1-2.6 ms for many-layer textures).
- Bounding the binding loop's hold (`MKW_TEX_HOLD_US`, off): no gain (hla/hlb), the loops rarely ran long.
- Textures under 16 KiB stay inline by design (7817 a race, lk7a).
- One hang at race start (csa1, the old commit path, `MKW_TEX_COMMIT_SEND=1`): frames stopped ~1 s into the race;
  not seen in 12 other races of the night. UNEXPLAINED.

## D-133: upstream merged, one HDR path, art made by the build, the package's install route, the night's cleanup (2026-11-14)

- Upstream mkw-recomp `e3f3b99..8dd7801` (314 commits) merged into `mkwr/` (mkwr/UPSTREAM.md, "The merge of
  2026-11-14"). The game code was generated again with the merged recompiler (35 of 357 files changed); the shaders
  were not translated again (that would invalidate the pipeline cache seed). Console: mg1a, mg2a race with no errors.
- HDR: upstream's `gfx_hdr.c` is the path on the PS5 too. `gfx_window_ps5.c` `wsys_hdr()` says the display is in HDR
  when VideoOut's output status does and gives the levels (paper white `MKW_HDR_PAPER_WHITE` 203, the peak from the
  console's HDR calibration, `MKW_HDR_PEAK_NITS` over it); our separate pick and nn::vi answers of D-130/D-131 are gone.
  `MKW_HDR` is upstream's `auto|off` (our `1` is gone). A refused HDR10 swapchain still falls back to SDR.
- The home-screen art (icon0, pic0, pic1, save_data) is made by `build-mkwr.sh` from the user's dump when it is missing
  (`make-art.sh`: the title logo and a menu background from the RomFS, 8 s); the repository holds no Nintendo art.
  `MKW_ART=0` skips it.
- The package: built and verified on the Mac (split PPSA99204, 127 MB). Installing it from a payload was refused on
  9.00 in every form tried (docs/PS5_PKG.md, "Remote install"); the payload code was removed. The package waits in
  `/data/pkg/mkw-test.pkg` for etaHEN's installer or the home screen's.
- Cleanup: the 120 Hz probes (`MKW_PS5_120_TRY`, `MKW_PS5_WSI_STDERR`, the stderr redirect) replaced by RADV's own
  messages (`wsi_videoout_messages()`) in the log; the display status decoded (no raw words); the WSI patch squashed into
  one commit (`tools/ps5/patches/ps5_mesa-videoout-vrr-hdr.patch`), PS5_Vulkan's `build-radv.sh` change kept as
  `tools/ps5/patches/ps5_vulkan-build-radv.patch`; the two experiments that measured nothing removed
  (`MKW_TEX_HOLD_US`, `MKW_TEX_UPJOB_COLD`).
- Tools: `tools/ps5/ab.sh` (short alternating A/B runs, 150 s by default) and `tools/ps5/race_stats.py` (a run's race
  figures, flags a run whose frames stopped) replace the session's scratch scripts.

## D-134: 60 fps mode is the PS5's default, not only the test runs' (2026-11-14)

- Found while rewriting STATE.md: the built-in PS5 defaults were `FPS` 30, `FRAME_STEP` 0, `MKW_REPLAY_PAR` 0 and
  `RESOLUTION` 1440; the console's mkw.ini set only the resolution (2160) and env-play.txt none of them. Every
  measurement since D-084 ran with `MKW_FPS=60 MKW_REPLAY_PAR=1 MKW_FRAME_STEP=1` from the harness, so a game started
  from the home screen ran at 30 fps.
- Now the PS5 defaults are `FPS` 60, `FRAME_STEP` 1, `MKW_REPLAY_PAR` 1 and `RESOLUTION` 2160 (cfg.c, vk_exec_par.c);
  the menu and mkw.ini can still change them. Desktop defaults unchanged.

## D-135: upstream's frame generation measured on the console: too heavy, off (2026-11-14)

- `MKW_FRAMEGEN=2` (upstream's optical-flow frame generation, D-133's merge) on the 119.88 Hz VRR output: it makes a
  frame for every game frame (7197 over 7200), but the GPU cannot afford it with the game: 4K picture (fg2a) the game
  fell to 48.5 fps and 190 frames a minute over 25 ms; a 1440-line picture (fg3a) 50.7 fps and 124 a minute; the display
  showed ~70-75 frames a second either way. Off (its default); the settings row stays hidden on the PS5. A cheaper flow
  (a smaller picture for the vectors, async compute) would be the way to 120 shown frames.


## D-136: dead experiment switches removed (2026-11-14)

- Switches measured on the console with no gain (or worse) and off by default are gone with the code that only they
  ran (counters, log lines, helpers); behaviour with the defaults is unchanged. The code stays in git (41ad58b).
  - `MKW_TEX_PREPASS` and `MKW_TEX_PREPASS_BURST` (D-117 q1 worse, D-118 bursts no better, D-122 entries made without
    tex_lock no better): vk_texture_new_slots, vk_texture_prepare_slot, create_tex_dry, tex_premade, vk_tex_alpha_warm
    and its per-thread memo, vk_tex_created.
  - `MKW_REPLAY_PAR_BURST_DRAWS` (D-122, bda/bdb: the same within the spread).
  - `MKW_UPLOAD_SEAL` (D-117, q0/q2: the same) and `MKW_UPLOAD_SEND_FREE` (D-120, sfa/sfb: the same): the flush still
    seals the open batch and sends the sealed ones under cmd_lock, as before.
  - `MKW_TEX_UP_RAW` (D-119, rwa/rwb: no difference): only the switch for the recording threads; the upload workers'
    BCn plain copies (plan_raw_job, D-124) stay.
  - `MKW_RELEASE_DRAIN=blit` (D-093, measured no gain in D-125 rdb/rdc and earlier rd1): queued releases wait for the
    idle present thread, the default "flip"; the present thread's `blitting` state went with it.
  - `MKW_TEX_PRECHECK` (D-109, st4: 45-52 fps against 57; off since): its verify mode (=2) only checked the pre-check
    itself (pc2: correct), so it went too, and the bind-check line no longer names it.
- Kept: the diagnostics (`MKW_SLOW_REC_MS`, `MKW_REPLAY_LATE_MS`, `MKW_TEX_STALE_CMP`, the hold log). The slow-recording
  line's parallel-submission part lost its two always-zero fields (new texture slots, pre-checks).

## D-137: the full package built at full size; the PS5 settings menu checked on the console (2026-11-14)

- Test B's build ran for the first time at full size (`build-ps5-pkg.sh --format pkg --layout full --title-id PPSA99204
  --out /Volumes/SSD/MKW/pkg`, the USB 2 drive): romfs.img 23.3 GB written in ~12 min, the package 22 172 MiB in
  ~45 min, fpkg_build's 49 checks passed. Two fixes: the builder counted the package's 48 GB against the Mac's work dir
  although it goes to `--out` (it refused to start); make-pkg's second `fpkg_verify` pass was killed for memory after
  17 min (8 GB Mac) and the package deleted: it now runs only under 4 GiB or with `MKW_PKG_VERIFY=1` (fpkg_build's
  checks and the extract-and-compare round trip still run). Not installed on the console (D-133).
- `MKW_MENU_TEST` on the console (mt1a): every tab of the merged settings menu renders with its strings (upstream's
  i18n catalogs and our PS5 strings). The Presentation row (VideoOut is FIFO only) and the Windows timer row are now
  hidden on the PS5. Turbo's description still names F2 (a keyboard key).


## D-138: the repository's own code is GPL-3.0-or-later (2026-11-14)

- The owner chose a copyleft licence after the research in `docs/LICENSING.md`. `LICENSE` is the GPL-3.0 text,
  verbatim (sha256 `3972dc97...36986`, the same as PS5_Vulkan's, the payload SDK fork's and GNU packages' COPYING);
  `NOTICE` and the README's "Licences" say: Copyright (C) 2026 the mkw-ps5-port authors, GPL-3.0-or-later; `mkwr/`'s
  upstream files stay MIT; third-party files keep their licences.
- Why: every console binary already links GPL-3.0-or-later code with no linking exception (the payload SDK and its
  platform layer, PS5_Vulkan's start-up code and `libc.prx`), so a shared binary is GPL-3.0 anyway; the tree already
  held GPL-3.0-derived material (`tools/ps5/patches/ps5_vulkan-build-radv.patch`); everything linked is
  GPL-3.0-compatible (no GPL-2.0-only code linked or copied). Cost: MIT projects such as mkw-recomp cannot copy from
  this repository; the authors can still offer their own changes upstream under MIT.
- No per-file SPDX headers: the root `LICENSE` covers the directories `docs/LICENSING.md` lists as ours.
- The rule in CLAUDE.md changes: GPL-3.0-compatible code may be taken with its notice kept; GPL-2.0-only, unlicensed
  or "all rights reserved" code and anything from Nintendo, Sony or NVIDIA never. The licence is no substitute for the
  clean-repository rule (D-104).
- Gaps closed: `mkwr/THIRD_PARTY_NOTICES` holds the MIT texts of the projects mkw-recomp took code from whose headers
  cite only a copyright line (LAS Recomp, MacNativeGames, d2r-mobile, SavageWindRecomp, nxnative, mkw-neo,
  SkyboundTotk, Ryujinx, switch2-mod-merger, AMD display-library); `docs/DEPENDENCIES.md` gains the GPL parts linked
  through PS5_Vulkan's recipe, libunwind, the Clang builtins, RADV's zlib, stb_image, NXFormat and the ported MIT code.
  The Mesa patches in `tools/ps5/patches` are offered under MIT; the PS5_Vulkan patch is GPL-3.0-or-later.

## D-139: packages install from the Mac; the installed title stops at its start (2026-11-14)

- `tools/ps5/install-pkg.sh PKG` (payloads/pkginst): FTP to /data/pkg/, then the escalated payload (uid 0, root and
  jail dir, all caps, system-install authid) calls sceAppInstUtilInstallByPackage with the system's own path,
  `/user/data/pkg/<name>`, and ShellCore's authid: 0, and /user/app/PPSA99204/app.pkg appeared with the home-screen art
  (`/data/pkg/...`: 0x80B2150F; file://: 0x80B21106; http: 0x80B22404, D-133). etaHEN's DPI is not needed.
- Launched (ps5vkctl, lncUtilApp), the installed test title (PPSA99204) is created and then held: the klog says
  `mDBG: Waiting for debug suspend`, the process stays STOP at 96 MB and logs nothing; SIGCONT does not release it.
  The folder title, launched the same way, runs (no such line). UNVERIFIED cause: a debugger-held start of installed
  titles (etaHEN's game options for installed games is the first suspect) that waits for something on the screen.
  Next: start it from the home screen with the TV on and see what shows.


## D-140: the merged translator's shaders: rendering fine, their seed needs a harvest (2026-11-14)

- The shaders translated again with the merged translator (4 493 of 11 587 programs change; pack 94.6 MB) render the
  title screen as before (screenshots of the same frames). From a seed baked from the recorded keys alone they stall:
  34 draws waited for their pipeline (some ~1 s each, compiled at first use) and the run never reached the race;
  the proven shaders from the same empty start: 8 waits, race at 59 fps (fresh1). The keys miss what only a harvest
  brings (compute variants and the rest), and some new pipelines take ~1 s to build.
- The bake needed two fixes: `pipebake_stubs.c` stubs for vk_tex_alpha_save and vk_mesh_cs_on (the console's default,
  mesh as compute), and the host RADV built with the console archive's build id (`build-radv-host.sh` reads `build id:`
  from PROVENANCE; it used the revision, so the baked cache's UUID differed and was not shipped).
- `harvest-tour.sh --set KEY=VALUE --harvest-from DIR`: a shader set on trial is toured from its own pack, seed and
  cache folder on the console (`spirv-new.pak`, `seed-new/`, `pc-new/`), leaving play's files alone. The full tour
  (~7 h) runs tonight; the proven shaders and seed stay what builds ship until the new seed is checked.


## D-141: the stall watch: every thread's stack when frames stop (2026-11-14)

- csa1's race stopped presenting ~1 s after its start (D-132) and nothing said where the threads were. Now, once 600
  frames were presented, a thread checks the present count every second; when it has not moved for
  `MKW_STALL_STACKS_S` seconds (default 5; 0 turns the watch off) it logs "stall: no frame presented for N s" and every
  registered thread's stack once (`ps5_stacks_dump`, the crash report's SIGUSR1 handler), then again only after frames
  moved. Loads present frames, so a normal run does not trip it (sw1a: a 150 s race, no line).

## D-142: what still holds tex_lock long, and the fence write-back's wait taken out of it: no gain, not kept (2026-11-14)

- `MKW_SLOW_REC_MS` now also logs an upload made in pieces under tex_lock that took 5 ms or more: the texture, why
  it was not staged without the lock, and its parts (batch sent, batch lock and staging, storage copied). pc1a/pc2a:
  the long ones (42-103 ms) are at boot, the title screen and character select, and their time is the storage copy
  itself (a 1024x1024 RGBA8 level in 42 ms, ~100 MB/s): guest storage paged in as it is read, not the batch. In the
  race these holds stay under ~9 ms. Not changed: the reading thread needs the texture either way.
- In the race the longest holds were the write-back at a fence (`vk_texture_write_back_small`, 5-23 ms): the GPU waited
  for under the lock. Tried: the image reads of every hit recorded into one batch, sent and waited for without
  tex_lock, each hit then checked (still in the owned list, same storage, image and render) before its storage was
  written. It worked (about 300 write-backs every 5 s waited without the lock, none lost; screenshots fine) and the
  holds fell by about a third (the longest 27 -> 17 ms, the rest waiting for the upload batch's lock while recording),
  but the lap frames did not move: three A/B pairs (wb, wc, wd; 150 s each), 26.4 slow lap frames a minute without
  it against 26.8 with it. Taken out again (as D-119's rule); kept: a write-back waits once per texture instead of
  once per level and layer, and `image_texels` has its read in two halves (record, then finish after the wait).
- The stall watch (D-141) with a 1 s threshold through a 150 s race (sw2a): no line, so no gap of a second after the
  first 600 frames in a normal race. The dump itself (the crash report's stack handler) is not exercised by it.

## D-143: the PS5 settings speak of the TV and the controller, not of a window or keys (2026-11-14)

- Turbo offers Off/On on the PS5 (its Hold and Toggle need F2, which the console does not have:
  `input_ps5.c input_hack_key`), with its own text; the freeze keys row (F3/F4) is left out. The overlay's text drops
  "F10 cycles the modes"; "Scaling to the window" is "Scaling to the TV"; HDR's text names the console's HDR setting
  instead of Windows'. The aspect ratio and picture shape rows are left out: the PS5's output is always 16:9.
- The frame rate and resolution help were out of date (they said 60 was not reached and 2160 might run out of
  memory): now 60 is the console's rate, 2160 a 4K TV's own size. New ids `UI_MENU_*_PS5*` (ui_text.h), strings in
  `i18n/mkw.pot`, the languages updated (`tools/i18n/catalog.py update`: shown in English until translated).
- Checked on the console with `MKW_MENU_TEST` (mt2a, mt3a): every tab renders with the new texts.
