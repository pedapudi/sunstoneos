# Loader admission of compiled NPU graphs

**Status.** Implemented in [drivers/npu/nbg_assembly.c](../../drivers/npu/nbg_assembly.c) and board-qualified for neural-network (NN), neural-transpose (NT), activation (ACT), stream-processor (SP) and shader (SH) operations, second-input fields, dynamic-input patches, dynamic-fixed-point 16-bit tensors and unquantized half-precision tensors. Field layouts and mutation evidence are in [npu-command-formats.md](../hardware/npu-command-formats.md). Board containment runs cover descriptor and shader program pointers ([npu-loader-admission.jsonl](../evidence/npu-loader-admission.jsonl) and [npu.jsonl](../evidence/npu.jsonl)).

## Five layers of admission

The OS keeps no allowlist of pre-approved graph hashes. An application submits any compiled Network Binary Graph (NBG) at open or run time, and the loader admits it only when every command stream matches a verified grammar and every patched address resolves inside a buffer the job owns. Hardware Memory Management Unit (MMU) page tables enforce memory containment at execution time.

1. **Container structure and integrity.** [nbg_model.c](../../drivers/npu/nbg_model.c) checks section bounds, overlaps, record strides and tensor metadata. [nbg_checksum.c](../../drivers/npu/nbg_checksum.c) verifies the container CRC-32 and, in directory format (`0x20000`), every listed section CRC-32.
2. **Command grammar.** For every operation, the load-state register stream must match its kind's grammar, write only allowed registers and name every pointer field through a patch record.
3. **Address relocation and geometry.** [nbg_relocate](../../drivers/npu/nbg_relocation.c) relocates each patch into caller-owned device allocations and refuses any reference outside its named source region. The assembler also checks circular-buffer rings, second-input rules, input/output aliasing, shader descriptor extents and tensor types.
4. **Private OS copy.** The OS copies the graph into kernel-owned memory before decoding or checking it, and LOAD assembles directly from that copy. Applications that require cryptographic authentication verify their own digest before registration.
5. **Unmapped low device range.** Any unpatched descriptor pointer word is admitted only when it is below `NBG_ASSEMBLY_LOW_RESERVED` (1 MiB, equal to `A733_NPU_MMU_LOW_RESERVED`). Compiled softmax stream-processor steps place small offsets (`0x4220` to `0x1cee0`) in unpatched output pointer words, which appear to index internal scratch. Both `placed()` in `nbg_assembly.c` and `a733_npu_mmu_build` refuse mappings below 1 MiB, matching the vendor driver. If the hardware ever dereferences such a word as a memory address, the MMU faults immediately (`npu-loader-admission-low-range-host-checks`).

Uninterpreted fields such as stream-processor microcode, shader instructions and uniform constants are documented as Unknown in [npu-command-formats.md](../hardware/npu-command-formats.md). They execute solely within the job's MMU mappings and shared internal SRAM.

## Admitted operation kinds

| Kind | ID | Admitted | Admission rules |
| --- | ---: | --- | --- |
| INIT | 65535 | Yes | Must match the exact expected initialization state bytes before the assembler omits it (cold bootstrap runs separately) |
| NN, NT | 2, 8 | Yes | Observed load-state stream grammar, 192-byte descriptor pointer slots, ring bounds and extended descriptors for a second input or 2×2 depth-to-space (`0x0e4c` bit 12) |
| ACT | 7 | Yes | Same state and patch rules as kind 2, with the activation lookup table supplied through patch source 5 |
| SP | 6 | Yes (`0x20000`) | State begins with `0x08010e5b` (program-memory offset at most 255), followed by 1 to 16 pairs of `0x08010e5c` and `0x08010e5d` instruction words and the 32-byte tail. One command patch targets `0x08010428`. Bit 12 of `0x0e4c` matches second-input presence. Instruction words are uninterpreted |
| SH | 1 | Yes (`0x20000`) | Shader rules S1, S2a and S4 to S9 in [npu-command-formats.md](../hardware/npu-command-formats.md#shader-operations-kind-1). MMU, control, command-fetch and unpinned flush writes are refused. Program bytes are copied into the slot's read-only region at a 256-byte boundary. Streams longer than 524,208 bytes are refused because they cannot share a 524,280-byte fetch segment with a LINK command. Tensor descriptors with width or height at least 65,536 are refused with `NBG_REFUSED_DIMENSION` because hardware shape fields are 16 bits wide. Instruction words and uniform constants are uninterpreted |
| TP, SW | 3, 4 | No | The A733 target reports zero tensor-processor engines, the compiler emits neither kind for it, and kind 4 requests vendor CPU callbacks absent from SunstoneOS |

## Hardware memory containment

Because microcode and shader instructions are opaque, hardware MMU page tables provide the isolation boundary for every job.

- **Active NPU MMU.** The controller verifies `+0x388 == 0x21` (page-descriptor MMU enabled) during bootstrap and CLOSE. Command fetches, descriptors, coefficients, shader programs and tensors all translate through 32-bit device virtual page tables built by [a733_npu_mmu.c](../../drivers/npu/a733_npu_mmu.c) exclusively from registered job buffers. Unmapped entries hold the fault-enabling sentinel `2` ([npu-mmu.md](../npu-mmu.md)).
- **Shared VIP SRAM window.** The 512 KiB internal SRAM routed to the NPU at device address `0x400000`–`0x47ffff` sits outside the RAM page tables. Both the assembler and memory layer refuse any DRAM buffer overlapping that window.

Two board runs on port 3-1 at 852 MHz and 800 mV verified MMU containment with a 1 MiB unmapped DRAM canary buffer ([reference-backsolve-npu.md](../reference-backsolve-npu.md#npu-mmu-exceptions)).

- **Descriptor pointers (`npu-loader-admission-mmu-containment`, `1793601982806302701-49b951b4`).** Five graphs (`sig` input, `tanh` output, `add` first input, `sub` output aimed at the canary, plus `swish` input aimed at page 0 address `0x180`) each faulted with an NPU MMU exception, left the canary CRC unchanged, recovered through cancel and reset, and allowed a subsequent `relu` job to match the simulator.
- **Shader data and program fetch (`1793605718512399089-e43229a0`).** Aiming `floor`'s first tensor descriptor (rule S7) and `sin`'s program address (`0x040a`, source 0) at the unmapped canary raised MMU exceptions with the canary unchanged and clean recovery, followed by four untouched shader graphs (`exp`, `gather`, `resize`, `pad`) matching the simulator byte for byte.

## Dynamic-fixed-point exponent handling

A 16-bit signed dynamic-fixed-point tensor record stores an integer `fixed_position` meaning that real values equal integer codes scaled by $2^{-\text{fixed\_position}}$. Tensors with large magnitudes carry negative exponents, such as `-2` (step size 4) in a 368-frame conformer convolution module. Because hardware descriptors embed their own internal scales and shifts, `fixed_position` is host-side metadata only. The loader admits every signed 32-bit value, verified on hardware across three consecutive jobs matching the simulator byte for byte (`npu-loader-admission-fixed-position-board`).

## Limits

1. **Opaque programs.** Arbitrary non-compiler shader or stream-processor instructions have not been tested against the MMU. Compiled graphs remain trusted at the application's privilege level.
2. **Shared internal SRAM.** Every graph without an external memory pool shares physical access to the 512 KiB VIP SRAM window.
3. **Unresolved linear access extents.** For weights, second inputs and dynamic inputs, the loader checks the relocated base and stated descriptor sizes and does not prove full prefetch bounds.
4. **No cross-slot isolation.** Because NPU translation-cache invalidation between slots is unqualified ([npu-breadth.md](npu-breadth.md)), a job can observe residual VIP SRAM contents from a prior job.
