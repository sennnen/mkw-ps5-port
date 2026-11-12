# References

What was learned, from where, and how reliable it is. "Unverified" means not yet checked
against the binary or hardware.

## Architecture and tools

- **Arm Architecture Reference Manual for A-profile (DDI 0487)**: encoding index (C4) and shared
  pseudocode (`DecodeBitMasks`, `AddWithCarry`, `CountLeadingSignBits`, bitfield moves,
  exclusives). The lifter is written from this.
- **LLVM `llvm-mc --disassemble`**: used as an oracle for which encodings are allocated, not as a
  source of semantics.
- **Apple M1**: runs the differential tests natively (ARMv8.4-class: LSE, RCpc, PAuth present).
  Not the Switch 2's Cortex-A78C: instructions that differ between the two will be checked
  against the manual.

## Switch 2 (all from secondary sources; unverified until Phase 1)

- Eden NX2 write-up, https://edennx2.net/switch-2-emulation/why-hard/ (fetched 2026-11-07):
  NSO executables with LZ4-compressed segments and SHA-256 hashes (decompressed in hardware on
  the console); 8 Cortex-A78C cores, 6 for games; Mario Kart World counts of 114,767 RETAA/RETAB,
  37,560 LDAPR, 24,718 LSE atomics, 6,640 CAS, 2,470 SWP; GPU Ampere SM86, shaders as SM86
  machine code; NVN2 API; 12 GB LPDDR5X with 9 GB for games; 39-bit guest address space
  (`memory_layout_mode=4`); kernel version 9.1, SVCs 0x01–0x36 and 0x80; several `svcGetInfo` ids
  stubbed with guesses because real values are undocumented. **Treat all of it as claims.** The
  same page says no Switch 2 console keys are public.
- How the owner's dump was made, and the Switch 2 tools around it: the owner's private notes
  (`docs/private/`, not in the repository, D-104). The builder takes a decrypted dump only.
- EglantinePS5, https://github.com/heydemoura/EglantinePS5 (GPL-3.0): an Eden-lineage Switch 2
  emulator on PS5 over the same RADV driver; Mario Kart World title screen at about 24 fps with its
  Switch 2 defaults. Expects `prod.keys`, firmware NCAs and NSP/XCI. Not used here; noted as the
  emulation baseline the native port should beat.
- nxnative / NX2-Port-Studio (Mario Kart World on Apple silicon and iPhone): runs the game's ARM64
  code directly and reimplements NVN2 on Metal (news reports, project README). Confirms an
  API-level NVN2 reimplementation is workable for this game. Code not read.
- Mario Kart World updates: 1.5.0 (2026-01-21), 1.6.0 (2026-03-30), 1.6.1 (2026-04-09), 1.7.0
  (2026-06-30) (Shacknews, Nintendo Life). A later update may exist; your console will tell.
- LASRecomp, EoWRecomp (Switch 1 static recompilations, ARM64 to C, NVN to Vulkan): same overall
  approach as this project. Their code has not been read; if it is studied later, what was
  learned goes here.

- Dataminer video transcript on Mario Kart World's files (supplied by the user 2026-11-07; YouTube,
  unnamed channel; **secondary, unverified**): engine is Nintendo's in-house "module system"
  engine (as in Tears of the Kingdom and Super Mario Bros. Wonder), so Switch 1 tools such as
  Switch Toolbox read most formats; most open-world terrain is generated at run time from height
  map textures (debris density, grass, grass height, ground height, map height) on a 16x6 grid,
  with baked lighting/shadow textures on a 128x128 grid (16,384 textures, about a third of all
  textures); tracks have separate LOD and cube-map models; textures live in one shared folder;
  cutscenes, cup intros, guide footage, credits and adverts are pre-rendered video; course data
  is YAML-like (BYML) under `Banc`.

## Floating point

- Arm ARM shared pseudocode: FPProcessNaN(s), FPProcessNaNs3, FPAdd/FPMul/FPMulAdd, FPMax/FPMin,
  FPMaxNum/FPMinNum, FPCompare, FPToFixed, FPRoundInt, FPConvert, FPUnpack (FZ), FPRoundBase
  (tininess before rounding), VFPExpandImm, AdvSIMDExpandImm.
- LLVM Language Reference, floating-point semantics: NaN results of arithmetic have unspecified
  sign and payload (prior knowledge; confirmed in practice by D-016's miscompile).
- Intel/AMD MXCSR layout (RC bits 14:13, FTZ bit 15, DAZ bit 6): prior knowledge, checked against
  the value read on the console.

## Formats used by the loader

- NSO0 header, MOD0 and NPDM/ACI0 layouts: as documented for Switch 1 on SwitchBrew (from prior
  knowledge, not re-fetched); confirmed field by field against the Switch 2 modules (hashes verify).
- LZ4 block format: the LZ4 project's `lz4_Block_format.md` (decoder written from it).
- ELF: System V gABI (dynamic tags, `Elf64_Sym`, `Elf64_Rela`, SHT_RELR packing) and the AArch64
  ELF ABI (relocation numbers 257, 1025–1032).
- BNTX texture format codes: Switch 1 values as documented by community format notes (prior
  knowledge); **unverified for Switch 2**, used only to estimate the ASTC share.

## PS5

- ps5-framegen project (`~/Developer/ps5-framegen/README.md`): console model, firmware, loader
  ports, deploy flow; tiled-memory, video-out and crash lessons.
- PS5_Vulkan README and `docs/DEPLOYMENT.md`: RADV port status (full 1.4 CTS run with 0
  failures on 2026-09-29 per the author; `conformanceVersion` stays 0.0.0.0), folder deployment,
  title link recipe.
- ps5-payload-dev/elfldr source: payload stdout/stderr are `dup2`ed to the sending socket.
- ps5-payload-sdk `bin/prospero-clang`: PS5 target defaults to flush-to-zero float; the wrapper
  overrides with IEEE.
- ps5-payload-sdk `target/lib` stubs (libScePad, libSceUserService, libSceSystemService; listed
  with `llvm-nm -D`): which pad, user and system-parameter functions a title can link (D-044).
  The SDK has no headers for them; its `samples/browser` declares `sceUserServiceInitialize(void*)`
  itself and passes NULL, which platform/ps5 does the same way.
- Pad, user-service and system-parameter prototypes, the `ScePadData` field order (buttons,
  sticks, triggers, orientation quaternion, acceleration, angular velocity, touch, connected),
  the `SCE_PAD_BUTTON_*` bits, `ScePadVibrationParam` {large, small}, the system parameter ids
  for language (1) and confirm button (1000) and the `SCE_SYSTEM_PARAM_LANG_*` numbering: prior
  knowledge of the PS4 SDK as documented by public homebrew SDKs (OpenOrbis-style headers), not
  re-fetched and no code copied. All UNVERIFIED on the PS5 until the console's logs confirm them
  (platform/ps5 logs the first raw pad reads for that).
- DualSense light bar and adaptive triggers (platform/ps5_sdl.c, `MKW_PS5_LIGHTBAR`,
  `MKW_PS5_TRIGGERS`): the names `scePadSetLightBar` and `scePadSetTriggerEffect` are exported by
  the payload SDK's `target/lib/libScePad.so` stub (`llvm-nm -D`); no header has them. The light bar
  parameter {r, g, b, reserved} is prior knowledge of the PS4 homebrew headers (OpenOrbis
  `OrbisPadColor`). The trigger-effect parameter (a mask byte, 7 bytes of padding, then L2 and R2
  commands of a 4-byte mode, 4 bytes of padding and a 48-byte union: feedback {position 0..9,
  strength 1..8}, weapon, vibration {position, amplitude 1..8, frequency}; mode 1 feedback, 3
  vibration) is prior knowledge of public reverse-engineered PS5 pad headers, not re-fetched, no
  local copy to compare, no code copied. Both UNVERIFIED on the console; the trigger switch is off by
  default for that reason. Searched again 2026-11-11 (payload SDK, ps5-framegen and its vendor tree,
  Spotlight): still no local declaration of the trigger effect, so it stays opt-in (on only with
  `MKW_PS5_TRIGGER_ACCEL`, where R2 accelerates).
- PS5_VulkanTemplate (MIT, `~/Developer/ps5-framegen/vendor/PS5_VulkanTemplate`: `ps5/src/platform.c`
  and `skills/ps5-homebrew/references/platform-contracts.md`, which cite PS5_vkQuake, ProsperoLight,
  PS5_RetroArch and PS5_ProsperoEden as hardware-checked): `scePadSetVibrationMode(handle, 2)` for the
  two-motor rumble, `scePadGetHandle(user, 0, 0)` for a handle already held, the 120-byte pad sample
  (connected at 0x4c, timestamp in us at 0x50), button `0x80000000` = the system has the pad. Read
  and re-declared in platform/ps5_sdl.c, no code copied. It also says DualSense haptics as sound go
  through the pad's vibration audio port in PS5_RetroArch's `src/input_ps5.cpp` (RetroArch is GPL:
  read only; not on this Mac).
- Console raw pad reads (logs/klog.txt, `sdl: pad 0 read N`): the ScePadData offsets of the
  quaternion (+12, w = 1 at rest), acceleration in G (+28; lying still y = +0.99, z = +0.14) and
  angular velocity (+40), connected (+76): the gyro and accelerometer frame is SDL's.
- nn::hid (Switch 1) as documented by public homebrew (libnx headers, switchbrew): npad button
  bit order, the 40-byte npad state, the 96-byte SixAxisSensorState field order and units,
  VibrationValue {amplitude/frequency low, high}, the IHidServer SendVibrationValues buffers.
  Prior knowledge, not re-fetched; the sizes were checked against this game's SDK (D-044).
- Audio out (D-047): the payload SDK's `target/lib/libSceAudioOut.so` stub (`llvm-nm -D`:
  `sceAudioOutInit`, `sceAudioOutOpen`, `sceAudioOutOutput`, `sceAudioOutClose`,
  `sceAudioOutSetVolume`, and the PS5's `sceAudioOut2*` family); no headers and no sample uses
  them. Prototypes and constants (main port type 0, format 1 = 16-bit stereo, grains in multiples
  of 256 frames, the system user id 255 for the main port, `sceAudioOutOutput` blocking until the
  previous grain is taken): prior knowledge of the PS4 SDK as documented by public homebrew SDKs
  (OpenOrbis-style headers and its audio sample), not re-fetched and no code copied. UNVERIFIED on
  the PS5 until the console's log shows the calls succeeding.
- Audio renderer (D-047, docs/AUDIO.md). Sources, in order of weight: (1) the parameter blobs
  this game sends (`MKW_AUDIO_DUMP`), which fix section order, entry sizes and most fields; (2) the
  game's own SDK code in the dump: the client side (`nn::audio::RequestUpdateAudioRenderer`, the
  output sizes it checks) and the DSP side, which the SDK also contains
  (`nn::audio::dsp::ApplyBiquadFilterFloat`, `WriteAuxBufferDsp` / `ReadAuxBufferDsp`,
  `nn::audio::common::SampleCounter`): read as disassembly for the biquad's sign convention and
  the aux ring bookkeeping, nothing copied; (3) prior knowledge of the Switch 1 audio renderer as
  documented by public homebrew (switchbrew's audio services pages, libnx's audren headers) and
  as open-source emulators describe it: the update blob's header of section sizes, the voice /
  wave buffer / splitter (`SNDH`/`SNDI`/`SNDD`) / mix / sink field order, memory-pool and effect
  state numbers, the default 6-to-2 down-mix coefficients. Not re-fetched for this work, no code
  copied; every field was located in this game's blobs, because the Switch 2 layouts differ (float
  biquads, larger voice and mix entries, a mix section that lists only changed mixes).
  (4) Nintendo DSP ADPCM (the GameCube-era format: 8-byte frames of 14 samples, a predictor/scale
  byte, two-tap prediction with 11 fractional bits): long-standing public knowledge. The first
  session of this work was interrupted and left code but no notes; its layouts were checked again
  against the dumps before being documented.
- PS5 user name as the game's nickname (mkwr ov_system.c, platform/ps5_sdl.c `ps5_user`):
  `sceUserServiceGetUserName(user, char *name, size)` from the payload SDK's libSceUserService stub
  (`llvm-nm -D`, no header); the prototype is the PS4 homebrew one, confirmed on this console by the
  earlier runtime (klog `acc: nickname "User1" (host user)`, D-044).
- PS5 on-screen keyboard (mkwr `sdk/swkbd/swkbd_ps5.c`, `MKW_PS5_IME`, off by default): the
  `sceImeDialogInit/GetStatus/GetResult/Term` names from the payload SDK's libSceImeDialog stub
  (`llvm-nm -D`, no header). The parameter layout (SceImeDialogParam, 0x60 bytes: user id, type,
  64-bit languages, enter label, input method, filter pointer, option bits (4 password), max length,
  UTF-16 buffer, float x/y, alignments, placeholder, title, 16 reserved bytes), the result
  {u32 end status (0 ok, 1 cancelled, 2 aborted), 12 reserved} and the status values (0 none,
  1 running, 2 finished) were read from the shadPS4 emulator's `src/core/libraries/ime/ime_common.h`
  and `ime_dialog.h` (GPL-2.0-or-later, fetched 2026-11-11): read, not copied; our struct is written
  from the field list. That is the PS4 library's layout; the PS5's is UNVERIFIED. The library is
  loaded with `sceKernelLoadStartModule("/system/common/lib/libSceImeDialog.sprx")` (path
  UNVERIFIED on the PS5) so an unloadable module cannot stop the title at start.
  Searched again 2026-11-11 (D-065): payload SDK headers and samples, ps5-framegen and its vendor
  trees hold no ImeDialog declaration; the stub exports are the PS4 set plus
  `sceImeDialogInitInternalWithSubInfo`. Layout still UNVERIFIED, `MKW_PS5_IME` stays off.
- PS5 focus, rest mode and system settings (mkwr `platform/ps5_sysevent.c`, `sdk/ov/ov_system.c`,
  D-065): function names from the payload SDK's libSceSystemService stub (`llvm-nm -D`:
  `sceSystemServiceGetStatus`, `ReceiveEvent`, `ParamGetInt`, `EnableSuspendNotification`,
  `DeclareReadyForSuspend`; no libSceSaveData, libSceLoginDialog or common-dialog stub). The
  SceSystemServiceStatus fields (event count, then the bools UI overlaid, background execution, CPU
  mode 7, live streaming, out of VR area), the event struct (s32 type + 8 KiB union), ON_RESUME
  0x10000000 and the parameter ids (1 language, 2 date format, 3 time format, 4 time zone, 5 summer
  time, 1000 enter button: 0 Circle, 1 Cross) are prior knowledge of the public PS4 homebrew SDKs
  (OpenOrbis-style headers), no local copy, no code copied: the PS4 layout, UNVERIFIED on the PS5.
  nn::oe messages 15 (FocusStateChanged) and 16 (Resume) and focus states 1/2/3 as libnx's
  AppletMessage / AppletFocusState name them (ISC; values only). MKW ships Brazilian Portuguese
  (romfs `Mals/USpt` beside `EUpt`), hence `pt-BR` for the PS5's language 17.
- PS5 save data (mkwr `platform/ps5_savedata.c`, `MKW_PS5_SAVEDATA`): no local source declares
  libSceSaveData (payload SDK, ps5-framegen and its vendor trees searched 2026-11-11). Field lists
  read, not copied, from two GPL-2.0 projects (fetched 2026-11-11): the shadPS4 emulator's
  `src/core/libraries/save_data/savedata.cpp` (PS4: Mount2 {user id, pad, dir name pointer, blocks,
  mount mode, 32 reserved, pad}, the mount result {16-char mount point, required blocks, unused,
  mount status, 28 reserved, pad}, the icon {buf, buf size, data size, 32 reserved}, mount modes
  1/2/4/8/16/32, parameter types 0-5, 32 KiB blocks, 96 to 32768 at creation) and the AnyPS5
  compatibility layer's `core/libs/SceTypes.hpp` and `core/libs/prx/libSceSaveData.native/`
  (the same PS4 layouts, SetParam's 0x530-byte parameter measured on a PS4 Pro, and the PS5-only
  calls: Mount3 {user id, pad, dir name, blocks, system blocks, mount mode, pad, transaction
  resource, 32 reserved}, CreateTransactionResource(u32 size), Prepare(mount point, {resource,
  mode, 32 reserved}), Commit({resource, mode, 32 reserved}), Umount2(mode, mount point),
  GetMountInfo {blocks, free blocks}). AnyPS5's own bodies for Mount3, Prepare and Commit are
  stubs, so their behaviour on a console is UNVERIFIED; the whole layout is the PS4 one,
  UNVERIFIED on the PS5's library.
- 120 Hz output (mkwr gfx_window_ps5.c `MKW_PS5_REFRESH`; docs/OUTPUT_MODES.md, D-089: our RADV's WSI tests
  attribute3 bit 0x40 alone; PS5_Mesa `12d03913d06` notes 0x80000 turns the system's VRR off and retail VRR titles carry
  0x40 | 0x40000): PS5_Vulkan `docs/HARDWARE_FINDINGS.md`
  (R92: VideoOut output modes 1 = 59.94 Hz and 15 = 119.88 Hz; 15 refused with 0x80290016 unless
  param.json `attribute3` holds 0x80040) and `docs/M5_PHASE_C.md` (R93: an accepted 120 Hz mode is
  checked by timing vblanks), `driver/ps5vk_wsi.c` (the 120 Hz mode listed first when declared) and
  `docs/RADV_PHASE.md` (vkQuake on RADV's VideoOut swapchain "taking the 120 Hz mode the title
  declares"). How RADV's own WSI orders the modes: UNVERIFIED (its source is in the build volume).
  The SDK's libSceVideoOut stub exports no title-level VRR call (`llvm-nm -D`: no *Vrr*); the
  PS5_Vulkan README reports VRR behaviour (48-120 Hz) on a VRR display in the 120 Hz mode.
- Packaging (docs/PS5_PKG.md, `tools/ps5/make-pkg.sh`, 2026-11-11): ShadowMountPlus README
  (github.com/drakmor/ShadowMountPlus, GPL-3.0): image formats `.ffpkg`/`.exfat`/`.ffpfs`/`.ffpfsc`,
  scan paths, per-image `ro`/`rw` in `profiles.ini`, 64 KiB exFAT clusters, files at the image root.
  Its `mkexfat_macos.sh` was read, not copied: the method (sparse `mkfile`, `hdiutil attach` as a raw
  image without mounting, `newfs_exfat` on the whole device, mount, copy) is macOS's documented use
  of its tools; our script is written from scratch. PS5_Vulkan `docs/FFPKG.md`/`DEPLOYMENT.md`
  (GPL-3.0): the UFS2Tool `makefs` arguments `make-pkg.sh --format ffpkg` passes, the UFS2
  superblock check, "no folder and image with the same title id in the scan paths", images
  reported launching on 6.02 and 12.70. Real PS5 `.pkg`: community posts (GBAtemp `fpkg`, the
  PSVIETHOA FPKG Builder release notes) name Drakmor's LibProsperoPkg as the engine and say it
  needs the PS5 debug keys and Oodle; licence not found. All UNVERIFIED on our console (fw 9.00).
- Fake packages (2026-11-11, `--format pkg`): **SvenGDK/LibProsperoPKG** (GPL-3.0-or-later, `748eabf`,
  drakmor/LibProsperoPkg is a fork of it): its own Kraken encoder, keys built in, no Oodle; read and built,
  then dropped (docs/PS5_PKG.md: no SHA3 in .NET on macOS, one-byte naps u2c base, single-indirect ib[1..4] past
  ~114 MiB, cannot read back its Kraken packages). **phantomptr/ps5upload** (GPL-3.0-or-later, `51660dbe`):
  `engine/crates/ps5upload-fpkg` (build, verify, extract; `naps.rs`: u2c = uint24 base + 7 deltas per 8 ublocks;
  `outer_write.rs`: dinode ib[k] nests k+1 levels as in UFS; `fself.rs`: writes 0x1D3D154F fake SELFs) is the
  builder used, run as a tool, no code copied. Its README: fPKGs install on 1.00-14.10, start up to 11.60, need
  kstuff; Debug Settings' Package Installer for system packages. knutwurst/ps5-ultrapack README (MIT + GPL parts):
  drakmor's LibProsperoPkg 1.2.0 used for packages that launched on 11.60 with kstuff-lite; quer3q/ps5-dump-forge
  (GPL-3.0) builds on ps5upload's crates. All UNVERIFIED on our console.
- **NX2navi** (a static recompilation of another Switch 2 NVN2 title; its additions are "all rights
  reserved": read for facts only, no code or comments copied; user's pointer, 2026-11-09). From
  its `runtime/input.c` / `motion_fusion.c` comments (D-044): the Switch six-axis frame (x right,
  y toward the top edge, z out of the face; acceleration as gravity reads, lying flat z = -1 G;
  angular velocity in revolutions per second; angle = integrated revolutions; direction = the
  controller's axes in a z-up reference frame, one row per controller axis), and a stick-direction
  threshold of 16384, which matches the one chosen here. UNVERIFIED claims about the Switch.

## GPU shaders (gfx/shader, docs/SHADER_ISA.md)

- **The game's own sead shader files** (`Lib/sead/primitive_renderer`, `Lib/sead/nvn2_font`):
  machine code next to glslang-built SPIR-V. The primary source of every verified claim.
- **SPIR-V 1.6 specification** (Khronos): opcode, decoration, built-in and GLSL.std.450 numbers
  used by `gfx/shader/src/spirv.h` and the test evaluator (`gfx/shader/tools/spirv_eval.h`).
- **NVIDIA open-gpu-doc, "Shader Program Header"** (prior knowledge, not re-fetched): field names
  for SPH word 0 and the input/output map idea. The binaries disagree with it on where the vertex
  output map starts (bit 400, not 416), so only what the binaries confirm is used.
- **Z. Jia, M. Maggioni, B. Staiger, D. Scarpazza, "Dissecting the NVIDIA Volta GPU Architecture
  via Microbenchmarking"** (arXiv:1804.06826, 2018; prior knowledge): 128-bit instruction words
  with the control fields (stall, yield, barriers, wait mask, reuse) in the top bits. Confirmed
  for the Switch 2 from the barrier pairing in the reference pair.
- **SPV_KHR_float_controls** and the Vulkan specification's float-controls properties (Khronos;
  prior knowledge): the `SignedZeroInfNanPreserve` execution mode (4461) and capability (4466),
  legal only with `shaderSignedZeroInfNanPreserveFloat32` (D-046). **VK_EXT_provoking_vertex**
  (Khronos; prior knowledge): the last-vertex mode for flat inputs (D-046).
- **Volta-family opcode numbering** (prior knowledge from public reverse-engineering write-ups;
  no code read): only working labels for the survey, marked unverified.
- **NVIDIA PTX ISA manual** (prior knowledge, not re-fetched): the semantics of `shfl.sync`
  (clamp / segment mask packing of c, minLane / maxLane, the out-of-range predicate and own-lane
  fallback), `bfind.shiftamt`, `vote.sync` ballot and `match.all.sync`. Used to give SHFL,
  UFLO.SH, VOTE and MATCH their meaning once the game's code had shown which fields are which
  (D-041); the SASS field positions themselves come only from the game's binaries.
- **Common NVIDIA SASS idioms** (prior knowledge from reading disassembly in general):
  `HADD2.F32 Rd, -RZ, Rb.H0_H0` as a half-to-float conversion, `IMAD.HI.U32` with 0xaaaaaaab
  for division by 3, warp-aggregated atomics (ballot, leader, popc, shuffle of the result). Each
  was checked against the surrounding code in the game before being used (D-041).
- **Turing/Ampere mnemonics** (prior knowledge, for the second 2026-11-09 batch, D-042): LEA.HI.X.SX32
  in 64-bit index arithmetic, F2FP.PACK_AB, BREAK, ULEA / UPLOP3 as uniform forms, SPH word 1 as the
  local memory size and the system-values-C map with point sprite S/T. They suggested where to
  look; every reading was then checked against how the game's own code uses the results.
- **NX2navi** (static recompilation of another Switch 2 NVN2 title; its additions are "all rights
  reserved" and its translator is a patched emulator translator; pointed at by the user
  2026-11-09, read-only clone, nothing built, run or copied). Read for facts only, after the D-046
  readings were made from our corpus: its notes on the Switch 2 instruction set (FSWZADD operation
  codes 0 a+b, 1 a-b, 2 b-a, 3 b; EXIT's second predicate at 87..90; ISETP.EX taking the low words'
  result at 68..71; HSETP2 field positions; TLD.MS sample index after the coordinates; packed-half
  TEX results two per register, low half first) and its hardware notes (integer vertex inputs
  read as raw bits, e.g. R8UI bone indices; unwritten vertex outputs read as (0, 0, 0, 1)). Where
  it covers a reading of ours it agrees; HSETP2's field positions were taken from it and checked
  only for consistency with the game's samples. Everything from it stays UNVERIFIED.
- **Switch Toolbox** (KillzXGaming, GPL-3.0; suggested by the user 2026-11-08): reads Switch 1
  BFSHA/BNSH, BFRES, BNTX, and most of the game's other formats per the user's dataminer notes.
  Not consulted yet; the planned reference for the BNSH container (reflection, variations), and
  later models and textures. Formats may be learnt from it; code is not copied.

## Other NVN 2 ports (Ocarina of Time remake, Switch 2; suggested by the user 2026-11-09)

Read for facts only. Nothing is copied: the licences do not allow it and the repository rule
forbids it. Everything below is **unverified for this title** until checked against our binary,
our shaders or the console; each item says so again where it is used.

- **NX2navi** (github.com/tangerineturtle1/NX2navi, read at 52cf976): static recompilation with a
  Vulkan renderer. The base import is MIT; everything added since is "all rights reserved"
  (LICENSE-ADDITIONS: no licence to copy, modify or distribute). Its shader translator is a patched
  emulator translator, so its ISA notes are second-hand. Read: `docs/maxwell.md` and the headers of
  the translator patches. Not built, not run.
- **Hookshot** (github.com/NotRexed/Hookshot) and **Echora** (github.com/Mars7x/echora): GPL-3.0.
  Not cloned, not read. Flagged to the user; they stay unused unless the user decides otherwise.
- **nx2navi-rx6800xt-investigation** (github.com/MitsuSarkar): a report on NX2navi with an RX 6800 XT
  (the PS5's GPU family): memory growth, crashes when pipeline libraries are linked in the AMD
  Windows driver, whole pipelines as the workaround. A different driver from RADV on the PS5.
- **Ocarina-of-Lain** (github.com/jabroni1kanobi, MIT): an AMD-fixed build of NX2navi. Skimmed.

What was learnt (their findings for their game, to be checked here before use):

- *Command buffers.* `SetRenderEnableConditional` compares two 64-bit counters at the address and
  16 bytes after it; their game wraps nearly every clear in it. Deferred texture binds read the
  handle from memory when the command runs, not when it is recorded. Counter reports are
  {counter, timestamp}. Indirect mesh draws read a {count, first} record.
- *Stage interfaces.* A vertex output the shader never writes reads as (0, 0, 0, 1) in the next
  stage. A colour target or component the fragment shader never writes keeps its old value (write
  mask off). Registers read before any write are 0. Integer vertex inputs arrive as raw bits. The
  provoking vertex is the last one.
- *Instructions.* FMNMX has NaN-ignoring min/max. BFE/BFI fields are cut at bit 31; SHF by 0
  returns the word unshifted. `ATOMG.CAS` stores Rb+1's value where the word equals Rb and returns
  the old word. Bank c1 holds compiler constants, never a buffer address. Storage tables can sit at
  computed offsets in bank 0. A jump-table bound scan has to look past BSSY.
- *AMD.* NaN, infinity and integer bit patterns carried in float registers need the SPIR-V
  `SignedZeroInfNanPreserve` execution mode. In a compare-and-swap loop a plain load may be served
  from a stale copy so the loop never ends; reading through an atomic operation avoids it.
  Subgroup size has to be pinned to 32 and subgroup operations kept out of branches they were not
  in (D-041 already pins 32).
- *Memory and formats.* Compute shared memory is 48 KiB per block and new memory reads as zero.
  D24 maps to D32F. Depth compare through a sampler with compare off still compares. Textures the
  CPU writes without a flush need write detection.

What was then checked in our translator and corpus (D-046; the hardware claims stay UNVERIFIED):
registers and predicates already start at 0 (local memory now too); FMNMX was already NMin /
NMax; FSEL was the one place integer patterns went through a float-typed value (now raw words)
and every module now declares `SignedZeroInfNanPreserve`; fragment targets and components the
program header does not list (1,871 of 7,022 fragment programs list part of a target) now have
their write-mask bits cleared by the runtime; 532 fragment programs have flat inputs, so the
last-vertex convention is requested through VK_EXT_provoking_vertex where the device has it;
generic vertex outputs start as (0, 0, 0, 1).

What this title was then measured to do (ours, from the native call counts of a Mac run to the
title screen): 78,545 `DrawMeshTasks`, 9,526 `SetRenderEnableConditional`, 9,524
`SetRenderEnable`, 33,200 `SetStencilRef`, 331,037 `SetBlendColor`, 942 `PushGraphicsConstants`,
no deferred binds, no `Downsample`/`Resolve`, no `CopyTextureToBuffer`.

- **NX2navi** (a static recompilation of another Switch 2 NVN2 title; additions "all rights
  reserved", read for facts only, nothing copied; pointed out by the user 2026-11-09): its runtime
  also limits the guest address space to 2^39 and places its GPU address window at 2^39 and
  above. Consistent with D-048, which was established independently from our own runs and the
  HIPC descriptor layout; UNVERIFIED for the console.
  For mesh shaders (D-045) its translator notes (`tools/xlate/MeshSpirv.cs`, the mesh parts of
  `AmpereLowering.cs`) were read after our own reading of the game's programs and agree with it:
  the two stage-memory instructions (it calls them ISBERD / ISBEWR), the region in bits 75..78
  with bit 79 the output side (15 vertex outputs, 0 index bytes, 1 primitive count, 7 task
  payload), 32-vertex blocks with a 32-word line per output component, index bytes from byte 4,
  the mesh workgroup count at payload byte 4 and the data from byte 16, the control-section fields
  (+0x58 workgroup size and payload size in 256-byte units, +0x5e task present, +0x5f primitive
  type, +0x60 vertex and primitive limits), counts that must start at zero and a mesh count
  clamped to the task's thread count, SPIR-V 1.4 needing every global in the entry point's
  interface. It does not handle per-primitive attributes; the per-primitive header (SHADER_ISA.md)
  is our own finding from the archive and the control section's +0x64 / +0x68. Its remark that
  indirect mesh draws read a {count, first} record is noted for when the game uses them. All of
  it UNVERIFIED on hardware; nothing was copied, built or run.
  For sparse textures (D-051) the clone was searched for "sparse", "virtual" and "MapVirtual":
  its `NVNmappingRequest` is the 40-byte layout we already used (pool, physical offset, virtual
  offset, size, storage class), its pool flag values are PHYSICAL 0x100 and VIRTUAL 0x200 (ours
  logged 0x18c and 0x2a1, consistent), and it keeps virtual pools as a 64 KiB page table; it
  declares `NVNtextureSparseTileLayout` as an opaque type and has nothing on sparse tiles or on
  filling sparse textures by copies. Its note that textures the CPU writes without a flush need
  write detection is why `nvn_sparse.c` sweeps mapped pages. The tile layout, the mapping pattern
  and the copy-based streaming in D-051 are from our title's SDK code and calls. Nothing copied,
  built or run.
- **NX2navi**, read for the renderer speed work (D-043): docs/architecture.md only (facts and
  ideas; no code or comments copied). Learnt, all
  UNVERIFIED for this game: that title rewrites per-object uniform blocks soon after submitting
  the frame that reads them, so a replay that lets the GPU run later than the submit must
  snapshot CPU-written uniform ranges at replay time (D-043 copies uniform buffers unless GPU work
  still pending writes them); they replay on the submitting thread and hand the `vkCmd*` calls to
  a recorder thread; pipelines are built ahead or on background threads, and a draw whose
  pipeline is not ready is skipped when its targets were drawn the frame before (not done here:
  the Mac's remaining stalls are pipeline compiles, docs/PERF.md).
- **Mesa (MIT), recalled, not consulted or copied for this**: its NGG lowering for AMD hardware
  (`ac_nir_lower_ngg*`) carries a remedy for "a GPU hang with 100% culling on GFX10": when a
  geometry-stage shader would export no primitive it exports one degenerate triangle on vertex 0,
  and it sets the vertex count to 0 with a primitive count of 0; the remedy is applied to the
  first NGG generation only. Used as the lead for D-045's empty-workgroup fix (our own code in the
  translated mesh `main`). Recollection of the source, to be checked against it; that the PS5's
  GPU behaves like that generation is UNVERIFIED.

## Other Mario Kart World ports and the emulator that first ran it (research of 2026-11-10)

Asked for by the user after D-049..D-052 ("stop treating GPL like it's toxic"; "you never looked for
a Mario Kart World one"). Read for facts and approaches; GPL sources are welcome to learn from (code
copied from a GPL project would make this repository GPL, which has not been decided). Every claim
below is theirs, UNVERIFIED for our port until our own runs agree. Our dump is the base game, 1.0.0
(no update), build id `9e244438…`, the same binary as mkw-recomp and kartnative.

| Project | Licence | What it is | State it reports |
|---|---|---|---|
| [adriadam10/mkw-recomp](https://github.com/adriadam10/mkw-recomp) (e3f3b99) | MIT (copied parts keep theirs) | Static recompilation of MKW 1.0.0, totk-pc-recomp lineage, NVN2 over Vulkan (VMA), own SM86 → GLSL → SPIR-V translator, mesh shaders through VK_EXT_mesh_shader or as compute, Vulkan sparse images | Boots, movies, menus and races on Linux (RADV, Radeon 660M, ~30 fps at 720p) and Windows; "on some AMD drivers the GPU can hang" |
| [pahorema/kartnative](https://github.com/pahorema/kartnative) (47f2d1d) | MIT | nxnative fork: the game's ARM code runs natively on Apple silicon, NVN2 on Metal, an SM86 frontend inside a vendored Ryujinx translator | Whole Grand Prix cups at 60 fps, terrain, water, movies; detailed per-game notes in `dm/games/0400C3F00006E000/README.md` and `docs/reference/` |
| [STS78721/MKW-THWOMP](https://github.com/STS78721/MKW-THWOMP) (8e83a67) | GPL-3.0 + MIT | Recompilation of MKW 1.8.0, Eden/Eglantine shader recompiler | Intro, title, menus; races load |
| [Takoroka/eden-nx2](https://git.eden-emu.dev/Takoroka/eden-nx2) (50fa86b) | GPL-3.0 | Eden (yuzu lineage) taught Switch 2 services and Ampere; the first to run MKW (title, cup movie, race) | `NX2_NOTES.md`: 149 blockers, each with cause and fix |
| Eglantine, Eden-NS2-Android, nx2android | GPL-3.0 | Eden-nx2 forks that run MKW 1.8.0 (45-60 fps reported on PCs) | Not read yet |

Findings that bear on this port (where each is used, it is cited again):

- **Constant bank 24 is the game's push constants** (kartnative `docs/reference/rendering.md`):
  `nvnCommandBufferPushGraphicsConstants(cmd, slot, offset, size, data)` (sdk+0x5d34b0; bytes, clamped
  to 256, below 4 nothing) loads Ampere's root table; graphics programs read slot k as bank 24 + k.
  MKW's one call (main+0x16d72e8) pushes {1/W, 1/H, W, H} into slot 0. Five agl programs read it
  (SMAA, which at render scale 1.0 writes the scene into the final target). Confirmed in our corpus:
  exactly five programs read `c[0x18]` (entries 445, 1088, 2720, 9599, 10590, all agl). We dropped
  the call, so they read zeros.
- **Conditional rendering must be evaluated** (kartnative, "Conditional rendering evaluated at
  replay"): after the forward pass shades the scene target MKW records two ClearColor of it, each
  under `SetRenderEnableConditional(RENDER_IF_NOT_EQUAL, rec)` and followed by
  `ReportCounter(TIMESTAMP_TOP, rec)` (counter field 0, time in the second field); drawn anyway, they
  wipe "black terrain, karts and buildings under a sky on every title shot". Evaluated from memory at
  replay, with reports replayed earlier in the same submission applied first, the title scenes
  render whole. Our D-049 counted conditions only at record time (and reports were written at record
  time, once per recording: wrong for command buffers submitted more than once).
- **Counter type 0x10 is TIMESTAMP_TOP** (kartnative `nvn2.md`, ReportCounter types 0x00-0x11); our
  D-049 statistics masked the type with 15 and called it type 0.
- **Uncompressed textures the CPU wrote before their first sample** (kartnative terrain tiles):
  260x260 R16 / RG8 / RGBA8 / RG11B10F tiles in a 0x24 pool are filled by the CPU, then the texture
  object is made over them; a host that only uploads on flush draws flat ground and no sea.
- **Sparse arrays** (eden-nx2 rows 87, 94; kartnative; mkw-recomp `vk_sparse.c`): the 8192x8192x68
  ASTC / BC6H arrays are filled by GPU copies, sampled from levels the game maps; eden-nx2 keeps the
  levels from the first that fits 512 MiB, mkw-recomp uses Vulkan sparse images with 64 KiB slots
  and orders `vkQueueBindSparse` after every earlier submission (it saw AMD page faults otherwise).
- **Mesh shaders on RADV** (mkw-recomp `sm86/translate/glsl/head.py`): drawn by default since their
  run mesh1 without hangs; outputs kept in shared memory, which is zeroed first ("shared memory keeps
  the previous workgroup's bytes on AMD"), at most 32 vertices emitted per workgroup.
- **Translator facts from eden-nx2**: SM70+ MUFU.SIN/COS take turns (sin(2πx)) (row 95); CALL.REL.NOINC
  is a forward branch (row 67); P6 must be preserved around R2UR / MATCH / HFMA2.RELU in their
  lowering (row 93, colour cast); the game polls CNTPCT while waiting for the GPU (row 127).
- **Services** (eden-nx2, kartnative): nv::InitCheck aborts unless the host answers it (we found the
  same, D-052 era); `nn::codec` video (VP9 movies, libvpx), `nn::syncpt` events; 31.25 MHz counter;
  six cores; the SDK's job system uses WaitForAddress / SignalToAddress pairs heavily (~1,400 SVCs a
  frame, eden-nx2 row 109) and a global scheduler lock is a known bottleneck there too.
- PS5 8-channel audio out (mkwr `platform/ps5_sdl.c`, D-066): no local header declares
  libSceAudioOut's formats (payload SDK, ps5-framegen and its vendor trees searched 2026-11-11).
  Read, not copied, from the shadPS4 emulator (GPL-2.0, fetched 2026-11-11):
  `src/core/libraries/audio/audioout.h` (formats S16 mono/stereo/8ch 0-2, float mono/stereo/8ch
  3-5, S16/float 8ch STD 6/7; the port state {u16 output, u8 channel, u8 reserved, s16 volume, u16
  reroute counter, u64 flag, u64 reserved[2]} and its output bits; the per-channel volume flags L R
  C LFE LS RS LE RE) and `audioout.cpp` (the STD formats swap channels 4-5 with 6-7; Output waits
  for the previous buffer). PS4 layouts, UNVERIFIED on the PS5's library.

## Fixes for the open problems in other projects (research of 2026-11-11)

Asked for by the user ("fix these remaining issues with other people's recomp code?"). Read only: nothing
was built or run, **no code copied**. Clones are in `$MKW_WORK_DIR/refs/` (outside the repository). Every
claim is the project's own and UNVERIFIED on the PS5 until our runs agree. Licences: MIT projects may be
copied with their notice (D-054 rules); GPL ones are ideas only.

| Project (commit read) | Licence | What was learnt |
|---|---|---|
| [adriadam10/mkw-recomp](https://github.com/adriadam10/mkw-recomp) `05057d8` (54 commits past our `e3f3b99`) | MIT | Translator fixes we lack: `74b2fd4` FMUL .D2/.D4/.D8/.M2/.M4/.M8 scale the product (9,140 multiplies in 4,579 programs read as a plain a*b; the race darker by 0.052, missing exhaust fire, light halos as white blobs, issues #31 #44 #60), `df42f33` each pixel-shader colour target takes four registers written or not (117 programs: partial masks read the wrong register, "the select screen's Mario"), `1bd32ff` FSWZADD codes 1/2 swapped on SM86, `3cd0d74` MEMBAR as a barrier and HADD2.SAT with nclamp, `b4f386a` vertex position starts at (0,0,0,1) (full-screen passes write only x, y). Also `98e8b0a` compressed buffer-to-image copies in whole blocks, `af5f324` sparse tiles fall back to non-device-local memory, `6c9b416`/`4d8830f` integer targets and images typed as integers, `f1efaa7` faster recomp generation. README still lists the mode/character/kart menus as needing work; issue #61 (labels swapping for one frame) blamed on the async replay reading the next frame's data |
| [MarcTheFennec/mkw-recomp](https://github.com/MarcTheFennec/mkw-recomp) branch `fix/amd` (`b826f94` and six more) | MIT (fork) | Wave64 32-lane virtual warps for GPUs that cannot pin subgroup size 32 (Vega); UMA zero-copy import; dynamic state dirty per command-buffer chunk; non-sparse fallback for unsupported sparse formats |
| [guillo1990/mkw-recomp](https://github.com/guillo1990/mkw-recomp) branch `fix/nvidia-sparse-destroy` `7ad4863` | MIT (fork) | A sparse image is destroyed only after the submission waiting for its last bind has run |
| [seedds/nxnative](https://github.com/seedds/nxnative) `7d8dcdf`, `3304d6a`, `323356506`, `84dea69`, `1110473` | MIT | **Host frame step for MKW** (`7d8dcdf`): at `main+0x3a9e28` (1.0.0) the framework's mode `[x19+0x210]` (0 = chosen from the frame's CPU time `[x19+0x128]`, 1 = interval 1, 2 = the game's 30 fps mode) gives the interval stored at `[x19+0x214]` (site +0x13c) that the game clock steps by; a stub at +0xa0 replaces it with the host's measured step (1 or 2 vsyncs) unless mode 2 is set: real speed at any frame rate. Timestamp reports per submission segment (MKW's dynamic resolution steers by them). Image slots viewed with the shader's declared type (MKW mip passes write one-layer 2D-array views through 2D slots). Placement-sparse tiles shared by physical page |
| [MenAtCafe/mkw-neo](https://github.com/MenAtCafe/mkw-neo) `cfa62dd` | MIT | nxnative build of MKW 1.0.0 in 4.1-4.5 GB: host frame step + `DM_FPS_HOLD=off` took a race from 38 fps with 30 fps stretches to 50.7-57.5 fps at one vsync and 1.000x game speed (9.5 % frames dropped); a 30 cap is the smoothest. Dropping a texture level broke MKW's terrain UVs (its terrain shaders read the texture size): a warning for `MKW_SPARSE_SKIP` |
| [pahorema/kartnative](https://github.com/pahorema/kartnative) `47f2d1d` | MIT | Memory census of a Grand Prix: `NinVirtualAddressHeap` never frees unless used memory counts mapped pages and maps past the pool fail (mkw-recomp already does both: `memory.c` R_LIMIT_REACHED, GetInfo 7); sparse tiles mapped 3.47 GB virtual onto 0.98 GB physical; GPU-written sparse textures (16384x16384 R8, 8192x8192 RG16/R16) need tiles only where mapped |
| [heydemoura/EglantinePS5](https://github.com/heydemoura/EglantinePS5) `268d43a` | GPL-3.0 | MKW on the same PS5 RADV: `docs/MKW-MEMORY-LEAK.md`, `MKW-MEMORY-BUDGET.md`: the game writes fresh pages of its 8 GB heap as it streams (150-260 MiB per 20 s), ~27 % LZ4 ratio for cold guest memory, packing cold slots moved the crash later but corrupted GPU reads unless GPU-reachable slots were skipped; RADV trim of VMA granules with nothing bound (`tools/patch-radv-trim.py`); RADV double-counts its heaps in the budget; impossible index counts (float 1.0 as a count) at race loads capped at 128 MiB; param.json attribute3 0x8480040 gives 13,440 MiB of direct memory "with PS5 Pro memory" against 12,224 MiB |
| [mihawk-99/PS5_Mesa](https://github.com/mihawk-99/PS5_Mesa) main `0f86253f674` (22 commits past our `7b59ef27c1b`) | MIT | `53cc83ff82b` a large buffer backed by several 2 MiB direct-memory ranges when no single range is free; `249fe49d2d8` pieces mapped only where nothing else is; `f5610fe2709` a freed buffer or sparse range keeps its memory until the GPU has run earlier submissions (GPU page faults when short of memory, "5.8 GB sparse image ranges"); `7bd4aac55d8` a cached pipeline that lost a stage is a miss; `0f86253f674` mesh scratch ring 128 MiB instead of 320 |
| [SerkiGohan/Eglantine-mkw60](https://github.com/SerkiGohan/Eglantine-mkw60) `12988ce781`, `989a358da6` (ported to Lichii as `752328bf3`) | GPL-3.0 | MKW "real-time dynamic" frame mode found by instruction patterns: mode 0, whole frame time `[x19,#0xe8]` instead of `[x19,#0x128]`, the game's own wait for the second vblank skipped (`ldr w8,[x19,#0x88]; cmp w8,#2; b.lo` -> `b`), presents at interval 1. Minimap 3D view off (`str w8,[x19,#0x424]` -> `str wzr`, 2-4 ms a frame in the open world). The patterns match once each in our 1.0.0 main (checked 2026-11-11 on `main.img`: mode load +0x3a9ec8, frame time +0x3a9f0c, interval store +0x3a9f64, vsync b.lo +0x25ec5f8, minimap +0x523508) |
| [zortos293/Lichii](https://github.com/zortos293/Lichii) `79c151694`, `bb353609e`, `7223507e4`, `e8be28e5d`, `5acbea8f0` | GPL-3.0 | Components a fragment shader does not write are masked out of the colour write mask per component (AMD writes its export registers' garbage: violet halos in OoT); an early EXIT without colour gives 0 on NVIDIA, garbage on AMD; required subgroup size chained for graphics stages; MKW lighting read past 8 MiB of a native compute pointer (dark lighting); MKW water: wave fallback for empty depth inputs and the collision height map written back |
| [NotRexed/Hookshot](https://github.com/NotRexed/Hookshot) `b744b1e`, [Mars7x/echora](https://github.com/Mars7x/echora) `63153c1` | GPL-3.0 | Hookshot's Vulkan back end (from an unpublished MKW recomp, BlueShell, empty on GitHub) caps huge textures at 2048 / 512 MiB instead of sparse images and keeps large decoded ASTC as BC3 under 8.5 GB of VRAM; parallel replay under one shared lock as ours. Echora: nothing for these problems |
| [Takoroka/eden-nx2](https://git.eden-emu.dev/Takoroka/eden-nx2) `NX2_NOTES.md` at `50fa86bbb` | GPL-3.0 | Row 67: the 3D colour-grading LUT is drawn once per scene; row 93: magenta/cyan colour cast from a predicate saved wrongly around R2UR/MATCH/HFMA2.RELU |
| Others found, not read further: [notquiteog/Lakitu](https://github.com/notquiteog/Lakitu), [CrownParkComputing/BananzaNative](https://github.com/CrownParkComputing/BananzaNative), [VendavalSC/Vendichii](https://github.com/VendavalSC/Vendichii), [Portablelle/EdGlantine-PS5](https://github.com/Portablelle/EdGlantine-PS5), [tangerineturtle1/NX2navi](https://github.com/tangerineturtle1/NX2navi) (additions all rights reserved), [SwitchRECOMP-Dev/Switch2RECOMP](https://github.com/SwitchRECOMP-Dev/Switch2RECOMP) | GPL-3.0 / AGPL-3.0 / none | MKW or Switch 2 ports and emulator forks active in November 2026 |

### Used from that research: the frame step and the mini-map (2026-11-11, D-071)

- **Host frame step** (`mkwr/runtime/core/boot/game.c`, `MKW_FRAME_STEP`): the idea and the facts are nxnative's
  `7d8dcdf` and mkw-neo's notes (MIT, clones in `$MKW_WORK_DIR/refs/`): the function at `main+0x3a9e28`, the mode word
  `[x19+0x210]` (load at +0xa0), the interval `[x19+0x214]` (store at +0x13c), the game stepping by it, the step from
  the host's measured time with a debt paid back one vsync a frame, at most 2, the game's own fixed mode left alone,
  late frames not held (`DM_FPS_HOLD=off`). No code copied: their version is a rewriter stub in ARM and a controller
  (`dm/gfx/nvn/nvn_fstep.h`) that also chooses holds; ours writes the game's own controller inputs from the vtable
  hook and keeps one vsync. Their Mac figures (38 fps with 30 fps stretches to 50-57 fps at 1.000x) are UNVERIFIED on
  the PS5.
- **The game's own controller on the whole frame's time** (`MKW_FRAME_STEP=game`): the facts of Eglantine-mkw60's
  "real-time dynamic" patches (GPL-3.0, facts only, no code): mode 0, the load at `main+0x3a9f0c` reading
  `[x19,#0xe8]` instead of `[x19,#0x128]`, the game's wait for the second vblank at `main+0x25ec5f8`.
- **Mini-map 3D view off** (`MKW_MINIMAP_3D=0`, `mkwr/recomp/patches-mkw.txt` set `minimap`): the fact of
  Eglantine-mkw60 (`str w8,[x19,#0x424]` at `main+0x523508` stored as zero; their "2-4 ms a frame in the open
  world" is UNVERIFIED here).
- All five addresses checked again on our 1.0.0 `main.img` with capstone on 2026-11-11: `0x3a9ec8` `b9421268`
  (`ldr w8,[x19,#0x210]`), `0x3a9f0c` `f9409668` (`ldr x8,[x19,#0x128]`), `0x3a9f64` `b9021668`
  (`str w8,[x19,#0x214]`), `0x25ec5f8` `54fffcc3` (`b.lo` after `ldr w8,[x19,#0x88]; cmp w8,#2`), `0x523508`
  `b9042668` (`str w8,[x19,#0x424]`); the vtable slot 28 of `main+0x329fc70` holds `0x3a9e28`, slot 34 the function
  with the vblank wait (`0x25ec50c`), slot 35 the GPU timestamp read (`0x13e174`).
- **Not taken**: nxnative `3304d6a` (timestamp reports per submission segment). Ours are written at the submit and
  moved to the GPU's end at the fence (`MKW_REPORT_AT_SUBMIT`, `MKW_REPORT_GPU_END`); a time per report needs a GPU
  timestamp query at each report in the replay, and the parallel replay (`MKW_REPLAY_PAR`) records chunks twice and
  leaves the reports to the first recording. With the frame step the game's interval no longer reads them.

## The controller guide's DualSense drawing (2026-11-12, D-074)

- **e7d/gamepad-viewer, DualSense skin** (MIT, Copyright (c) 2017-2020 Michael "e7d" Ferrand; licence kept as
  `tools/ps5/LICENSE.gamepad-viewer`): https://github.com/e7d/gamepad-viewer/tree/563552931253a2e558cf6fd5fc7fd254eefd9b2f/templates/dualsense
  (commit `563552931253a2e558cf6fd5fc7fd254eefd9b2f`). Downloaded to `$MKW_WORK_DIR/padart-src/gamepad-viewer-dualsense/`
  (not in the repository; read as data only). sha256:
  `8cfac8257c3c3a9b9e0974ef51502c866a72b49437775d4859e16187f412faeb` base-white.png,
  `127fefcdf6a0469ce6da094a45424744c1021282e107929884d61f865cebe015` dpad.png,
  `af97a2ebe41892c95d823468507beb33337962b5ae57c24cf47b30f2d7b6701f` buttons.png,
  `caaa4e14cad5d35e0bd1df4d74086964cf79f3338e628e5c39167012c4f1afd5` select.png,
  `ca37b9ce5872c081582aa7b56d2710f9158a4a6990023386fa7a642976b06fb5` sticks.png,
  `e46d2476afe9e144ee867692f3462864efcacf7df8cb3362c926b0bb625970f1` bumper.png,
  `d1506de02a9f57a4ed2a071936d8ba9ed9066b41e2179091aa2d5f7a1856c3ba` template.css,
  `206036d8e17ab58d80936e13f460b36d6e7a50a6ecc1d18900a033d3bbd79dd7` LICENSE.
  Used: outlines and places traced by `tools/ps5/pad_trace.py` into the Bezier tables of `tools/ps5/pad_art.swift`
  (numbers only; no pixel of the skin is in our pictures). The repository's README credits its skins as "largely
  reworked from" mrmcpowned's gamepadviewer.com assets; whether that applies to the DualSense skin, and under what
  terms those assets were, is UNVERIFIED (mrmcpowned/gamepadviewer is no longer on GitHub); the skin was added to
  gamepad-viewer itself and is under the repository's MIT licence there.
- Looked at, not used: Wikimedia Commons photos of the DualSense (CC BY-SA / CC0; perspective and skins make them
  poor references for a flat front view), in `$MKW_WORK_DIR/padart-src/commons-*` and `flickr-dualsense-by`.

## Local multiplayer and the DUALSHOCK 4 (2026-11-12, D-076)

- System notifications: `sceKernelSendNotificationRequest(0, &req, sizeof req, 0)` with a 45-byte header and the text,
  as the samples of John Törnblom's ps5-payload-sdk call it (`samples/notify_debug/main.c`, GPL-3.0; read, not copied:
  only the call's ABI is used, written anew in `mkwr/runtime/platform/ps5_sdl.c`).
- libScePad exports on the PS5 (scePadOpenExt, scePadGetControllerInformation, scePadVirtualDevice*): the stub list
  `ps5-framegen/vendor/PS5_PayloadSDK/sce_stubs/libScePad.c` (names only).
- libSceUsbd: the PS4 library's libusb-1.0-like calls (sceUsbdGetDeviceList, sceUsbdOpen, sceUsbdClaimInterface,
  sceUsbdInterruptTransfer, ...) as public PS4 homebrew SDKs (OpenOrbis) name them; signatures follow libusb-1.0
  (LGPL-2.1; only the API shape, no code). UNVERIFIED on the PS5.
- The DS4's USB input report 1 and output report 5: the controller's public documentation (psdevwiki "DS4-USB";
  also the Linux kernel's hid-playstation.c, GPL-2.0, read only). Our parser is written from the byte table.
- PS5 param.json attributes: psdevwiki's Param.json page (via the Internet Archive): no controller or DS4 bit.
- Sony's statement that the DS4 works with PS4 games only on the PS5 (2020 press coverage, e.g. gamesradar.com,
  tomsguide.com).

## What is new upstream (research of 2026-11-12)

Asked for by the user ("look for anything upstream that's new ... they might fix something"). Read only, nothing built
or run, **no code copied**. Every claim is the project's own and UNVERIFIED on the PS5. mkw-recomp's own items are in
`mkwr/UPSTREAM.md` (PR #141, #129, `649bab1`, issue #61).

| Project (commit read) | Licence | What was learnt |
|---|---|---|
| [NotRexed/Hookshot](https://github.com/NotRexed/Hookshot) `c544828` (178 commits past `b744b1e`; OoT recomp, NVN2 over Vulkan, virtual cores like ours) | GPL-3.0 | `e0dbf40`: a fence wait returned after the first part of a split submission, so the game rewrote uniforms/vertices the later parts still read (HUD stretched for a frame, whole-screen flashes on UMA GPUs). `76bbe4a`: a CPU read-back waits only for the part that writes its range, not the whole submission (5.5 ms a frame of a job thread blocked, the others polling). `128c32e`: write-back waits on the recording's own timeline. `a1eb460`/`4d488bc`: the game's sub-millisecond `SleepThread`s wait on a timer instead of a yield loop (-21 % CPU). `57ed3aa`: `HOS_CHAIN`, a per-frame critical-path recorder of every blocking wait and the signal that ended it; a presenter thread. `docs/cpu-profile.md` (`e567c0f`): "not GPU-bound, no thread saturated: the frame is paced by the chain of hand-offs between threads". `bce1476` and the vcore notes in `host/hos_thread.c`: escapes after 2 s, kicks at checkpoints. `434cdd3`: RADV's native task/mesh deadlocks the gfx and gang-compute rings (compute path by default). `dd2369e`: a subgroup barrier between STS and the next LDS. `fce5345`: out-of-bounds fetches return 0 on AMD, 1/512 gather offset |
| [Mars7x/echora](https://github.com/Mars7x/echora) `a70ccfb` (61 commits) | GPL-3.0 | `9817462`: polygon offset units in D24 steps on DEPTH24_STENCIL8 held as D32F (`VK_EXT_depth_bias_control`, forced UNORM representation, which RADV exposes). `bab879e`: NVN blend factors 0x61..0x64 are the constant colour. `6039671`: colour targets keep their NVN index as location. `23b8b57`: alpha to coverage from the bound state |
| [zortos293/Lichii](https://github.com/zortos293/Lichii) `e612af1c2` | GPL-3.0 | `cedfc26f4`: an idle guest core polled 100 us on yield before blocking, 20 % of the guest cores' CPU in MKW; now MONITORX/MWAITX with a haltpoll-style adaptive window. `9f932fe3c`: the GPU thread woken instead of polling suspended channels (112k loops a second in MKW) |
| [seedds/nxnative](https://github.com/seedds/nxnative) `f4b7e77c9` | MIT | `1e3fd0317`: MKW at ~40 fps came from the frame-step hold stepping up after any three late frames; now it needs the 30-frame average late too, and the stub hands MKW at most a step of 2. `6815810df`: the 1.8.0 frame-step site (main+0x69cbb0). `224ecb186`: IPA at an offset, barycentric attributes a[0x3a8]/a[0x3b4] |
| [Portablelle/EdGlantine-PS5](https://github.com/Portablelle/EdGlantine-PS5) `59f32d6e2` | none stated (read only) | `93ad63667`: GPU read-backs waited for outside the buffer-cache lock; `05fb60fb5`: Ampere work submitted every 512 draws |
| [mihawk-99/PS5_PayloadSDK](https://github.com/mihawk-99/PS5_PayloadSDK) `55a2de04e`, `3345cde74` | GPL-3.0-or-later (fork) | the title heap leaves a gap between mappings so dlmalloc gives back emptied segments, `ps5_heap_trim()` every ~10 s (3.4 -> 2.2 GiB after a pipeline burst on a PS5 Pro); setup moves to SDK v0.45 (unvalidated on a console) |
| [mihawk-99/PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) `7f492b4c6` (69 past our `5b5e4fc`), [PS5_Mesa](https://github.com/mihawk-99/PS5_Mesa) | GPL-3.0 / MIT | PS5_Mesa: nothing past `0f86253f674`. PS5_Vulkan: gpu-broker/Wine work, a RADV smoke test of buffer offsets, ps5vkctl answering while a system call hangs (`50b16f8af`) |
| [phantomptr/ps5upload](https://github.com/phantomptr/ps5upload) v12.4.12, [ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) 1.7beta12, etaHEN 2.5B | GPL-3.0 / - | fpkg crates touched by an audit after our `51660dbe` (outer.rs, pfs_source.rs); ShadowMountPlus 1.7beta10 no longer closes FPKG games at rest mode; etaHEN unchanged |
| [LightningMods/etaHEN](https://github.com/LightningMods/etaHEN) `main` (2026-05), [EchoStretch/kstuff](https://github.com/EchoStretch/kstuff) (2026-01) | etaHEN: not checked / kstuff: GPL-3.0 (ps5-payload-dev lineage) | How kstuff is paused: 0xffff/0xdeb7 in the top two bytes of `sysentvec.sv_table` (native and PS4), kstuff's crypt singleton marks, the 9.00 offsets; etaHEN's pause on launch and its start-up pause (D-112). Read only, nothing copied |
| Unchanged since the last look: kartnative `47f2d1d`, mkw-neo `cfa62dd`, EglantinePS5 `268d43a`, Eglantine-mkw60, eden-nx2 (`a2aa4d97e`, 2026-10-29), Lakitu, MKW-THWOMP. No new MKW port found by a GitHub search | | |
