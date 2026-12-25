# BXM-4-64 PCO instruction co-issue rules

This document specifies the instruction-group encoding, phase acceptance,
register-bank port limits, internal routing, and dependency rules for the
Imagination PowerVR BXM-4-64 MC1 GPU (hardware version code BVNC
`36.56.104.183`, Rogue architecture). All rules come from the pinned Mesa
compiler revision `86c7176d2dd0065555521bf8c61f208bf53c75d6` under
`src/imagination/pco/` (PowerVR Compiler) and
`src/imagination/common/device_info/bxm-4-64.h`.

This specification assumes familiarity with compiler intermediate
representations (IR), static single-assignment (SSA) form, register allocation,
and Very Long Instruction Word (VLIW) instruction packets.

## Target core and instruction group layout

The BXM-4-64 MC1 contains one Unified Shading Cluster (USC) with 16 Arithmetic
Logic Unit (ALU) pipelines, a unified-store depth of 256 32-bit words per
instance across eight unified-store banks, and 19,456 common-store words
(`bxm-4-64.h:133-213`, `rogue_hw_defs.h:162`). Each USC instruction group packs
up to four execution phases into one variable-length packet of 2 to 32 bytes
(`ROGUE_MAX_INSTR_BYTES = 32`, `rogue_hw_defs.h:47`), padded to an even byte
count and 8-byte aligned at the shader end (`pco_group_instrs.c:111-172`,
`rogue_hw_defs.h:49`).

`pco_encode_igrp` (`pco_binary.c:62-104`) writes each instruction group in the
seven-field byte order below.

1. **Group header.** Two bytes (`I_IGRP_HDR_MAIN_BRIEF`) or three bytes
   (`I_IGRP_HDR_MAIN`, `I_IGRP_HDR_BITWISE`, or `I_IGRP_HDR_CONTROL`,
   `pco_isa.py:198-310`).
2. **Phase instructions in reverse phase order.** `backend` (5), `2_mov` (4),
   `2_tst` (3), `2_pck` (2), `1` (1), and `0` (0) (`pco_isa.py:6-15`,
   `pco_binary.c:72-75`).
3. **Lower source block (`S0`–`S2` and `IS0`).** One to six bytes
   (`pco_isa.py:461-588`).
4. **Upper source block (`S3`–`S5`).** One to six bytes (`pco_isa.py:590-719`).
5. **Internal source selector (`ISS`) byte (`IS1`–`IS5`).** One byte, present in
   main ALU groups only (`pco_isa.py:762-788`, `pco_map.h.py:205-211`).
6. **Destination block (`W0`, `W1`).** Zero to four bytes
   (`pco_isa.py:791-913`).
7. **Alignment pad.** One `0xff` padding byte when the unpadded length is odd
   (`pco_binary.c:34-37`).

Header byte 0 packs two 4-bit hardware fields (`pco_isa.py:201-202,222-223`).

- `length` gives the total group size in 16-bit words wrapped modulo 16
  (`1..16` words, encoding 2 to 32 bytes).
- `da` (decode assist) gives the byte offset from the group start to Phase 1
  (or Phase 0 when Phase 1 is absent) in main ALU groups, and to the start of
  sources in bitwise and control groups (`pco_group_instrs.c:27-55`). For a
  main ALU group, `da = hdr_bytes + len(backend) + len(2_mov) + len(2_tst) + len(2_pck)`,
  and `da` must not exceed 15.

## ALU types and valid phase organizations

The 2-bit `alutype` header field partitions instruction groups into three
mutually exclusive types (`pco_isa.py:174-180`).

- **Main ALU (`alutype = 0b00`).** Executes floating-point, 32-bit and 64-bit
  integer, pack and unpack, test, conditional move, and backend memory or
  sampling operations. A 3-bit `oporg` field selects one of eight fixed phase
  combinations (`pco_isa.py:142-153`).

| `oporg` | Encoding | Active phases |
| --- | --- | --- |
| `p0` | `0b000` | Phase 0 only |
| `p2` | `0b001` | Phase 2 only |
| `be` | `0b010` | Backend only |
| `p0_p1` | `0b011` | Phase 0 and Phase 1 |
| `p0_p2` | `0b100` | Phase 0 and Phase 2 |
| `p0_p1_p2` | `0b101` | Phase 0, Phase 1, and Phase 2 |
| `p0_p2_be` | `0b110` | Phase 0, Phase 2, and Backend |
| `p0_p1_p2_be` | `0b111` | Phase 0, Phase 1, Phase 2, and Backend |

No hardware encoding exists for `p1` alone, `p0_be` without Phase 2, or
`p0_p1_be` without Phase 2. Inside Phase 2, instructions appear in reverse
order (`2_mov`, `2_tst`, `2_pck`) and are identified by their 3-bit `main_op`
prefix (`0b110` for `MOVC` and `MOVWM`, `0b111` for `TST`, `0b100` for `PCK`).
When `2_mov` or `2_tst` is the final Phase 2 instruction in the packet (no
`2_pck` follows it), its `p2end` bit must be set (`pco_isa.py:1190,1197`,
`pco_map.py:2273,2446,3143`).

- **Bitwise ALU (`alutype = 0b10`).** Uses a 3-bit `opcnt` bitmask
  (`p0 = 0b001`, `p1 = 0b010`, `p2 = 0b100`, `pco_isa.py:155-161`) to chain
  mask, count, and first shift (`P0`), logical operation (`P1`), and second
  shift (`P2`) inside one group (`pco_map.py:3509-3733`). Bitwise groups cannot
  co-issue with main ALU or control instructions.
- **Control (`alutype = 0b11`).** Encodes one control-flow, wait, mutex,
  branch, or direct-iteration instruction per group (`pco_isa.py:182-196`,
  `pco_map.py:3735-3940`).

## Operations accepted by each main ALU phase

Mesa's `encode_map` tables (`pco_map.py:864-1615`) fix the exact phase and
operand slots for every hardware operation. `FT0`, `FT1`, `FT2`, `FTE`, and
`FTT` are intra-group feed-through wires that pass results between phases
without writing to the register file.

| Phase | Operations | Inputs | Outputs | Source reference |
| --- | --- | --- | --- | --- |
| Phase 0 (feed-through) | `FADD`, `FMUL` | `S0`, `S1` | `FT0` | `pco_map.py:864-894` |
| Phase 0 (feed-through) | `FMAD` | `S0`, `S1`, `S2` | `FT0` | `pco_map.py:896-927` |
| Phase 0 (feed-through) | `MBYP`, `FDSX`, `FDSXF`, `FDSY`, `FDSYF`, `UNPCK` | `S0` | `FT0` | `pco_map.py:1028-1116,1142-1151` |
| Phase 0 (feed-through) | `IMADD32` (also encodes `IADD32`, `IMUL32`) | `S0`, `S1`, `S2`, optional `P0` | `FT0` (hardware `INT32_64` unit also drives `FTE`) | `pco_map.py:1272-1300,2723-2771` |
| Phase 0 (dual feed-through) | `ADD64_32`, `IMADD64` | `S0`, `S1`, `S2`, optional `IS0` or `P0` | `FT0`, `FTE` | `pco_map.py:1214-1270` |
| Phase 0 (direct write) | `FRCP`, `FRSQ`, `FLOG`, `FLOGCN`, `FEXP`, `FSINC`, `FRED` | `S0` (and `S3` or `imm` for `FRED`) | `W0` (plus `W1` and `P0` for `FRED`, `P0` for `FSINC`) | `pco_map.py:929-1026` |
| Phase 1 | `FADD`, `FMUL` | `S3`, `S4` | `FT1` | `pco_map.py:864-894` |
| Phase 1 | `FMAD` | `S3`, `S4`, `S5` | `FT1` | `pco_map.py:896-927` |
| Phase 1 | `MBYP`, `FDSX`, `FDSXF`, `FDSY`, `FDSYF` | `S3` | `FT1` | `pco_map.py:1028-1116` |
| Phase 2 (`2_pck`) | `PCK`, `PCK_PROG` | `IS3` (and `FTE` for `PCK_PROG`) | `FT2` | `pco_map.py:1118-1140` |
| Phase 2 (`2_tst`) | `TST` | `IS1`, `IS2` | `FTT`, optional `P0` | `pco_map.py:1153-1175` |
| Phase 2 (`2_mov`) | `MOVC`, `MOVWM` | `FTT` (for `MOVC`), feed-through (`FT0`/`FT1`/`FT2`/`FTE`), `IS4`/`IS5` | `W0`, optional `W1` | `pco_map.py:1177-1212` |
| Backend (`be`) | `LD`, `ST`, `IDF`, `ATOMIC`, `SMP`, `FITR`, `UVSW`, `SAVMSK`, `ALPHATST`, `EMITPIX`, `SETL` | `S0`–`S5` or `W0`, `DRC`, `imm` | `S3`/`S4` descriptor or `W0`/`W1`/`P0` | `pco_map.py:1302-1615` |

Phase 1 accepts floating-point `FADD`, `FMUL`, and `FMAD`, scalar move bypass
(`MBYP`), and screen-space derivatives (`FDSX` and `FDSY`). Integer
multiply-add (`IMADD32`, `IADD32`, `IMUL32`, `ADD64_32`, `IMADD64`), `UNPCK`,
and complex transcendental operations run in Phase 0 only. Because Phase 0 and
Phase 1 execute concurrently in one `p0_p1` group, an integer Phase 0 operation
or `UNPCK` can co-issue with a Phase 1 `MBYP`, `FADD`, `FMUL`, or `FMAD`, and
two independent `MBYP` operations can co-issue across Phases 0 and 1 (matching
Mesa's existing `O_MBYP2` group map at `pco_map.py:3155-3182`).

## Source slots, register banks, and port limits

A main ALU group provides six external source slots divided into lower (`S0`,
`S1`, `S2`) and upper (`S3`, `S4`, `S5`) groups, plus two destination write
ports (`W0`, `W1`, `rogue_hw_defs.h:53-55`).

### Register-bank encoding

`F_REGBANK` assigns 3-bit bank codes (`pco_isa.py:326-337`, `pco_map.py:106-118`,
`pco_map.h.py:74-87`).

| Bank code | Hardware bank | PCO register classes | Minimum bank bits (`util_last_bit`) |
| --- | --- | --- | ---: |
| `0b000` (0) | `special` | `CONST`, `SPEC`, `INTERN`, `PIXOUT`, `GLOBAL`, `SLOT` | 0 (fits 1B) |
| `0b001` (1) | `temp` | `TEMP` (`rN`) | 1 (fits 1B) |
| `0b010` (2) | `vtxin` | `VTXIN` (`viN`) | 2 (needs 2B) |
| `0b011` (3) | `coeff` | `COEFF` (`cfN`) | 2 (needs 2B) |
| `0b100` (4) | `shared` | `SHARED` (`shN`) | 3 (needs 3B) |
| `0b101` (5) | `coeff_alt` | alternate coefficient bank | 3 (needs 3B) |
| `0b110` (6) | `idx0` | `INDEX` (`idx0`) and `idx0[...]` | 3 (needs 3B) |
| `0b111` (7) | `idx1` | `idx1[...]` | 3 (needs 3B) |

### Encoding widths per slot

The widest `I_SRC` and `I_DST` bit-structs (`pco_isa.py:569-588,699-719,901-913`)
impose strict per-slot bit-width ceilings.

| Slot | Widest encoding | Max bank bits | Max index bits | Maximum static index |
| --- | --- | ---: | ---: | --- |
| `S0` | `3lo_3b11i_2b8i_3b11i_3m` (6 B) | 3 | 11 | 2,047 (indexed allowed) |
| `S1` | `3lo_3b11i_2b8i_3b11i_3m` (6 B) | 2 | 8 | 255 |
| `S2` | `3lo_3b11i_2b8i_3b11i_3m` (6 B) | 3 | 11 | 2,047 (indexed allowed) |
| `S3` | `3up_3b11i_2b8i_2b8i` (6 B) | 3 | 11 | 2,047 (indexed allowed) |
| `S4` | `3up_3b11i_2b8i_2b8i` (6 B) | 2 | 8 | 255 |
| `S5` | `3up_3b11i_2b8i_2b8i` (6 B) | 2 | 8 | 255 |
| `W0` | `2_3b11i_3b11i` (4 B) | 3 | 11 | 2,047 (indexed allowed) |
| `W1` | `2_3b11i_3b11i` (4 B) | 3 | 11 | 2,047 (indexed allowed) |

`S2` and `S5` are asymmetric. `S2` supports 3 bank bits and 11 index bits,
whereas `S4` and `S5` support at most 2 bank bits and 8 index bits.
Consequently, `SHARED`, `INDEX`, and indexed register operands (`idx0[...]` and
`idx1[...]`, which require 11 index bits at `pco_map.h.py:137-138`) cannot be
placed in `S1`, `S4`, or `S5`.

### Hardware source-port routing restrictions

`ref_src_map_valid` (`pco_internal.h:3010-3044`) and `pco_validate_ref_maps`
(`pco_validate.c:362-424`) enforce two hardware port rules beyond bit widths.

- `COEFF`, `SHARED`, `INDEX`, `PIXOUT`, and any indexed register reference
  (`idx0[...]` or `idx1[...]`) are restricted to `{S0, S2, S3}`.
- `SPEC` registers are restricted to `{S1, S2, S4}`.
- `TEMP`, `VTXIN`, `CONST`, `INTERN`, `GLOBAL`, and `SLOT` may map to any of
  `{S0, S1, S2, S3, S4, S5}` within that slot's bank-bit and index-bit ceiling.

Because `S3` accepts `COEFF`, `SHARED`, and indexed common-store operands
(`cfN[idx0]`), a Phase 1 `MBYP` (which reads only `S3`) can load a common-store
word into a temporary register while co-issuing alongside a Phase 0 ALU
instruction reading from unified-store or constant banks. To avoid common-store
and index-port stalls on RogueXE hardware, the grouper allows at most one
common-store (`COEFF`, `SHARED`, or `PIXOUT`) or indexed (`idx0` or `idx1`)
source per instruction group.

## Internal source selectors and result routing

Main ALU groups connect phases and write ports through six internal source
selectors (`pco_isa.py:313-324,722-788`, `pco_map.py:129-166`).

| Selector | Encoding location | Valid sources | Consumer |
| --- | --- | --- | --- |
| `IS0` | Lower source block (2 or 3 bits) | `s0` (`000`), `s3` (`001`), `s4` (`010`), `s5` (`011`), `s1` (`100`), `s2` (`101`) | Drives `FTE` when Phase 0 is not an `INT32_64` opcode (`IMADD32`, `IADD32`, `IMUL32`, `ADD64_32`, `IMADD64`), and feeds `IMADD64` source 3 |
| `IS1` | ISS byte bit 0 | `ft0` (`0`), `fte` (`1`) | Phase 2 `TST` source 0 |
| `IS2` | ISS byte bit 1 | `ft1` (`0`), `fte` (`1`) | Phase 2 `TST` source 1 |
| `IS3` | ISS byte bits 3:2 | `ft0` (`00`), `ft1` (`01`), `fte` (`11`) | Phase 2 `PCK` and `PCK_PROG` source 0 |
| `IS4` | ISS byte bits 5:4 | `ft0` (`00`), `ft1` (`01`), `ft2` (`10`), `fte` (`11`) | Write port `W0` (when `2_mov` is absent) or `MOVC`/`MOVWM` false path |
| `IS5` | ISS byte bits 7:6 | `ft0` (`00`), `ft1` (`01`), `ft2` (`10`), `fte` (`11`) | Write port `W1` (when `2_mov` is absent) or `MOVC` `w1` false path |

When `2_mov` is absent, hardware routes `IS4` to `W0` (enabled by header bit
`w0p`) and `IS5` to `W1` (enabled by header bit `w1p`). Both
`{IS4=ft0, IS5=ft1}` (`O_MBYP2`, `pco_map.py:3175-3176`) and
`{IS4=ft1, IS5=ft0}` (`O_IADD32_ATOMIC`, `pco_map.py:2966-2967`) are valid
dual-result routes.

## Intra-group dependency and execution-control rules

Every instruction packed into one main ALU group shares a single header, which
imposes six invariants.

1. **Matching execution controls.** All instructions in a group share one
   execution condition (`cc`), repeat count (`rpt`), atomicity flag (`atom`),
   and overlap-check flag (`olchk`). Grouping requires `rpt == 1`,
   `atom == false`, and `olchk == false` on every merged instruction plus
   identical `exec_cnd`. Only the last instruction in program order may carry
   `end == true`, which moves to `igrp->hdr.end`.
2. **Disjoint write ports.** A group writes at most two destinations (`W0` and
   `W1`), and they must not target overlapping registers
   (`!pco_refs_are_overlapping_regs(w0, w1)`).
3. **Parallel Phase 0 and Phase 1 independence.** Hardware reads all external
   source slots `S0`–`S5` before committing `W0` and `W1`. To preserve
   sequential semantics and satisfy Mesa's verifier and existing tests
   (`checks/pvr-fir-pco.py:31-33`), Phase 0 and Phase 1 instructions placed in
   one group must have no read-after-write (RAW), write-after-read (WAR), or
   write-after-write (WAW) register overlaps, and neither may read or write
   predicate `P0` or index registers (`IDX0` and `IDX1`).
4. **Intra-group Phase 0 or Phase 1 to Phase 2 (`2_pck`) chaining.** A Phase 2
   `PCK` instruction reads `IS3`.
   - **Dependent chaining.** When `PCK` consumes the register written by Phase
     0 (`FT0`) or Phase 1 (`FT1`), `IS3` routes `FT0` or `FT1` directly into
     `PCK`, producing `FT2`. If `PCK` writes in place
     (`pck.dst == producer.dst`), one write port suffices (`W0 = pck.dst`,
     `IS4 = FT2`). If `PCK` writes a different register and the second write
     port is free (no third live result), both outputs commit in the same group
     (`W0 = pck.dst` via `IS4 = FT2`, `W1 = producer.dst` via `IS5 = FT0` or
     `FT1`), keeping exact physical register state without post-allocation
     liveness analysis.
   - **Independent co-issue.** When `PCK` is independent of Phase 0 (Phase 1 is
     absent so `S3` and `W1` are free, and Phase 0 is not an `INT32_64`
     operation that drives `FTE` in hardware), `PCK`'s source goes into `S3`
     (subject to `ref_src_map_valid` and `3B11I`) and travels along
     `IS0 = s3 -> FTE -> IS3 = fte -> FT2 -> IS4 = ft2 -> W0`, while Phase 0
     writes `FT0 -> IS5 = ft0 -> W1`. Because `INT32_64` Phase 0 operations
     (`IMADD32`, `IADD32`, `IMUL32`, `ADD64_32`, `IMADD64` with
     `main_op = 0b111`) drive `FTE` from the integer unit's high-word or carry
     output and override the `IS0 -> FTE` bypass, `pco_group_instrs` excludes
     them from `S3 -> IS0 -> FTE` co-issue and `pco_validate_ref_maps` rejects
     any `IMADD32` group that sets `IS0` or reads `FTE`.
5. **Lookahead across skipped instructions within one basic block.** Pulling a
   later candidate instruction `C` forward into an earlier group starting at
   `A` across skipped instructions `S_1, ..., S_k` is legal only when four
   conditions hold.
   - No skipped instruction alters control flow, execution mask, predicate
     `P0`, index registers (`IDX0` and `IDX1`), or memory and barrier ordering
     relative to `C`.
   - `C` has no RAW, WAR, or WAW register overlap with any skipped instruction
     `S_i`.
   - `C` does not carry `end == true` while any skipped instruction follows it.
   - All skipped instructions remain in their original relative order after the
     emitted group.
6. **Packet bounds.** Every emitted group must satisfy `total_bytes <= 32`
   (`ROGUE_MAX_INSTR_BYTES`) and `da <= 15`.

## Packed FP16 (`F16SOP`) status on BXM-4-64

BXM-4-64 silicon supports two-lane packed 16-bit floating-point (FP16)
sum-of-products (`F16SOP`) in its USC pipelines. `bxm-4-64.h:172` sets
`.has_usc_f16sop_u8 = true`, and `pco_isa.py:936` reserves `sngl_op = 0b0100`
(`f16sop`) in `F_SNGL_OP`. That hardware unit provides the vendor-rated 128
FP16 operations per clock (64.5 GMAC/s at 1008 MHz).

In pinned Mesa `86c7176d`, the `F16SOP` binary bitfield layout is unimplemented
(`pco_isa.py:1383-1384` marks `# F16SOP / # TODO`), and Imagination's public
PowerVR Instruction Set Reference omits the raw bit encodings. Because
SunstoneOS neither disassembles proprietary compiler binaries nor guesses
undocumented opcodes, the compiler emits no `F16SOP` instructions under this
Mesa pin.

Pinned Mesa `86c7176d` does implement complete encodings for four FP16 paths.

- `O_UNPCK` with `PCO_PCK_FMT_F16F16` and `.rpt = 2` (`pco_map.py:1142-1151`,
  `pco_trans_nir.c:4063-4069`) unpacks two FP16 lanes from one 32-bit register
  into two FP32 temporaries in one Phase 0 instruction.
- `O_PCK` with `PCO_PCK_FMT_F16F16` and `.rpt = 2` (`pco_map.py:1118-1128`,
  `pco_trans_nir.c:4055-4061`) packs two FP32 temporaries into one 32-bit
  `half2` register in one Phase 2 instruction, using round-to-nearest-even when
  `roundzero = false`.
- Dual-issue Phase 0 plus Phase 1 FP32 `FMAD`, `FADD`, and `FMUL`
  (`pco_map.py:864-927`) execute both lanes of a `half2` pair in one
  instruction group (up to 32.3 GMAC/s at 1008 MHz) while keeping memory and
  common-store traffic at 16 bits per element.
- Phase 2 `PCK.F16F16` co-issue with Phase 0 or Phase 1 arithmetic for scalar
  conversions (`rpt = 1`) folds FP32-to-FP16 rounding into the producing
  arithmetic group.

## Register allocation, unified-store banking, and load overlap

Three BXM-4-64 microarchitectural factors govern sustained throughput beyond
instruction-group packing alone.

1. **Unified-store residency and loop-edge phi copies.** BXM-4-64 provides 256
   words per bank across `ROGUE_USC_NUM_UNIFIED_STORE_BANKS = 8` banks
   (`rogue_hw_defs.h:162`, `bxm-4-64.h:201`) and 64 USC task slots. Each
   32-lane task allocates $\lceil R/4 \rceil \cdot 4 + 8$ unified-store words
   per instance out of 896 available words per 32-lane task. Mesa NIR phi
   lowering creates scalar virtual registers (`$v`) surrounded by loop-entry
   `mbyp %a0, $v` and loop-latch `mbyp $v, %ak` copies. Because `$v`'s linear
   live range spans the whole loop, stock PCO register allocation assigns `$v`
   and its inner-loop SSA chain to separate physical temporaries, doubling
   accumulator register pressure, adding two `mbyp` copies per accumulator per
   iteration, and blocking first-step `FMAD` pairing.
   `sdk/mesa/pco-loop-coalesce.patch` aliases qualifying single-block
   loop-carried scalar chains directly onto `$v` when `$v` has exactly one read
   and one write inside the loop and its live range strictly encloses
   `[read, write]`, and fixes `pco_ra_func`'s post-rewrite identity-copy
   deletion so both `mbyp rN, rN` boundaries disappear.
2. **Eight-bank unified-store read conflicts on dual-issue `FMAD` groups.** A
   single-phase `FMAD` (12 bytes) reads three temporaries (`S0`–`S2`) and
   writes one (`W0`), retiring near 1.05 cycles per group on silicon (13.65
   GMAC/s on `checks/pvr-compute-fp32-alu.cl`). A dual-issue `FMAD` (16 bytes)
   reads six temporaries (`S0`–`S5`) and writes two (`W0` and `W1`). Across the
   eight unified-store banks, bank collisions (`rA % 8 == rB % 8`) among
   `S0`–`S5` add 0.38 equivalent groups per conflict (24.61 GMAC/s with zero
   conflicts compared with 19.21 GMAC/s with 0.75 conflicts per dual group).
   `choose_accumulator_reg` in `sdk/mesa/pco-loop-coalesce.patch` tracks up to
   64 frequency-weighted co-issued `FMAD` operand and partner-accumulator peers
   per register-allocation node and picks the minimum-conflict register within
   `[first_avail, first_avail + 7]` without increasing spilling.
3. **Dual-DRC vector-load overlap and post-allocation `wdf` sinking.**
   `sdk/mesa/pco-prefetch.patch` overlaps independent cached compute loads
   across both Data Request Counters (`drc0` and `drc1`), emitting
   `ld drc0`, address ALU, `ld drc1`, `wdf drc0`, and `wdf drc1`
   (Wait-for-Data-Fence). In `mark_load_pairs`, `PCO_OP_COMP` component
   extracts from `first->dest[0]` are tracked in a component-SSA set while
   treating only real hardware uses as consumers, so independent vector loads
   (`ld.2`, `ld.4`, `ld.5`, `ld.16`) overlap across `comp` extracts and pure
   address ALU (`add64_32`, `iadd32`, `imadd32`, `imul32`, `movi32`, `movs1`,
   `shift`, `mbyp`, `vec`), whereas any actual consumer of `first->dest[0]` or
   an extracted component forces serial `wdf drc0` ordering. After pairing
   `wait0` and `wait1`, `sink_wdf_pair` moves both waits together past
   consecutive pure-ALU instructions in the same basic block that write only
   non-indexed temporaries and touch neither `dst0`/`dst1` nor `addr0`/`addr1`,
   hiding global-load latency behind software-pipelined ALU groups.

## Implementation in SunstoneOS

Four patch files under `sdk/mesa/` extend pinned Mesa `86c7176d`.

- `sdk/mesa/pco-prefetch.patch` implements dual-DRC load overlap and
  post-allocation `wdf`-pair sinking for scalar and vector compute loads in
  `pco_schedule.c` while preserving serial `wdf` ordering on dependent loads.
- `sdk/mesa/pco-loop-coalesce.patch` implements loop-carried scalar `vreg`
  accumulator coalescing, post-allocation identity `mbyp` removal, and weighted
  minimum-conflict 8-bank `FMAD` register selection in `pco_ra.c`.
- `sdk/mesa/pco-general-groups.patch` implements the general multi-phase
  grouper in `pco_group_instrs.c` (Phase 0 plus Phase 1 pairing with symmetric
  phase swap across a 16-instruction lookahead window, float-pair priority,
  Phase 2 `PCK` dependent and independent co-issue, and the single
  common-store or indexed source cap).
- `sdk/mesa/pco-fp16.patch` adds 16-bit memory-access packing
  (`nir_lower_mem_access_bit_sizes`), 16-bit float ALU promotion
  (`nir_lower_bit_size`) with IEEE-754 round-to-nearest-even `f2f16`, direct
  folding of packed `half2` transfers to `UNPCK.F16F16` and `PCK.F16F16`
  (`.rpt = 2`), and Vulkan `VK_KHR_16bit_storage` and
  `VK_KHR_shader_float16_int8` (`shaderFloat16`) enablement.

`sdk/mesa/cross.py` applies these patches when building the static AArch64
Vulkan SDK. Host checks `checks/pvr-pco-coissue.py`,
`checks/pvr-pco-fte-invariant.py`, and `checks/pvr-compute-fp16.py` verify the
emitted PCO IR, binary invariants (including `INT32_64` Phase 0 `FTE`/`IS0`
exclusivity across all SDK compute shaders), load-overlap safety, and exact
IEEE-754 binary16 arithmetic.
