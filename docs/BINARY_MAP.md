# Binary map: Mario Kart World

Established from the dump on 2026-11-07 with `tools/dump/verify_dump.py`, `tools/loader/nso.py`
and `tools/loader/modinfo.py`. Facts here were read from the bytes; anything inferred is marked.
No game data is in this repository: only identifiers, sizes and counts.

## Dump

| | |
|---|---|
| Content | **base game only** (`MKW_DUMP_DIR/base`), a decrypted dump of the owner's copy. The user's console has no update installed, so this is the version targeted. No DLC |
| Program ID | `0400c3f00006e000` (from `main.npdm`, name "Application") |
| ExeFS | `main`, `sdk`, `subsdk0`, `rtld`, `main.npdm` |
| RomFS | 205,781 files, 23.28 GB |
| SHA-256 manifest | `logs/dump-manifest-base.txt` (gitignored) |

## Executable format: unchanged from Switch 1 at the container level

- Every module is **NSO0** with the Switch 1 header layout: text/ro/data segment table, module
  name at 0x100, 32-byte module ID at 0x40, compressed sizes at 0x60, api_info/dynstr/dynsym
  offsets at 0x88, segment SHA-256 at 0xA0. Flags `0x3f` (all segments LZ4 compressed and hashed).
- Segments are **LZ4 block** compressed. Our decoder reproduces all 12 segments with matching
  SHA-256, which verifies both the layout and the decoder.
- Each module starts with a branch and the offset of a **MOD0** header. MOD0 has the Switch 1
  fields (dynamic, bss start/end, eh_frame_hdr start/end, module object) **plus a seventh field
  that points at the start of the data segment in every module** (meaning not established;
  perhaps the end of read-only-after-relocation memory).
- Dynamic linking is standard ELF (`Elf64_Dyn`, `Elf64_Sym`, `Elf64_Rela`), with **DT_RELR packed
  relative relocations** in every module next to RELA and PLT relocations. Relocation types
  seen: RELATIVE, ABS64, GLOB_DAT, JUMP_SLOT. No TLS relocations, no IRELATIVE.
- `.eh_frame_hdr` is present (version 1, `pcrel|sdata4` / `udata4` / `datarel|sdata4`), so DWARF
  unwind data exists for C++ exceptions and gives function start addresses.

## Modules

| File | Name | Module ID (build ID) | text | ro | data | bss | FDEs (functions with unwind info) |
|---|---|---|---|---|---|---|---|
| main | `Drive` | `9e244438c3d8ef1c703a6a85ef99c4f0` (16 bytes, rest zero) | 42.2 MB | 8.9 MB | 3.0 MB | 0.5 MB | 181,132 |
| sdk | `nnSdk` (soname `nnSdk.nss`) | `90ebba182862b9ecdc21fcb87b99901224fb8f72` | 7.8 MB | 6.1 MB | 0.3 MB | 1.4 MB | 36,607 |
| subsdk0 | `nnEcli` (soname `nnEcli.nss`) | `d39a7a3d44530bb61b35690e5b0383d51f86ff05` | 2.6 MB | 0.9 MB | 42 KB | 5.4 MB | 6,086 |
| rtld | `nnrtld` | `35b31ae27e4726024edd493321d26bea1a2de891` | 8 KB | 4 KB | 49 KB | 64 KB | 31 |

About 13.2 million instructions of code in all (text size / 4, upper bound: text also holds
data such as jump tables).

## Versions (api_info strings)

- **NintendoSDK 19.3.3** (`NintendoSdk_nnSdk-Generic_19_3_3-Release`, 64-bit), **NVN 19.3.3**
  (inside `sdk`), libz 19.3.3.
- In `main`: NintendoWare G3d2, Ui2d, Font, Vfx2 19.3.3; NintendoWare Ndsr 1.1.0; Pia 6.37.3
  (networking: Local, Lan, Session, Sync, Transport, Nplnd, ZStandard); NPLN 1.33.0 with Google
  APIs, gRPC, OpenSSL and libcurl 19.3.3 (online: out of scope, to be stubbed).

## Linking

- `main` needs `nnEcli.nss` and `nnSdk.nss`. All 1,289 of its imports resolve: 1,273 to `sdk`,
  2 to `subsdk0`. `sdk` exports 27,427 named symbols (22,690 functions) and imports 8 from
  `main`; `subsdk0` imports 214 from `sdk` and 2 from `main`; `rtld` imports 2 from `sdk`.
  No unresolved strong symbols anywhere.
- `main` exports 151 symbols (32 functions) and keeps its own functions unnamed (no internal
  symbol table). `sdk` symbol names cover most of its functions, which helps discovery there.

### What `main` imports, by namespace

`nn::audio` 234, `nn::os` 127 (+21 C `nnos*`), `nn::codec` 77, `nn::hid` 58, libc++ 53,
`nn::movie` 52, `nn::util` 48, `nn::async` 44, `nn::socket` 32 (+29 C `nnsocket*`), `nn::prepo` 31,
`nn::fs` 27, `nn::ldn` 25, `nn::fontll` 25, `nn::account` 20, `nn::oe` 19, pthreads 18,
`nn::time` 15, `nn::friends` 14, `nn::vi` 13, `nn::image` 13, `nn::mem` 12, `nn::err` 9,
`nn::nifm` 8, `nn::ssl` 8, `nn::swkbd` 8, `glslc` 8, `nn::syncpt` 6, `nn::diag` 5, `nn::crypto` 5,
`nn::lmem` 5, `nv` 5, `nn::pia` 4, `nn::pl` 4, `nn::nsd` 2, C maths and string functions.

**Every one of the 1,289 imports is used** (`tools/loader/importuse.py`): 128,616 direct call sites
through 1,209 PLT stubs, 5,120 tail branches, 97 imports also referenced as function pointers.
This is the boundary for the native runtime (D-012): the full list with call counts is
[RUNTIME_SURFACE.md](RUNTIME_SURFACE.md).

### Graphics

- `main` imports **`nvnBootstrapLoader`** and `nvnPrivate0` only; NVN functions are fetched by
  name. `main` contains **361 `nvn*` name strings** (its proc table); `sdk` contains 42 (NVX
  extensions, interop, devtools). The NVN2 surface to implement is at most those 361 names,
  reached through `nvnDeviceGetProcAddress`.
- `nv::InitializeGraphics`, `nv::SetGraphicsAllocator`, `nv::GetGraphicsMemoryInfo` and
  `nn::syncpt::sdk::*` (GPU sync points as OS events) are imported directly.
- **`main` imports the GLSL compiler** (`glslcInitialize`, `glslcCompile`, `glslcCompileSpecialized`,
  `glslcCompilePreSpecialized`, ...), exported by `sdk`, but **never calls any of them directly**:
  each one's address is stored once through a GOT relocation, the shape of a table of function
  pointers handed to a library (most likely NintendoWare's optional run-time shader compile
  path). No GLSL source was found in RomFS and shaders ship precompiled (below). Inference: not
  used in normal play. If tracing in Phase 2/3 shows a call, the runtime aborts with the source
  so it can be translated offline.
- Shaders: `romfs/Shader` holds NintendoWare shader archives (`.bfsha.zs`, zstd) for a platform
  tagged **`Nin_Ounce_NVN2`**, 6 archives, about 9.3 MB, plus `Drive.Nin_Ounce_NVN2.release.sarc.zs`.

### `subsdk0` is a Mono runtime

`nnEcli` exports `mono_jit_init`, `mono_jit_exec`, `mono_image_open_from_data`,
`mono_runtime_invoke`, `mono_add_internal_call` and the `nn::ecli` allocator, and holds .NET class
library strings. **`main` imports only `nn::ecli::Allocate` and `nn::ecli::Deallocate` from it**
(9 call sites), `main` has no `mono_*` strings, and RomFS has no `.dll`. Conclusion: the game
does not run .NET code; `subsdk0` contributes only its allocator, which the runtime provides
natively. `subsdk0` is not lifted.

## Services

Under D-012 the runtime implements the 1,289 SDK functions in RUNTIME_SURFACE.md, so the game's
service surface is that list, not Horizon IPC services. For reference, the IPC services the SDK
code can open:

### IPC service names in `sdk` (static, incomplete)

`sdk` contains these Horizon service-name strings (names with `:` or `-` only; plain names such
as `hid` or `appletOE` are not caught by this search). They are what the SDK *can* open, a
superset of what the game uses; the exact set comes from logging the runtime's service
lookups in Phase 2, or earlier from the call graph of `main`'s imports.

`acc:aa acc:su acc:u0 acc:u1 aoc:u aud:a aud:d aud:u auddev:s auddmg:s auddmg:u audin:u audout:u
audren:u audsmx:u bcat:a bcat:m bcat:s bcat:u bsd:a bsd:s bsd:u caps:su caps:u dns:priv ectx:aw
friend:a friend:m friend:s friend:u friend:v fsp-ldr fsp-pr fsp-srv hid:dbg hid:sys htc:tenv
htcs:sys irs:sys jit:u ldn:m ldn:s ldn:u lm:get mii:e mii:u nfc:sys nfc:user nfp:dbg nfp:sys
nfp:user ngc:u nifm:a nifm:s nim:eca nim:ecas notif:a nsd:a nsd:u nvdrv:a nvdrv:s nvdrv:t pctl:a
pctl:r pctl:s pl:u prepo:a2 prepo:m prepo:s prepo:u set:cal set:fd set:sys sm-lrf sm-shm sm:m
ssl:s time:a time:r time:s time:su time:u`

### Services the game may open: `main.npdm` ACI0 (authoritative)

The NPDM's service access control list is what sm enforces, so it is the exact client set (43):
`acc:u0 aoc:u apm appletOE aud:u auddmg:u audsmx:u banana bcat:u bsd:u caps:su caps:u csrng
ectx:aw friend:u fsp-srv hid htc htc:tenv htcs hwopus imf irs ldn:u ldr:ro lm mii:u nfc:mf:u
nfc:user nfp:user ngc:u nifm:u nim:eca notif:a nsd:u ntc pctl pl:u prepo:u set sfdnsres ssl
time:u`. `banana` and `imf` are not Switch 1 names. Kernel capabilities: ThreadInfo priorities
28-59, cores 0-5; handle table 72; MiscFlags 0x200. The runtime's sm refuses anything else, as
the console does (the SDK relies on it: `nn::pctl` tries `pctl:s`, `pctl:a`, `pctl:r`, `pctl` in
turn and keeps the one sm grants).

sm's TIPC replies have a fixed layout: `nn::sm::GetServiceHandle` reads the result *after* the
move-handle slot even when the request failed, so a refusal still carries a (zero) handle.

## Functions (`tools/loader/functions.py`)

From `.eh_frame` (every FDE parsed; three CIEs, one of them `zPLRB`: C++ personality, LSDA,
B-key return-address signing):

| Module | Functions | Text covered | Gaps |
|---|---|---|---|
| main | 181,132 | 41.70 of 42.14 MB (99.0%) | 15,117, 0.44 MB in all, largest 234,508 bytes |
| sdk | 36,607 | 7.51 of 7.83 MB (96.0%) | 14,613, 0.31 MB, largest 154,236 bytes |
| subsdk0 | 6,086 | 2.40 of 2.63 MB (91.3%) | 5,033, 0.23 MB, largest 83,484 bytes |
| rtld | 31 | 96.0% | 21 |

No FDEs overlap. Most gaps are alignment padding; the large ones hold the PLT (1,209 stubs in
`main`) and code without unwind info, still to be examined.

## Start-up (read from rtld, 2026-11-08)

- **`rtld` is the process entry** (`main`+0 is a `udf`; `main`'s first function is at +0x20). Entry
  registers: `x0` = 0 for a normal start, `x1` = main thread handle.
- `rtld` clears its BSS, relocates itself, then finds the other modules by walking the address space
  with **svcQueryMemory**, taking every region with state 3 (Code) and execute permission (other
  than itself) as a module. It relocates and links them, using **svcSetMemoryPermission** for RELRO.
  It calls **svcGetInfo type 33** once and uses the value as an alignment mask (value - 1): the page
  size (runtime answers 0x1000; assumption).
- It then calls **`nn::init::Start(thread_handle, rtld_base + 0x20000, f1, f2, f3)`** in `sdk`: the
  second argument is where `main` sits (modules are contiguous and `main` follows `rtld`), and the
  callbacks are `rtld`+0x1698, +0x1340, +0x13c0. After that, `rtld` spins (`b .`).
- `sdk` calls back into `main` through `nninitStartup` and `nnMain`, and imports `main`'s
  `malloc`/`free` family. `main` is lazily bound (its PLT slots resolve on first call through the
  stub); `sdk` and `subsdk0` are bind-now.
- SVCs `rtld` uses (Switch 1 numbering): 0x02 SetMemoryPermission, 0x03 SetMemoryAttribute,
  0x06 QueryMemory, 0x26 Break, 0x27 OutputDebugString, 0x28 ReturnFromException, 0x29 GetInfo.

### SDK start-up as observed (Mac boot, 2026-11-08)

In order: `nn::init::Start` -> OS initialisation (`nnosInitialize`, sdk+0x14e1a0) -> svcGetInfo 11
(random entropy, subtypes 2 and 3) -> an address-space table filled from svcGetInfo 4/5 (heap),
2/3 (alias), **29/30** (an unknown address/size pair; Switch 2), 12/13 (ASLR) -> 14/15 (stack) ->
svcGetThreadPriority (main thread) -> svcGetInfo 28 (alias extra size, inferred) -> 22/21 (used and
total non-system memory) -> **svcConnectToNamedPort("sm:")**, the first IPC.

Then `nninitInitializeSdkModule`: `nn::oe::Initialize`, `nn::aoc::Initialize`,
`nn::err::InitializeContextWriterApi`, `nn::diag::InitializeApplicationAbortObserver`,
`nn::pctl::Initialize`, `nn::fs::InitializeForApplication`; then `nninitStartup` (time
initialisation first, then the game's own start-up in `main`), then `nnMain`.

**Applet start-up (nn::oe::Initialize), as answered by the runtime:** appletOE command **10**
(not in the Switch 1 list; pid + process handle + a u64 = 2) returns the application proxy.
The proxy is asked for Switch 1 getters 0-4, 11, 20 and two new ones, **40** and **60** (no
input, one object out; what they are is unknown until something calls them). Then:
IWindowController 1 (applet resource user id), ICommonStateGetter 900, ISelfController 91
(suspended-tick event), IApplicationFunctions 130 (GPU error event), ICommonStateGetter 0 / 1
(message event, FocusStateChanged), IWindowController 10, ISelfController 13 and 16. Command
numbers otherwise match Switch 1, and symbol names in the backtraces (for example
`nn::oe::SetFocusHandlingMode` sending ISelfController 13) confirm them.

**Kernel conventions read from the SDK's nn::os code:** a mutex word holds the owner's thread
handle with bit 30 meaning "has waiters"; the thread handle lives at ThreadType+0x1b0; the current
ThreadType pointer at TPIDRRO_EL0+0x1f8. After svcWaitProcessWideKeyAtomic the SDK assumes it
holds the mutex on success and calls `Enter()` itself on 0xEA01 (timed out). The SDK uses LSE
atomics (`cas`, `casa`, `casl`).

**time:u shared memory** (0x1000 bytes, read by `nn::time::detail::SharedMemoryClient`): blocks
of a u32 generation counter plus two entries, the reader taking entry `counter & 1`:
0x00 steady clock {offset, source id}; 0x38 user and 0x80 network system clock contexts (0x20
bytes each); 0xc8 automatic correction; **0xd0 continuous adjustment** {base ns, multiplier,
shift, offset, clamp, source id} (0x38 each; newer than the Switch 1 layout I know). Current time
= (system tick in ns + clamped adjustment) / 1e9 + context offset, valid only when the context's
source id equals the adjustment's.

**Lazy binding:** `main` binds imports lazily. A PLT stub's first call goes to PLT0 (no FDE; now
added to the function list by `functions.py`), which pushes {x16 = GOT slot, x30} and jumps to
rtld's resolver (rtld+0x1604); the resolver computes the import index from x16/x17 and tail-jumps
to the target. Values travel in x16/x17 across these jumps.

## Floating-point control

- **`main` turns on flush-to-zero.** Two functions do `mrs x8, fpcr; orr x8, x8, #0x1000000; msr
  fpcr, x8` (FPCR.FZ, bit 24); a third sets or clears FZ from its argument (text+`0xcf2490`,
  `0x16e653c`, `0x16e656c`). No other FPCR or FPSR access in `main`.
- `sdk`: libc-style environment save/restore (`fegetenv`/`fesetenv`: FPCR and FPSR), a rounding
  mode setter (`fesetround`: FPCR bits 24:22), and saves around a callback.
- The Switch 2's FPCR value when a thread starts is not known (unverified assumption: 0, as Arm's
  reset value and the Switch 1 practice suggest).

## Instruction mix (`tools/loader/insnmix.py`, measured)

LLVM's disassembler over every function range; acceptance by the current lifter:

| Module | Instructions | Lifter implements today |
|---|---|---|
| main | 10,424,248 | 95.2% at first; 99.1% after scalar FP; **100% after NEON** (only 125 trap words remain, below) |
| sdk | 1,878,389 | 97.5%; 98.9%; **99.9%** (1,501 AES/SHA crypto instructions, deliberately not lifted) |
| subsdk0 | 600,104 | **100%** |
| rtld | 1,981 | **100%** |

The 125 words left in `main` are all `0xe7ffdefe`, an unallocated AArch64 encoding that always sits
right after a `retab` (or 40/56 bytes before a function's end): unreachable trap markers, not
instructions. The lifter turns them into a run-time abort, which is what the hardware would do.
The crypto instructions (AES, SHA-1, SHA-256) are only in `sdk`'s SSL code (online play: out of
scope); executing one aborts with its address.

Most frequent in `main`: `ldr` 1.50M, `mov` 1.42M, `add` 0.97M, `str` 0.65M, `bl` 506k, `adrp` 428k,
`stp` 417k, `cmp` 388k, `ldp` 345k, `b` 334k, `cbz` 265k, `blr` 121k (indirect calls: vtables and
function pointers). Return-address signing uses the **B key**: `pacibsp` 111,354, `retab` 87,888,
`autibsp` 45,414 (D-004 covers both keys).

After the scalar floating-point batch (2026-11-07) what remains in `main` is NEON: vector float
(`fmul` 21k, `fadd` 12k, `fsub` 6k, `fmla` 5k, `faddp`, `fmax`/`fmin`, `fdiv`, compares, `fneg`,
`fsqrt`), permutes (`ext` 6k, `zip1/2`, `tbl`, register `mov`), vector logic (`and`, `orr`, `eor`,
`bic`, `bsl`/`bit`/`bif`), lane loads/stores (`ld1`, `st1`, `ld1r`), by-element scalar `fmul`/`fmla`,
`crc32*` (5k), and 380 `udf`. `sdk` adds structure loads (`ld2`, `st2`, `ld4`), saturating and
widening integer NEON (`sqrdmulh`, `sqadd`, `smull`, `sqxtn`, `sshll`) and a few SHA instructions.

Originally (before that batch) the lifter lacked in `main`, by count: scalar single-precision float (`fmul` 72k, `fmov` 49k,
`fcmp` 47k, `fmadd` 39k, `fadd` 36k, `fsub` 31k, `fcsel` 16k, `fdiv` 10k, `fneg`, `fnmul`, `fsqrt`,
`fmsub`, conversions `scvtf`/`ucvtf`/`fcvtzs`/`fcvt`), NEON float (`fmul` 21k, `fadd` 12k, `fsub`,
`fmla`, `faddp`, `fmax`/`fmin`, compares), NEON moves and permutes (`mov` lane 20k, `movi` 24k,
`dup` 9k, `ext` 6k, `zip1/2`, `tbl`), `crc32*` 5k, lane loads/stores (`ld1`, `st1`, `ld1r`), 380
`udf` (deliberate traps). Full counts: `MKW_WORK_DIR/base/main.insnmix.txt`.

## RomFS

23.28 GB in 205,781 files. Largest types: `.bntx.zs` textures 14.16 GB (58,152 files), `.bwav`
audio 2.18 GB, `.bfres.zs` models 1.48 GB, `.webm` video 1.45 GB (49 files: VP9 is likely, VP9
decoding still to be planned), `.dlpg.zs` 0.95 GB, terrain-like `extm`/`norm`/`hght`/`mate` about
1.7 GB, `.bphsh`/`.bphsc` physics (Havok-like naming; unverified) 0.73 GB.

### Texture formats (sample of 400 BNTX files)

Read from the format field of each `BRTI` block, interpreted with the **Switch 1 BNTX format codes
(unverified for Switch 2)**: ASTC 8x8 (`0x34xx`) 163, ASTC 4x4 (`0x2dxx`) 36, ASTC 6x6 (`0x31xx`)
28, BC4/BC5/BC6H/BC7/BC1 (`0x1d`–`0x20`, `0x1a`) 42, other (uncompressed, `0x0a01` 126 and a few
more) 131. **About 57% of sampled textures are ASTC**, which the PS5 GPU cannot sample.
