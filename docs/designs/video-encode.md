# Design: the video encoder service and its cold start

The OS encoder service uses PLL_VE1 at 624 MHz and receives completion on
INTID 80. Board runs cover cold start, JPEG encoding and H.264 streams at
640 by 480 and 1280 by 720. The [video status](../status/video.md) identifies
the evidence and its scope.

## Purpose and shape

Any application that holds raw pictures and needs compressed ones uses the encoder: a camera pipeline that sends
frames over a network, a recorder, a thumbnail generator. The encoder is a device class like the decoder
([video-decode-os.md](../video-decode-os.md)): an image links the encoder service when its application lists `sunstone-a733-os-video-encode` in `LIBRARIES` (`apps/os/os-services.h`), the service starts on the application's first open, one device owner (`apps/os/device-owner.h`: one OS task and a call queue, whose stop closes the encoder)
makes every register access, and the application calls a class interface. What the encoder and the decoder service share (the fault and the phase, the leases, the wait for the domain's row, the binding's close) is `apps/os/video-unit.c`. Open and close are calls that block until the owner has run them; the pictures are a queue that the owner works between calls. The interface names no application and no
platform. It takes a picture format, dimensions, a codec and its parameters, and buffers that the application owns; the
per-part facts (register values, supported sizes and formats) stay behind it in the encoder binding, and the board
description supplies the clock and the interrupt. A second encoder part would add a binding and a description entry,
not a change to the interface.

The owner maps the application's input region read-only for IOMMU master 3.
For JPEG the owner maps the output region with read and write access, and
the encoder writes entropy data into it directly. H.264 writes into the
owner's bitstream ring and the owner copies each access unit to the
application's output region. Closing the service retires the device and
detaches its mappings. INTID 80 wakes the owner to acknowledge completion.

## The cold start of the encoder

The board leaves the encoder dark at FEL entry: PLL_VE1 is disabled at `0x41205600`, the module word `+0xa80` is 0, and
the critical MBUS clock `0x5e4` bit 1 is closed (`0x5e4` reads `0x4`). The encoder's cold start is the decoder's
([video-pll.md](video-pll.md)) on the encoder's own registers. Every register and bit comes from the pinned vendor
sources: the clock tree `ccu-sun60iw2.c`, the device tree `sun60iw2p1.dtsi` (ve2 node), the VE driver `cedar_ve.c`,
and the PCK600 domain driver `pck600_domains.c`.

| Step | Decoder | Encoder | Source |
| --- | --- | --- | --- |
| Power domain | 2 | 3, VE_ENC; same delay row (`0x1f1f1f`, `0x1f1f`, `0x08080808`, `0x0808`, `8`) | `pck600_domains.c` 540-560; the power-domain check compares the rows |
| Supply | DCDC2, 800 mV | DCDC2, 800 mV (VDD-VE) | [video-pll.md](video-pll.md), supply |
| Critical gates | `0x5c0` bit 0, `0x5e0` bit 14, `0x5e4` bit 18 | `0x5c0` bit 1 (`ve-enc-ahb-gate`), `0x5e0` bit 12 (`ve-mbus-gate`), `0x5e4` bit 1 (`ve-mclk`) | `ccu-sun60iw2.c` 617-620, 668-671, 729-732 |
| MBUS clock open | key value `0x40302` ORed into `0x5e4` | the same write: it sets bits 1, 8, 9 and 18 together | `ccu_gate.c` 213-240 |
| Reset release, bus gate | `0xa8c` bits 18, 2 | `0xa8c` bits 16, 0 | `ccu-sun60iw2.c` 987-990, 2099 |
| Module word | `0xa88`, mux 1 = PLL_VE0 | `0xa80`, mux 1 = PLL_VE1 | `ccu-sun60iw2.c` 965-981 |
| PLL | `0x220`, N=78, P0=3 | `0x240`, N=78, P0=3: the same word `0x00204d00` | `ccu-sun60iw2.c` 291-333: identical fields and limits |
| Pulse | `VE+0x804` bits 0 and 4 | `VE+0x804` in the encoder window | `cedar_ve.c` 388-405, 1836 (`ve_top_reg_offset` 0x800) |
| Identity | window `+0xe0`, three versions | window `+0x8e0`, `0x0003331000021320` | existing descriptor |
| Interrupt | INTID 81 (SPI 49) | INTID 80 (SPI 48) | `sun60iw2p1.dtsi` 847-893 |

The order is the vendor's (`cedar_ve.c` 144-148): reset released, rate set with the module clock closed, MBUS gate, bus
gate, module clock last. The PLL table is the manual's enable method 2 with the kernel's lock wait, as the decoder's. At
the FEL word the LDO is already on, so the table writes `0x41204d00`, `0xc1204d00`, `0xe1204d00`, waits for three LOCK
reads, then writes `0xe9204d00` and reads `0xf9204d00`. The close runs in the reverse order and leaves `0x01204d00`.

One difference matters for ownership. Opening `0x5e4` bit 1 also sets bit 18, the decoder's gate, because the key value
is one write. The encoder's open therefore leaves the decoder's MBUS clock open, as the decoder's open leaves the
encoder's. Both are critical clocks in the vendor tree.

What no source states, and the board must show: how the encoder's `VE+0x804` pulse bits read back (the decoder's read
zero), and whether the encoder has an autonomous power word like the decoder's `0x1b10`. The cold start checks neither;
the record keeps the words read.

## What the host check covers

`checks/video-encode-cold.py` runs the actual binding, the clock and PCK managers and the power-domain owner against a
register model that starts from the FEL words. It asserts the 11 open writes and 7 close writes above in order, that the
binding writes no PCK600 word and no master gate, that every read passes the native read allowlist and every CCU write
the native write rule, and that the lock wait spaces its reads at least 4 microseconds apart. It also covers domain 3
adopted ON, PLL_VE1 adopted or left enabled, refusals before any write, a PLL that never locks closed by the fault close,
and 21 mutants.

## The clock point: PLL_VE1 at 624 MHz

| | |
| --- | --- |
| Rate | PLL_VE1 at 624 MHz: N=78, P0=3, a 1,872 MHz oscillator divided by 3; the encoder module at mux 1, divider 1 |
| Rail | DCDC2 at 800 mV, which the decoder run already used at this rate on PLL_VE0 |
| Source | `sun60iw2p1-cpu-vf.dtsi` 2142-2189 (VE table, 624 MHz at 800 mV, every bin); `cedar_ve.c` 351-366; the ve2 node gives the encoder PLL_VE1 as its parent |
| Why it is new | PLL_VE1 has never been enabled on a board; the factors are the qualified PLL_VE0 ones on a PLL with an identical register layout |
| Time budget | the reset takes 16.68 s; open about 1 ms of register work after the supply verification (at most 105 ms from provider start); PLL lock wait at most 420 us; one encode bounded at 100 ms; close under 1 ms; the run ends in about 22 s, as the decoder run did |
| Failure handling | a PLL that does not lock fails the open with the PLL enabled and the output closed; the close then disables it. No module clock opens before LOCK and the output gate |

## The service and the interface

The declarations in `include/sunstone_video_encode.h` cover capability
queries, opening and closing the service, and submitting and reaping queued
pictures. `ss_video_encode_picture` submits and reaps a single picture.
Each job supplies a codec, format, dimensions and input and output spans.
The JPEG executor admits the dimensions and formats listed by
`ss_video_encode_caps`. The H.264 executor fixes its dimensions and format
when it allocates reconstruction buffers for the first admitted picture.

Images that use the service link `sunstone-a733-os-video-encode`. The owner
runs at priority 3 on core 5. An image that also uses the decoder links
the shared video unit core once.

The owner arms INTID 80 before it triggers the encode. The handler masks
the line and publishes the interrupt timestamp. The owner acknowledges
the device status, checks that it cleared, reads the bit count and checks
the IOMMU fault status before publishing the picture. A synchronous
submit refusal is recorded by the submitting task. The owner writes the
service's own fault fields.

For JPEG the owner writes the 623-byte header before it starts the device
and appends the end-of-image marker after completion. The caller can
request a SHA-256 digest of the file.

The JPEG register executor selects the encoder in the shared TOP block and
pulses bit 24 of TOP+4. Before triggering, it clears observed stale status
and requires clean low status bits. Completion requires a fresh low nibble
of 1 and a nonempty, byte-aligned entropy stream with room for the end
marker. The CPU supplies the header and 128 reciprocal quantization words.
The device writes the entropy stream through IOMMU master 3. The
[reference manifest](../vendor-firmware/jpeg-encode-sources.json) pins the
effective A733 libraries used for the host instruction trace. No vendor
library executes in the OS.

## Board stages

Stage 1 is one run of the `venc-check` image (`-DSUNSTONE_APPLICATION=venc-check`) on a board. The application generates the picture of `apps/venc-check/frame.h`, opens, encodes,
closes and returns the record and the file. `apps/venc-check/host.py` decodes the result, decodes the file with ffmpeg and
reports PSNR per plane against the source and against the quiesced prediction of the file's own quantiser tables.

**Expected quality.** The tables are the standard Annex K tables scaled for quality 75 (scale 50 percent). The host
simulates the standard pipeline on the source with those tables (8-by-8 DCT, quantise, dequantise, inverse DCT) and predicts
the PSNR per plane. The synthetic picture is smooth with a few steps, so the quantiser costs little: the prediction is
48.5 dB for luma and 54.1 dB for each chroma plane. A measured value
within 0.75 dB of the prediction passes. The same simulation against ffmpeg's own JPEG encoder differed from its round trip by
0.1 to 0.3 dB, which is the rounding spread the tolerance covers.

**Time budget.** Terms from [the runner's measurements](../board-runner.md#time-budget-in-the-hypothesis): reset 16.68 s worst,
rails 15.9 s, DRAM 17.4 s, prepare 1.6 s, launch with a 1.2 MB OS image about 5 s and no input upload, restore of rails 13 s. The
image's own work: the CPU clock wait at most 2 s, supply verification at most 105 ms, domain 3 at most 10 ms, PLL lock at most
420 us, the picture generation and the encode (device bound 100 ms, expected a few milliseconds) and the close, all inside the
5 s. The run finishes well inside the runner's default 60 s bound (`--run-seconds`); the decoder's stage-2 run took 25 s end to end.

**Prediction.** The record's PLL_VE1 word reads `0x41205600` at entry, `0xf9204d00` when started and `0x01204d00` after the close; the
module word `0x81000000` then `0x01000000`; reset and bus gate `0x10001` then 0; `0x5e4` reads back `0x40306`; the identity is
`0x0003331000021320`; domain 3 answers ON; one INTID 80 interrupt is taken while armed and none stray; master 3 has no IOMMU fault;
every guard byte is intact; the executor makes 159 writes with the trigger `0xb18 = 0x10008` the 158th; the file is a baseline
640 by 480 JPEG with 4:2:0 sampling.

## Board result of stage 1

Run `1796819264526353770-c5a09965` (port 3-1) was refused at the domain-3 row with nothing written: the owner's native allowlist
covered the PPU blocks of domains 1, 2, 4 and 5. Run `1796819447733440205-86e48741`, after block 3 joined the list, returned and
matched the cold-start prediction: PLL_VE1 locked in 4 reads, domain 3 was adopted ON, 159 executor writes with the trigger at
write 158, one INTID 80 interrupt, no stray, master 3 fault-free and every guard intact. One frame:

| Term | Value |
| --- | --- |
| Trigger to completion interrupt | 1.12 ms (the encode time of a 640 by 480 frame) |
| Interrupt to acknowledgment | 38 us |
| Request to trigger (staging copy and programming) | 1.51 ms |
| Owner CPU time for the picture | 4.16 ms (copy in 460,800 bytes, programming, completion, copy out and hash) |
| Application call, request to answer | 5.29 ms |
| File | 14,054 bytes, baseline, 4:2:0, Annex K tables at quality 75 |
| PSNR, luma | 48.36 dB (quantiser prediction 48.46) |
| PSNR, Cb and Cr | 53.27 and 53.30 dB (prediction 54.10 and 54.12) |

The input is NV12: reading the same bytes as planar gives 14 dB. The chroma figures are 0.83 dB under the prediction, over the
0.75 dB tolerance that this document set before the run; the cause is not yet known (the device's fixed-point transform or
quantiser rounding for chroma are the candidates) and the record is `failed` for that reason alone. The owner's CPU time is
dominated by the staging and file copies through non-cacheable memory, which the streaming stage removes.

## CPU cost of a frame and the chroma gap

**Where the 4.16 ms went.** Stamps in the record place it: 2.4 ms in the byte-wise scan of the poisoned guard pages (16 KiB of
non-cacheable reads at about 150 ns), about 1 ms in the 460,800-byte copy into non-cacheable memory, and the rest in the 159
register writes. The scan checked what the IOMMU already guarantees (a transfer past the extent faults), so it was removed. The
owner now maps the application's regions in place, cleans the picture's lines by range (41 us for 7,200 lines) and cleans and
invalidates the output's by range, so no copy remains. Programming cost 7 us a write because each write was its own register-lock hold with
lease checks and clock reads; the 24 programming words and 128 quantiser words are now two batches. Result, same file bit for bit:

| Run | Owner time per frame | Programming |
| --- | --- | --- |
| stage 1 (staging copies, byte scan, single writes) | 4.16 ms | about 1.1 ms |
| in-place mapping, range maintenance | 1.41 ms | 1,132 us |
| plus batched writes | 0.555 ms | 289 us |

The encode itself takes 1.12 ms, so the owner still spends half that. What remains is 289 us of programming (14 polls with reads and the
two batches), 209 us after the interrupt (acknowledgment, count, the IOMMU scan, a 14 KB range operation, the hash, the record's
reads) and 57 us before it. Stage 2's streaming removes most of it: a stream programs the quantiser and the geometry once, writes only the
addresses, trigger and acknowledgment per frame, and overlaps the owner's work on frame N with the encode of frame N+1.

**The chroma gap.** The decoded chroma equals the prediction's in every AC level: all 75,600 AC levels of each chroma plane
equal the prediction's, though most are zero. Only the DC level differs, and by a fixed rule: with the block's DC coefficient c (the sum of its
level-shifted samples over 8) and the chroma divisor 9, the device rounds up from 7 of 9 where the standard rounds up from 4.5
(a DC that reads 2 low in chroma, 0.25 of a pixel level; the bias in the decoded chroma is -0.27 to -0.28). Luma's DC threshold lies
at 3.5 to 3.6 of 8 where the standard has 4. So the prediction and the setup are right (the file's tables are the standard ones, and the
prediction matches ffmpeg's own encoder to 0.3 dB); the device quantises the DC coefficient with its own rounding. The frame is smooth, so
few blocks have AC energy and the DC rule shows alone. The next run encodes a textured frame, which exercises every coefficient position,
and the prediction then gets the measured DC rule as a stated, tested model of the part.

## Stage 2 so far: streaming on one open, board result

`ss_video_encode_open_stream` reserves one application-mapped record for each submitted and unreaped picture the client declares.
`ss_video_encode_submit` and `ss_video_encode_reap` use this queue. Each record contains a request and its answer.
The owner copies a request into private memory before resolving its addresses. It needs two private records to overlap
one JPEG picture's preparation with the preceding picture's encode. The owner prepares a successor during an active encode
only when their output spans are disjoint. Applications keep output spans separate until reaping their answers.
`ss_video_encode_picture` submits and reaps one picture.

`ss_video_encode_open_stream_until`, `ss_video_encode_submit_until` and `ss_video_encode_picture_until` take an absolute
deadline in counter microseconds. The plain calls pass none: the picture waits for the engine's completion interrupt, and a
stop ends that wait (`os_media_job_deadline` in `apps/os/media-deadline.h`). The open also observes
the power provider's supply and transition deadlines. Each picture's deadline covers queued work, register accesses, the
interrupt wait and result publication. An expired queued picture is refused before starting the encoder.

The interrupt timestamp determines whether hardware completed within the
picture's deadline. The owner drains a completed picture within the close
deadline (`os_media_close_deadline`: the stop's bound once a stop runs,
otherwise the failure-recovery interval). A result published past its deadline reports
`ENCODE_RESULT_LATE`
and the stream can continue. A picture whose interrupt missed the
deadline takes the fault close, which resets the encoder before detaching
its mappings. The supervisor's return deadline bounds this cleanup when a
return is in progress.

The owner validates page-aligned backing for the complete input
macroblocks before it starts the device and cleans the cache lines of
that extent. Plane bases still use the active height. For 1920 by 1080
NV12 with a 1,920-byte stride, the last chroma row of the 1,088-row
macroblock extent ends at byte 3,118,080, an additional 7,680 bytes beyond
the active planes. The backing therefore needs 3,121,152 bytes after
rounding to a 4 KiB page. The owner cleans and invalidates the JPEG output
range before the device writes.
The JPEG writer programs the whole admitted span in the stream size register
(`ENC+0xb8c`) in bits. Its maximum representable page-aligned capacity is `(UINT32_MAX / 8) & ~4095` bytes. The file,
including the CPU-written end marker, must fit the job's span.
[Allwinner encoder register definitions](https://github.com/allwinner-zh/media-codec/blob/a912bbe300d522e199001bd903bab22e54eff37b/sunxi-cedarx/SOURCE/vencoder/include/video_enc_reg.h#L52-L56). Picture 0 runs the executor's full sequence. Each later picture starts with one batch of 8
stores (the 6 words that carry the job, the output bit position and the trigger, plain stores to the Device mapping and one barrier) and finishes under one hold
(status, acknowledgment, bit count). While the device encodes picture n the owner prepares n+1; at the interrupt it finishes n, starts n+1
and only then does n's remaining work.

Run `1796820439367476694-a5bd70ae` (port 3-1), 64 pictures of 640 by 480 at quality 75, three smooth for every textured one:

| Term | Value |
| --- | --- |
| Pictures per second | 864 (device bound: 1.123 ms encode plus 26 us between pictures) |
| Latency, submit to answer, queue of 4 | median 2.30 ms, p99 2.83 ms |
| Device idle between pictures | 25.9 us mean, 26.9 us worst |
| Owner CPU time per picture | 230 us median, 779 us p99 (the first pictures of the ring) |
| Smooth pictures, fast start against full sequence | all 64 bit for bit equal: the quantiser and the reset persist |

**What a later picture writes, and the check.** The first stream run wrote the 24 programming words and the trigger. Writing only the 6 job words
(the three picture addresses, the output start, end and capacity) and the trigger failed on the board: the pictures after the first grew by
a picture each, because the part advances the output bit position (0xb88) through a picture. That word and the job words and the trigger are the 8
stores; the 17 others hold their values, the quantiser, resets and enables among them, which the run showed with every smooth picture bit for bit equal
to the full sequence's. `checks/video-encode-stream.py` guards this on the host: against a model of the registers it proves the
register file after a stream start equals the full sequence's for the same job, that the words written are the ones that differ between two
jobs' full sequences (derived by comparison) plus 0xb88 and the trigger, then the acknowledgment, in one batch hold and one finish hold; it reads the
AArch64 assembly of the batch write for one DSB SY, the stores with none between, and one DSB SY after; and it refuses 12 mutants: each barrier
dropped or moved, a stale address, an address or the capacity left out, the bit position left out, a constant word or the quantiser rewritten,
the trigger first and the batch split into holds. A model of storage cannot show a register that the part advances; the board run did.

**What the device's quantiser does.** The textured picture (hashed noise on every sample) gives every coefficient position energy. Its PSNR is
31.22, 35.15 and 35.13 dB against the standard quantiser's prediction of 31.23, 35.17 and 35.15, within 0.05 dB. AC levels differ from the
standard rounding in 4% (luma, low positions) and 1% (chroma) of coefficients, and by one level at most. The DC level follows a clean threshold: with c the DC
coefficient and r the remainder of c divided by the divisor q, the device raises the level from r = 3.5625 for luma at q = 8 (standard 4) and
from r = 6.5625 for chroma at q = 9 (standard 4.5), with no block on the wrong side of it in 4,800 and 1,200 blocks. That is the cause of the smooth
picture's chroma gap: its energy is nearly all DC. Two divisors fix two points; the grid's pictures at other qualities supply two more for luma, below.

**The rule in the prediction.** The host's prediction now carries the measured rule (`DC_THRESHOLD` in apps/venc-check/host.py), keyed by the plane's
kind and the DC divisor, each entry cited to the run that measured it: luma q=8 from 3.5625 and chroma q=9 from 6.5625 (the textured picture, 4,800 and
1,200 blocks with none on the wrong side); luma q=16 from 7.5625 and q=32 from 15.625 (the 320 by 240 and 176 by 144 grid pictures, intervals of 0.125 and
0.25). Luma's shift from the standard threshold is -0.44 at q=8 and 16 and -0.38 at q=32, near a constant; chroma's is +2.06 at q=9 and the grid's
chroma intervals at q=17 and q=34 lie well below the standard threshold (4 to 5 of 8.5, and 12 to 14 of 17), so chroma is not a constant shift and its
rule is not yet known beyond q=9; where nothing is measured the model is the standard rounding, which says what has not been measured. Recomputed from run
`1796819447733440205-86e48741` and the later runs' output with no new run: the smooth 640 by 480 picture's chroma PSNR is 53.27 and 53.30 dB against a
prediction of 53.10 and 53.15 (0.17 dB, the device slightly above), luma 48.36 against 48.45, and the textured picture's 31.22, 35.15 and 35.13 against 31.23, 35.15
and 35.13 (0.01 dB). The earlier 0.83 dB chroma miss was the standard rounding's, not the device's.

## The grid: any size, quality and format

The part takes any picture whose sides are 1 to 8,192 (at most 64 megapixels), a stride of at least the width, one of the four 4:2:0 formats
(NV12, NV21, I420, YV12) and a quality from 10 to 99; `ss_video_encode_caps` reports it, and a job outside it is refused with the step
`ENCODE_PARAMS`. The library raises a quality below 10 to 10 and lowers 100 to 99, so the driver refuses what it would approximate.

**Derivation.** `tools/jpeg-encode-trace.py` runs the pinned library's own instructions (the stage 1 trace, generalised in size, stride, format
and quality) and records every register write and the file header. Each register is a closed form of the picture; the forms hold for every
picture of the grid (checks/video-encode-grid.py compares the executor with the library for 30 pictures, refuses 7 and refuses 16 mutants):

| Register | Value |
| --- | --- |
| ENCPP+0x00, +0x2c | the size in 8-pixel units: ceil(width / 8) and ceil(height / 8), packed high to low in +0x00 and swapped in +0x2c |
| ENCPP+0x04, +0x14 | ceil(width / 16), the 16-pixel columns, in bits 31:16 and alone |
| ENCPP+0x08 | 0x00020001 with the format code in bits 31:24: NV12 0x00, NV21 0x20, I420 0xc0, YV12 0xd0 |
| ENCPP+0x78, +0x7c, +0x80 | luma at the picture's address; the chroma at stride * height beyond it; the third plane a quarter of that beyond the second |
| ENC+0x04 | 0xc0000000 and the DC reciprocals: 1024 / q rounded for the chroma DC divisor (bits 25:16) and the luma one (bits 15:0) |
| ENC+0xbe4 | the 128 quantiser words, luma then chroma in natural order: (q >> 1) << 16, then 65536 / q + 1 limited to 0xffff |
| the file | the 623-byte header, with the two tables of the quality (the standard tables scaled by 5000 / q below 50, 200 - 2 q from there, rounded and limited to 1 to 255), the frame header's height and width, and the standard Huffman tables |

The library programs the same three plane addresses for all four layouts.
The register traces vary the supplied stride and show that it changes
plane bases. The programmed macroblock column count still follows the
picture width. Board results use the width rounded up to 16 as the
stride. Numerical output with a wider stride remains unmeasured.

**Stream starts.** A picture after the first writes the job words, then the size and format words only when they differ from the previous picture's,
then the DC reciprocals and the 128 quantiser words only when its quality differs (checks/video-encode-stream.py proves the register file equals the
full sequence's over such chains).

**Board result** (run `1796824409619545820-6fd9fb67`, port 3-1). The eight grid pictures: 1280 by 720 NV12 q75, 1920 by 1080 I420 q90 (264,760
bytes), 320 by 240 NV21 q50, 176 by 144 YV12 q25, 100 by 50 NV12 q75 on a stride of 112, 64 by 64 I420 q99, 640 by 480 NV21 q10, and 1024 by 16 YV12 q75
all produced files with the right frame header and tables, whose whole-block PSNR is within 2 dB of the prediction (or above 45 dB, where the standard pipeline
is nearly exact and the gap is not a judgement of the device). Streams:

| Picture size | Pictures per second | Encode | p99 latency (queue of 4) | Owner CPU per picture |
| --- | --- | --- | --- | --- |
| 640 by 480 | 871 | 1.123 ms | 2.30 ms | 69 us, 6 percent of the encode |
| 1280 by 720 | 296 | 3.353 ms | 6.76 ms | 120 us, 3.6 percent |

The device idles 25 us between pictures. The digest of the file is now optional (`SS_VIDEO_ENCODE_HASH`): software SHA-256 of a 53 KB file was
0.4 ms of the 0.72 ms the owner first spent per 720p picture.

## H.264 (stage 3)

### The reference model and what it fixes

`tools/h264-encode-trace.py` runs the pinned library's own H.264 instructions (`H264EncOpenVer2`, `H264SetParameterVer2`, `H264InitVer2`,
`H264EncEncodeVer2`) in isolated Unicorn for a picture of any size, stride and format, with the parameters of the stage 1 reference: CAVLC, fixed
QP 26, 30 frames a second, one reference picture, a 2,000,000 bits a second rate, the level that the picture needs, a 4 MiB output ring (a 1 MiB ring
fails the library's own free-space guard) and, by default, profile 100. It is the stage 3 reference model of 2026-10-21 with its inputs generated. It
records every register write, every allocation and, after each picture, the memory. A picture from 96 by 48 up to 4096 by 2304 encodes (an IDR and a P
picture: 72 writes each). The library fails to initialise at 64 by 64, 96 by 32 and 2048 by 16 (it accepts 72 by 96 and 96 by 48); the executor starts at 96 by 48 as a limit of this stage, and the
level table of the model ends at 36,864 macroblocks (level 5.2), so those are the executor's limits, refused rather than approximated. The sides must be
even, because the stream crops in units of two pixels.

The executor (`drivers/video/a733_video_h264_encode.c`) takes everything from the picture, and `checks/video-encode-h264.py` requires it to equal
the library for 39 pictures (sizes that are and are not multiples of 16, strides beyond the width, the four formats; the buffer sizes, the 68
programming words of the IDR and of the first P picture, the miscellaneous buffer's contents and the parameter sets) and refuses 11 pictures outside its
limits; 28 mutants, each changing one rule, must make a picture of the grid differ.

| Word or buffer | Rule |
| --- | --- |
| ENCPP+0x00, +0x04, +0x08, +0x14, +0x2c, +0x7c, +0x80 | as the JPEG executor's: 8-pixel units, 16-pixel columns, the format code in bits 31:24 (an IDR sets bit 17 of +0x08, a P picture does not), the planes by stride and height |
| ENC+0x08 | 0x1a, with k = ceil(macroblock columns / 48) in bits 11:10, and bit 8 on a P picture whose 16-aligned width is above 192 |
| ENC+0x48, +0x4c (a P picture of aligned width above 192; 0 below) | with a the 16-aligned width: floor(3 a / 80) and floor(a / 160), floor(a / 5) and floor(13 a / 80), as 16-bit pairs |
| ENC+0x88, 0x80, 0x84, 0x8c | the bit position after the CPU-written slice header (80 bits for an IDR, 72 for a P picture, from the ring offset of the picture), the ring's start and end addresses, and its size in bits |
| ENC+0xba0, 0xba4 | the reference picture's luma and chroma, in 256-byte units; 0xbb0, 0xbb4 the picture being built; 0xbb8, 0xbbc the two auxiliary buffers (reference, current); 0xbc0, 0xbc4 the line buffers; 0xb9c the miscellaneous buffer. Picture k builds into pair k mod 2 and references the other; an IDR names pair 0 as both |

Buffer sizes, from the allocation code (`H264InitVer2`, anchors in [h264-encode-native.md](../history/h264-encode-native-20261213.md)), with w16 and h16 the sides rounded up to 16,
mw and mh in macroblocks, and pitch = w16 rounded up to 32:

| Buffer | Bytes |
| --- | --- |
| Reconstruction (two) | luma: ((h16 + 71) & ~63) * pitch, then chroma: (((h16 + 127) & ~127) * pitch) / 2 (0x24b8c; the chroma plane starts at the luma plane's size) |
| Auxiliary (two) | (2 * (mw rounded up to 32) + 32 * ceil(mw / 48)) * ((h16 + 72) / 8) (0x250c4) |
| Line (two) | 8 * w16 (0x25278) |
| Miscellaneous | 500 + 12 * mh (0x25324) |

The library allocates the auxiliary buffers only when a field it sets at open (offset 0x268 of its state) exceeds 5,734, and the second line buffer only when that
field exceeds 131,087 or the width reaches 2048. The harness leaves the field above both for every size of the grid, including 96 by 48. I did not identify what the field
holds (it is not the pixel count); the executor is the configuration in which both are allocated.

### What the device writes into the miscellaneous buffer, and what it does not need

The library writes the miscellaneous buffer before every picture (h264EncFrame, 0x2b2dc to 0x2b540): the first 512 bytes are the per-row weights it reads (zero
here, so every row weighs 1) and then, for each macroblock row but the last, six 16-bit words, the running total of the weights scaled by 38, 26, 45, 19, 51
and 13 over 32 and stored in the order 0, 2, 4, 1, 3, 5. `a733_h264_encode_misc` writes the same bytes; the check compares them with the library's for every
size. On the board the output of the stream was byte for byte the same with and without them (runs 1796827255391715849-b5022301 and 1796827667786622794-539caec8), so at a fixed
quantiser the rate unit does not use the table; the executor writes it because the library does and the part is documented by the library, not by its use.

### The parameter sets: the device codes High profile

The first two board streams were rejected by ffmpeg at the first macroblock (an intra 4x4 mode that needs a left neighbour; luma PSNR 16 dB). The
register file was the library's, so the cause was in what describes the stream. Parsing the first macroblock by hand showed the extra bit that a High
profile intra macroblock carries after its type: the device always codes `transform_size_8x8_flag` and the 8x8 tools. The registers that the library writes
do not depend on the profile (the traces for profiles 66, 77 and 100 differ only in the CPU-written parameter sets), so a Baseline or Main header describes a
stream the device does not write. The executor writes the sets the library writes for profile 100: level, 4:2:0 at 8 bits, one reference, `direct_8x8_inference_flag` 1, the crop
of the padding in units of two pixels, and in the picture parameter set the 8x8 transform on (`a733_h264_encode_headers`; the check compares it with the library for every size). With these
the same bytes decode, all 36 pictures, with no complaint from ffmpeg.

The slice header's first bytes are written by the CPU into the ring (`a733_h264_encode_prefix`): for an IDR picture a start code, the NAL header and 40 bits (first
macroblock 0, slice type 7, frame number 0, picture order count 0, no long-term marking, QP delta 0, the deblocking filter on); for a P picture a start code, the
header and the frame number k and picture order count 2k of its place in the sequence. The sequence parameter set, picture parameter set and the IDR slice are one access unit; the
service copies the parameter sets to the front of every IDR access unit.

### The service

One coded sequence is an IDR picture and up to 29 predicted ones (the 12-bit counters and the library's own key interval); `SS_VIDEO_ENCODE_KEY` starts a new sequence at
any picture and the owner starts one after the 29th. The picture size is fixed for the open: the first picture's size sets the sizes of the owner's buffers,
which the part's reconstruction memory requires. The cached bitstream ring
is sized from the declared access unit capacity, rounded up to a page. The owner
also takes the two reconstructions,
the two auxiliary and line buffers and the miscellaneous buffer from the ledger once, each between two device pages that no master maps, and attaches master 3 with the application's input region (read
only, mapped whole, as for JPEG) and those nine extents. Each picture is served alone, on the shared encoder's cold start and identity:

1. prepare: the picture's parameters against the part, its regions against the ledger, the range clean of the input;
2. start: the library's sequence on the shared encoder (the executor, `a733_h264_encode_platform_attach`: reset, enables, the 68 words, the status clear, the header handshake of a P picture), the CPU
   writing the slice header and the miscellaneous table first, INTID 80 armed before the trigger;
3. wait for INTID 80; the executor reads the status and the bit count, the owner acknowledges the completion;
4. the fault scan of master 3, the ring's range dropped from the cache, the parameter sets (IDR) and the entropy data copied into the application's output region;
5. the answer: size, status, stamps, and `SS_VIDEO_ENCODE_DONE_KEY` for an IDR picture.

The H.264 stream declaration can give the maximum size of a complete Annex B access unit, including the parameter sets.
A zero declaration uses the registered output region's capacity, up to the stream size register's page-aligned limit of
`(UINT32_MAX / 8) & ~4095` bytes. The owner maps a private bitstream ring for one access unit because it copies each picture
before starting the next one. The executor starts at offset zero when the remaining contiguous space would run out.
A picture whose finished access unit exceeds its job's output span is refused without copying it. The stream continues if
the access unit fit the private ring.
[Allwinner encoder register definitions](https://github.com/allwinner-zh/media-codec/blob/a912bbe300d522e199001bd903bab22e54eff37b/sunxi-cedarx/SOURCE/vencoder/include/video_enc_reg.h#L52-L56).

### Board results (640 by 480 and 1280 by 720, PLL_VE1 at 624 MHz, 36 pictures each, port 3-1)

| | 640 by 480 (run 1796828064590632531-81b03e91) | 1280 by 720 (run 1796828405693091129-3f2a7810) |
| --- | --- | --- |
| Pictures per second | 628 | 277 |
| Device time per picture | 1.00 ms | 2.97 ms |
| Latency from submit to answer | median 1.59 ms, p99 3.18 ms | median 3.61 ms, p99 6.50 ms |
| Owner CPU per picture | median 0.59 ms, first 2.24 ms | median 0.63 ms, first 3.77 ms |
| IDR / predicted picture | 9.7 KB / 4.9 KB | 38.4 KB / 17.5 KB |
| ffmpeg decode, PSNR against the source | none rejected; luma 45.7 to 47.1 dB, Cb 47.4 to 49.5, Cr 40.1 to 49.1 | none rejected; luma 44.2 to 45.6 dB, Cb at least 47.5, Cr at least 40.2 |

The prediction before the first run said the QP 26 error would put the PSNR near 36.6 dB (the mean square of a uniform quantiser with step 13); the measured
46 dB is 9 dB higher because the test picture is smooth and most blocks code no residual. The prediction for the 1280 by 720 IDR size (28 KB) was low; the device time followed
the macroblock count (3,600 against 1,200: 3.0 ms against 1.0 ms).

### The fast start of a predicted picture

The device idled about 0.6 ms between pictures, 37 percent of the 1.6 ms period at 640 by 480: each picture ran the executor's whole sequence, 85 register accesses each under its own
register-lock hold. In the library's run, two consecutive predicted pictures differ in ten registers only: the three source plane addresses (ENCPP+0x78, 0x7c, 0x80), the
reference and reconstruction pair (ENC+0xba0, 0xba4, 0xbb0, 0xbb4), the two auxiliary buffers (0xbb8, 0xbbc) and the bit position (0xb88); the reset, the enables, the
other 58 words and the status clear repeat. A predicted picture after a predicted picture (the third of a sequence and later) therefore starts with one batch of those words
under one register-lock hold, then the header handshake (0xb20 = 0xf, 0xb18 = 0x601) and the trigger (`a733_h264_encode_fast_pairs`; the executor's FAST state).
The batch also writes the ring's start, end and size words (0xb80, 0xb84, 0xb8c): the first board run with the ten words alone returned units
without their slice headers from the third picture, because the device advances the writer's registers as it encodes, which a register model such as the trace
cannot show; the JPEG executor restarts all four writer words for each picture for the same reason (the second run, with 13 words, is byte for byte the full sequence).

`checks/video-encode-h264-fast.py` shows the same on the host: the register file after an IDR picture and three predicted ones is equal in the full
and the fast run for seven sizes; the fast words equal the library's final values; the last picture's writes are exactly the 13 words, the handshake, the trigger and the
acknowledgment of the status; the picture after an IDR is not started fast; 8 mutants (a word left out, a fast start after the IDR or for every picture, the batch not written) are refused.

| | full sequence | fast start |
| --- | --- | --- |
| 640 by 480: pictures per second | 628 | 871 |
| 640 by 480: owner CPU per picture, median | 589 us | 104 us |
| 640 by 480: device idle between pictures | 591 us | 147 us |
| 1280 by 720: pictures per second | 277 | 316 |
| 1280 by 720: owner CPU per picture, median | 634 us | 149 us |
| 1280 by 720: device idle between pictures | 638 us | 193 us |

Runs 1796829333865379295-f33c688f and 1796829691347889894-77fe8b17: the access units are byte for byte those of the full sequence (186,204 and 672,860 bytes), so the device needs no
reset or enable between predicted pictures. The prediction of 250 us for the owner and 800 pictures per second at 640 by 480 was exceeded; what remains is the copy of the access unit, the
acknowledgment and the interrupt arming, and the unit's first pictures (an IDR picture and the first predicted one use the full sequence: 2.3 ms of owner time at 640 by 480).

### The service's host check

`checks/video-encode-service.py` (with `checks/os-venc-service.c`) runs the service's own owner, with the real call queue of `apps/os/device-owner.c`, its encode binding and both executors on the host runtime against a model of the
encoder's registers and interrupt. The cold start and close of the binding are checked by `checks/video-encode-cold.py` and are one recorded call here. Six cases: open and close (the
second open after a close is refused); an H.264 stream of nine pictures with the queue kept full, answered in submission order, each unit holding its own picture's marker, the first and the requested pictures
IDR with the parameter sets in front, then the refusals (an odd side, a height or width below the minimum, another size, a quality, an output too small for the unit, the other codec) each answering -1 with its step and the stream
going on; a JPEG stream and the refusal of an H.264 picture after it; a completion interrupt that never comes (the picture and every one queued behind it fail, the service is FAULT, a submit is refused, the application's close runs the binding's close once, faulted, and
answers -1, the first fault is kept); and the supervisor's quiesce step of an open and of a faulted service. Five mutants (the codec not latched, another size accepted, the queue left standing by a fault,
the parameter sets left out, the completion not acknowledged) must each fail a case.

## Stages

1. One JPEG encode of a 640 by 480 frame generated on the board, decoded on the host and compared by PSNR with the
   source (above). The JPEG programming is the pinned vendor trace's, which has never run on a board, so the first run tests it as
   well as the clock; a bad picture will show in the output and the record.
2. Repeated frames of any size, quality and format on one open (below).
3. H.264: the executor for any size, the service stream and the board streams at 640 by 480 and 1280 by 720 (above).

## Stage 2 plan

Two limits bind stage 2: no fixed picture size, and the decoder and encoder in one image.

**Geometry, quality and format as functions.** Every register that the VGA trace fixes is a function of the job: width,
height, strides, pixel format, quality and the buffer addresses. The hardware limits come from the part (the manual: 64
megapixels in a snapshot; 4K at 15 frames per second), checked against the library's own size test (`jpegInitSize`), and the
interface reports them through `ss_video_encode_caps`. The derivation, before any board run:

1. Trace the pinned vendor library (`JpegEncEncode`) under the instruction emulator that produced the VGA trace, for a grid of
   sizes (multiples and non-multiples of 16, odd and very wide shapes), every pixel format the library accepts and
   qualities 1, 25, 50, 75 and 100. The emulator needs no device.
2. Express each written word as a closed form of the job (the VGA values suggest `0xa00` and `0xa2c` carry the size in
   8-pixel units and `0xa14` the 16-pixel column count; the planar offsets `0xa7c` and `0xa80` follow the plane sizes). A form is
   accepted only when it reproduces every traced point and has a reason in the vendor sources; a table of points is not.
3. Derive the file header from the job: the quantiser tables from the standard scaling of the Annex K tables, the frame header from
   the size, the rest fixed; the 128 reciprocal words from the tables. The host test compares header and words with the traced
   ones for the whole grid.
4. Size every buffer from the job: the staging buffers from the picture and the output buffer from the worst-case file the
   library's own bound gives for the picture, with the capacity register and the interrupt bound scaled to the size.

The pixel format of the VGA trace is open: it supplies a chroma address at Y plus 307,200 bytes and a third at Y plus 384,000,
which is also exactly where a planar 4:2:0 picture's Cr plane would start. The first board run therefore also judges
the format: `venc-check/host.py` reports the chroma PSNR against both readings of the same bytes, NV12 (interleaved) and planar
(Cb then Cr), so one run settles which one stage 1 programmed.

**Streaming.** One open serves many frames: the binding takes a new job per picture on the same mappings and the same
deadline policy (a job's deadline is its own), the owner keeps a ring of staging buffers sized at open from the largest
picture declared there or per call, and the interface becomes a queue of jobs with one completion per picture. The owner overlaps
the CPU copy of frame n+1 with the device encoding frame n; the interrupt wakes it for the acknowledgment and copy-out. The
application's buffers can be mapped directly once cache maintenance on write-back memory is in the owner's path (clean the
picture before the trigger, invalidate the output after the interrupt), which removes the staging copy. The stage reports frames
per second at 640 by 480 and 1280 by 720, the 99th-percentile per-frame latency from request to written output, and the owner's CPU
time per frame, from the same stamps as stage 1.

**Decoder and encoder in one image.** The shared unit core is split out (done; see above). What else the two services touch in
common, and why none of it needs a reference count:

| Shared resource | Decoder | Encoder | Rule |
| --- | --- | --- | --- |
| PLL | PLL_VE0 (exclusive scope) | PLL_VE1 (exclusive scope) | different PLLs; each service programs and stops its own |
| Power domain | 2 | 3 | different rows of the one owner |
| `0x5e4` MBUS clock gates | bit 18 | bit 1 | one key write sets all four bits; a second opener finds the key set and writes nothing; neither closes it |
| Reset and bus gates `0xa8c` | bits 18, 2 | bits 16, 0 | disjoint owned bits in the native write rule |
| Register lock, IOMMU owner, GIC | shared | shared | already serialize by lock and by master |
| PCK client, rail token | first free client, own owner id | second free client, own owner id | distinct leases |

A reference count appears only when two consumers need one PLL: the encoder's module running on PLL_VE0, or the decoder's on
PLL_VE1. Neither service does; the write rule refuses a retune of a PLL while another module runs on it, which is the guard that a
count would replace. When a consumer must share a PLL, the clock registry's shared scope already counts holders.

The image check of stage 2 links both services and opens both in one run: decode the stage-1 file back to YU12 and compare it with
the source frame, which also exercises the 0x5e4 and IOMMU interplay.
