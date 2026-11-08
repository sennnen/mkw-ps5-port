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

## Translation model (gfx/shader/src/translate.cpp)

- Registers: one Function-storage `uint` variable per register used, starting at 0; floats are
  bitcasts. Predicates: not yet.
- Constant buffer bank n ≥ 3: a `Uniform` block `{ uvec4 c[N]; }` (ArrayStride 16), descriptor
  set 0, binding n − 3. N covers the highest offset read.
- Vertex: one `vec4` input per generic vector in the input map (location = vector index), one
  `vec4` output per generic vector in the output map, `Position` built-in. `ALD`/`AST` become
  per-component loads/stores.
- Fragment: `FragCoord` built-in, one `vec4` input per generic vector (perspective only in strict
  mode), one `vec4` output per render target; registers stored to the outputs at `EXIT`.
- Straight-line programs only: a single unconditional `EXIT`, then the closing branch.
- Strict mode (default) accepts only encodings marked verified above; `--lax` also accepts the
  unverified operand modifiers, other forms, flat/linear inputs and other render targets.
- Anything not understood (an opcode, a form, any set bit outside the known fields) fails with
  the instruction index. The translator never guesses silently.
