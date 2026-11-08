# Emulation ledger

Every part of the port that is still emulated (simulated in software at run time) rather than
native, why, and what it would take to make it native. This list should shrink.

Nothing of the game runs yet (Phase 0), so the entries are design-level: what the current
lifter and runtime design emulate.

| # | Component | What is emulated | Why | Path to native |
|---|---|---|---|---|
| 1 | CPU register file | Guest registers live in a `CpuState` struct in memory, not in host registers | Simplest correct translation; flags too | Register caching in C locals per function (D-001), flag liveness analysis so NZCV is computed only when read |
| 2 | Exclusive monitor | `LDXR`/`STXR` simulated with a recorded value and compare-and-swap (D-005) | x86 has no load-linked/store-conditional | Pattern-match LDXR...STXR loops into single native atomics (`lock xadd`, `lock cmpxchg`) at lift time; keep the monitor only for unrecognised loops |
| 3 | Guest address translation | Every access adds `rt_mem_offset` (D-002) | Guest addresses differ from host addresses | If the guest layout can be placed at its own addresses on the host (base 0), the add disappears; depends on the title address-space probe |

## Known divergences that are not emulation

- FPSR.QC (cumulative NEON saturation) is not set by saturating instructions. The game never
  reads FPSR.
- FPSR cumulative exception flags (IOC, DZC, OFC, UFC, IXC, IDC) are not accumulated: an `MRS
  FPSR` returns the last value written. The game itself never reads FPSR; `sdk`'s
  `fegetenv`/`fesetenv` only save and restore it (BINARY_MAP.md). Making it native would mean
  reading the host's own sticky flags (MXCSR bits 0-5) and mapping them, which is cheap if ever needed.

- Pointer authentication is not performed (D-004).
- **Preemption is deferred inside runtime code.** Guest threads follow Horizon's per-core
  priority rules (D-025) and are preempted asynchronously, by a host signal, the moment a
  higher-priority thread wants their core (D-026), wherever their lifted code is. A thread that is
  inside runtime code at that moment (an SVC being serviced, a native function) gives the core up
  at its next SVC instead, because the signal must not pause a thread holding a runtime lock. The
  game cannot observe the difference except as timing. Not emulation.
- **Shared memory and svcMapMemory copy instead of aliasing.** With guest addresses equal to host
  addresses (D-020) the runtime cannot portably map one page at two addresses, so a mapping moves
  the contents (in at map, back at unmap). Exact for svcMapMemory (the source is inaccessible
  while mapped) and for service shared memory mapped once; would be wrong for memory mapped twice
  at once (fatal if it happens).
- Host pages are 16 KiB, guest pages 4 KiB (D-002); any reliance on 4 KiB protection
  granularity will be listed here when found.

## Expected entries (not yet built; recorded so they are argued, not assumed)

- **ASTC textures.** The PS5 GPU samples BC1–7 only (HARDWARE.md). Native options: transcode to
  BC7/BC6H offline at build time (no run-time cost, but lossy: not bit-identical to the Switch 2's
  decoder), or decode to uncompressed RGBA offline (exact, 4–8x the memory). A run-time GPU
  decoder would be emulation and is the option of last resort. Decide in Phase 3 with captures.

- **Video.** Cutscenes, cup intros, guides and adverts are pre-rendered `.webm` files (49 files,
  1.45 GB; codec presumably VP9, unverified) played through `nn::movie` (52 imports). Native path:
  decode with a software VP9 decoder on the CPU (e.g. libvpx, BSD-3-Clause) or the PS5's own video
  decoder if homebrew can reach it. Not emulation either way; recorded so it is planned.
- **Terrain generated on the GPU (reported).** If the height-map terrain is built by compute
  shaders, it is ordinary shader translation; if by CPU code, ordinary lifting. Nothing to emulate,
  but it makes compute-shader translation a first-class requirement, not an edge case.
