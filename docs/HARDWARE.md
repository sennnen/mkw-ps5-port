# Hardware

Everything here was measured on the console unless marked otherwise. Connection details (IP,
paths) live in `config/local.env`, not here.

## PS5

- Model **CFI-1216B 01Y** (base, digital), firmware **9.00** (`kernel_get_fw_version()` = `0x09000045`).
  Never update it.
- Same console as the ps5-framegen project, whose notes (`~/Developer/ps5-framegen/README.md`)
  hold more findings on video out, direct memory and what crashes the console.

### Homebrew stack and the deploy loop

Order after each power-on (the jailbreak is lost on every reboot):

1. **You** run the jailbreak so that elfldr listens on port 9021. (This is the one step that needs
   your hands.)
2. `tools/ps5/up.sh` does the rest and is safe to re-run:
   - sends klogsrv (port 3232), ftpsrv (2121) and ps5vkctl (title control, 9111) from the
     framegen project's `payloads/`;
   - starts the klog capture into `logs/klog.txt`;
   - if etaHEN's FTP (port 1337) is closed, loads `file:/data/ps5_autoloader/etaHEN-2.5B.bin`
     through elfldr. etaHEN loads **kstuff**, which is what lets fake-signed titles run;
   - if no `shadowmountplus.elf` process exists, loads `file:/data/ps5_autoloader/shadowmountplus.elf`
     (v1.6beta9). **ShadowMountPlus** registers each `/data/homebrew/<TITLE_ID>` folder as an app
     (it logs `Installed NEW!` and then the title can be launched).
3. Payloads: `tools/ps5/run-payload.sh build/ps5/<x>.elf`. elfldr connects the payload's stdout
   and stderr to the sending socket, so output comes straight back and is saved to `logs/`.
4. Titles: `tools/ps5/build-title.sh <name>` (Linux container), then
   `python3 tools/ps5/run-title.py build/ps5/titles/<ID> --tag <tag> --pull <files>`: uploads,
   launches through ps5vkctl, follows klog lines tagged `[<tag>]` to `[<tag>] done`, pulls files
   back into `logs/<ID>/`.

The console's autoloader (ChronicLoader, `/data/ps5_autoloader/autoload.txt`: etaHEN,
nanodns, garlic-savemgr) did not run on the 2026-11-07 boot; not investigated, not needed.

Quirks found while setting this up:

- **The FTP server decrypts signed files when they are read.** Reading back `eboot.bin` or
  `libc.prx` gives the plain ELF inside, with a different size and hash. Plain files round-trip
  exactly. So uploads of SELFs cannot be verified by reading them back.
- **On this Mac, Homebrew Python cannot open local-network connections** (`No route to host`,
  even the system Python), while `nc` and `curl` can: macOS Local Network privacy. All tools use
  `nc` and `curl` for console traffic. The FTP server has no `NLST`; use `LIST`.
- Loading etaHEN when it is already running restarts its services; it does not crash anything
  (seen once, 2026-11-07). `up.sh` checks first.
- A title returning from `main` ends with `signal: 12 (SIGSYS)` in klog. The framegen project found
  the PS5 kills a process that calls `sigaction`; the exit path probably does. Harmless so far;
  to be checked when the game runtime has a proper exit.
- Wi-Fi blips of a second or two happen; tools should retry rather than fail.

### CPU (hello payload, 2026-11-07)

- AMD Zen 2: `AuthenticAMD` family 23 model 70. 16 logical CPUs online in a payload process
  (how many a title may use is not yet measured).
- **Page size 16 KiB** (`getpagesize()`). The Switch uses 4 KiB pages: guest mappings and
  protections finer than 16 KiB cannot be mirrored one-to-one.
- Present: SSE4.2, POPCNT, AES, PCLMUL, AVX, AVX2, FMA, F16C, BMI1, BMI2, ADX, SHA, LZCNT, MOVBE,
  CMPXCHG16B, CLFLUSHOPT, CLWB, RDPID, RDTSCP. **Absent: AVX-512, VAES.** 48-bit virtual and
  physical addresses. Lifted code may therefore be built for x86-64-v3 (DECISIONS D-009).
- `rdtsc` runs at a constant **1596.3 MHz**; `CLOCK_MONOTONIC` resolution 81 ns;
  `sceKernelGetCpuFrequency()` reported 800 MHz (an idle clock, or a different counter: unknown).
- **A payload process starts with MXCSR `0x9fc0`: flush-to-zero and denormals-are-zero on**,
  round to nearest, exceptions masked (liftcheck, 2026-11-07). Arm's default (FPCR = 0) is full
  IEEE, so the runtime sets MXCSR from the guest FPCR on every guest thread (D-017). The SDK's
  compiler wrapper overrides the matching compiler default (`-fdenormal-fp-math=preserve-sign`)
  with IEEE.
- **Zen 2's FTZ+DAZ matches Arm FPCR.FZ** on everything the lifter tests exercise, including the
  tininess-before-rounding case (`(1 - 2^-24) * 2^-126`, which rounds up to the smallest normal:
  both flush it to zero) in single and double precision (liftcheck, 2026-11-07).

### Address space (hello payload and capdump title, 2026-11-07)

- Payload process: the largest single `mmap(PROT_NONE)` reservation granted is **4 GiB**
  (2^33 to 2^40 refused with ENOMEM). Committing 64 MiB inside it and touching every page works.
- **Title process: plain `mmap` grants no reservation of 1 GiB or more.** A title gets its
  memory as direct and flexible memory (framegen: 12,592 MiB of direct memory in a game). The
  guest address space needs a different route: next probe is `sceKernelReserveVirtualRange` plus
  `sceKernelMapDirectMemory`, and how large a contiguous range a title can reserve.
- **Title process, console calls (vmprobe, 2026-11-08):** `sceKernelReserveVirtualRange` grants
  one contiguous **16 GiB** (2^34) reservation (2^35 and up refused with `0x8002000c`; only one of
  that size at a time). Address hints are honoured below 1 TiB: 1-64 GiB ranges were placed
  exactly at `0x8000000`, `0x100000000`, `0x1000000000`, `0x4000000000`, `0x8000000000`; at and
  above `0x10000000000` refused. Direct memory: 12,288 MiB in all, 12,224 MiB allocatable by one
  title (15 pieces); flexible memory 448 MiB configured, 419 MiB free. Mapping 256 MiB of direct
  memory at a fixed offset inside a reservation works and reads back; a second (alias) view of
  the same physical memory works too.
- Why it matters: the Switch 2 guest address space is reported as 39 bits (Eden NX2 notes,
  unverified), with the game's heap and modules spread across it. Lifted code reaches guest
  memory as `host = guest + base` (DECISIONS D-002); that needs one contiguous host range covering
  every guest address the game uses, or a remapping of guest addresses at load time.

### GPU (capdump title, 2026-11-07)

Full report: [hardware/vulkan-capdump.md](hardware/vulkan-capdump.md) (decoded from
`logs/PPSA99201/capdump.json` by `tools/ps5/capdump_decode.py`). Summary:

- **PlayStation 5 GPU (RADV NAVI21)**, Vulkan **1.4.354**, Mesa **26.2.0** (PS5 Mesa fork at
  `7b59ef27c1b`, release build), `conformanceVersion` 0.0.0.0 (not claimed conformant; the
  driver author's CTS record is in PS5_Vulkan `docs/CTS_GAPS.md`). Vendor 0x1002, device id 0.
- 219 device extensions. Present and relevant to an NVN2 mapping: extended dynamic state 1/2
  (all) and 3 (18 of 31 fields), vertex input dynamic state, custom border colour, transform
  feedback, robustness2, provoking vertex, depth clip enable/control, conditional rendering,
  mesh shaders (EXT), descriptor buffer, shader object, legacy vertex attributes, fragment shader
  interlock, 64-bit image atomics.
- **Texture compression: BC1–BC7 only. No ASTC (LDR or HDR) and no ETC2/EAC.** Switch 2 games are
  expected to use ASTC (Eden NX2 decodes it on the GPU; unverified for this game until Phase 1).
- Shader float controls: denormal preserve and flush-to-zero both available for FP16 and FP32,
  RTE and RTZ rounding, signed zero/inf/nan preservation; but `denormBehaviorIndependence` and
  `roundingModeIndependence` are both NONE (FP16/32/64 settings cannot be chosen separately).
- Subgroups: size 64 (min 32, max 64), all stages, quad operations in all stages.
- No float32 atomic add on buffers or images (`shaderBufferFloat32AtomicAdd` = 0,
  `shaderImageFloat32AtomicAdd` = 0); float min/max and exchange are partly present.
- Memory: an 8,192 MiB device-local heap and a 4,096 MiB host heap; device-local memory has
  host-visible coherent types (resizable-BAR style), and host-cached types exist.
- Queues: one graphics+compute+transfer+sparse queue, and a family of four compute queues. The
  driver author notes compute and transfer families are served from the graphics ring: no real
  asynchronous compute yet.
- Limits of note: 256-byte push constants, 16384 max 2D image size, 8 colour attachments.

## Switch 2

Nothing measured yet. Needed from you (see the first-reply questions): how you can capture
reference footage and frames, and the console's firmware version.
