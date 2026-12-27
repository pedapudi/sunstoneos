# Design: the video encoder service and its cold start

The OS video encoder service drives Video Engine 1 (`VE1`, register base
`0x01c10000`, PCK600 power domain 3) from `PLL_VE1` at 624 MHz with
completion interrupts on `INTID 80`. Physical runs on board port 3-1 verify
cold start, JPEG encoding across sizes from 64 × 64 through 1920 × 1080,
fixed-QP High-profile H.264 streams at 640 × 480, 1280 × 720 and 1920 × 1080,
and switching from H.264 back to JPEG on one boot. See
[video status](../status/video.md) for evidence records and open limits.

The [encoder register definitions](https://github.com/allwinner-zh/media-codec/blob/a912bbe300d522e199001bd903bab22e54eff37b/sunxi-cedarx/SOURCE/vencoder/include/video_enc_reg.h#L52-L56)
give the bit assignments used to interpret the hardware result.

## Purpose and shape

Applications with raw YUV frames (camera pipelines, recorders, thumbnail
generators) encode them into JPEG or H.264 through
[`include/sunstone_video_encode.h`](../../include/sunstone_video_encode.h).
Images link `sunstone-a733-os-video-encode` under `LIBRARIES`, and the shared
video lifecycle core (`apps/os/video-unit.c`) is linked once even when an
image uses both encoder and decoder. One privileged owner task
([`apps/os/video_encode.c`](../../apps/os/video_encode.c)) in the elastic
Cortex-A55 pool (`os_elastic_affinity()`) serializes all register access and
shuts down cleanly on OS stop.

Open and close block until the owner finishes them, while picture encoding
runs through an ordered submission and reap queue for one producer task. The
public interface stays platform-independent, taking pixel format, dimensions,
codec, quality or flags, and caller-acquired memory regions.

The owner maps the application's input region read-only for Input-Output
Memory Management Unit (IOMMU) master 3. For JPEG, it maps the application's
output region read-write so `VE1` writes entropy bytes directly after the
CPU-written header. For H.264, `VE1` writes into a private cached bitstream
ring and the owner copies each finished Annex B access unit into the
application's output region. `INTID 80` wakes the owner at completion, and
close detaches master 3 and gates clocks.

## The cold start of the encoder

At Fast Execution Loader (FEL) entry, `PLL_VE1` is disabled (`0x41205600`),
module clock `CCU+0xa80` is `0`, and critical Memory Bus (MBUS) gate `0x5e4`
bit 1 is closed (`0x5e4 == 0x4`). The encoder cold start mirrors the
[decoder cold start](video-pll.md) on `VE1`'s own registers, derived from
pinned `ccu-sun60iw2.c`, `sun60iw2p1.dtsi` (`ve2`), `cedar_ve.c` and
`pck600_domains.c`.

| Step | Decoder (`VE0`) | Encoder (`VE1`) | Source |
| --- | --- | --- | --- |
| Power domain | Domain 2 | Domain 3 (`VE_ENC`), identical delay row (`0x1f1f1f`, `0x1f1f`, `0x08080808`, `0x0808`, `8`) | `pck600_domains.c` lines 540–560 |
| Supply | `DCDC2`, 800 mV | `DCDC2`, 800 mV (`VDD-VE`) | [video-pll.md](video-pll.md) |
| Critical gates | `0x5c0` bit 0, `0x5e0` bit 14, `0x5e4` bit 18 | `0x5c0` bit 1 (`ve-enc-ahb-gate`), `0x5e0` bit 12 (`ve-mbus-gate`), `0x5e4` bit 1 (`ve-mclk`) | `ccu-sun60iw2.c` lines 617–620, 668–671, 729–732 |
| MBUS clock open | Key `0x40302` ORed into `0x5e4` | Same single key write (opens bits 1, 8, 9 and 18 together) | `ccu_gate.c` lines 213–240 |
| Reset release, bus gate | `0xa8c` bits 18, 2 | `0xa8c` bits 16, 0 | `ccu-sun60iw2.c` lines 987–990, 2099 |
| Module word | `0xa88`, mux 1 = `PLL_VE0` | `0xa80`, mux 1 = `PLL_VE1` | `ccu-sun60iw2.c` lines 965–981 |
| PLL | `0x220`, `N = 78`, `P0 = 3` | `0x240`, `N = 78`, `P0 = 3` (`0x00204d00`) | `ccu-sun60iw2.c` lines 291–333 |
| Cold VCU pulse | `VE+0x804` bits 0 and 4 | `VE+0x804` in encoder window | `cedar_ve.c` lines 388–405, 1836 |
| Identity | Offset `+0xe0`, three versions | Offset `+0x8e0`, `0x0003331000021320` | Shared unit descriptor |
| Interrupt | `INTID 81` (SPI 49) | `INTID 80` (SPI 48) | `sun60iw2p1.dtsi` lines 847–893 |

Startup follows `cedar_ve.c` lines 144–148. It releases reset, configures
`PLL_VE1` with the module gate closed (enable method 2, writing `0x41204d00`,
`0xc1204d00`, `0xe1204d00`, waiting for three consecutive `LOCK` reads plus
20 µs, then writing `0xe9204d00` and confirming `0xf9204d00`), opens the MBUS
and bus gates, and opens the module clock gate last. Close reverses the order
and leaves `PLL_VE1` at `0x01204d00` with domain 3 ON. Opening `0x5e4` bit 1
also sets decoder bit 18 in the same critical-clock key write, and neither
service closes `0x5e4`.

## What the host check covers

[`checks/video-encode-cold.py`](../../checks/video-encode-cold.py) exercises
the encoder binding, clock and PCK lease managers and power-domain owner
against a FEL-initialized register model. It verifies all 11 open writes and
7 close writes in order, zero PCK600 or master-gate writes by the binding,
native read/write allowlists, 4 µs minimum lock-poll spacing, domain-3 and
`PLL_VE1` adoption, clean reopen after close and permanent refusal after lock
failure.

## The clock point: PLL_VE1 at 624 MHz

| Property | Value |
| --- | --- |
| Rate | `PLL_VE1` at 624 MHz (`N = 78`, `P0 = 3`, 1,872 MHz VCO divided by 3), module mux 1, divider 1 |
| Rail | `DCDC2` at 800 mV (shared with `VE0` and verified on port 3-1) |
| Reference | `sun60iw2p1-cpu-vf.dtsi` lines 2142–2189 (624 MHz at 800 mV across every speed bin), `cedar_ve.c` lines 351–366 |
| Board status | Verified on port 3-1 (`1796819447733440205-86e48741` and later runs). `PLL_VE1` locked in 4 reads. |
| Failure handling | Lock timeout fails open with PLL output and module clock closed, and close disables `PLL_VE1`. |

## The service and the interface

[`include/sunstone_video_encode.h`](../../include/sunstone_video_encode.h)
exposes `ss_video_encode_caps`, `ss_video_encode_open_stream` (and `_until`),
`ss_video_encode_submit` (and `_until`), `ss_video_encode_wait`,
`ss_video_encode_reap`, `ss_video_encode_fault` and `ss_video_encode_close`.
One producer task submits and reaps pictures in FIFO order. All pictures in
one open session share one input allocation and one output allocation from
`ss_memory_acquire`, kept live from first submission through close. Each
outstanding picture must use a disjoint output span until reaped, and inputs
must stay immutable until reaped. After a clean close, reap every remaining
result before opening another stream (which may switch between JPEG and
H.264). A hardware fault blocks further opens until reboot.

```c
struct ss_video_encode_stream_config cfg = { .outstanding = 2 };
if (ss_video_encode_open_stream(&cfg) == 1) {
    struct ss_video_encode_job job = {
        .input_base = (uint64_t)(uintptr_t)in_buf, .input_bytes = 640u * 480u * 3u / 2u,
        .output_base = (uint64_t)(uintptr_t)out_buf, .output_bytes = 262144u,
        .format = SS_VIDEO_FORMAT_NV12, .width = 640, .height = 480,
        .quality = 75, .stride = 640, .codec = SS_VIDEO_CODEC_JPEG,
    };
    struct ss_video_encode_done done;
    int result = ss_video_encode_submit(&job);
    if (result == 1) {
        while ((result = ss_video_encode_reap(&done)) == 0) {
            ss_progress();
            ss_video_encode_wait(100000u);
        }
    }
    int closed = ss_video_encode_close();
    if (closed == 1 && result == 1) {
        /* The encoded picture is ready to use. */
    }
}
```

The owner runs on the elastic Cortex-A55 pool (`OS_PRIORITY_VIDEO_ENCODE`)
and arms `INTID 80` before every trigger. The interrupt handler masks
`INTID 80` and records the 24 MHz timestamp without touching `VE1` registers.
The owner then acknowledges status, checks it cleared, reads the bit count and
scans IOMMU master 3 before publishing the answer. Synchronous submit refusals
are stored in a per-producer diagnostic visible via `ss_video_encode_fault`
until the next submit, reap or lifecycle call, while service faults take
precedence.

For JPEG, the owner writes the 623-byte standard Annex K header before
trigger, appends the 2-byte End-of-Image (EOI) marker after completion, and
optionally computes a SHA-256 digest when `SS_VIDEO_ENCODE_HASH` is set. The
register executor pulses `TOP+4` bit 24, checks clean low status before
trigger, requires low-nibble finish `1` and a byte-aligned entropy count
fitting EOI, and writes 128 reciprocal quantization words. No vendor library
executes on the board ([source manifest](../vendor-firmware/jpeg-encode-sources.json)).

## Streaming, deadlines and memory alignment

`ss_video_encode_open_stream` allocates one shared queue slot per declared
outstanding picture, while the owner maintains two private work slots so it
can prepare JPEG picture `n + 1` (cleaning caches and writing its header)
while `VE1` encodes picture `n`, provided their output spans are disjoint.
`done_ticks - submit_ticks` includes time in the queue. `busy_ticks` counts
the owner's preparation and completion work.

Close retires the active picture and cancels the remaining queue. If shutdown
cannot return the buffers to the CPU, reap delivers any published answers
and then returns `SS_VIDEO_ENCODE_RETAINED` for outstanding pictures. Stop
waiting and leave both allocations untouched until reboot.

Calls ending in `_until` take absolute system-counter deadlines in
microseconds (`0` waits for hardware completion or OS shutdown). An expired
queued picture is refused before triggering `VE1`. If `INTID 80` arrives on
time but publication finishes late, `reap` returns `-1` for that picture.
The owner records `VE_STEP_ENCODE_RESULT_LATE` and the stream continues. If hardware misses the deadline, fault close resets
`VE1` before detaching master 3.

`VE1` reads complete 16 × 16 macroblocks. Although plane bases use active
height, input allocations must back the full macroblock-aligned height (for
1920 × 1080 `NV12` at stride 1,920, the 1,088-row macroblock extent ends at
byte 3,118,080, requiring 3,121,152 page-aligned bytes) and input offsets must
be page-aligned. JPEG outputs also require page-aligned offsets and whole-page
sizes up to `max_output_bytes = (UINT32_MAX / 8) & ~4095` (the bit-count cap
of `ENC+0xb8c`). H.264 outputs are CPU-copied from the private ring and need
no output page alignment.

Picture 0 runs the full JPEG register sequence. Each later JPEG picture uses a
fast batch of 8 stores (6 job address/capacity words, output bit offset
`0xb88`, which hardware advances during encoding, and trigger `0xb18`), plus
geometry/format words only when size or format changes and quantization words
only when quality changes. [`checks/video-encode-stream.py`](../../checks/video-encode-stream.py)
verifies full register equivalence, single `DSB SY` batch barriers in AArch64
assembly and rejection of 12 mutants.

## Measured JPEG board performance and quantizer behavior

Port 3-1 runs (`1796819447733440205-86e48741`, `1796820439367476694-a5bd70ae`
and `1796824409619545820-6fd9fb67`) confirmed `PLL_VE1` locking in 4 reads,
compound identity `0x0003331000021320`, zero IOMMU faults and intact buffers.
In-place buffer mapping with range cache maintenance and batched register
writes reduced per-frame owner CPU overhead from 4.16 ms to 69 µs at VGA and
120 µs at 720p (without optional SHA-256).

| Picture size | Pictures/s | Hardware encode | p99 latency (queue of 4) | Owner CPU/picture |
| --- | ---: | ---: | ---: | ---: |
| 640 × 480 (quality 75) | 871 | 1.123 ms | 2.30 ms | 69 µs (6% of encode) |
| 1280 × 720 (quality 75) | 296 | 3.353 ms | 6.76 ms | 120 µs (3.6% of encode) |

Device idle time between back-to-back pictures averaged 25 µs. On textured
frames, Peak Signal-to-Noise Ratio (PSNR) matched standard Annex K rounding
within 0.05 dB (31.22 / 35.15 / 35.13 dB vs 31.23 / 35.17 / 35.15 dB).
Hardware DC coefficient quantization uses part-specific rounding thresholds
measured in `apps/venc-check/host.py` (`DC_THRESHOLD`), with luma `q = 8` at
`3.5625`, `q = 16` at `7.5625`, `q = 32` at `15.625`, and chroma `q = 9` at
`6.5625`, matching smooth VGA captures to 0.17 dB (luma 48.36 dB, chroma
53.27 and 53.30 dB).

## The grid: any size, quality and format

For JPEG, `ss_video_encode_caps` admits dimensions from 1 through 8,192 pixels
per side (up to 64 megapixels), stride at least `width`, four 4:2:0 formats
(`NV12`, `NV21`, `I420` and `YV12`) and quality 10 through 99, refusing
out-of-range parameters at `ENCODE_PARAMS` without clamping them.

[`tools/jpeg-encode-trace.py`](../../tools/jpeg-encode-trace.py) derived
closed-form register rules from the pinned library, checked across 30 valid
pictures, 7 invalid cases and 16 mutants by
[`checks/video-encode-grid.py`](../../checks/video-encode-grid.py).

| Register | Closed-form rule |
| --- | --- |
| `ENCPP+0x00`, `+0x2c` | `ceil(width / 8)` and `ceil(height / 8)`, packed high-to-low in `+0x00` and swapped in `+0x2c` |
| `ENCPP+0x04`, `+0x14` | `ceil(width / 16)` in bits 31:16 (`+0x04`) and low bits (`+0x14`) |
| `ENCPP+0x08` | `0x00020001` plus format code in bits 31:24 (`NV12` `0x00`, `NV21` `0x20`, `I420` `0xc0`, `YV12` `0xd0`) |
| `ENCPP+0x78`, `+0x7c`, `+0x80` | Luma base, chroma base at `stride * height`, third plane at `+stride * height / 4` |
| `ENC+0x04` | `0xc0000000` plus rounded `1024 / q` DC reciprocals (chroma bits 25:16, luma bits 15:0) |
| `ENC+0xbe4` | 128 quantization words (luma then chroma), encoded as `(q >> 1) << 16 | min(65536 / q + 1, 0xffff)` |
| File header | 623-byte Annex K header scaled by `5000 / q` (`q < 50`) or `200 - 2q` (`q >= 50`), clamped to 1–255 |

Port 3-1 (`1796824409619545820-6fd9fb67`) verified all eight grid shapes from
64 × 64 through 1920 × 1080 `I420` q90 (264,760 bytes) and 100 × 50 `NV12` on
stride 112. Numerical output for strides wider than `align16(width)` remains
unmeasured.

## H.264 (stage 3)

### The reference model and what it fixes

[`tools/h264-encode-trace.py`](../../tools/h264-encode-trace.py) traces
`H264EncOpenVer2`, `H264SetParameterVer2`, `H264InitVer2` and
`H264EncEncodeVer2` in Unicorn for fixed QP 26, CAVLC, High profile (100),
30 fps and one reference picture. Because 4:2:0 crops use 2-pixel units and
`h264CheckCapability` requires width > 71 and height > 47, the service admits
even dimensions from 72 × 48 up to 36,864 macroblocks (level 5.2).

[`drivers/video/a733_video_h264_encode.c`](../../drivers/video/a733_video_h264_encode.c)
implements the closed-form executor, verified by
[`checks/video-encode-h264.py`](../../checks/video-encode-h264.py) across 39
valid pictures, 11 rejected sizes and 28 mutants.

| Word or buffer | Rule |
| --- | --- |
| `ENCPP+0x00`, `+0x04`, `+0x08`, `+0x14`, `+0x2c`, `+0x7c`, `+0x80` | Same geometry and format codes as JPEG (`+0x08` sets bit 17 on IDR, clears it on P) |
| `ENC+0x08` | `0x1a`, with `ceil(mb_cols / 48)` in bits 11:10, and bit 8 on P pictures with 16-aligned width > 192 |
| `ENC+0x48`, `+0x4c` | For P pictures with 16-aligned width `a > 192`, pairs `(floor(3a/80), floor(a/160))` and `(floor(a/5), floor(13a/80))`, else `0` |
| `ENC+0x88`, `0x80`, `0x84`, `0x8c` | Bit offset after CPU-written slice header (80 bits IDR, 72 bits P), ring start, ring end and ring bit size |
| `ENC+0xba0`–`0xbc4`, `0xb9c` | Reference and reconstructed luma/chroma (256-byte units), auxiliary pair, line buffers and misc buffer (alternating `k mod 2`, both pair 0 on IDR) |

With `w16 = align16(width)`, `h16 = align16(height)`, `mw = w16 / 16`,
`mh = h16 / 16` and `pitch = align32(w16)`, internal scratch buffer sizes are
computed as follows.

| Buffer | Bytes |
| --- | --- |
| Reconstruction (two) | Luma `((h16 + 71) & ~63) * pitch`, followed by chroma `(((h16 + 127) & ~127) * pitch) / 2` |
| Auxiliary (two) | `(2 * align32(mw) + 32 * ceil(mw / 48)) * ((h16 + 72) / 8)` |
| Line (two) | `8 * w16` |
| Miscellaneous | `500 + 12 * mh` |

### What the device writes into the miscellaneous buffer, and what it does not need

`a733_h264_encode_misc` fills the 512-byte per-row weight table and scaled
running sums matching `h264EncFrame`. Although fixed-QP board runs
(`1796827255391715849-b5022301` and `1796827667786622794-539caec8`) produced
bit-identical bitstreams with or without that table, the executor populates it
to match the traced library.

### The parameter sets: the device codes High profile

`VE1` always emits High-profile `transform_size_8x8_flag` macroblocks
regardless of register configuration. `a733_h264_encode_headers` therefore
writes High-profile (profile 100) Sequence Parameter Set (SPS) and Picture
Parameter Set (PPS) NAL units with level, 8-bit 4:2:0, one reference,
`direct_8x8_inference_flag = 1`, 2-pixel crop offsets and `8x8` transform
enabled. `a733_h264_encode_prefix` writes the start code, NAL header and
initial slice header bits into the bitstream ring before trigger. Every IDR
access unit prepends SPS and PPS ahead of the IDR slice.

### The service

An H.264 stream codes one IDR followed by up to 29 P pictures (or starts a new
IDR whenever `SS_VIDEO_ENCODE_KEY` is set or after an overflowed/late picture).
The first submitted picture fixes the stream's width, height and format for
that open. The owner allocates and maps nine guarded buffers (the cached
bitstream ring, two reconstructions, two auxiliary buffers, two line buffers
and the misc buffer) plus the application's read-only input region on IOMMU
master 3.

The bitstream ring holds one access unit of `h264_picture_bytes` (or output
region capacity when `0`, up to `(UINT32_MAX / 8) & ~4095`), resetting to
offset 0 when remaining contiguous ring space runs low. If a finished access
unit exceeds a job's `output_bytes`, that picture fails with `-1` without
copying while the stream continues cleanly on the next IDR.

### Board results (640 by 480 and 1280 by 720, PLL_VE1 at 624 MHz, 36 pictures each, port 3-1)

| Metric | 640 × 480 (`1796828064590632531-81b03e91`) | 1280 × 720 (`1796828405693091129-3f2a7810`) |
| --- | --- | --- |
| Pictures/s (full sequence) | 628 | 277 |
| Hardware encode time | 1.00 ms | 2.97 ms |
| Submit-to-answer latency | median 1.59 ms, p99 3.18 ms | median 3.61 ms, p99 6.50 ms |
| Owner CPU/picture | median 0.59 ms, first 2.24 ms | median 0.63 ms, first 3.77 ms |
| IDR / P size | 9.7 KB / 4.9 KB | 38.4 KB / 17.5 KB |
| FFmpeg decode and PSNR | All 36 decoded, luma 45.7–47.1 dB, Cb 47.4–49.5, Cr 40.1–49.1 | All 36 decoded, luma 44.2–45.6 dB, Cb >= 47.5, Cr >= 40.2 |

A subsequent 1920 × 1080 High-profile run on port 3-1
(`1798051547635271126-36a00f5c`) delivered 143.3 pictures/s across 36 frames
with minimum luma PSNR 41.69 dB, and run `1798134385447803059-bb266f51`
closed a 36-frame VGA H.264 stream and reopened `VE1` for a bit-exact JPEG on
one boot.

### The fast start of a predicted picture

Consecutive P pictures (the third picture in a group and beyond) differ in 13
registers only (3 input plane addresses, 4 reference/reconstruction addresses,
2 auxiliary addresses and 4 bitstream ring words `0xb80`, `0xb84`, `0xb88`,
`0xb8c`). `a733_h264_encode_fast_pairs` writes those 13 words in one
register-lock batch followed by the header handshake (`0xb20 = 0xf`,
`0xb18 = 0x601`) and trigger.
[`checks/video-encode-h264-fast.py`](../../checks/video-encode-h264-fast.py)
verifies register equality across seven sizes and rejects 8 mutants.

| Metric | Full sequence | Fast start |
| --- | ---: | ---: |
| 640 × 480 pictures/s | 628 | 871 |
| 640 × 480 owner CPU (median) | 589 µs | 104 µs |
| 640 × 480 device idle gap | 591 µs | 147 µs |
| 1280 × 720 pictures/s | 277 | 316 |
| 1280 × 720 owner CPU (median) | 634 µs | 149 µs |
| 1280 × 720 device idle gap | 638 µs | 193 µs |

Port 3-1 runs (`1796829333865379295-f33c688f` and
`1796829691347889894-77fe8b17`) matched the full-sequence bitstreams byte for
byte (186,204 and 672,860 bytes).

### The service's host check

[`checks/video-encode-service.py`](../../checks/video-encode-service.py)
drives the owner task and both executors against modeled registers and
interrupts, covering JPEG encoding, clean close, switching to H.264 on the
same owner, early close with queued results, timeout retention and IOMMU
buffer holds.

## Decoder and encoder in one image

Both services link the shared unit core (`apps/os/video-unit.c`) and coexist
in one image without reference-counting their clocks or domains because every
hardware resource is either disjoint or already serialized.

| Shared resource | Decoder (`VE0`) | Encoder (`VE1`) | Rule |
| --- | --- | --- | --- |
| PLL | `PLL_VE0` (exclusive) | `PLL_VE1` (exclusive) | Separate PLLs, each started and stopped by its owner |
| Power domain | PCK600 domain 2 | PCK600 domain 3 | Separate rows on the power-domain owner |
| `0x5e4` MBUS clock gates | Bit 18 | Bit 1 | One critical-clock key write (`0x40302`) opens both, and neither service closes it |
| Reset and bus gates (`0xa8c`) | Bits 18, 2 | Bits 16, 0 | Disjoint owned bits enforced by write policy |
| Register lock, IOMMU, GIC | Shared | Shared | Serialized by mutex, distinct IOMMU masters (6/7 vs 3) and distinct IRQs (81 vs 80) |
| PCK client, rail token | Distinct client and owner ID | Distinct client and owner ID | Independent leases |

Open work includes encoder shutdown under active load, distinct per-picture
input buffers, strides wider than `align16(width)`, rate control and H.265
encoding.
