# Switch 2 GPU shader machine code (NVN2): what we know

The game ships its shaders as GPU machine code for the Switch 2's NVIDIA GPU. This file records
the program and instruction layout as established for the translator in `gfx/shader/`
(`nvshader` library, `nvsh` tool). Every claim carries one of these labels:

- **verified (R1)**: established from the sead primitive-renderer pair
  (`romfs/Lib/sead/primitive_renderer/primitive_drawer_nvn2_shader.bin`), which ships each stage
  both as SPIR-V and as machine code. Our translation of that machine code and the shipped SPIR-V
  produce the same outputs on 64 random input sets per stage (`nvsh reftest`).
- **verified (R2)**: established from the three sead font pairs (`romfs/Lib/sead/nvn2_font/
  nvn2_font_shader*.bin`), same container, by reading the machine code against the SPIR-V (no
  translation yet: they need control flow and texture sampling).
- **observed (C)**: a statistic over the corpus: all 3,260 programs in the six
  `romfs/Shader/*.bfsha.zs` archives (2,357,504 instructions). It shows which bits vary and with
  what, not what they mean.
- **unverified**: prior knowledge of NVIDIA's Volta/Turing/Ampere generation (public: NVIDIA's
  open-gpu-doc "Shader Program Header" description; Jia et al., "Dissecting the NVIDIA Volta GPU
  Architecture via Microbenchmarking", 2018, for the control bits), or a guess. Not to be relied on
  until checked against a reference.

Bit numbering: bit n of a 16-byte instruction is bit n%8 of byte n/8 (little-endian 128-bit
word). Bits 0..63 are the first 8 bytes ("lo"), 64..127 the second ("hi").

## Containers

**sead NVN2 shader file** (verified R1, R2: all four files): u32 at 0x8 = file offset of the
vertex program, u32 at 0xc = file offset of the fragment program. Two SPIR-V modules (magic
0x07230203), each preceded 8 bytes earlier by its size in bytes; the first is the vertex shader.
The other header words were not needed (0x0 = 0x10; 0x4 = an offset near the end of the SPIR-V).
The SPIR-V is glslang output (SPIR-V 1.6, GLSL 440 with `GL_NV_gpu_shader5`); the font
fragment shaders use `SPV_NV_bindless_texture`: the texture is a 64-bit handle read from a
uniform block (verified R2).

**BFSHA archives** (`romfs/Shader/*.bfsha.zs`, zstd): magic `FSHA`, each with one or more `BNSH`
sections. Every program header found sits on a 256-byte boundary (observed C, 3,260 of 3,260),
so the survey finds programs by scanning 256-byte boundaries for a plausible header and parsing
to the program's end. The BNSH structure itself (variations, stage tables, reflection) is not
parsed yet. Switch Toolbox's BFSHA/BNSH readers (Switch 1) are a candidate reference for that
layout (to be learnt from, not copied; REFERENCES.md).

## Program layout

A program is a 0x80-byte shader program header (SPH) followed by 16-byte instructions.
It ends with an unconditional `EXIT`, then `BRA` to itself, then `NOP`s up to the next 256-byte
boundary (verified R1, R2; observed C: in 3,258 of 3,260 programs the instruction before the final
branch is `EXIT`, in 2 it is op 0x150). Programs may contain several `EXIT`s: 2,941 have one, 319
have two to four (observed C).

## Shader program header (SPH)

Word 0 (verified R1, R2, observed C):

| Bits | Field | Values seen |
|---|---|---|
| 0..4 | SPH type: 1 vertex/tess/geometry, 2 pixel | 1, 2 |
| 5..9 | version | 4 |
| 10..13 | shader type: 1 vertex, 5 pixel (2 tess control, 3 tess eval, 4 geometry: unverified) | 1, 5 |
| 14 | MRT enable (unverified name) | set on all pixel programs |
| 15 | "kills pixels" (unverified; set on 319 of 2,217 pixel programs, which presumably use discard) | 0, 1 |
| 17..20 | SASS version | 6 |
| 25 | unknown | set on all but 2 vertex programs |

Word 0 takes two values for pixel programs in the corpus (0x000c5482, 0x000cd482) and two for
vertex programs (0x020c0481; 0x000c0481 twice) (observed C). No tessellation, geometry or compute
programs were found in the archives.

**Vertex input/output maps** (verified R1): one bit per 32-bit attribute word, indexed by
attribute address / 4. Input map from bit 160 (byte 0x14), output map from bit 400 (byte 0x32).
In R1 the input map has generic vector 0 xyz and vector 2 x (bytes 0x18 = 0x07, 0x19 = 0x01),
and the output map has position (address 0x70..0x7c) and generic vector 0 (0x80..0x8c). These
match the shader's `ALD`/`AST` addresses and the SPIR-V's locations. (The open-gpu-doc layout
puts the output map at bit 416. The binaries say 400; the field names in that document are not
relied on.)

**Pixel input map** (verified R1, R2): system values one bit per word from bit 160 (addresses
below 0x80; byte 0x17 = 0x80 is position.w at 0x7c); generic vectors 2 bits per component from
byte 0x18 (0 unused, 2 perspective; 1 = constant and 3 = screen-linear are unverified). R1
has byte 0x18 = 0xaa (vector 0 xyzw perspective), R2 has 0x0a (vector 0 xy).

**Pixel outputs** (verified R1, R2 for render target 0): 4 bits per render target from byte
0x48 (component mask; 0x0f = RT0 rgba). At `EXIT` the colour is in R0..R3 (verified R1: the
last four multiplies write R0..R3, which the SPIR-V outputs). For several targets or partial
masks the packing (enabled components in consecutive registers) is unverified. Bytes 0x4c.. (sample
mask, depth) are unknown; the translator refuses programs that set them.

## Instruction encoding

### Common fields

| Bits | Field | Status |
|---|---|---|
| 0..8 | opcode | verified R1, R2 |
| 9..11 | form: which kind of operand sits in the 32-bit slot, see below | verified R1 (forms 1, 2, 3, 5), R2 (form 4 for MOV) |
| 12..14 | guard predicate P0..P6, 7 = PT (always) | verified R1 (PT only); other values observed C |
| 15 | guard negate | observed C |
| 16..23 | destination register Rd; 255 = RZ | verified R1 |
| 24..31 | first source register Ra | verified R1 |
| 32..63 | 32-bit operand slot (form dependent) | verified R1 |
| 64..71 | second register slot | verified R1 (FFMA's addend) |
| 105..108 | stall cycles | verified R1 (consistent with the barrier pairing below) |
| 109 | yield | unverified meaning |
| 110..112 | write barrier set by this instruction (7 = none) | verified R1 |
| 113..115 | read barrier (7 = none) | verified R1 (values only) |
| 116..121 | wait mask: barriers to wait for before issuing | verified R1 |
| 122..125 | operand reuse flags | verified R1 (values only) |

Barrier check (R1): the first `ALD` sets write barrier 0, the second barrier 1; the first
instruction reading the first load's register waits on mask 0x01, the first reading the second's
waits on 0x02. Control bits do not change what an instruction computes; the translator ignores them.

Registers are 8-bit indices, RZ = 255 reads as zero and discards writes (verified R1: `ALD`'s
unused base register is 255). Some unused register fields are 0 instead of 255 (for example
bits 24..31 of `IPA`, `MUFU` and the font shaders' `MOV`) (verified R1, R2).

### Operand slots by form (FMUL, FADD, FFMA, MOV)

| Form | 32-bit slot (bits 32..63) | Seen with | Status |
|---|---|---|---|
| 1 | register (bits 32..39) | FMUL, FADD, FFMA, MOV | verified R1 (FMUL); others observed C |
| 2 | 32-bit immediate | FADD, FFMA | verified R1 (FADD `1.0`) |
| 3 | constant buffer | FADD, FFMA | verified R1 (FADD) |
| 4 | 32-bit immediate | FMUL, FFMA, MOV | observed C |
| 5 | constant buffer | FMUL, FFMA, MOV | verified R1 (FMUL, FFMA), R2 (MOV) |

FMUL and MOV take their second source from the 32-bit slot; FADD too (forms 1, 2, 3). For FFMA
(`a * b + c`), forms 1, 4 and 5 put `b` in the 32-bit slot and `c` in bits 64..71; forms 2 and 3
put `c` in the 32-bit slot and `b` in bits 64..71 (verified R1 for form 5; forms 2, 3, 4 and
the swap are inferred from FADD and from the bit statistics, unverified).

**Constant buffer operand** (verified R1, R2): byte offset = bits 40..53 × 4, bank = bits
54..58. Bits 32..39 are zero. R1 reads `BlockWVP` (binding 0) from bank 3 and `BlockUser`
(binding 1) from bank 4; R2 reads binding 0 from bank 3. So **bank = binding + 3** for uniform
blocks (verified R1, R2). Banks 0..2 are driver banks, contents unknown. The corpus uses
banks 3 to 7 at least (observed C).

**Immediates** are raw 32-bit values: `0x3f800000` = 1.0 for FADD (verified R1). MOV with an
immediate loads integer constants as well (observed C).

### Floating-point modifiers

| Bits | Meaning | Status |
|---|---|---|
| 72 | negate Ra | verified R1 (FADD: `-ColorRate + 1.0`); assumed the same for FMUL/FFMA (unverified) |
| 73 | abs Ra | unverified |
| 62 / 63 | abs / negate of the 32-bit-slot operand when it is a register or constant | unverified (observed C: vary) |
| 74 / 75 | abs / negate of the bits 64..71 register (FFMA) | unverified |
| 77 | saturate | unverified |
| 78..79 | rounding / zero handling | FMUL value 3 and value 0 both verified R1 to compute a plain product (no scaling); meaning unverified |
| 80 | set on every FADD/FFMA and most FMUL in R1 | unverified (perhaps flush-to-zero) |
| 84..86 | FMUL: value 4 in R1 | unverified (perhaps a ×2^n scale field where 4 = none) |

The translator ignores bits 78..80 (they cannot change the value beyond rounding or denormal
handling: verified R1 for the values seen there), requires FMUL bits 84..86 = 4, and treats every
other set bit as unknown.

### Instructions in the reference pairs

| Op | Name | Layout | Status |
|---|---|---|---|
| 0x020 | FMUL | Rd = Ra × slot | verified R1 |
| 0x021 | FADD | Rd = Ra + slot | verified R1 |
| 0x023 | FFMA | Rd = Ra × b + c (operands above) | verified R1 |
| 0x002 | MOV | Rd = slot; bits 72..75 = 0xf (lane mask?) | verified R2 (form 5); forms 1, 4 observed C with the same 0xf |
| 0x108 | MUFU | Rd = f(register in bits 32..39); function in bits 74..77, 4 = RCP | verified R1 (RCP); forms 1 and 5 observed C |
| 0x121 | ALD | Rd.. = attribute[address]; address bits 40..49 (byte), size bits 74..75 (0 = 1 word .. 3 = 4 words), base register bits 24..31 = RZ, vertex register bits 32..39 = RZ | verified R1 (.32, .96) |
| 0x122 | AST | attribute[address] = register in bits 32..39 (and following); address bits 40..49, size bits 74..75, bits 24..31 and 64..71 = RZ | verified R1 (.128) |
| 0x126 | IPA | Rd = interpolated attribute; attribute word index bits 64..71 (address = × 4), bits 32..39 = RZ, bits 81..83 = 7 | verified R1 |
| 0x14d | EXIT | form 4; bits 87..89 = 7 (a predicate operand, PT) | verified R1 (unconditional only) |
| 0x147 | BRA | form 4; signed byte offset in bits 32..79 relative to the next instruction; bits 87..89 = 7 | verified R1 (only the branch-to-self) |
| 0x118 | NOP | form 4 | verified R1 |
| 0x160 | TEX | form 5: the constant-buffer slot addresses the 64-bit bindless handle (R2: bank 3 offset 0x10 = `BlockPixcel` member 1 at offset 16); Ra = coordinates | verified R2 (that it samples, and the handle operand); other fields not decoded |

MUFU function codes seen in the corpus: 5 (33,570), 4 (30,265 + 4,748 constant-buffer form), 8
(20,658), 2 (16,831), 3 (14,115), 1 (6,159), 0 (5,421) (observed C). Working labels from
earlier generations: 0 COS, 1 SIN, 2 EX2, 3 LG2, 4 RCP, 5 RSQ, 8 SQRT (unverified except RCP;
the SIN/COS input scaling in particular needs a reference).

**IPA semantics** (verified R1): a plain `IPA` of a perspective attribute returns the attribute
already multiplied by the interpolated 1/w. The shader reads position.w at 0x7c (which is
1/w_clip, `gl_FragCoord.w`), takes `MUFU.RCP`, and multiplies each attribute by it. The
translator therefore emits `input × FragCoord.w` for such an `IPA`, and `FragCoord.w` for 0x7c.

**IPA bit 76** (observed C, meaning unknown): set on 45,309 of the 45,413 corpus `IPA`s of
perspective generic attributes and on 3,252 of 3,264 reads of position.w, clear on the 6,777 reads
of position.x/y. R1 never sets it, so the translator refuses it for now. This is the most common
blocker after uniform-register loads.

### Opcode labels used by the survey (unverified)

Working names, from prior knowledge of the Volta-family numbering, used only to make survey
output readable (shown with `?` in disassembly): 0x007 SEL, 0x008 FSEL, 0x009 FMNMX, 0x00a FSET,
0x00b FSETP, 0x00c ISETP, 0x010 IADD3, 0x011 LEA, 0x012 LOP3, 0x019 SHF, 0x024 IMAD, 0x025
IMAD.WIDE, 0x105 F2I, 0x106 I2F, 0x107 FRND, 0x109 POPC, 0x110 F2F, 0x119 S2R, 0x141 BSYNC, 0x145
BSSY, 0x181 LDG, 0x182 LDC, 0x186 STG, 0x1b9 ULDC. Unlabelled and common: 0x0b9 (form 5, 16,214;
probably a uniform-register load from a constant buffer, the first blocker in 1,325 programs),
0x11a (14,976), 0x045, 0x169, 0x005, 0x08c.

## Atomics, subgroup operations and 64-bit addresses (D-041)

All readings below come from the game's own code (field surveys over the 10,734-program corpus,
then the instructions around each sample); none is verified against a reference pair or the
console, so all are **UNVERIFIED** and the translator marks them with `guess()`. "Confidence" says
how strongly the surrounding code supports the reading.

### Global atomics: ATOMG (0x1a8) and RED (0x18e)

| Bits | Field | Evidence |
|---|---|---|
| 16..23 | ATOMG Rd (old value); RED: zero | all 174 samples |
| 24..31 | Ra: 32-bit offset next to a uniform base, else the low register of a 64-bit address pair | |
| 32..39 | data Rb | |
| 40..63 | signed byte offset | 0 or 4 in the samples |
| 64..69 | URb (uniform base) when bit 91 is set; zero otherwise | |
| 70 | set on all 10 form-4 ATOMG, clear on RED and form-1 ATOMG; meaning unknown (treated as a hint) | |
| 72 | .E (64-bit addressing) | always set |
| 73..75 | size: 0 = 32 bits (the only value seen) | |
| 76..79 | cache / scope hints | |
| 81..83 | 7 on ATOMG, 0 on RED | |
| 84 | set | always |
| 87..89 | operation: 0 ADD, 1 MIN, 2 MAX | see below |
| 90 | Ra is 64-bit (only next to a uniform base; seen with Ra = RZ, as on LDG) | |
| 91 | uniform base present | |

Forms: ATOMG 0x9a8 (form 4, uniform base) and 0x3a8 (form 1, register pair); RED 0x98e (form 4;
bit 91 says whether URb is used).

Operation numbering (confidence: good): fragment shaders reduce a depth range with a RED of
operation 1 on the transformed minimum and operation 2 on the transformed maximum of the same
quad (the transform is increasing); a compute shader clamps a counter with operation 1 and a
constant capacity right after adding to it; another raises an indirect dispatch group count
(`(count + 63) >> 6`) with operation 2; operation 0 follows the warp-aggregated increments
(`VOTEU` ballot, `UBREV`/`UFLO.SH` leader, `POPC` count, then `SHFL` of the returned old value).
MIN/MAX are translated as unsigned (all values seen are non-negative). Operations 3..7, sizes
other than 0 and 64-bit data are refused.

### 64-bit register-pair addresses

`LDG`/`STG` form 1 (0x381 / 0x386: no uniform base, bits 32..39 resp. 64..69 zero), `ATOMG`
form 1 and `RED` without bit 91 address memory through the register pair Ra:Ra+1. In the game the
pair is always built from a bank-0 buffer-table entry: `IADD3 Rlo, Pn, Roff, c[0][T]` /
`LEA Rlo, Pn, Ridx, c[0][T], sh` / `MOV` or `IMAD.MOV` of `c[0][T]`, then `IADD3.X` /
`IMAD.X Rhi, RZ, RZ, c[0][T+4], Pn` (or `MOV` of `c[0][T+4]`), sometimes under a guard predicate
that the access repeats. The translator tracks this with a forward dataflow (`base_step_r`) and
addresses the storage buffer of entry T at byte `Rlo - c[0][T] + imm`, which is right whatever the
carries were. Uniform bases get the same treatment when a register offset is added to them
(`UIADD3`, and `UIMAD.WIDE URd, UR(=1), URtable, URoff` seen as `table + c[1][0]`).

New encodings this needed (confidence: good, from the address idioms):
- **IADD3.X / IMAD.X** carry-in predicate at 87..90 (IMAD bit 74 = .X).
- **LEA carry-out** predicate at 81..83 (low word of an index-scaled address).
- **LEA.HI.SX32** (bit 73 with .HI at 80): high word = sign of Ra, i.e. `Ra >> (32 - sh)`
  arithmetic; seen as the rounding step of signed division by a power of two (`SHF.R.S32.HI`,
  `LOP3 & (2^k - 1)`, `IADD3`, `LEA.HI.SX32 ..., 32 - k`). 222 instructions, the first blocker of
  283 programs before this change.

### Subgroup operations

All assume 32-lane subgroups; the translator sets `NVSH_NOTE_SUBGROUP` so the runtime can require
a subgroup size of 32.

- **SHFL (0x189)** (confidence: good; 950 samples). Rd 16..23, value Ra 24..31; form 2 (0x589):
  lane in a register at 32..39, c immediate 40..52; form 7 (0xf89): lane immediate 53..57, c
  immediate 40..52; form 4 (0x989): lane immediate 53..57, c in a register at 64..71 (RZ in all
  132). c holds the clamp in bits 0..4 and the segment mask in bits 8..12; mode 58..59: 0 IDX,
  1 UP, 3 BFLY; Pd 81..83. Supporting samples: BFLY 1, 2, 4, 8, 16 with c = 0x1f (warp
  reductions); BFLY 1, 2, 3 with c = 0x1c1f (quad swaps horizontal / vertical / diagonal); IDX
  0..2 with c = 0x1c03 (quad broadcasts); IDX by register with c = 0x1f after a leader election
  (broadcast of an atomic's result); UP 1 with c = 0 followed by a compare with the lane's own
  value (neighbour test in a sorted list). Semantics as PTX `shfl.sync`. Mode 2 (presumably
  DOWN) never occurs and is refused.
- **VOTE (0x006) / VOTEU (0x086)** (confidence: good for the ballot). Rd 16..23 (VOTEU URd
  16..21) = ballot of Pa (87..89, negate 90) over the active lanes; mode 72..73 (0, or 1 on 11
  VOTEU); Pd 81..83. Pd is PT / UPT in all 141 VOTEU and 83 of 215 VOTE; the other 132 are
  `VOTE RZ, Pn, Pn` (mode 0) in a few large compute programs that also use unsupported
  half-precision instructions. Whether mode 0 is ALL or ANY is not established from them, so a
  predicate result is refused.
- **MATCH (0x1a1, form 1)** (confidence: fair). `MATCH.ALL Pd, RZ, Ra.64`: Rd 16..23 (RZ in all
  10), Ra 24..31, bit 73 64-bit, Pd 81..83. Read as "all active lanes hold the same address"
  because the code then takes either one ATOMG per lane (`@!P0`) or a warp-aggregated one (`@P0`).
- **REDUX (0x1c4, form 1)** (confidence: fair). URd 16..21, Ra 24..31, operation 78..80: 3 = sum
  (fed to an aggregated `ATOMG.ADD`), 5 = maximum (fed to a `RED.MAX` of a group count). Others
  refused.
- **UBREV (0x0be) / UFLO (0x0bd)**, uniform, form 1 (confidence: good): URd 16..21, URb 32..37,
  bit 91; UFLO bit 74 `.SH` (shift amount `31 - position`, as PTX `bfind.shiftamt`). `UBREV` then
  `UFLO.SH` gives the lowest set lane of a ballot. `FLO` and `POPC` also take a uniform register
  (form 6).
- **S2R SR 0x00 / 0x39** (lane id / lower-lane mask) also count as subgroup use.

### Other instructions decoded with these

- **S2UR (0x1c3, form 4)**: URd 16..21, SR 72..79 (0x25..0x27 workgroup id x, y, z).
- **UMOV form 6**: URd, URb at 32..37 (seen with URZ).
- **ULDC with an index (0x0bb, form 5)**: ULDC's layout plus URa at 24..29: `c[bank][URa + off]`
  (121 samples, e.g. `c[0x3][UR4]`).
- **ULEA (0x091)**: LEA in the uniform datapath (URd 16..21, URa 24..29, URc 64..69, bit 91).
- **UIMAD.WIDE (0x0a5, form 1)**: URd:URd+1 = URa * URb + URc:URc+1.
- **IMAD.HI (0x027)**: high word of Ra * B (seen with 0xaaaaaaab, division by 3; Rc = RZ).
- **HADD2.F32 Rd, -RZ, B.H0_H0 / .H1_H1 (0x030)**: B a register at 32..39 (form 1, 5,396
  samples) or a constant (form 3, 8 samples), half select at 60..61 (2 low, 3 high), bit 72
  (negated RZ), bit 78; seen unpacking 64-bit loads of packed halves before float arithmetic.
  Other HADD2 forms (a few hundred packed-half adds in compute programs) are refused.
- **F2FP.F16.F32.PACK_AB Rd, Ra, Rb (0x03e, form 1)**: Rb rounded to half in the low 16 bits, Ra
  in the high 16 (796 samples; with Ra = RZ the code keeps the low half with `PRMT 0x5410` and tests
  it as a half bit pattern, so Rb is low; Ra high by elimination).
- **WARPSYNC 0xffffffff (0x148)**: no-op.

### Readings from the game's code, second batch of 2026-11-09 (D-042, all UNVERIFIED)

Read from how the game's programs (the 10,765 in `MKW-work/shaders`) use inputs and outputs; none
is checked against a reference pair. Counts are instructions in that corpus. Instructions
decoded by both sessions are described in the D-041 section above. The translator marks
each with `guess()`. "Prior knowledge" means the Volta-family naming (REFERENCES.md); it only
suggested where to look.

| Op (form) | Reading | Fields | Evidence |
|---|---|---|---|
| 0x09c | UPLOP3: PLOP3 on uniform predicates, no bit 91 | 105 | sets UP0 from UP3/UP5/UP6 computed by ULOP3 from a constant's bits |
| 0x01c PLOP3 | bit 67: Pc (68..70) is a uniform predicate | 1,644 | `PLOP3 Pk = PT & PT & UPn` right after ULOP3/UISETP set UPn; the last writer of number n is a uniform op ~600 times, a regular compare ~45 |
| guard (12..15) | on uniform-datapath ops (0x080..0x0bf) it names a uniform predicate | | the guard of a ULDC was last written by UISETP 7,012 times, by FSETP 92 |
| 0x106 I2F | converts an 8/16-bit part: size 84..85 (0 8-bit, 1 16-bit; I2FP and F2I have 2 = 32-bit), part select 60..61, unsigned (bit 74 never set) | 909 | four I2F of one register with selects 0..3, each ×1/255 (RGBA8); `I2F R.B0` × 0.618034 and 1 − i/128 (a 256-point Fibonacci sphere); 16-bit select 1 after `LOP3 & 0xff0000`. Replaces the earlier reading of bit 84 as "signed 32-bit" |
| 0x182 LDC | sizes 0 (U8) and 2 (U16) at any byte offset | 48 | `LDC R15, c[3][R6]` then `LDC.U8 R11, c[3][R6]` |
| 0x184 LDS | size 2 (U16) | 764 | single halves of F2FP-packed pairs stored with STS |
| 0x183 (4) / 0x187 (1) | LDL / STL: local memory, fields as LDS/STS (bit 84 set, 85 a hint) | 43 / 537 | constant-offset stores, register-indexed loads; size = SPH word 1 bits 0..23 (0x10, 0x30, 0x100, 0x130, 0x200, always ≥ the constant-offset extent) |
| 0x186 STG | size 2: U16 store | 1 | `STG.U16 [R11 + UR4], R & 0xffff` |
| 0x160 TEX | bit 76: texel offset, one more value after coordinates and LOD, 4 bits signed per component (x 0..3, y 4..7, z 8..11) | 703 (3D, 2D, arrays; never with depth compare) | `MOV Rb, 0x1 / 0x10 / 0xf0 / 0xf` before a cross of four samples; 3D with `0x33` after an explicit LOD |
| 0x163 TLD4 | bit 77: four per-texel offsets in a register pair | 6 | not translated |
| 0x142 | BREAK Bn (16..17) | 60 | `@!P1 BREAK B2; @!P1 BREAK B1; @!P1 BRA` out of loops |
| 0x019 SHF (2) | form 2: the immediate is the high word, the shift the register at 64..71 (operands swapped as in FFMA forms 2/3) | 49 | `SHF.L.U32.HI R9, RZ, R9, 0xf` after `R9 = lane & ~3`: a quad's lane mask |
| SPH 0x3a..0x3b | one bit per system-value word from 0x2c0; byte 0x3b bits 0..1 = point sprite S/T (0x2e0/0x2e4) | 8 programs, all 0x03 | those programs read a[0x2e0]/a[0x2e4] with IPA |

Not decoded in this batch: EXIT with a predicate operand and IPA form 2 (both decoded in the
D-046 batch below); op 0x03b (LDSM-like, next to HMMA, 9). Op 0x123 turned out to belong to task
and mesh programs (the section after the D-046 batch).

### Readings from the game's code, batch of D-046 (all UNVERIFIED)

Same method as above (corpus of 10,765 programs in `MKW-work/shaders`; counts are instructions).
After the readings were made from the game's code, the NX2navi project's notes on the Switch 2
instruction set were compared (REFERENCES.md): where they say something about the same field it
agrees, and it is cited as "NX2navi agrees" (still UNVERIFIED: neither is a hardware check).

| Op (form) | Reading | Fields | Evidence |
|---|---|---|---|
| 0x022 (4) FSWZADD | per-quad-lane `Rd = op(Ra, Rb)`: lane q = lane & 3 uses the 2-bit code at bits 6 - 2q of the pattern (lane 0 at the top): 1 Ra - Rb, 2 Rb - Ra, 3 Rb, 0 (not seen) refused | Rd 16..23, Ra 24..31, pattern 32..39, Rb 64..71 (102 in 37 fragment programs) | Ra = SHFL.BFLY 1 of Rb with 0x66 (fine d/dx), BFLY 2 with 0x5a (fine d/dy), Ra = quad lane 0 of Rb with 0xeb then broadcasts of lanes 1, 2 (coarse d/dx, d/dy): only this lane order gives all three the same sign; the codes give +derivative. NX2navi agrees on the codes |
| 0x00c ISETP bit 72 (.EX) | high word of a 64-bit compare: the low words' result is the predicate at 68..70 (negate 71); EQ: hi == hi' && Pc, NE: hi != hi' \|\| Pc, ordered: hi strictly ordered, or equal and Pc | 12 in 6 vertex programs, all NE | `ISETP.NE P0, lo, lo'; ISETP.NE.EX P0, hi, hi', P0; @!P0 BRA` in a 64-bit key search loop. NX2navi agrees on 68..71 |
| 0x14d EXIT, 87..90 | a second condition: the lane exits only where the guard and this predicate hold | 10 in 10 fragment programs | the operand always repeats a KILL's condition under the same guard (`@P1 KILL` with P1 = c && P0; P1 = c; `@P0 EXIT P1`): it ends discarded lanes; reading it as a hint would end live lanes before their colour is computed. NX2navi agrees |
| 0x163 TLD4 bit 77 | four per-texel offsets (textureGatherOffsets) in the two registers after the coordinates: x0 y0 x1 y1, x2 y2 x3 y3 as signed bytes; result k = the i0j0 texel at offset k | 6 in 3 fragment programs, 2D, no depth compare | constants 0xff0000ff, 0x01000001 = (-1,0) (0,-1) (1,0) (0,1) (a cross) and 0xfe0000fe, 0 |
| 0x166 TLD bit 78 | TLD.MS: fetch of one sample of a multisampled 2D texture, the sample index the value after the coordinates (Rb with split packing); LOD mode 1 | 14 in 3 fragment programs | indices 0, 1, 2, 3 (or more) in Rb, results summed and scaled by 1/n (MSAA resolves). NX2navi agrees |
| 0x160 TEX bit 79 | results as packed halves: enabled components two per register, Rd then Rc, low half first | 3 in 3 fragment programs | mask 0xf: HADD2.F32 of Rd.H0, Rd.H1, Rc.H0 (colour) and Rc.H1 (alpha tested before KILL); mask 0x8: Rd.H0 alpha-tested. NX2navi agrees |
| 0x126 IPA (2) | IPA with the attribute address plus a uniform register: URa 24..29 (bit 91), otherwise as form 1 | 12 in 4 fragment programs | URa = USHF.L(UMOV URZ, 4) = 0 in all; translated for any value by selecting among the declared inputs |
| 0x034 (1, 3) HSETP2 | compare the two half lanes: Ra 24..31 (negate 72, abs 73, swizzle 74..75), B register 32..39 or constant (swizzle 60..61, abs 62, negate 63; 0 H1_H0, 2 H0_H0, 3 H1_H1), comparison 76..79 as FSETP, Pd 81..83 lane 0, Pq 84..86 lane 1, combined with Pc 87..90 by 69..70; H_AND (71) not seen | 132 in 30 compute programs (still blocked by HMMA / LDSM), 2 in 2 vertex programs (form 3) | swizzles 74..75 = 2 and 60..61 = 2 / 3 in every sample (EQ of a register's own halves; RZ > c.H1); field positions as NX2navi's notes, which the samples are consistent with |
| 0x19f (2) | an atomic reduction on a storage image without a result (to SUST 0x19b what RED 0x18e is to STG 0x186): bits 16..23 zero, coordinates Ra.. 24..31, data Rb 32..39, handle offset 40..53 (x4), bank 54..58, dimension 61..63, bit 84 set, operation 87..89 = 0 taken as ADD (RED's numbering); bits 77..79 = 7 not understood. Translated as OpAtomicIAdd on an R32ui image (reflection flag `NVSH_TEXF_ATOMIC`) | 1, in a 15-instruction compute program the console runs at the title screen | `v = buffer[tid.y * c + c']; if (float(tid.x) / 64 >= v) { R0 = 1; op 0x19f img[R4 = tid.x, R5 = tid.y], R0 }`: the data register is loaded with 1 just before; with 1 into a cleared image ADD, OR, MAX and exchange all agree |
| CALL / RET | the game calls subroutines as `MOV Rx, <address after the CALL>; CALL`, RET jumping to that register | 559 CALL / RET in 232 programs | used by the dataflows: RET's successors are the instructions after the CALLs (it used to be "any block", which merged every block's storage-buffer bases; 7 compute programs could not trace their buffers) |

Not decoded (left unsupported): the 30 compute programs with HMMA (0x23c), LDSM (0x83b), packed
half arithmetic (0x230 HADD2, 0x240, 0x840) and VOTE predicate results; STG / LDG through a
pointer the dataflow cannot trace; op 0x158 and a misaligned branch (1 program each).

## Mesh and task programs (D-045, all UNVERIFIED on hardware)

The game calls `nvnCommandBufferDrawMeshTasks` 78,545 times on the way to its title screen, with
24 task and mesh programs: 3 task and 17 mesh programs in
`Shader/Drive.Nin_Ounce_NVN2.release.sarc.zs` and 4 task programs captured at run time, bound
with stage bits 0x40 (task) and 0x80 (mesh). Everything below is read from those
programs, their NVN control sections (`MKW_MESH_PROBE`) and the bytes around them in the archive;
the names ISBERD / ISBEWR and the region numbering agree with what another NVN 2 port documents
(REFERENCES.md), which was read after the fact and is not a hardware check either.

**Which stage a program is.** The 0x80-byte program header does not say: task programs and mesh
programs without a task stage carry a vertex-type header (shader type 1) with input-map bit 0x2fc
(byte 0x2b = 0x80) set, mesh programs fed by a task stage a tess-eval-type header (type 3, byte 3 =
0x02). The stage is in the NVN control section given to nvnProgramSetShaders (magic 0x98761234):

| Control section | Meaning |
|---|---|
| +0x56 (u8) | NVN stage: 1 fragment, 6 task, 7 mesh (0 vertex, 5 compute by the same numbering) |
| +0x58 (u16) | workgroup size (threads): 32 or 8 in the game |
| +0x5a (u16) | bytes of the task payload area, 16-byte header included: 0x100 or 0x580 where a task stage exists, 0x80 without (the high byte counts 256-byte units) |
| +0x5e (u8) | mesh: 1 when a task stage feeds it |
| +0x5f (u8) | mesh: output primitive type; 3 (triangles) in every mesh of the game |
| +0x60, +0x62 (u16) | mesh: maximum vertices, maximum primitives (128/64, 256/192, 32/16 ...) |
| +0x64, +0x68 (u32) | mesh: offset from the program header and size (0x80) of the per-primitive header; 0 when there is none |

The translator, which sees only the code, tells the stage from the stage-memory instructions
(`program_stage` in decode.cpp): stores to regions 15, 0, 1 or loads from region 7 make a mesh
program, stores to region 7 a task program.

**The per-primitive header.** A mesh program that writes per-primitive values is followed (after
its code, at the offset above) by a second 0x80-byte header: type 1, shader type 4, bytes 0x0b,
0x0f, 0x10 = 1, and an **output map that names the per-primitive attributes** with the same bits
as a program header's (generic vectors from byte 0x36, a nibble each). Example: a mesh whose
vertices carry position and generics 4, 5 has a per-primitive map of generic 0.x and generics 1,
2, 3; its fragment program reads exactly those with constant interpolation. `nvsh extract` scans
for headers and so lists five of these blocks, with the task program that happens to follow them
in the archive, as "geometry" programs (4076e5a857024469 and four more): they are not programs.

**Stage memory.** Two instructions, both form 4, reach the memory a task hands to its mesh
workgroups and a mesh hands to the rasterizer:

| Op | Fields |
|---|---|
| 0x123 ISBERD | Rd 16..23 = [Ra 24..31 + imm 40..63]; bits 32..39, 64..71 zero |
| 0x127 ISBEWR | [Ra 24..31 + imm 40..63] = Rb 32..39; bits 16..23, 64..71 zero |

Bits 75..78 name a region and bit 79 the output side (bits 72..74 always zero), so the byte at
72..79 is:

| 72..79 | Stage | Meaning |
|---|---|---|
| 0xf8 (region 15, out) | mesh, store | the output memory, 32-bit words (below) |
| 0x80 (region 0, out) | mesh, store | primitive index bytes: primitive p's corner k at byte 4 + 3 p + k (byte stores) |
| 0x88 (region 1, out) | mesh, store | the primitive count; always `[RZ + 3]`, first with RZ (zero), then with the count |
| 0xb8 (region 7, out) | task, store | the payload area: word at byte 4 = mesh workgroups to launch, payload words from byte 16 |
| 0x38 (region 7, in) | mesh, load | the task's payload area: byte 0 = this workgroup's index in the launch, payload from byte 16 |
| 0x78 (region 15, in) | task, mesh without task, load | byte 0 = the workgroup's own index (presumably counted from DrawMeshTasks' `first`; the game passes 0) |

**Output memory layout** (from the address arithmetic of the game's meshes, e.g. `IMAD R, group,
0x680, 0x3000` in f7a6bd88a726c490 with 256 vertices, 12 vertex components and 13 per-primitive
ones): vertices in blocks of 32, one 128-byte line (32 words) per enabled output component in
output-map order (position x, y, z, w, then the generic components):
`byte = (v / 32) * lines * 128 + line * 128 + (v % 32) * 4`. The per-primitive values follow the
`ceil(max vertices / 32)` vertex blocks in the same shape, primitives in blocks of 32 with one line
per component of the per-primitive header's map.

**How the game's tasks count.** Every task program tests each thread's object (LDG from the
storage buffers at bank 0 + 0x670 + 16 i), takes a ballot (VOTE), gives each passing thread the
index `POPC(ballot & lower lanes)`, stores that thread's record at `16 + index * record size`, and
one lane, elected from the ballot, stores `POPC(ballot)` as the mesh workgroup count. So the count never
exceeds the task's workgroup size. Mesh programs read their storage buffers from bank 0 +
0x770 + 16 i. One more uniform op appears only here: **UPOPC URd, URb (0x0bf, form 1)**, the
population count of a uniform register (2 samples, counting a VOTEU ballot).

**The quad meshes of the title scene** (53afd80283942739 and its like; from their code and a
Mac frame's buffers). Thread `workgroup * 32 + lane` leaves when that index is not below a count
in a uniform buffer (c[5][0], c[5][4] or c[5][0x10]), reads its record from a storage buffer
(16 or 48 bytes), and leaves again when the record's square does not overlap the rectangle of
the pass's layer (centre c[3][0x100..0x104], side c[3][16 i + 0xc] * c[3][16 i + 4] with
i = c[4][0] + c[3][0x108], c[4][0] being the layer 0..4). The threads that stay take a ballot
and write a quad each (4 vertices, 6 index bytes) at their rank; one lane writes twice the
ballot's population as the primitive count. A workgroup whose threads all left writes no count:
**zero primitives is a normal outcome**, and DrawMeshTasks is called with as many workgroups as
the records need (30 for 934), not 1.

**Translation** (translate.cpp "Task and mesh programs", SPIR-V 1.4, SPV_EXT_mesh_shader). The
program becomes a function; `main` clears the count, calls it, waits at a workgroup barrier, then
a task emits `min(count, workgroup size)` mesh tasks with the payload (a `TaskPayloadWorkgroupEXT`
array of words), and a mesh calls SetMeshOutputsEXT (NVIDIA's programs write the primitive count
last, Vulkan wants it before any output write), never with a primitive count of 0 (an empty
workgroup outputs one degenerate triangle: D-045, the PS5's GPU stopped on empty workgroups), and
every thread copies vertices and primitives i, i + threads, ... from the output memory, kept in workgroup arrays, to the outputs: Position,
a vec4 per generic at location = generic index, PrimitiveTriangleIndicesEXT (indices clamped to the
vertex limit), and 16 scalar float PerPrimitiveEXT placeholders. Sizes are specialization
constants (nvsh.h); the workgroup size uses the WorkgroupSize built-in as for compute. What the
translator cannot know (limits, payload size, which generic components the placeholders are) the
runtime supplies per pipeline: runtime/mesh_link.c rewrites the OutputVertices /
OutputPrimitivesEXT literals and the placeholders' Location / Component decorations, and gives the
fragment module PerPrimitiveEXT on the inputs at those locations. A scalar per-primitive output
at (location, component) feeding a vec4 fragment input is what glslang's component layout
qualifiers produce too, but whether the PS5's driver links it is UNVERIFIED.

## Translation model (gfx/shader/src/translate.cpp)

- Registers: one Function-storage `uint` variable per register used (general, uniform, and one
  `bool` per predicate of either kind), each with a zero / false initialiser, so a register read
  before any write is 0 on every path; floats are bitcasts at the instruction that computes with
  them. Local memory (LDL / STL) is a zero-initialised Function array (D-046). Compute shared
  memory is a Workgroup variable and is not initialised (SPIR-V cannot; UNVERIFIED whether the
  game relies on it reading zero).
- Integer data stays in integer types: MOV / SEL / LOP3 and friends never bitcast, and FSEL
  selects raw words (negate / abs as sign-bit operations, D-046). Float-typed values carry
  integer bit patterns only across stage interfaces (`vec4` varyings and attributes loaded with
  ALD / IPA and bitcast at once) and in real float instructions. Every module declares the
  `SignedZeroInfNanPreserve` execution mode for 32-bit floats (SPV_KHR_float_controls), so a
  driver may not assume NaN / infinity / -0 away; the runtime strips it where the device lacks
  `shaderSignedZeroInfNanPreserveFloat32` (`gfx/shader/include/nvsh_float_controls.h`).
  FMNMX is NMin / NMax and saturate (bit 77) is NMin(NMax(x, 0), 1): NaN-ignoring, a NaN
  saturates to 0 (UNVERIFIED against hardware).
- Constant buffer bank n ≥ 3: a `Uniform` block `{ uvec4 c[N]; }` (ArrayStride 16), descriptor
  set 0, binding n − 3. N covers the highest offset read.
- Vertex: one `vec4` input per generic vector in the input map (location = vector index), one
  `vec4` output per generic vector in the output map, `Position` built-in. `ALD`/`AST` become
  per-component loads/stores. Generic outputs start as (0, 0, 0, 1), so a component the program
  does not store is defined in the next stage (D-046; the default is UNVERIFIED). Inputs fed by integer attribute formats are retyped to uvec4 /
  ivec4 by the runtime per pipeline (`gfx/shader/include/nvsh_vinput.h`, D-046): the shader then
  sees the raw integer words the hardware loads.
- Fragment: `FragCoord` built-in, one `vec4` input per generic vector (perspective only in strict
  mode), one `vec4` output per render target the header lists; the listed components' registers
  are stored to the outputs at `EXIT`. Targets and components the header does not list are not
  declared or stored: the runtime clears their colour write-mask bits from the reflection's
  output masks (D-046), so they keep their old value. Flat inputs (532 of the game's 7,022
  fragment programs, 1,485 components) take the provoking vertex: the runtime asks for the last
  one (VK_EXT_provoking_vertex) where the device has it (UNVERIFIED that the console uses the last).
- Straight-line programs only: a single unconditional `EXIT`, then the closing branch.
- Strict mode (default) accepts only encodings marked verified above; `--lax` also accepts the
  unverified operand modifiers, other forms, flat/linear inputs and other render targets.
- Anything not understood (an opcode, a form, any set bit outside the known fields) fails with
  the instruction index. The translator never guesses silently.
