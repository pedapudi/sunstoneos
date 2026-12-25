# NBG `0x20000` directory container wire format

This document is the **wire-format reference** for the Vivante network binary graph (NBG) `0x20000` directory container produced by the pinned A733 compiler ([npu-compiler.md](npu-compiler.md)). The native decoder ([nbg-model.md](nbg-model.md)), checksum verifier ([nbg-checksum.md](nbg-checksum.md)), and assembler ([nbg-assembly.md](nbg-assembly.md)) implement and enforce this 32-bit-address layout.

## Header, subheader, and 44-byte section records

A packed 32-bit-address `0x20000` container opens with a 48-byte format header, one 12-byte subheader at offset 48, and consecutive 44-byte section directory records starting at offset 60. In the header, bytes 12 to 15 hold the primary CRC-32 checksum, bytes 16 to 23 hold the 64-bit total file length, and bytes 24, 28, and 32 hold the subheader offset, size, and count.

Each 44-byte section record holds a section type, 64-bit file offset, 64-bit byte count, 64-bit address, alignment, entry size, and two reserved words. In the pinned 8×8 convolution fixture (`conv8`, SHA-256 `db42d815100417f4b8913896462ed031beafae35fb4ee1c28569ac950a9e8fca`, 1,928 bytes), all address and reserved fields are zero, only the coefficient section specifies 64-byte alignment, and the thirteen payloads occupy bytes 632 to 1927 with no gaps.

| Section | Type | Offset | Bytes | Entry bytes |
| --- | ---: | ---: | ---: | ---: |
| Network information | 35 | 632 | 220 | 220 |
| Internal SRAM requirement | 38 | 852 | 4 | 4 |
| Section checksums | 40 | 856 | 24 | 8 |
| Input | 1 | 880 | 112 | 112 |
| Output | 2 | 992 | 112 | 112 |
| Layer | 3 | 1104 | 76 | 76 |
| Operations | 4 | 1180 | 64 | 32 |
| Neural descriptor | 7 | 1244 | 192 | 192 |
| Address patches | 10 | 1436 | 140 | 28 |
| Coefficient ranges | 23 | 1576 | 8 | 8 |
| Command-state ranges | 27 | 1584 | 16 | 8 |
| Coefficients | 24 | 1600 | 256 | 1 |
| Command states | 21 | 1856 | 72 | 1 |

## Record layout changes from format `0x1001e`

DWARF type records and reader routines in the pinned SDK inspector `nbinfo` (SHA-256 `5ef6bb4f1590e0d1b9603506574bee09321d6159e32a6b3aaef66148085b2639`, network reader at ELF offset `0x40d82d` and patch reader at `0x40ea8c`) establish four format changes relative to `0x1001e`.

- **Tensor records (112 bytes).** Store an 8-byte quantization union at byte 40 and a 64-byte name at byte 48. Asymmetric quantization stores scale at byte 40 and zero point at byte 44 (in `0x1001e`, fixed-point, scale, and zero-point fields sit separately and the name begins at byte 52).
- **Address patches (28 bytes for 32-bit addresses).** Seven 32-bit words store patch type, destination offset, source type, source index, source offset, transformation flag, and name identifier. A declared 40-bit address width selects a 40-byte patch record, which [nbg-model.md](nbg-model.md) refuses.
- **Network-information flags.** The 32-bit word at `NBG_NETWORK_INFO` byte 92 packs the change-parameter bit (bit 0), two-bit neural width selector (bits 1 to 2), two-bit tensor width selector (bits 3 to 4), and two-bit DMA selector (bits 5 to 6). `conv8` stores `0x0a`, setting both command-width selectors to 1 (192-byte descriptors).
- **Ambiguous `operation_count` field.** Byte 80 of `NBG_NETWORK_INFO` (named `operation_count` in SDK debug symbols) holds 5 in `conv8`, while the operations section holds 2 records (64 bytes) and `nbinfo` reports 2 operations. The native decoder derives `header.operation_count` from the validated operation section size and leaves byte 80 accessible only through raw `NBG_NETWORK_INFO`.

## Payload and section checksums

CRC-32/ISO-HDLC verification rules are implemented in [nbg-checksum.md](nbg-checksum.md). On `conv8`, hashing declared payloads across bytes 632 to 1927 with the three checksum-value words at bytes 860, 868, and 876 treated as zero (keeping section-type words) reproduces the stored primary CRC `0xe5e19256` and all three section CRCs.

| `conv8` payload | Stored and computed CRC |
| --- | --- |
| Neural descriptor | `0x9c9826b8` |
| Coefficients | `0xf326459f` |
| Command states | `0xef85cb7a` |

The padded [two-stage graph](npu-two-stage.md) confirms gap handling. Bytes 2084 to 2111 are zero padding before 64-byte-aligned coefficients, excluding that gap reproduces the stored primary CRC `0xe864f719`, and including it yields `0xa44bd11c`. Because header and directory bytes sit outside CRC coverage, modifying the target ID leaves every CRC unchanged.

Extracted DWARF definitions and inspector reader listings remain archived under `~/.cache/sunstoneos/evidence/nbg-directory-20261016/`.
