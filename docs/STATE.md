# State

Last updated: 2026-11-07, session 1 (Phase 1 started). Read this and DECISIONS.md first.

## Phase 0: exit criteria met (2026-11-07)

| Criterion | Result |
|---|---|
| Repo builds | `cmake -S . -B build -G Ninja && ninja -C build` builds `mkw-lift`; `make -C payloads` builds the payloads; `tools/ps5/build-title.sh capdump` builds the title |
| Lifter tests pass on the dev machine | `ctest --test-dir build` (or `python3 -I tests/lifter/run_tests.py --lift build/mkw-lift --out build/lifter-tests`): 43 hand-written cases + 967 random-encoding cases, 8,768 state vectors, 0 failures; 0 decoder disagreements with LLVM; harness catches planted bugs |
| Lifter tests on the PS5 | `payloads/liftcheck`: the same lifted C built for the console reproduces all 8,768 golden results (`logs/liftcheck-20261107-193305.log`) |
| Hello-world payload from this repo runs on the PS5, logs come back automatically | `tools/ps5/run-payload.sh build/ps5/hello.elf` (`logs/hello-20261107-193253.log`) |
| Vulkan capability dump from the PS5 driver saved | `docs/HARDWARE.md` (summary) and `docs/hardware/vulkan-capdump.md` (full), from the `capdump` title PPSA99201 |

## What works

- Lifter (`recomp/`): ARM64 integer data processing (immediate and register, all classes incl.
  bitfield, extract, conditional compare/select, multiply/divide, bit operations), branches
  (direct, conditional, compare/test, register, PAC variants), loads/stores (all addressing
  modes, integer and SIMD&FP registers, pairs, literal), exclusives (byte to doubleword),
  load-acquire/store-release, LDAPR, LSE atomics and CAS, barriers, hints, DC ZVA, NZCV/FPCR/FPSR/
  TPIDR system registers. Output is readable C with the address and encoding of each instruction.
- Console loop, fully scripted after you run the jailbreak: `tools/ps5/up.sh` (services, klog,
  etaHEN/kstuff and ShadowMountPlus when missing), `run-payload.sh`, `build-title.sh`,
  `run-title.py`.

## Not done / known gaps

- **Lifter: no SIMD&FP data processing** (FADD, FMUL, conversions, NEON integer and float, AdvSIMD
  loads LD1–LD4): every such instruction lifts to `rt_unimplemented`. No `CRC32*`, `LDXP`/`STXP`,
  `CASP`, `LDAPUR` (RCpc2), MSR immediate, `SVC` beyond calling `rt_svc`. No function discovery,
  no executable loading: nothing game-shaped yet.
- System registers other than NZCV/FPCR/FPSR/TPIDR* go to `rt_read_sysreg`, which the runtime
  does not have yet. `CNTVCT_EL0`, `CNTFRQ_EL0`, `DCZID_EL0` and `CTR_EL0` will be needed.
- Lifted code keeps all registers in memory (D-001): correct, slow.
- Title address space: plain `mmap` grants no 1 GiB reservation in a title (HARDWARE.md). The
  guest memory design (D-002) depends on what the PS5's virtual-memory calls allow.
- No ASTC/ETC2 on the PS5 GPU: texture path to be decided (EMULATION_LEDGER).
- Repository licence not chosen (DEPENDENCIES.md).
- Waiting on you: the game dump, Switch 2 firmware version, how you can capture reference
  footage.

## Risks

- **Dev machine is an 8 GB M1 MacBook Air.** Lifting a game this size may produce tens of
  millions of lines of C; compiling it for the PS5 on 8 GB will be slow and may run out of memory.
  Plan: many small translation units, parallelism capped by memory, `-O1` for most code; measure
  in Phase 1 once the size of the executable is known.
- Switch 2 formats are known only from secondary sources (REFERENCES.md); Phase 1 starts by
  establishing them from the dump.

## Phase 1 (binary analysis): in progress

Dump received (base game only, no update). Done: container format established and verified
(NSO0, LZ4, all segment hashes match; DT_RELR relocations; one extra MOD0 field), SDK and library
versions, module linking (every import resolves), import map by namespace, NVN2 entry pattern,
function counts from unwind tables, static service-name superset, RomFS census, texture-format
sample. See docs/BINARY_MAP.md. Tools: `tools/loader/nso.py`, `tools/loader/modinfo.py`; derived
images and JSON go to `MKW_WORK_DIR` (outside the repo).

Open for the Phase 1 exit ("a map of every service the game imports"): the exact service set
(needs the call graph of `main`'s imports, or Phase 2 tracing), whether `glslcCompile` and Mono
are ever used, and the instruction mix.

## Next three steps

1. Function discovery over all modules: start from the 181,132 + 36,607 + 6,086 unwind-table
   entries, exports and relocation targets; decode every instruction with the lifter's decoder
   and report the instruction mix and every unimplemented encoding by count (this sets the
   lifter's work order, SIMD&FP first).
2. Call graph from `main` into `sdk`: which `sdk` functions are reachable, which reach `glslc*`,
   Mono, and which service names; that settles the service list for the Phase 1 exit.
3. Probe title virtual memory on the console (`sceKernelReserveVirtualRange`, direct memory) to
   settle D-002, and decide the texture path with you (ASTC is about 57% of textures).
