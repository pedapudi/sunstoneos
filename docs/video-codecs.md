# A733 video and image codecs

SunstoneOS drives the A733 hardware video accelerators natively under
FreeRTOS. The [OS decoder service](video-decode-os.md) runs on Video Engine 0
(`VE0`) for JPEG, H.264 and HEVC decode, and the
[OS encoder service](designs/video-encode.md) runs on Video Engine 1 (`VE1`)
for JPEG and H.264 encode. Applications can link any subset of decoders and
switch codecs by closing and reopening `VE0`. See
[video status](status/video.md) for board results.

Inside the A733, each video engine combines several codec register groups
behind a small number of Input-Output Memory Management Unit (IOMMU) masters.
An IOMMU master identifies a memory-bus requester, and several codec register
groups can share one master. An I/O Virtual Address (IOVA) is the translated
address that requester uses on the memory bus.

## Primary sources establish separate decode and encode resources

A733 User Manual V1.00 (sections 14.1–14.2, pages 637–640, PDF SHA-256
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`, cached at
`~/.cache/sunstoneos/sources/camera-research/A733_User_Manual_V1.00.pdf`)
lists supported codec families and throughput limits without documenting
codec register layouts.

The [Orange Pi Linux device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi),
clock driver and `bsp/drivers/ve/cedar-ve` driver (all pinned at revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`) define the platform resources.

| Resource | Decoder (`VE0`) | Encoder (`VE1`) |
| --- | --- | --- |
| Register base and device-tree span | `0x01c0e000`, `0x3000` bytes | `0x01c10000`, `0x1000` bytes |
| Top-level register offset | `0` | `0x800` |
| Level-high interrupt | SPI 49, Generic Interrupt Controller (GIC) `INTID 81` | SPI 48, GIC `INTID 80` |
| IOMMU masters | 6 and 7 (bank 1 local IDs 0 and 1) | 3 (bank 0 local ID 3) |
| NSI memory-interconnect ports | 7 and 8 | 9 |
| Power-domain symbol | `SUN60IW2_PCK_VE_DEC` (domain 2) | `SUN60IW2_PCK_VE_ENC` (domain 3) |

The secondary `ve1` device-tree node supplies decoder IOMMU master 7 and NSI
port 8 with no separate register window or interrupt. Both decoder masters
stay under one ownership contract. Because the decoder's `0x3000`-byte span
overlaps the encoder window at `0x01c10000`, the decoder allowlist forbids
writes into the encoder range.

The Clock Control Unit (CCU) controls each engine at these offsets. Shared
Advanced High-performance Bus (AHB) and Memory Bus (MBUS) registers require
key masks while preserving unrelated consumers.

| Control | Decoder (`VE0`) | Encoder (`VE1`) |
| --- | --- | --- |
| Module clock | `0xa88` | `0xa80` |
| Divider, source mux, gate | bits 4:0 plus one, bits 26:24, bit 31 | Same fields |
| Bus gate at `0xa8c` | bit 2 | bit 0 |
| Reset at `0xa8c` | bit 18 | bit 16 |
| AHB gate at `0x5c0`, key `0x010000ff` | bit 0 | bit 1 |
| MBUS master gate at `0x5e0`, key `0x41055800` | bit 14 | bit 12 |
| MBUS clock at `0x5e4`, key `0x00040302` | bit 18 | bit 1 |

Decoder clock mux parents (0 to 6) are `PLL_VE1`, `PLL_VE0`, peripheral 800,
600 and 480 MHz, display-engine 3× and `PLL_NPU`. Encoder parents swap
`PLL_VE0` and `PLL_VE1`. `PLL_VE0` (`CCU 0x220`) and `PLL_VE1` (`CCU 0x240`)
are also potential NPU parents, so clock leases coordinate exclusive use.

## The published runtime provides a concrete JPEG register reference

Radxa's [A733/T736 root-filesystem recipe](https://github.com/radxa/allwinner-debian/blob/7f592b79a85cb7b5ef86dabaf2016013b85a8d4d/mk-custome-rootfs.sh)
installs [CedarC `libcedarc-dev_2.0.0_arm64.deb`](https://github.com/radxa/allwinner-debian/blob/7f592b79a85cb7b5ef86dabaf2016013b85a8d4d/packages/arm64/libcedarc/libcedarc-dev_2.0.0_arm64.deb)
(953,940 bytes, SHA-256
`ea2c62123466e233e5f358fffac10499a5ae3886d9fe340532907bba6f2f6d4e`, Debian
metadata version `1.0.7`), unpacked offline with `dpkg-deb -x`.

| Extracted library | SHA-256 | Reference behavior |
| --- | --- | --- |
| `libawmjpeg.so` | `c6c0fff04dcddc633544831430727b445a3f1fe4873c881a16aeaed958513e65` | JPEG parsing, quantization/Huffman SRAM packing, plane layout and trigger |
| `libVE.so` | `3af49a5eb24f6832518a858274fb206d60e490985bff02f5d5be36d053f65be4` | Compound identity, register routing, engine selection |
| `libvideoengine.so` | `abfea1fa75f6a3ca5413d16eb69fcb87692f3e3b6552d83a222a998e909cef82` | Codec selection and frame allocation geometry |

These Linux libraries serve solely as an offline register reference. No vendor
codec library runs on the board under FreeRTOS.

The package routes legacy `mjpeg` decode for three compound hardware
identities (`0x0003332100021321`, `0x0003331000021320` and
`0x0003052000012011`), constructed from the low 20 bits of `VE+0xe0` (high
half) and `VE+0xe4` (low half) when `VE+0xf0` reads `0` or `0x16670040`.
Physical board port 3-1 reports `0x0003331000021320`
([video evidence](evidence/video.jsonl)). In the split register map, decoder
top registers start at offset `0` and legacy JPEG uses the MPEG register block
at `0x100` (distinct from the separate `libawmjpegplus.so` block at `0xe00`).

## The decoder accepts baseline JPEG with two sampling formats

[`include/a733_video_jpeg.h`](../include/a733_video_jpeg.h) parses baseline
8-bit YCbCr 4:2:0 and horizontal 4:2:2 JPEGs with components 1, 2 and 3 in
one interleaved scan. Explicit Huffman and quantization tables are required
(Huffman IDs 0 or 1 matching between Cb and Cr, quantization IDs 0 to 3 where
Cb and Cr tables must match in content at scan start). The parser validates
segment lengths, canonical Huffman codes, symbol ranges, restart markers and a
trailing End-of-Image (EOI) marker, leaving output untouched on refusal.
Progressive JPEG, multi-scan frames, implicit-table MJPEG and Adobe RGB are
refused. Because the parser does not Huffman-decode entropy coefficients,
hardware and IOMMU bounds still protect against malformed bitstreams.

The table builder emits 128 quantization words and 512 little-endian Huffman
static RAM (SRAM) words. Minimum Coded Units (MCUs) are 16 × 16 pixels for
4:2:0 and 16 × 8 for horizontal 4:2:2, supporting up to 16,384 pixels per side
within the 16 MiB input cap.

[`include/a733_video_jpeg_run.h`](../include/a733_video_jpeg_run.h) runs the
hardware executor from zeroed storage with one privileged caller and no
internal allocation. Callers supply disjoint IOVA spans below 4 GiB (16-byte
aligned input up to 16 MiB, 32-byte aligned output planes). Both 4:2:0 and
4:2:2 inputs decode to planar `YU12` (`Y`, `Cb`, `Cr`, with hardware
4:2:2-to-4:2:0 conversion selected per
[JPEG decode data](vendor-firmware/data/jpeg-decode.json)), rounding luma
width and height up to multiples of 32 bytes for hardware buffers.

The executor steps through six stages.

1. Acquire stable ownership of leases, frozen input, both IOMMU masters,
   power, clocks, reset and `INTID 81` without resetting or programming codecs.
2. Parse the JPEG, build SRAM tables and verify compound hardware identity.
3. Call `memory` to map both masters and flush input caches, then select MPEG
   mode 0 with Video Control Unit (VCU), scaling and rotation disabled.
4. Confirm clean status and issue the 659 register writes (restart count,
   sampling, quantization, output addresses, MCU dimensions, Huffman SRAM,
   inclusive input end at `0x134`, planar format preserving `0xec` outside
   mask `0x77`, strides, scan bit offset and scan bit length including EOI).
5. Enable codec interrupts (`0x7c` at `0x114`), set input base (`0x128`) and
   trigger decode with byte write `0x0e` at `0x118`.
6. After `INTID 81`, read status (`0x11c`), reject any error bits before
   accepting bit 0, mask codec interrupts, acknowledge observed status bits
   and invoke the separate `drain` callback before reporting `DONE`.

Every callback runs under monotonic microsecond deadlines. Timeouts, clock
regressions, callback errors or device errors enter a terminal retained
`FAULT`. Neither `DONE` nor `FAULT` authorizes unmapping or releasing leases
until the OS owner finishes drain and shutdown.

## Instruction comparisons verify preparation and programming

An offline Unicorn instruction trace ran the original AArch64 vendor library
parsers and hardware setup (`SetJpegFormat`, `InitJpegHw`, `JpegHwDec`) on a
48 × 32 baseline JPEG and a restart-interval case, matching every quantization
write, Huffman SRAM word, geometry word, pre-trigger register image and
trigger byte while rejecting truncated and malformed headers. Sanitizer host
models verified pending completion, fault retention, unknown identity and
invalid spans. See [video-codecs.jsonl](evidence/video-codecs.jsonl).

[`checks/video-decode-reference.py`](../checks/video-decode-reference.py)
repeats this check against the cached libraries
(`~/.cache/sunstoneos/sources/video-codecs/runtime/usr/lib/aarch64-linux-gnu`)
for the 48 × 32 board fixture and a synthetic horizontal 4:2:2 frame,
verifying SHA-256 hashes, `JpegMallocFrmBuffer`, `GetBufferSize`, all 661
executor writes, `VeReset` across all three identities and register routing
(`checks/video-reference/`). On board port 3-1, a saved 1920 × 1080
horizontal 4:2:2 webcam JPEG also matched software decode within 1 code
([G2D status](status/display-g2d.md#g2d)).

## Full codec support remains required

The table pairs the A733 manual's advertised hardware limits with current
SunstoneOS support.

| Direction and family | Advertised profile or limit | Runtime reference and native status |
| --- | --- | --- |
| JPEG encode | Baseline, 64-megapixel snapshots, 4K at 15 fps, 4:2:0/4:2:2/4:4:4 and grayscale | Public OS encoder for `NV12`, `NV21`, `I420` and `YV12`. Board grid verified from 64 × 64 through 1920 × 1080 at quality 10 to 99. |
| H.264 encode | Baseline/Main/High, level 4.2, up to 4K at 30 fps | Public OS encoder for fixed-QP High-profile streams, board-verified at VGA, 720p and 1080p. Rate control and other profiles remain open. |
| H.265 encode | Main, level 5 Main Tier, 4K at 30 fps | Vendor libraries present. Unsupported in SunstoneOS. |
| MJPEG decode | Up to 16,384 × 16,384, 1080p at 60 fps | Public OS decoder for baseline YCbCr 4:2:0 and horizontal 4:2:2. Board-verified through 1920 × 1080 ([video status](status/video.md)). |
| H.265 decode | Main/Main10, level 5.2, 8,192 × 4,352 at 24 fps | [Sequence API](video-decode-os.md#decode-an-h264-or-hevc-sequence) verified exact Main 8-bit IDR and P output at 640 × 480 and four 2048 × 1080 pictures across three calls reusing both reference slots ([video status](status/video.md)). Main 10 remains unsupported. |
| VP9 decode | Profiles 0/2, level 6.1, 8,192 × 8,192 at 24 fps | `libawvp9HwAL.so`. Unsupported in SunstoneOS. |
| AVS2 decode | 8,192 × 4,608 at 24 fps | `libawavs2.so`. Unsupported in SunstoneOS. |
| H.264 decode | Baseline/Main/High, level 5.1, 4,096 × 2,304 at 30 fps | [Sequence API](video-decode-os.md#decode-an-h264-or-hevc-sequence) verified exact pixels through 1080p Constrained Baseline and 720p High. Parser accepts progressive Baseline and High with CAVLC and one reference through 1920 × 1088 coded. Larger sizes, CABAC and multiple references remain open. |
| H.263, MPEG-4 SP/ASP level 5, XVID, Sorenson decode | 1080p at 60 fps | Vendor libraries present. Per-format native paths open. |
| MPEG-1/2 decode | 1080p at 60 fps | `libawmpeg2.so`. Unsupported in SunstoneOS. |
| VP8 decode | 1080p at 60 fps | `libawvp8.so`. Unsupported in SunstoneOS. |
| AVS/AVS+ decode | 1080p at 60 fps | `libawavs.so`. Unsupported in SunstoneOS. |
| WMV9/VC-1 decode | Simple/Main/Advanced, 1080p at 30 fps | No dedicated library in inspected package. Unsupported in SunstoneOS. |

The manual lists no AV1 hardware block, and software libraries inside CedarC
do not imply hardware acceleration. No external VE firmware blob is loaded by
Linux `cedar-ve` or required by the current decode/encode paths. VCU
scheduling functions in `libvdecVcs.so` still need analysis for codecs that
rely on them.

## Native binding and physical qualification are the next dependencies

The [native binding](video-platform.md) and
[OS decoder service](video-decode-os.md#jpeg-frames-share-one-open-and-reuse-dma-mappings)
provide cold startup, identity verification, guarded IOMMU master 6 and 7
apertures, cache maintenance and fault close, with board evidence covering
single and repeated JPEG opens, 1080p Baseline and 720p High H.264, and
four-picture 2048 × 1080 HEVC.

Remaining work includes sustained live JPEG decoding with varying sizes and
buffer growth, continuous multi-call H.264 and HEVC streams with broader
profiles (CABAC, Main 10, multiple references), hardware fault recovery under
active DMA, and native drivers for the remaining codec families in the table.
