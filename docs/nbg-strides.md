# NPU simulator channel-stride interpretation

This document records **host research evidence** from isolated Unicorn execution of the pinned SDK simulator library `libEmulator.so`. It establishes that the A733 target selects the Vivante revision-9.2 neural descriptor decoder (`cmoNeuralNetV92`) and shows how that decoder packs 32-bit input and output channel strides inside 192-byte neural descriptors. Complete hardware access bounds remain enforced by per-slot NPU MMU page tables ([designs/npu-loader-admission.md](designs/npu-loader-admission.md)) alongside the full descriptor word map in [hardware/npu-command-formats.md](hardware/npu-command-formats.md).

Descriptor words below are zero-based little-endian 32-bit integers. A channel stride is the byte offset between adjacent feature-map channels in device memory.

## Target lookup selects the revision-9.2 decoder

`libEmulator.so` (SHA-256 `2d102725286968ffa4b011dfb7f92ca9f4434a71fd19920beaf4045923bbac6a`) was extracted from `/root/Vivante_IDE/VivanteIDE5.11.0/cmdtools/vsimulator/lib/` inside the stopped compiler container ([npu-compiler.md](npu-compiler.md)). Its feature lookup accepts model `0x9000`, revision `0x9202`, product `0x05090009`, customer `0x08000000`, and target `0x1000003b`, returning the record at ELF virtual address `0x5432e0`. Isolated execution of the version predicates returns true for revision 9.2 and false for revision 9, dispatching descriptor decoding to `cmoNeuralNetV92`.

| Routine in `libEmulator.so` | ELF address | Verification scope |
| --- | --- | --- |
| Feature lookup | `0xc99c6` | Isolated execution against embedded table |
| Revision-9.2 predicate | `0xc9e24` | Isolated execution with returned target record |
| Revision-9 predicate | `0xc9e52` | Isolated execution with returned target record |
| Descriptor decoder | `0x1583e6` | Static inspection plus selected arithmetic blocks |
| Input address calculation (non-SRAM branch) | `0x15985c` | Selected branch with synthetic state, halted before memory helper |
| Output address calculation | `0x16bb66` | Isolated execution with synthetic state |

## Split 32-bit channel-stride fields

The arithmetic block at `0x1591ee` to `0x15921a` concatenates two 16-bit halves directly without multiplying by row stride (the older revision-9 decoder multiplied them, which overestimated channel spacing on A733 descriptors).

| Stride value | Low 16 bits | High 16 bits |
| --- | --- | --- |
| Input channel stride | Word 16, bits 16 to 31 | Word 26, bits 0 to 15 |
| Output channel stride | Word 8, bits 16 to 31 | Word 26, bits 16 to 31 |

Low row-stride fields sit in word 16 bits 0 to 15 (input) and word 17 bits 0 to 15 (output). Extended row-stride bits exist in the format and were not exercised by this check.

- **Compiled `conv8` descriptor.** Input row and channel strides are 8 and 64 bytes. Output row and channel strides are 6 and 36 bytes. On synthetic byte-element non-interleaved state, the exercised input leaf computes `base + channel * channel_stride + row * row_stride + column`, reaching offset 191 at the final input coordinate.
- **First ShuffleNetV2 descriptor.** Input row and channel strides are 224 and 50,176 bytes. Output row and channel strides are 112 and 12,544 bytes.

## Limits and archived evidence

Because the exercised non-SRAM input branch was selected synthetically (its feature bit is zero in the returned target record), these expressions do not establish complete hardware accesses across SRAM routing, pooling, transpose operations, coefficient streams, burst alignment, prefetch, or circular-buffer wrapping.

No active host check re-runs the Unicorn comparison. The one-time verification results, disassembly, and passing comparison (`stride-check-corrected/comparison.json`) are archived under `~/.cache/sunstoneos/evidence/nbg-access-research-20261016/` and summarized in [evidence/nbg-strides.jsonl](evidence/nbg-strides.jsonl) (viewable via `tools/evidence.py table nbg-strides`).
