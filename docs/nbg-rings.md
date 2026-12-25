# Validate encoded NPU circular-buffer ranges

Circular-buffer (ring) validation in the native assembler is **implemented, host-tested, and active on hardware** ([status/npu.md](status/npu.md)). Before writing caller buffers, [nbg_assembly.c](../drivers/npu/nbg_assembly.c) verifies every encoded circular-buffer span inside 192-byte neural descriptors and encodes exclusive ring ends via `NBG_ADDRESS_END_SHIFT6` in [nbg_relocation.c](../drivers/npu/nbg_relocation.c).

A circular buffer is specified by a byte length and an exclusive end address. Its valid readable and writable byte range is `[end - length, end - 1]`. The exclusive end address itself lies one byte past the buffer.

## Descriptor ring fields and validation rules

The assembler permits descriptor pointer patches only at the observed pointer and ring-end offsets documented in [npu-command-formats.md](hardware/npu-command-formats.md). Full 32-bit tensor pointers use `NBG_ADDRESS_WORD`, while weights and ring ends use 64-byte-shifted encodings.

| Ring role | Size word and unit | Exclusive end word | Disabled sentinel |
| --- | --- | --- | --- |
| Output ring | Word 18 low 26 bits (64-byte units) | Word 19 (`NBG_ADDRESS_END_SHIFT6`) | `0x03ffffff` |
| First-input ring | Word 20 low 26 bits (64-byte units) | Word 21 (`NBG_ADDRESS_END_SHIFT6`) | `0x03ffffff` |
| Second-input ring (VIP SRAM only) | Word 33 low 26 bits (32-byte units) | Word 35 (`NBG_ADDRESS_END_SHIFT6`) | `0x03ffffff` |

For every active (nonzero-length) ring, assembly enforces four invariants.

- **Matched source allocation.** Both the tensor pointer and the ring-end relocation reference the same source allocation (checked by source ID and device base, even during layout planning).
- **Complete span inside source.** `end - length` through `end - 1` fits inside that allocation without underflow or overflow.
- **Tensor pointer inside span.** The tensor start offset satisfies `end - length <= start < end`.
- **Representable exclusive end.** `NBG_ADDRESS_END_SHIFT6` validates the nonempty span and writes `(end >> 6)` while preserving destination bits 31:26. The end may equal the allocation end, must be 64-byte aligned, and must remain strictly below `2^32`.

When a ring size is zero, no end relocation may exist and the low 26 bits of the end word must equal the disabled sentinel `0x03ffffff`. A second input outside VIP SRAM (source 1, 2, 3, or 6) has no ring-end patch, requires word 33 to be 0 or 1, and requires the disabled sentinel in word 35. An absent first input or output (such as a constants-only stream-processor operation) requires an unpatched pointer word below `NBG_ASSEMBLY_LOW_RESERVED` (1 MiB) and a disabled ring.

In the pinned ShuffleNetV2 model, all 105 input rings and 102 output rings fit their declared allocations, while 20 input descriptors and 23 output descriptors use the disabled-ring form.

## SDK HAL packing provenance

Ring field positions and units were cross-checked against `libVIPhal.so` (SHA-256 `3ed5357b26bd6c4fb68fbdc0b21d637227dda711d1fe67b9e28accdc48bb11f2`) from the [pinned A733 SDK](https://github.com/ZIFENG278/ai-sdk/tree/fc90006d0f6569da2f6726c2d8395877686f5aca). Its transpose helper invokes a leaf encoder spanning ELF offsets `0x4620` to `0x497c` that converts a 184-byte parameter struct into a 192-byte descriptor.

Isolated Unicorn execution of `0x4620` to `0x497c` confirmed that the encoder copies tensor pointers from parameter offsets `0x20` and `0x48` and shifts input ring length/end (`0x88`/`0x8c`) and output ring length/end (`0x90`/`0x94`) right by six into words 18 to 21, matching Mesa's ring layout. That HAL encoder also sets bit 1 of word 31, matching the 48 weight-free descriptors in ShuffleNetV2 (whose word 35 is 0), whereas the 77 weight-bearing descriptors clear bit 1 and store `0x07ffffff` in word 35.

## Evidence and containment boundary

Fifteen isolated HAL packing comparisons (across SRAM-like, ordinary, high, and near-limit device addresses), sanitizer refusal suites, and full ShuffleNetV2 submission comparisons are recorded in [evidence/nbg-rings.jsonl](evidence/nbg-rings.jsonl) (viewable via `tools/evidence.py table nbg-rings`), with raw local artifacts under `~/.cache/sunstoneos/evidence/nbg-rings-20261016/`.

Validating encoded ring spans checks descriptor self-consistency and keeps patched ring pointers inside declared allocations, while linear tensor and weight references still check one addressed byte. Hardware containment for all accesses and prefetch relies on per-slot NPU MMU page tables ([designs/npu-loader-admission.md](designs/npu-loader-admission.md)).
