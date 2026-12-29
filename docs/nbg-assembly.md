# Native assembly of compiled NPU models

The native C assembler is **implemented, host-tested, and active on hardware** in the SunstoneOS neural processing unit (NPU) runtime ([status/npu.md](status/npu.md)). Given a decoded Vivante network binary graph (NBG) view, it computes buffer sizes, validates operation profiles and circular-buffer spans, relocates device addresses, copies coefficients and dynamic/program payloads, and builds the executable NPU command stream in caller-owned RAM.

The public interface is [nbg_assembly.h](../include/nbg_assembly.h), implemented in [nbg_assembly.c](../drivers/npu/nbg_assembly.c). It builds on [nbg-model.md](nbg-model.md), [nbg-checksum.md](nbg-checksum.md), and [nbg-relocation.md](nbg-relocation.md). Wire-level operation formats are specified in [npu-command-formats.md](hardware/npu-command-formats.md), and containment rules are specified in [npu-loader-admission.md](designs/npu-loader-admission.md).

## Admitted profiles and operation kinds

Every one-call requirements or assembly call verifies the container checksum first (`nbg_checksum_verify`). Both formats require target `0x1000003b`, one core, 192-byte neural descriptors, 64-byte working-pool alignment, internal VIP SRAM between 1 byte and 512 KiB, zero fixed pool and SRAM bases, and zero external AXI SRAM. An initialization operation (`kind 0xffff`, omitted from the emitted command stream after matching its expected bytes and single SRAM patch) must precede one or more graph operations (there is no 1,024-operation cap).

| Property | Fixed-header profile (`0x1001e`) | Directory profile (`0x20000`) |
| --- | --- | --- |
| Feature word | `0x02d00027` | `0x0a` |
| Initialization layer ID | `0xffff` | `0xffffffff` |
| Operation state word 1 | `0x0491e040` | `0x0493e040`, `0x04b3e040` (also used by [linked residual producers](hardware/npu-command-formats.md#load-state-stream)), or `0x04b3f040` (second input) |
| Relocation record bytes | 40 | 28 |
| Admitted operation kinds | NN (2) | NN (2), NT (8), ACT (7), SP (6), SH (1) |

- **Engine operations (NN, NT, ACT, SP).** Share the 192-byte descriptor format and observed pointer patch offsets. Neural-transpose (NT, kind 8) has no coefficients. Activation-table (ACT, kind 7) places an activation table in the weight slot. Stream-processor (SP, kind 6) prepends program writes (`0x08010e5b`, alternating `0x08010e5c` and `0x08010e5d`) to the 32-byte tail.
- **Shader operations (SH, kind 1).** Carry no 192-byte descriptor. Their command stream is validated packet by packet against the register allowlist, uniform bank, and descriptor bounds in [npu-command-formats.md](hardware/npu-command-formats.md#loader-specification-shader-operations), and their binary program comes from `NBG_PPU_INSTR`.
- **Refused operation kinds.** Tensor-processor (TP, kind 3) and software (SW, kind 4) operations are refused.

The general layout interface accepts affine-quantized (`quantization == 2`) UINT8 (format 2), INT8 (format 3), and INT16 (format 5) tensors, dynamic-fixed-point (`quantization == 1`) INT16 tensors, and unquantized FP16 (`quantization == 0`, format 1) tensors. Directory graphs containing only shader and neural-transpose operations also accept unquantized FP32 (format 0) ports. The assembler checks byte extents and packet grammar. It does not interpret shader instructions. Per-channel weight scales live inside the compiled coefficient bytes copied verbatim by the assembler.

## General layout, dynamic allocation, and six-slot wrappers

`nbg_assembly_layout` and `nbg_assemble_layout` impose no fixed tensor-count cap. The caller queries `nbg_assembly_layout_entries(model)` (`NBG_LAYOUT_ENTRIES(inputs, outputs) = NBG_ALLOC_INPUT + inputs + outputs + 1`) and supplies a `buffers` array of that capacity in `struct nbg_assembly_layout`. Buffer slots follow one fixed order.

1. `NBG_ALLOC_NN` (192-byte neural descriptors, or one 4 KiB placeholder page for a shader-only graph).
2. `NBG_ALLOC_COEFF` (coefficients plus 128-byte padding, or empty when a graph has no coefficients).
3. `NBG_ALLOC_POOL` (working pool, or empty when `pool_bytes == 0`).
4. `NBG_ALLOC_COMMAND` (command stream, LINK packets, footer, and END padding).
5. One slot per input tensor in model order (logical bytes rounded up to 64, plus 64).
6. One slot per output tensor in model order (same padding rule).
7. Optional `dynamic` slot (`layout.dynamic == 1`, index `nbg_layout_dynamic_index`), present whenever the graph contains `NBG_DYNA_IO` (patch source 6) or shader programs (`NBG_PPU_INSTR`, copied at 256-byte-aligned `program_offset` for `program_bytes`), padded by 128 bytes. The runtime maps this slot read-only alongside coefficients.

`nbg_assembly_requirements` and `nbg_assemble` remain thin six-slot wrappers restricted to one affine UINT8 input, one affine UINT8 output, and no `dynamic` allocation.

## Command stream sizing, LINK segmentation, and stepwise assembly

The assembler writes the 48-byte command prefix, each operation's state stream, a 56-byte footer using processing-engine event 0 (replacing the SDK's event 4), and `END` (`0x10000000`) pairs across the remaining allocation.

Command allocations are **sized from the graph** (`command_bytes + NBG_COMMAND_TAIL_BYTES` where tail is 64 bytes, minimum `A733_NPU_MIN_COMMAND_BYTES` = 4,096 bytes, rounded up to 4 KiB). When a stream exceeds one hardware fetch window (`A733_NPU_FETCH_BYTES` = 524,280 bytes), the assembler aligns the break to 64 bytes, emits a `LINK` packet (`0x40000000 | (window >> 3)` followed by the target device address), and continues in the next segment ([npu-command-formats.md](hardware/npu-command-formats.md#command-segments)).

Two example models illustrate current graph-sized allocations (legacy SDK captures in [nbg-loader-trace.md](nbg-loader-trace.md) and [nbg-conv-loader.md](nbg-conv-loader.md) had no 4 KiB rounding and preceded graph-sized command fetch).

| Allocation | ShuffleNetV2 payload / allocated | `conv8` payload / allocated |
| --- | ---: | ---: |
| Neural descriptors | 24,000 / 24,576 B | 192 / 4,096 B |
| Coefficients | 892,608 / 892,928 B | 256 / 4,096 B |
| Working pool | 1,092,352 / 1,093,632 B | 0 / 0 B |
| Commands | 3,112 / 4,096 B | 136 / 4,096 B |
| Input tensor | 150,528 / 151,552 B | 192 / 4,096 B |
| Output tensor | 2 / 4,096 B | 72 / 4,096 B |
| **Total allocated** | **2,170,880 B** | **20,480 B** |

For large graphs loaded inside the OS service without long non-yielding pauses ([designs/npu-breadth.md](designs/npu-breadth.md)), `nbg_assembly_begin` and `nbg_assembly_next` assemble a bounded number of operations per call using a `struct nbg_assembly_cursor`. `nbg_assembly_begin` repeats profile and placement checks without rerunning CRC-32 (the runtime's admission digest supersedes it) and writes nothing. Each `nbg_assembly_next` validates and writes up to `operations` descriptors and command states, returning 0 while work remains, 1 on completion (after verifying all patches were consumed and writing the footer), or `-1` on refusal (in which case the caller discards the partial buffers). The caller writes coefficients, `dynamic` bytes, trailing `END` pairs, and zero-filled tensor/pool buffers separately.

`nbg_assembly_refusal(&operation)` reports an advisory, unsynchronized reason for the most recent refusal (`NBG_REFUSED_DIMENSION` when a shader tensor width or height is 65,536 or larger, exceeding the 16-bit hardware field).

## Placement checks and safety boundary

Every nonempty buffer supplied to `nbg_assemble_layout` or `nbg_assembly_begin` must match the planned 4 KiB-rounded size, start on a 4 KiB boundary in both CPU and device address space, have device address at least `NBG_ASSEMBLY_LOW_RESERVED` (1 MiB, keeping unpatched small pointer words unmapped), avoid the VIP SRAM window (`0x400000` to `0x47ffff`), and remain disjoint from all other buffers, the model view, the file bytes, buffer metadata, and output structs. Empty slots must be `{NULL, 0, 0}`.

`nbg_assemble_layout` runs two passes so any refusal, even on the final operation, leaves caller buffers unchanged. Per-operation checks verify ring geometry for first-input, output, and VIP-SRAM second-input rings ([nbg-rings.md](nbg-rings.md)), verify that graph-input byte counts fit the tensor, refuse input/output overlap on second inputs and on non-NN first inputs (NN first input and output may share a ring, as in ShuffleNetV2), and verify that unpatched weight and pointer words stay below `NBG_ASSEMBLY_LOW_RESERVED`.

Assembly does **not** prove complete hardware access extents for linear tensors, weights, or prefetch, and does not map pages or authorize execution. Runtime memory containment comes from per-slot NPU MMU page tables verified on hardware ([designs/npu-loader-admission.md](designs/npu-loader-admission.md)).

## Build target, host checks, and evidence

The isolated AArch64 CMake target is `nbg-assembly` in [cmake/npu.cmake](../cmake/npu.cmake). Active host checks exercising the assembler are [checks/nbg-graph-admission.py](../checks/nbg-graph-admission.py), [checks/nbg-command-link.py](../checks/nbg-command-link.py), and [checks/os-npu-graphs.py](../checks/os-npu-graphs.py). Historical sanitizer, SDK buffer-comparison, and layout-comparison records live in [evidence/nbg-assembly.jsonl](evidence/nbg-assembly.jsonl) (viewable via `tools/evidence.py table nbg-assembly`), with raw local captures under `~/.cache/sunstoneos/evidence/nbg-assembly-20261016/` and `~/.cache/sunstoneos/evidence/nbg-directory-assembly-20261016/`.

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/nbg-assembly.md#L213-L218)
