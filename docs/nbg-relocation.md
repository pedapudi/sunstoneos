# Checked address relocation for compiled NPU models

The native address encoder is **implemented, host-tested, and active on hardware** inside the SunstoneOS neural processing unit (NPU) assembler ([status/npu.md](status/npu.md)). It patches resolved 32-bit device virtual addresses into an offline, caller-owned descriptor or command buffer.

The interface is [nbg_relocation.h](../include/nbg_relocation.h), implemented in [nbg_relocation.c](../drivers/npu/nbg_relocation.c). Each `struct nbg_relocation` supplies already-resolved loader inputs (destination byte offset, source allocation device base and length, source byte offset, referenced access length, and encoding mode). The encoder does not parse serialized network binary graph (NBG) patch records, map memory, or authorize execution.

## Atomic validation and supported encodings

`nbg_relocate(buffer, bytes, patches, count)` writes little-endian 32-bit words at 4-byte-aligned destination offsets inside `buffer` (the CPU buffer pointer itself may be unaligned). Every destination offset in a batch must be distinct, so `count` must satisfy `1 <= count <= bytes / 4` (there is no fixed 4,096-entry limit).

| Encoding enum | Written 32-bit word | Required alignment |
| --- | --- | --- |
| `NBG_ADDRESS_WORD` | Full resolved device address | 1 byte |
| `NBG_ADDRESS_SHIFT6` | Existing bits 31:26 plus address bits 31:6 | 64 bytes |
| `NBG_ADDRESS_FLAGS6` | Aligned address bits 31:6 plus existing bits 5:0 | 64 bytes |
| `NBG_ADDRESS_END_SHIFT6` | Existing bits 31:26 plus exclusive span-end bits 31:6 | End aligned to 64 bytes |

Every entry is validated before any byte of `buffer` is modified, so refusal returns 0 and leaves `buffer` unchanged. Validation enforces all of the following invariants.

- **Device range.** Source base and `source_bytes` are nonzero and fit inside the 32-bit device virtual address space (`<= 2^32`).
- **Access span.** `referenced_bytes` is nonzero and `source_offset + referenced_bytes <= source_bytes`. For `NBG_ADDRESS_END_SHIFT6`, the exclusive end (`source_device + source_offset + referenced_bytes`) may equal the allocation end, must be 64-byte aligned, and must remain strictly below `2^32` so it fits in 32 bits ([nbg-rings.md](nbg-rings.md)).
- **Buffer hygiene.** Destination offsets are 4-byte aligned, in bounds, and pairwise distinct. CPU ranges cannot wrap, and the `patches` metadata array cannot overlap `buffer`.

The caller must keep `buffer` and `patches` stable and exclusively owned during the call. `nbg_relocate` uses no heap memory, cache maintenance, MMIO, locks, or temporary batch array. Device virtual addresses are 32-bit values mapped by the NPU MMU to 40-bit physical addresses ([npu-mmu.md](npu-mmu.md)). Split high-address fields are unsupported.

## SDK reference provenance

The encodings were cross-checked against `viplite-tina/lib/aarch64-none-linux-gnu/v2.0/libNBGlinker.so` (SHA-256 `82f049b0ed0065dd4d443e37eeb1edfcbef24457c9c24e36170d64d5b748ca66`) from the [pinned A733 SDK](https://github.com/ZIFENG278/ai-sdk/tree/fc90006d0f6569da2f6726c2d8395877686f5aca). In that binary, the memory-pool relocation routine begins at ELF virtual address `0xb830` and the internal-SRAM routine begins at `0xb920`.

Isolated Unicorn execution compared `nbg_relocate` byte for byte against those SDK routines on all 241 memory-pool and 215 internal-SRAM relocations in the pinned ShuffleNetV2 model plus 264 constructed edge cases, followed by full-buffer verification in [nbg-loader-trace.md](nbg-loader-trace.md) (all 659 active relocations at two device bases) and 15 isolated HAL ring-packing comparisons in [nbg-rings.md](nbg-rings.md). `libNBGlinker.so` is a research reference only and is never linked into SunstoneOS.

## Build target and evidence

The isolated AArch64 CMake target is `nbg-relocation` in [cmake/npu.cmake](../cmake/npu.cmake). Historical ASan/UBSan test runs and isolated SDK comparison records are archived in [evidence/nbg-relocation.jsonl](evidence/nbg-relocation.jsonl) (viewable via `tools/evidence.py table nbg-relocation`), with raw host evidence under `~/.cache/sunstoneos/evidence/npu-relocation-20261016/`, `~/.cache/sunstoneos/evidence/nbg-loader-20261016/`, and `~/.cache/sunstoneos/evidence/nbg-rings-20261016/`.

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/nbg-relocation.md#L101-L106)
