# Verify compiled-model integrity before assembly

Native checksum verification is **implemented, host-tested, and active on hardware** in the SunstoneOS neural processing unit (NPU) runtime ([status/npu.md](status/npu.md)). It checks CRC-32/ISO-HDLC integrity for Vivante network binary graph (NBG) format `0x1001e` and the packed 32-bit-address layout of format `0x20000`.

The interface is [nbg_checksum.h](../include/nbg_checksum.h), implemented in [nbg_checksum.c](../drivers/npu/nbg_checksum.c). Verification detects corruption within each format's covered bytes without modifying caller memory. A CRC match does **not** authenticate a model, establish target compatibility, or prove command safety.

## Algorithm and hardware acceleration

Both formats use CRC-32/ISO-HDLC (reflected polynomial `0xedb88320`, initial state `0xffffffff`, final bitwise complement). On AArch64 builds without `NBG_CRC_SOFTWARE`, [nbg_checksum.c](../drivers/npu/nbg_checksum.c) executes Armv8 hardware CRC instructions (`__crc32d` over 8-byte aligned chunks and `__crc32b` for unaligned head and tail bytes). Host builds and software-fallback builds use a 64-byte read-only 4-bit lookup table. Neither path uses heap memory, mutable static state, locks, or device registers.

## Format coverage rules

Coverage differs sharply between the two NBG container versions.

- **Fixed-header format (`0x1001e`).** Requires at least 592 bytes and hashes the entire file while substituting four zero bytes for the stored checksum field at bytes 108 to 111. This rule matches the pinned SDK CRC routine at ELF offset `0x12b70` and two independently published models (provenance pinned in [npu.md](npu.md)). Format `0x10014` is refused.
- **Directory format (`0x20000`).** First calls [nbg_model_open](nbg-model.md) and requires 32-bit addresses, the 48-byte header, a 12-byte subheader at offset 48, and consecutive 44-byte directory records starting at offset 60 ([nbg-directory.md](nbg-directory.md)). It further enforces ascending nonempty payload offsets, zero-filled alignment gaps (excluded from the CRC), and no trailing bytes. In a single pass over declared payloads in 4 KiB chunks, it computes both the primary CRC (treating each checksum-value word in `NBG_SECTION_CHECKSUM` as zero while keeping section-type words) and every listed section CRC. The section-checksum table must be nonempty, name distinct present sections, and exclude itself.

| Published or compiled model | Format | Bytes | Stored and computed CRC | SHA-256 |
| --- | --- | ---: | --- | --- |
| A733 SDK ShuffleNetV2 UINT8 | `0x1001e` | 964,224 | `0xdd476ad1` | `fc0d50bdc863e4dfc74eef6dad9d34655c560e759a2f426979a01c505fa9b95f` |
| TIM-VX conv/ReLU/max-pool FP32 (target `0xba`) | `0x1001e` | 9,152 | `0x48739b09` | `e898680018e90837ec6941c9f0fa5566bde8876ac29a366d9ee53469342cb276` |
| Compiled 8×8 convolution (`conv8`) | `0x20000` | 1,928 | `0xe5e19256` | `db42d815100417f4b8913896462ed031beafae35fb4ee1c28569ac950a9e8fca` |
| Compiled padded two-stage graph (`subsample2`, [npu-two-stage.md](npu-two-stage.md)) | `0x20000` | 2,720 | `0xe864f719` | `6110a0d5a6146cd31473c217060ec2ae875025f25a39fa993476c5912d6a8544` |

In format `0x20000`, header and directory bytes lie **outside checksum coverage**. Modifying the target ID in the header leaves the primary and section CRCs unchanged, so structural decoding, target admission, and trusted model identity must be checked independently.

## API contract

`nbg_checksum_verify(data, bytes, result)` accepts unaligned readable input and a writable `struct nbg_checksum` disjoint from the input span. A stored checksum of zero is compared normally and never disables checking.

- **`NBG_CHECKSUM_MATCH`.** Returns the primary stored and computed CRC pair.
- **`NBG_CHECKSUM_MISMATCH`.** Returns the first failing pair, testing the primary CRC before section CRCs in table order.
- **`NBG_CHECKSUM_INVALID`.** Leaves `*result` unchanged when the container fails header, structure, gap, or checksum-table checks.

`nbg_assembly_layout` and `nbg_assemble_layout` require `NBG_CHECKSUM_MATCH` on every call ([nbg-assembly.md](nbg-assembly.md)). Stepwise loading (`nbg_assembly_begin`) skips the CRC pass only when the runtime already authenticated the file digest at admission.

## Build target and evidence

The isolated AArch64 CMake target is `nbg-checksum` in [cmake/npu.cmake](../cmake/npu.cmake), which links against [nbg_model.c](../drivers/npu/nbg_model.c). Historical ASan/UBSan test campaigns (both published fixed-header models, zero-CRC fixtures, 64 corruption cases, 18 invalid-input cases, directory section corruption, and isolated SDK CRC comparisons) are recorded in [evidence/nbg-checksum.jsonl](evidence/nbg-checksum.jsonl) (viewable via `tools/evidence.py table nbg-checksum`), with local archives under `~/.cache/sunstoneos/evidence/nbg-checksum-20261016/`, `~/.cache/sunstoneos/evidence/nbg-directory-checksum-20261016/`, and `~/.cache/sunstoneos/evidence/npu-two-stage-20261019/`.

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/nbg-checksum.md#L109-L114)
