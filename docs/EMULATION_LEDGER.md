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

- Pointer authentication is not performed (D-004).
- Host pages are 16 KiB, guest pages 4 KiB (D-002); any reliance on 4 KiB protection
  granularity will be listed here when found.

## Expected entries (not yet built; recorded so they are argued, not assumed)

- **ASTC textures.** The PS5 GPU samples BC1–7 only (HARDWARE.md). Native options: transcode to
  BC7/BC6H offline at build time (no run-time cost, but lossy: not bit-identical to the Switch 2's
  decoder), or decode to uncompressed RGBA offline (exact, 4–8x the memory). A run-time GPU
  decoder would be emulation and is the option of last resort. Decide in Phase 3 with captures.
