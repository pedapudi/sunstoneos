# A733 video and image codecs

SunstoneOS exposes baseline JPEG decode and JPEG and H.264 encode through
public FreeRTOS application interfaces. The [decoder service](video-decode-os.md)
uses the JPEG parser, hardware-table builder and register executor described
here. It powers the decoder, owns the interrupt and IOMMU mappings, and copies
decoded pixels to application memory after completion. H.264 and HEVC decode
use the same OS owner in separate diagnostic builds. The
[video status](status/video.md) gives the evidence and scope of each board
result.

This document is for engineers implementing FreeRTOS device drivers. A video
engine (VE) contains several codec register groups. An IOMMU master identifies a
memory requester; it does not identify an independently programmable codec.
An I/O virtual address (IOVA) is the address presented by that requester.

## Primary sources establish separate decode and encode resources

The A733 User Manual V1.00, sections 14.1–14.2, pages 637–640, specifies codec
families and limits. It does not describe the codec registers. Its SHA256 is
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`.
The local copy is
`~/.cache/sunstoneos/sources/camera-research/A733_User_Manual_V1.00.pdf`.

The [OrangePi kernel device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi),
clock driver and `bsp/drivers/ve/cedar-ve` platform driver establish the operating
system resources. All references use revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.

| Resource | Decoder | Encoder |
| --- | --- | --- |
| Register base and device-tree span | `0x01c0e000`, `0x3000` bytes | `0x01c10000`, `0x1000` bytes |
| Top-level register offset | `0` | `0x800` |
| Level-high interrupt | SPI 49, GIC INTID 81 | SPI 48, GIC INTID 80 |
| IOMMU masters | 6 and 7, bank 1 local IDs 0 and 1 | 3, bank 0 local ID 3 |
| NSI memory-interconnect ports | 7 and 8 | 9 |
| Power-domain symbol | `SUN60IW2_PCK_VE_DEC` | `SUN60IW2_PCK_VE_ENC` |

The decoder's `ve1` device-tree node supplies master 7 and NSI port 8. It has no
independent register window or interrupt. Both decoder masters must remain under
one ownership contract until the selected profile's use of each master is
established. The advertised decoder span overlaps the encoder window; decoder
ownership does not authorize writes anywhere in that span.

The clock-control unit (CCU) uses the following offsets. Keys are required for
the shared AHB and memory-bus registers. A provider must preserve every unrelated
user while changing these registers.

| Control | Decoder | Encoder |
| --- | --- | --- |
| Module clock | `0xa88` | `0xa80` |
| Divider, source mux, gate | bits 4:0 plus one, bits 26:24, bit 31 | Same fields |
| Bus gate at `0xa8c` | bit 2 | bit 0 |
| Reset at `0xa8c` | bit 18 | bit 16 |
| AHB gate at `0x5c0`, key `0x010000ff` | bit 0 | bit 1 |
| MBUS master gate at `0x5e0`, key `0x41055800` | bit 14 | bit 12 |
| MBUS clock at `0x5e4`, key `0x00040302` | bit 18 | bit 1 |

Decoder clock parents, in mux order, are PLL VE1, PLL VE0, peripheral 800 MHz,
peripheral 600 MHz, peripheral 480 MHz, display-engine 3x, and PLL NPU.
Encoder parents swap the first two entries. PLL VE0 and VE1 control offsets are
`0x220` and `0x240`; NPU also uses these PLLs. The JPEG executor does not program
shared clocks or infer their current rates. The native provider needs a qualified
power/reset sequence and shared-clock ownership before using these fields.

## The published runtime provides a concrete JPEG register reference

Radxa's [A733/T736 root-filesystem recipe](https://github.com/radxa/allwinner-debian/blob/7f592b79a85cb7b5ef86dabaf2016013b85a8d4d/mk-custome-rootfs.sh)
installs the [CedarC development package](https://github.com/radxa/allwinner-debian/blob/7f592b79a85cb7b5ef86dabaf2016013b85a8d4d/packages/arm64/libcedarc/libcedarc-dev_2.0.0_arm64.deb).
The package is 953940 bytes and has SHA256
`ea2c62123466e233e5f358fffac10499a5ae3886d9fe340532907bba6f2f6d4e`.
Its filename says 2.0.0; Debian metadata identifies
`libcedarc-dev-2.0.0-arm64`, version `1.0.7`.
Extraction used `dpkg-deb -x`; package scripts were not executed.

| Extracted library | SHA256 | Reference behavior |
| --- | --- | --- |
| `libawmjpeg.so` | `c6c0fff04dcddc633544831430727b445a3f1fe4873c881a16aeaed958513e65` | JPEG parsing, quantization/Huffman SRAM packing, plane layout and trigger |
| `libVE.so` | `3af49a5eb24f6832518a858274fb206d60e490985bff02f5d5be36d053f65be4` | Compound identity, register routing, engine selection |
| `libvideoengine.so` | `abfea1fa75f6a3ca5413d16eb69fcb87692f3e3b6552d83a222a998e909cef82` | Codec selection and frame allocation geometry |

These Linux libraries provide the JPEG register-format reference. The
FreeRTOS implementation uses native code on the board. Cached binaries
retain their original contents and notices.

The package selects the legacy `mjpeg` decoder for compound identities
`0x0003332100021321`, `0x0003331000021320` and `0x0003052000012011`.
The native executor admits these identities. The opening diagnostic on port 3-1
read `0x0003331000021320`. See the [video evidence](evidence/video.jsonl).
Identity admission requires top register `0xf0` to be zero or
`0x16670040`; the compound identity combines the low 20 bits of `0xe0` and `0xe4`
as high and low 32-bit halves.

For the package's split register map, the decoder context routes top-level
registers to offset zero and MPEG registers to `0x100`. Legacy JPEG uses this
MPEG group. A separate JPEG group exists at `0xe00`, and the package includes
`libawmjpegplus.so`; that layout is not the selected profile. The shipped header's
numeric group labels disagree with the binary's split-map top-level entries.
The routing check executes the binary dispatch with a decoder context and uses
its returned addresses. The decoder0/encoder1 creator flags select encoder top at
`0x800`, so that flag is part of the checked reference setup.

## The decoder accepts baseline JPEG with two sampling formats

[The parser interface](../include/a733_video_jpeg.h) accepts baseline 8-bit
YCbCr 4:2:0 or horizontal 4:2:2 with components 1, 2 and 3 in one interleaved
scan. The file must supply explicit tables. Huffman IDs must be zero or one
and agree between Cb and Cr. Quantization IDs can range from zero to three.
Cb and Cr may use different IDs if all 64 values agree at the start of the scan.
The parser validates segment lengths, canonical Huffman codes,
symbol ranges, scan framing, restart-marker order/count and an exact terminal
end-of-image marker. Unsupported or malformed input leaves output unchanged.

Progressive JPEG, multiple scans, other sampling formats, abbreviated MJPEG
with implicit tables, and Adobe RGB are refused. The caller's input contract is
YCbCr. The parser does not decode entropy-coded coefficients, so accepted marker
framing does not establish a valid coefficient stream or bounded device access.

The table builder emits 128 quantization writes and 512 little-endian Huffman
SRAM words. Frame size and restart accounting use minimum coded units (MCUs)
of 16 by 16 pixels for 4:2:0 and 16 by 8 pixels for horizontal 4:2:2.
The parser and executor accept up to 16,384 pixels per side, subject to
the input and output capacities below.

[The executor interface](../include/a733_video_jpeg_run.h) requires fresh zeroed
storage and a single privileged caller. It performs no allocation. The caller
supplies a CPU input alias and disjoint input, luma and chroma IOVA spans.
Input addresses must be 16-byte aligned; output addresses must be 32-byte
aligned. All spans must fit below 4 GiB, and the input capacity is at most
16 MiB. The complete input file must fit that capacity.

Both inputs produce planar YU12 with luma and separately addressed Cb and Cr
planes. The [CedarC sampling and allocation paths](vendor-firmware/data/jpeg-decode.json)
select hardware conversion for horizontal 4:2:2 on the admitted identities.
Luma stride and row allocation round the width and height up to 32.
Each chroma plane occupies one quarter of the padded luma allocation.
The executor checks minimum span sizes. The provider is responsible for
hardware burst extents and physical alias exclusion.

The controller advances through these operations:

1. Acquire stable ownership of the job, frozen input, both masters, decoder
   registers, power, clocks, reset and interrupt. Before identity admission,
   permit only power/clock prerequisites for identity reads. Do not reset,
   select or program engines, or change translations in acquisition.
2. Parse the file and build tables. Read and admit the compound identity before
   invoking preparation. Unknown identities retain ownership and never prepare
   translations or program the codec.
3. Require the provider to establish cold handoff, independent recovery, both
   masters' translations, full access extents and cache publication. Select the
   MPEG engine with VCU, scaling and rotation disabled.
4. Check engine selection and absence of stale status. Program restart count,
   sampling, quantization, output addresses, MCU size, Huffman SRAM, input end,
   planar format, strides, scan bit offset and scan bit length.
5. Enable codec completion/error interrupts with mask `0x7c` at `0x114`. Encode the
   input base at `0x128` and trigger with a byte write of `0x0e` at `0x118`.
6. Read status at `0x11c` after the OS owner receives INTID 81. Reject error bits
   before accepting completion bit zero.
   Clear the interrupt mask while preserving sampling mode. Acknowledge only
   observed low status bits. Require a separate completion callback to confirm
   stopped producers, completed external transactions, no IOMMU faults and
   invalidated output caches before reporting DONE.

The register program contains 659 writes before polling. The input end at
`0x134` is inclusive. The scan length includes the end-of-image marker, matching
`JpegHwDec`. Shared output-format bits at `0xec` are preserved outside mask
`0x77`. The first profile requires no scaling, rotation or video-control-unit
(VCU) execution.

Every external operation has monotonic deadline checks before and after it.
Unexpected callback results, backward time, timeout and device errors produce a
terminal retained FAULT. Even a trigger that completes after its deadline leaves
ownership retained. DONE allows output consumption under retained ownership;
neither terminal state authorizes reset, unmap, memory reuse or lease release.
The package's unconditional successful return after waiting is not used as
completion evidence.

## Instruction comparisons verify preparation and programming

A host comparison ran original vendor AArch64 library instructions in Unicorn
with bounded memory and explicit service stubs, without emulating the codec
hardware. It executed the package's DQT, DHT, SOF, SOS and DRI parsers,
`SetJpegFormat`, `InitJpegHw` and `JpegHwDec` for a 48-by-32 baseline JPEG and
a constructed restart/table-selection case. Quantization writes, Huffman SRAM
words, geometry, restart settings and, for planar YU12 with 32-byte stride and
row alignment, the complete pre-trigger register image and trigger matched.
Every prefix truncation of the baseline fixture and the selected malformed
metadata cases were refused. The executor's sanitizer model covers success,
pending completion, preparation failure, unknown identity, stale interrupt
status, device error, late trigger, write failure, completion failure,
unexpected read result, backward time and invalid span. Unknown identity never
calls preparation, successful output requires the completion callback, and
failures retain the ownership token. The original malformed-input run cannot
be reconstructed because its script was not archived. Artifacts, hashes and
that limitation are in [the evidence file](evidence/video-codecs.jsonl).

`checks/video-decode-reference.py` repeats the comparison for the 48-by-32
nonconstant fixture that the board decodes (`apps/vdec-check/fixture.py`) and a
synthetic horizontal 4:2:2 frame with separate, identical chroma tables and
one restart interval per MCU row. It executes `JpegMallocFrmBuffer` and
`GetBufferSize` to check the planar allocation for both inputs. The 4:2:2 path
still needs board verification of the output pixels. The check reads
the pinned libraries from
`~/.cache/sunstoneos/sources/video-codecs/runtime/usr/lib/aarch64-linux-gnu`
and checks their SHA-256 values against the table above. It compares the
tables, geometry, restart settings, the complete register image before the
trigger and the trigger byte with the native executor's trace of 661 writes.
It also compares `VeReset` for the three admitted identities and the register
routing; the comparison scripts are in `checks/video-reference/`. The trace supplies the programming reference for the board decode. The
fixture’s independent decoded output supplies the pixel reference.

## Full codec support remains required

The manual's advertised limits define the remaining hardware inventory. The native status column describes the scope implemented and tested in
SunstoneOS.

| Direction and family | Advertised profile or limit | Runtime reference and native status |
| --- | --- | --- |
| JPEG encode | Baseline, 64-megapixel snapshots, 4K at 15 fps; 4:2:0/4:2:2/4:4:4, grayscale | Public OS encoder for NV12, NV21, I420 and YV12. Board test grid spans 64 by 64 through 1920 by 1080, with quality settings from 10 to 99. |
| H.264 encode | Baseline/Main/High, level 4.2, up to 4K at 30 fps | Public OS encoder for fixed-QP High-profile streams, demonstrated at VGA and 720p. Rate control and other profiles remain open. The manual’s level and resolution combination needs clarification. |
| H.265 encode | Main, level 5 Main Tier, 4K at 30 fps | Encoder libraries present. Native unsupported. |
| MJPEG decode | Up to 16384 by 16384, 1080p at 60 fps | The OS accepts baseline YCbCr 4:2:0 and horizontal 4:2:2. [Board evidence](status/video.md) covers sizes through 1920 by 1080. |
| H.265 decode | Main/Main10, level 5.2, 8192 by 4352 at 24 fps | The [sequence API](video-decode-os.md#decode-an-h264-or-hevc-sequence) produced exact 640-by-480 Main 8-bit IDR/P output. The driver accepts other sizes and retains the preceding picture across calls. Board verification remains open for both. Main 10 remains unsupported. |
| VP9 decode | Profiles 0/2, level 6.1, 8192 by 8192 at 24 fps | `libawvp9HwAL.so`. Native unsupported. |
| AVS2 decode | 8192 by 4608 at 24 fps | `libawavs2.so`. Native unsupported. |
| H.264 decode | Baseline/Main/High, level 5.1, 4096 by 2304 at 30 fps | The [sequence API](video-decode-os.md#decode-an-h264-or-hevc-sequence) produced exact 48-by-32 Baseline IDR/P and 640-by-480 IDR/P/P output. The driver also contains wider profiles with host coverage. Full-HD High allocates up to three reference slots plus one destination. The public API accepts the two Baseline geometries. |
| H.263, MPEG-4 SP/ASP level 5, XVID, Sorenson decode | 1080p at 60 fps | MPEG-4 family libraries present. Per-format paths need derivation. |
| MPEG-1/2 decode | 1080p at 60 fps | `libawmpeg2.so`. Native unsupported. |
| VP8 decode | 1080p at 60 fps | `libawvp8.so`. Native unsupported. |
| AVS/AVS+ decode | 1080p at 60 fps | `libawavs.so`. Native unsupported. |
| WMV9/VC-1 decode | Simple/Main/Advanced, 1080p at 30 fps | No dedicated VC-1 library in the inspected package. Native unsupported. |

The manual does not advertise AV1. A generic header enumeration is insufficient
evidence of A733 AV1 hardware support. The package also contains software codec
libraries; their presence does not establish hardware implementation.

The manual describes codec framework software running on the ARM host. No
external firmware file was found in the extracted package, and the inspected
kernel VE path does not call `request_firmware`. The chosen JPEG register path
does not load a firmware image. The VCU scheduling functions in `libvdecVcs.so` still need source analysis to
determine their native requirements.

## Native binding and physical qualification are the next dependencies

The [native binding](video-platform.md) admits the cold hardware state,
checks the compound identity, and coordinates shared clocks, reset and power.
The [OS decoder](video-decode-os.md#jpeg-frames-share-one-open-and-reuse-dma-mappings)
uses guarded apertures for both IOMMU masters, maintains caches and checks idle
status and IOMMU faults before publishing pixels. The tested geometry and
guard checks bound the observed board results. Hardware prefetch and bursts
at larger sizes and under faults still need qualification.

Qualify a wider JPEG stream through the public interface with output
comparison, guards and repeated opens. For H.264 and HEVC, connect the
executors to a public stream API with reference-picture lifetime and abort
handling, then test more than the IDR/P pair on the board. Other codec
families need native parser and register control, memory and firmware
contracts, and board qualification.
