# Native decoding of compiled NPU containers

The native C decoder is **implemented, host-tested, and active on hardware** in the SunstoneOS neural processing unit (NPU) runtime ([status/npu.md](status/npu.md)). It parses Vivante network binary graph (NBG) containers in format `0x1001e` and the 32-bit-address form of format `0x20000`, publishing a bounded zero-copy view without heap allocation or driver calls.

The public interface is [nbg_model.h](../include/nbg_model.h), implemented in [nbg_model.c](../drivers/npu/nbg_model.c). A borrowed view points directly into caller-owned file bytes so the decoder never copies the model file.

## Structural validation before publishing a view

`nbg_model_open` validates the entire container before writing to `*result`, leaving `*result` unchanged on any refusal and rejecting overlap between `*result` and the input buffer. Input bytes may be unaligned, and all multi-byte little-endian fields are decoded explicitly without relying on out-of-range signed conversions or floating-point arithmetic. Validation runs in linear time in record count plus a fixed pairwise overlap check across the 40 section slots (`NBG_SECTION_COUNT`).

- **Fixed-header format (`0x1001e`).** Requires at least 592 bytes and populates the original 27 section slots. Wide arithmetic guards against 32-bit overflow when checking section offsets and lengths against the supplied buffer size.
- **Directory format (`0x20000`).** Requires a 48-byte header, one 12-byte subheader, and up to 40 unique 44-byte section records with valid entry sizes and zero address and reserved fields ([nbg-directory.md](nbg-directory.md)). The declared total file size must equal the supplied buffer length. Header, subheader, directory, and nonempty payload ranges cannot overlap, and directory order is independent of section ID. Forty-bit-address directory files return `NBG_DECODE_UNSUPPORTED`.

Across both formats, `nbg_model_open` checks magic, version, supported neural and tensor command widths, power-of-two working-pool alignment (directory files omit this field and receive the SDK 64-byte convention), section bounds and overlap, record strides, header counts, offset/length tables (`COEFF_HEADER_TABLE`, `COEFF_TABLE`, `PPU_INSTR_TABLE`, `DYNA_IO_TABLE`, `LOAD_STATES_TABLE`, `ICDT`), tensor dimensions and overflow-safe logical byte sizes, positive finite IEEE binary32 asymmetric scales (stored raw in `scale_bits`), operation state and patch ranges, layer indices, and tensor patch indices.

In `0x20000` files, `NBG_NETWORK_INFO` supplies tensor and layer counts, command widths, core count, and version-specific flags, while `header.operation_count` comes from the validated operation section size so the ambiguous count at network-info byte 80 does not govern reads. Optional scalar sections (`NBG_MEMORY_POOL`, `NBG_VIP_SRAM`, `NBG_AXI_SRAM`) default to zero when absent. Names preserve 64 raw bytes plus a guaranteed NUL byte without checking UTF-8.

Unknown operation kinds, relocation sources, and relocation kinds remain visible as raw values, and undecoded sections (such as debug or customer data) remain accessible as raw byte spans. `nbg_model_open` does **not** verify checksums, target compatibility, or command safety. Callers pair it with the [checksum verifier](nbg-checksum.md) and [native assembler](nbg-assembly.md).

## Immutability contract and accessors

The caller must keep both the input file bytes and the published `struct nbg_model` immutable and alive until all accessor calls and returned `struct nbg_span` slices finish. The decoder performs no locking, cache maintenance, or memory mapping.

Five accessors inspect a published view and return 1 on success or 0 on refusal (leaving output unchanged and rejecting output overlap with the view or file).

- **`nbg_model_section`.** Returns the raw `struct nbg_span` of any of the 40 section slots (absent sections have length zero).
- **`nbg_model_tensor`.** Decodes an input or output tensor (112 bytes in `0x20000`), normalizing the quantization union and separating `logical_bytes` from device allocation padding.
- **`nbg_model_operation`.** Returns the operation kind, descriptor index, layer index, state index, patch range, and two preserved auxiliary words.
- **`nbg_model_patch`.** Decodes a relocation record (40 bytes in `0x1001e`, 28 bytes in 32-bit `0x20000` with absent high-address fields zeroed).
- **`nbg_model_table`.** Resolves an index in one of the six offset/length tables to its bounded payload `struct nbg_span` (zero-length entries return an empty span).

## Build target and evidence

The isolated AArch64 CMake target is `nbg-model` in [cmake/npu.cmake](../cmake/npu.cmake). Host verification runs through [checks/nbg-model.py](../checks/nbg-model.py) and downstream assembler checks ([checks/nbg-graph-admission.py](../checks/nbg-graph-admission.py), [checks/os-npu-graphs.py](../checks/os-npu-graphs.py)). Historical ASan/UBSan test campaigns (635 fixed-header refusals, 512 deterministic mutations, 84 directory refusals, and directory comparison against the SDK reference) are recorded in [evidence/nbg-model.jsonl](evidence/nbg-model.jsonl) (viewable via `tools/evidence.py table nbg-model`), with local artifacts under `~/.cache/sunstoneos/evidence/nbg-model-20261016/` and `~/.cache/sunstoneos/evidence/nbg-directory-native-20261016/`.

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/nbg-model.md#L129-L134)
