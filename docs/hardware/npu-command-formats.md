# NPU command formats of compiled graphs

**Status.** Implemented in [drivers/npu/nbg_assembly.c](../../drivers/npu/nbg_assembly.c) and board-qualified for operation kinds 1, 2, 6, 7 and 8 ([status/npu.md](../status/npu.md)). Field semantics come from differential compilation, single-field mutations in the SDK simulator and targeted board runs.

This document defines the binary records inside directory-format (`0x20000`) Network Binary Graphs (NBGs) that the SunstoneOS loader parses and validates. The vendor Linux kernel driver submits opaque command buffers built in user space and does not document their fields, so every field below carries an explicit evidence class.

| Class | Basis |
| --- | --- |
| **Confirmed** | Mutating the field with [tools/npu-nbg-mutate.py](../../tools/npu-nbg-mutate.py) and running the repaired binary in the SDK simulator changed the output exactly as predicted |
| **Named** | The compiler's own patch table identifies the field as an address with a destination offset, source region and index |
| **Inferred** | Differential compilation ([tools/npu-graph-variants.py](../../tools/npu-graph-variants.py) or [tools/npu-descriptor-sweep.py](../../tools/npu-descriptor-sweep.py)) changed the field consistently across variants without a mutation check |
| **Unknown** | Observed in compiled graphs without established semantics. The loader admits it uninterpreted and relies on Memory Management Unit (MMU) page tables for confinement |

[tools/npu-graph-build.py](../../tools/npu-graph-build.py) compiles and simulates the graphs listed in [tools/npu-fixtures.json](../../tools/npu-fixtures.json) inside an offline Docker container, writing artifacts under `~/.cache/sunstoneos/build/npu-graph-variants` and verifying every size and SHA-256 digest. Prior open-source references (`etna_viv` `rnndb/state_3d.xml` and Mesa's `etnaviv_ml_nn.c`) describe the older neural-network (NN) descriptor layout only and omit stream-processor (SP) microcode, activation (ACT) tables and shader (SH) instructions.

## Engine operation records (kinds 2, 6, 7 and 8)

Each NN (kind 2), SP (kind 6), ACT (kind 7) and neural-transpose (NT, kind 8) operation pairs a 192-byte descriptor (48 little-endian 32-bit words, where word $n$ sits at byte $4n$) in `NBG_NN` with a load-state stream in `NBG_LOAD_STATES`. The NPU executes the concatenation of these load-state streams. A patch of kind 1 relocates a descriptor word. A patch of kind 0 relocates a load-state stream word (the operand of `0x08010428`, pointing at the descriptor).

### Load-state stream

Every load-state entry pairs a register header word with an operand word.

| Header and operand | Kinds | Class | Meaning |
| --- | --- | --- | --- |
| `0x08010e4c`, operand | 2, 6, 7, 8 | Inferred bits 12 and 21 | A [linked residual group](../vendor-firmware/data/npu-image-schedule.json) uses `0x04b3e040` on its producers and `0x04b3f040` on Add. Bit 21 covers the group's input capacity. Bit 12 selects an extended fetch for a second operand or a depth-to-space shuffle. Also seen `0x0493e040` and the older `0x0491e040`. Other fields remain unresolved |
| `0x08010e5a`, `0x00451440` | 2, 6, 7, 8 | Unknown | Constant across every inspected graph |
| `0x08010428`, operand | 2, 6, 7, 8 | Named | Device address of the 192-byte descriptor (`NN_base + 192 * slot`), preserving low 6 flag bits |
| `0x08010429`, `0` | 2, 6, 7, 8 | Unknown | Zero across every inspected graph |
| `0x08010e5b`, operand | 6 | Inferred | Program-memory start slot (0 to 255), equal to cumulative prior SP instruction count modulo 256 (verified in 2,903 of 2,903 SP ops) |
| `0x08010e5c` / `0x08010e5d` pairs | 6 | Inferred structure, Unknown bits | 1 to 16 64-bit SP instructions (low word then high word). Zeroing all operands aborts the simulator |

### Neural, stream-processor, activation and transpose descriptors

Activation descriptor shape and stride fields follow Mesa's `struct etna_nn_params` and were verified across 35 compiled ReLU shapes and single-field simulator mutations with `tools/npu-descriptor-sweep.py`.

| Word (byte) | Kinds | Class | Meaning |
| --- | --- | --- | --- |
| 5 (20) | 2, 6, 7 | Named | Weight, activation table or constant address (patch source 5, shifted right by 6) |
| 6 (24) | 2, 6, 7, 8 | Named | First input device address |
| 7 (28) | 2, 6, 7, 8 | Named | Output device address |
| 19 (76) | 2, 6, 7, 8 | Named | Output circular-buffer exclusive end (shifted right by 6), or low 26 bits `0x03ffffff` when disabled |
| 21 (84) | 2, 6, 7, 8 | Named | First input circular-buffer exclusive end (shifted right by 6), or `0x03ffffff` when disabled |
| 34 (136) | 2, 6 | Named | Second input device address |
| 35 (140) | 2, 6 | Named | Second input VIP SRAM ring end (shifted right by 6), or `0x03ffffff` when disabled |
| 1, bits 6–18 and 19–31 | 7 (2, 6, 8 Inferred) | **Confirmed** | Input width ($x$) and height ($y$). Shrinking $x$ or $y$ reads border value 0 past the bound |
| 3, bits 6–18 and 19–31 | 7 (2, 6, 8 Inferred) | **Confirmed** | Output width ($x$) and height ($y$). Shrinking leaves trailing columns or rows unwritten |
| 4, bits 0–13 | 7 | **Confirmed** | Output planes (`out_image_z_size`). Setting 1 in a two-plane graph leaves plane 1 unwritten |
| 4, bits 18–24 and 25–31 | 7 | Inferred | Output tile $x$ and $y$ dimensions ($\min(\text{width}, 127)$ by $\min(\text{rows}, \lfloor 320 / \text{tile}_x \rfloor)$ in 16-bit graphs) |
| 8 bits 16–31, 26 bits 16–31 | 7 | **Confirmed** | Output plane stride in bytes (low 16 bits in word 8, high 16 bits in word 26) |
| 15, bit 21 (bit 20 Inferred) | 7 | **Confirmed** | Output (and input) element type bit 2, set for 16-bit elements and clear for 8-bit |
| 15 | 7 | Inferred | Conversion (`0x30200000` half to fixed, `0x30000000` half to half, `0x30380000` fixed to fixed). The table selects the function. |
| 16 bits 0–15 | 7 (2, 6, 8 Inferred) | **Confirmed** | Input row stride in bytes |
| 16 bits 16–31, 26 bits 0–15 | 7 (2, 6, 8 Inferred) | **Confirmed** | Input plane stride in bytes (low 16 bits in word 16, high 16 bits in word 26) |
| 17 bits 0–15 | 7 (2, 6, 8 Inferred) | **Confirmed** | Output row stride in bytes |
| 18, low byte | 2, 6, 8 | Inferred | Row width in elements (for example `0xb0` for 176) |
| 19, bits 26–27 | 7 | Inferred | Set when output byte size is a multiple of 64 (32 of 35 shapes) |
| 2, top nibble | 2, 6, 7, 8 | Inferred | Varies with input fixed-point exponent |
| 27, bit 29 | 6 (add/sub) | **Confirmed** | Set selects subtraction of second input from first. Clear selects addition |
| 29, 30 | 6, 7 | Inferred | IEEE binary32 maximum and minimum clamp bounds of 16-bit fixed-point output |
| Remaining nonzero words | All | Unknown | Shape- or placement-dependent constants admitted uninterpreted. Word 26 is zero for planes under 64 KiB |

### Unpatched pointer words

A descriptor pointer word without a patch (such as the output of an SP softmax step that keeps its intermediate in engine scratch) holds a small offset below 1 MiB. In 92-frame attention softmax chains, word 7 steps by `0x4220` (16,928 bytes) from `0` to `0x1cee0`, and word 8 carries the same step in its upper half.

Because `nbg_assembly.c` (`placed()`) and `a733_npu_mmu_build` never map device addresses below `NBG_ASSEMBLY_LOW_RESERVED` (`0x100000`, 1 MiB), the loader admits any unpatched pointer word strictly below `0x100000`. If the hardware interprets it as internal scratch, no bus access occurs. If it ever issues a bus access, the MMU faults immediately ([npu-loader-admission.md](../designs/npu-loader-admission.md)).

## Second input

An operation with a second input sets bit 12 of `0x0e4c`, patches word 34 (address) and, when the operand resides in on-chip VIP SRAM (source 8), patches word 35 (ring end). Observed second-input sources include graph inputs (source 1), earlier graph outputs reused as intermediates (source 2), external memory pool (source 3), dynamic inputs (source 6, SP ops) and VIP SRAM (source 8).

Across 441 examined layer and single-op records, `nbg_assembly.c` enforces these rules.

| Case | Word 33 | Word 35 (low 26 bits) | Pointer words |
| --- | --- | --- | --- |
| No second input | `0` | Unchecked | Word 34 below `0x100000` |
| Graph input, pool or dynamic input | `0` (batched MatMul) or `1` | `0x03ffffff` (disabled) | Word 34 patched |
| VIP SRAM (source 8) | Ring size in **32-byte units** (Confirmed) | Patched exclusive end (shifted by 6) | Word 34 patched inside `[limit - size, limit)` |

Mutating word 33 to 88 and moving the ring limit to 2,816 bytes (half a 16×176 tensor) wrapped the second half of reads back to `limit - 88 * 32`, confirming the 32-byte ring unit. Words 16 and 32 upper halves never exceed the logical byte count of a graph input (58 of 58 ops). No input ring overlaps an output ring in VIP SRAM for kinds 6, 7 or 8 (534 of 534) or any second input (54 of 54). Kind 2 NN ops may overlap first input and output in place (7 of 535 ops in ShuffleNetV2). For layer normalization, epsilon (`1e-5` to `1e-7`) is fixed inside the compiler and weights/biases travel in the dynamic-input section (source 6).

## Shader operations (kind 1)

**Status.** Grammar and mutation checks pass on the host (55 graphs, 66 shader ops, 31 programs, 49 simulator mutation checks in [tools/npu-shader-probe.py](../../tools/npu-shader-probe.py) and 33 negative cases in [tools/npu-shader-state.py](../../tools/npu-shader-state.py)). Board execution and MMU containment for both tensor-descriptor data reads and program fetches (`0x040a`) passed on port 3-1 (`1793605718512399089-e43229a0`).

For a 2×2 depth-to-space filter, word 28 bit 29 selects the shuffle.
The horizontal and vertical factors are one plus word 25 bits 3–0
and one plus word 36 bits 15–14 respectively, with the high vertical
bits in word 43 clear. Four channels produce one plane of four times
the area. The pinned simulator decodes the factors in `GetNnInst`
(0x158616, 0x1586b2) and computes the address in
`GetDepth2SpaceOutputAddress` (0x16bb92). The loader checks the
expanded pitch separately from the pre-shuffle filter count.

### Operator lowering on target `0x1000003b`

Differential compilation with [tools/npu-shader-variants.py](../../tools/npu-shader-variants.py) maps ONNX operators as follows.

| Compiled operation kind | Operators observed |
| --- | --- |
| Shader (kind 1) | `Exp`, `Sin`, `Floor`, `Reciprocal`, `Pow` (exponents 3, 0.5), `Gather` (constant or input indices, embedding lookup), `Resize` (nearest, bilinear), `Tile`, `TopK`, `ArgMax`, `CumSum`, `LRN`, batched `Einsum`, `Mod`, `OneHot`, `Round`, `ReduceProd`, rank-3 FP32 `Pad`, `ScatterND` (4 shaders), `GatherND` (NT + SH) |
| Activation (kind 7) | `Erf`, erf-form `Gelu`, `Abs`, `Elu`, `LeakyRelu`, `Log`, `Sqrt`, `Softplus`, `HardSwish`, `Pow` (exponent 2) |
| Stream processor (kind 6) | `Neg`, `Clip`, `HardSigmoid`, `Sign`, `Expand`, `ReduceMean`, `ReduceMax`, `ReduceSum` |
| Neural network (kind 2) | Max/average/global pooling, convolutions, NCHW `Pad` |
| Transpose (kind 8) | `Transpose`, `Concat`, `Split`, `Slice`, `SpaceToDepth`, `DepthToSpace` |
| Mixed | Tanh-form `Gelu` (2 ACT, 3 NN, 4 SP) and constant-weight `MatMul` (2 NT, 1 NN) |
| Refused by compiler | `Where` and `GridSample` (export fails), plus `NonMaxSuppression`, `NonZero`, `RoiAlign`, and `Unique` (import fails) |

### Program tables and state-stream grammar (S1 to S9)

A kind-1 operation indexes an 8-byte entry in `NBG_SH` (`program_row`, `param_row = 0`), which indexes an 8-byte `(offset, length)` entry in `NBG_PPU_INSTR_TABLE` into `NBG_PPU_INSTR` (16-byte instructions, 256-byte aligned offsets). Simulator row-swap mutations confirm that the executed program is `program[shader_table[op.index].program_row]`.

`nbg_assembly.c` and [tools/npu-shader-state.py](../../tools/npu-shader-state.py) enforce rules S1, S2a and S4 to S9 (S2 and S3 record observed register order and constants without refusing harmless compiler variations).

| Rule | Enforced requirement |
| --- | --- |
| **S1** | Stream consists of 8-byte-aligned load-state packets (`bits 31:27 == 1`, `bit 26 == 0`, count 1 to 64), stall packets (`0x48000000`, token `0x701`) and trailing pad words rewritten to `0x18000000` |
| **S2a** | Non-uniform writes stay strictly within the 36-register observed shader set (43 operand words), blocking all MMU (`0x0060`–`0x006c`, `0x00e2`–`0x00e5`), command-fetch (`0x00e9`–`0x00ed`, `0x0195`), front-end (`0x0180`–`0x01ff`) and control (`0x0000`–`0x000f`) registers. Flush/sync writes are pinned (`0x0e02 = 0x701`, stall `0x701`, `0x0e03 = 0x24`) |
| **S4** | Uniform bank (`0xd800`–`0xd8ff`) uses 1-to-4-operand packets with no register written twice |
| **S5** | `0x0424` equals instruction count, `0x0425` equals `count - 1`, and `16 * count` equals the program-table byte length |
| **S6** | Exactly one source-0 patch targets `0x040a` (`index = -1`, `source_offset = 0`, `transformed = 0`). All other patches are kind-0 patches on distinct uniform-bank operands |
| **S7** | A patched word starting two consecutive 4-operand uniform packets at a 4-register boundary defines an 8-word tensor descriptor where `plane_stride = row_stride * height`, `height > 0`, `depth > 0`, `width = word2 - (height << 16) <= row_stride`, and both `width` and `height` are strictly below 65,536 (refused with `NBG_REFUSED_DIMENSION` otherwise) |
| **S8** | `source_offset + plane_stride * depth` stays within the named region's byte size |
| **S9** | Shader table row exists with `param_row = 0` and its program lies within `NBG_PPU_INSTR` |

### Key shader state registers and uniform descriptors

| Register / Word | Class | Meaning |
| --- | --- | --- |
| `0x040a` | Confirmed | Program device address (`dynamic_base + program_offset + table_offset`, 256-byte aligned) |
| `0x0424` / `0x0425` | Confirmed | Instruction count and end program counter (`count - 1`) |
| `0x0250` / `0x0253` | Confirmed | Work groups in $x$ minus 1, and elements per thread minus 1 |
| `0x0251`–`0x0258` | Inferred | Remaining work-group dimensions and sizes per axis |
| `0x0403` | Inferred | Temporary register count (2 to 14, and zero fails in simulator) |
| `0x021f`, `0x0240`, `0x0402`, `0x024d` | Unknown, sensitive | Changing them alters simulator output without established semantics |
| `0x0248` (`0xbadabeeb`) + 26 constants | Unknown | Admitted inside S2a. `0x0248` immediately precedes flush (`0x0e03`) and stall, acting as work launch |
| Uniform descriptor words 0, 1, 2, 4 | Confirmed | Word 0 plain 32-bit byte address (patched). Word 1 row stride bytes. Word 2 `(height << 16) + width` mod $2^{32}$ (coordinates clamp at bounds). Word 4 channel stride bytes |
| Uniform descriptor words 3, 5, 6, 7 | Inferred / Unknown | Word 3 element format (bit 12 set when `height > 1`). Word 5 depth (work description controls channels). Word 6 type-dependent constant. Word 7 always 0 |

Two non-descriptor uniform patches occur in compiled ops (`Reciprocal` at `0xd818` word 0 and `TopK` 64 KiB scratch at `0xd81c` word 2 with `transformed = 14`), both using source 6 (dynamic-input row). The scratch form writes through that uniform. For a single zeroed dynamic row used only as scratch, with no separate graph pool, bind the row to the writable pool. Ordinary dynamic inputs and programs remain read-only. All shader patches add `region_base + source_offset` unshifted across sources 0 (program), 1 (input), 2 (output), 3 (pool), 5 (constant-data row), 6 (dynamic-input row) and 8 (VIP SRAM at `0x400000`).

### Long tensors and the 16-bit hardware dimension limit

The compiler packs shader descriptor word 2 as `(height << 16) + width` without masking. When a flattened dimension reaches 65,536 or more, bits carry into the upper half or truncate at 32 bits. The SDK simulator computes using 32-bit sizes and hides the bug, whereas the A733 hardware uses 16-bit shape fields and produces corrupted bytes.

A historical board sweep temporarily disabled S7 to separate flat width from byte size and index-table size. The loader now enforces S7 in every build.

| Position-score graph | Flat width | Total bytes (all heads) | Indices | Board output vs simulator |
| --- | ---: | ---: | ---: | --- |
| 4 heads, 128 rows | 32,640 | 261,120 | 16,384 | Byte-exact |
| 4 heads, 200 rows | 65,400 | 523,200 | 25,600 | Byte-exact |
| 4 heads, 202 rows | 66,458 | 531,664 | 25,856 | 54 bytes differ |
| 1 head, 256 rows | 98,048 | 196,096 | 32,768 | 37 bytes differ |
| 8 heads, 140 rows | 37,380 | 598,080 | 17,920 | Byte-exact |
| 4 heads, 128 rows, 300 keys | 54,656 | 437,248 | 38,400 (153,600 B) | Byte-exact |

Because 1 head at 98,048 elements (196 KiB, below 512 KiB SRAM) fails while 8 heads at 37,380 elements (598 KiB) and 300 keys (153 KiB indices) pass, the hardware failure tracks the 16-bit dimension limit. `nbg_assembly.c` therefore enforces rule S7 strictly and rejects widths or heights of 65,536 or more with `NBG_REFUSED_DIMENSION`. For relative-shift attention, query blocks stay within $\lfloor 65{,}535 / (2T - 1) \rfloor$ rows (64 rows up to $T = 512$).

### Maximum of negative values

Both `Max(a, b)` and `ReduceMax(a)` preserve negative maxima in 16-bit dynamic fixed point on the simulator and on the board (20 jobs matching `-2.35`, `10.20`, `-30.0` and `10.77`, 2026-11-02). No positive score offset is needed before softmax.

### Command segments

The hardware doorbell `+0x3a4` encodes fetch length in 16 bits of 8-byte units, capping one hardware fetch at `A733_NPU_FETCH_BYTES` (524,280 bytes). For streams exceeding one fetch, `nbg_assembly.c` splits operations across 64-byte-aligned segments inside the read-only command allocation using the vendor's two-word LINK command (`0x40000000 | (next_window >> 3)` followed by the next segment's 32-bit device address), padding the gap to the next 64-byte boundary with `END` (`0x10000000, 0`) pairs. Any single operation stream exceeding 524,208 bytes is refused.

[checks/nbg-command-link.py](../../checks/nbg-command-link.py) verifies one-call and stepwise segmentation at reduced limits (192 to 1,100 bytes) across eight compiled graphs. On hardware, two-fetch LINK execution passed for both ReLU (`1797897496365777912-fafaa229`) and Swish-to-multiply (`1797921040770381976-cdcac335`) joined pairs ([status/npu.md](../status/npu.md)).

### Loader specification (shader operations)

1. Admit kind-1 operations purely by structural validation, checksums, grammar rules and hardware MMU confinement (no digest allowlist).
2. Enforce rules S1, S2a and S4 to S9 without refusing harmless register reordering or uninterpreted uniform constants.
3. Resolve the program via `program[shader_table[op.index].program_row]`, writing `dynamic_base + program_offset + table_offset` (256-byte aligned) into `0x040a`.
4. Relocate uniform patches across sources 1, 2, 3, 5, 6 and 8 as unshifted 32-bit sums `region_base + source_offset`. Refuse sources 4, 7 and 9+, negative indices on sources 1, 2, 5 and 6, and indices other than `-1` on sources 3 and 8.
5. Enforce descriptor extent bounds (`offset + extent <= region_bytes`) on tensor descriptors and row bounds on source 6.
6. Rewrite all load-state pad words to `0x18000000` and place streams at 8-byte-aligned command offsets (at most 524,208 bytes per stream).
7. Refuse any graph with a nonempty `NBG_PPU_PARAM` section, nonzero `param_row`, kind-1 patch on a shader op, or source-6 `transformed` value outside `{0, 14}`.

### Limits

- **Shader instructions.** [Mesa’s Etnaviv ISA](../sources.md) describes common arithmetic fields. Image transfers and lane selection follow the [tested shader profiles](../../tools/npu/shader.c). Hardware MMU containment has been verified on port 3-1 for compiler-generated shader data descriptors and program fetches (`1793605718512399089-e43229a0`), while hostile custom shader instructions remain untested.
- **Unmodeled configuration registers.** Simulator-insensitive shader registers classified as Unknown may still affect physical silicon.
- **Unexamined profiles.** Dynamic-shape shader parameter sections, general second-input linear extents and non-`{0, 14}` shader `transformed` flags remain refused until tested fixtures require them.

## Tensor processor (kind 3) and software (kind 4) operations

**Status.** Never emitted for A733 target `0x1000003b` and permanently refused by the loader.

Compiling 36 operators across nine Vivante targets showed that `0x1000003b` and four sibling targets (`0x1000003F`, `0x1000004C`, `0x10000023`, `0x10000036`) emit zero kind-3 or kind-4 operations, lowering all ops to kinds 1, 2, 6 and 8. Older targets (`0x1000000B`, `0x10000016`, `0x1000001D`, `0xA0`) emit kind 3 for transposes, slices and pooling. Both the board feature database and the SDK query report zero tensor-processor engines on `0x1000003b` ([npu-relative-shift.md](../npu-relative-shift.md)), and kind 4 names vendor CPU runtime callbacks absent from SunstoneOS.

## Host verification tools

- `tools/npu-shader-probe.py` rebuilds 49 single-field mutation checks across nine experiment groups (`elementwise`, `gather`, `embedding`, `reciprocal`, `vip-sram`, `program`, `mmu`, `descriptor`, `registers`), passing 49 of 49 in the offline simulator (4.3 GB peak RAM per simulation, 4.6 to 5.2 GB per compile).
- `tools/npu-shader-state.py --check GRAPH...` and `--self-test` validate rules S1 to S9 against compiled graphs and negative mutations.
- [checks/nbg-graph-admission.py](../../checks/nbg-graph-admission.py) tests `drivers/npu/nbg_assembly.c` admission and single-field refusals on all compiled fixtures.
