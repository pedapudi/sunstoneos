# Video decoder in the OS image

Applications link `sunstone-a733-os-video-decode` and call
[`include/sunstone_video_decode.h`](../include/sunstone_video_decode.h) to
decode JPEG, H.264 or HEVC streams on Video Engine 0 (`VE0`, register base
`0x01c0e000`, PCK600 power domain 2). One privileged FreeRTOS owner task in
the elastic Cortex-A55 pool serializes open, decode and close calls, blocking
callers until it returns `1` on success or `-1` on refusal or fault. Interrupt
`INTID 81` is routed to CPU 0. Shared rail (`DCDC2`), clock, PCK600 row and
close helpers live in [`apps/os/video-unit.c`](../apps/os/video-unit.c),
alongside [`apps/os/video_decode.c`](../apps/os/video_decode.c) and
[`apps/os/image-tables.c`](../apps/os/image-tables.c).

Opening the service powers and clocks `VE0` at 624 MHz and verifies its
compound hardware identity. One open session runs one codec. To switch codecs,
call `ss_video_decode_close`, verify it returns `1`, and reopen with
`ss_video_decode_open_codec_until` passing `SS_VIDEO_DECODE_JPEG`,
`SS_VIDEO_DECODE_H264` or `SS_VIDEO_DECODE_HEVC`. Close detaches Input-Output
Memory Management Unit (IOMMU) Direct Memory Access (DMA) mappings and frees
private codec buffers before another codec uses `VE0`. Port 3-1 has verified
repeated JPEG opens and [switching from JPEG to H.264](status/video.md), while
[`checks/os-vdec-sequence.py`](../checks/os-vdec-sequence.py) tests sequence
reopen and fault retention on the host. A fault after hardware writes begin
makes the decoder unavailable until reboot.

Calling `ss_video_decode_jpeg_until` decodes one JPEG and writes decoded
dimensions, byte count, completion status and 24 MHz counter timestamps into a
caller-owned `struct ss_video_decode_done` only on success. Keep a distinct
result struct per call. Call `ss_video_decode_fault` to read the latest
service fault step and value. After a successful JPEG decode,
`ss_video_decode_jpeg_view` validates the result and returns zero-copy `Y`,
`U` and `V` plane views (`struct ss_video_yu12`) for vision code.
For direct G2D input, packed YU12 also needs an even height, width divisible
by eight and four-byte-aligned offsets. Keep the allocation intact until
every reader finishes.

```c
if (ss_video_decode_open_codec_until(SS_VIDEO_DECODE_JPEG, 0) == 1) {
    struct ss_video_decode_jpeg job = {
        .input_base = (uint64_t)(uintptr_t)in_buf, .input_bytes = jpeg_len,
        .output_base = (uint64_t)(uintptr_t)out_buf, .output_bytes = out_cap,
    };
    struct ss_video_decode_done done;
    uint64_t deadline = ss_counter_ticks() / 24u + 250000u;
    if (ss_video_decode_jpeg_until(&job, &done, deadline) == 1) {
        struct ss_video_yu12 view;
        if (ss_video_decode_jpeg_view(&job, &done, &view) == 1) {
            /* Read the planes here. Check G2D alignment before conversion. */
        }
    }
    (void)ss_video_decode_close();
}
```

Functions ending in `_until` take absolute system-counter deadlines in
microseconds (`0` means no caller deadline, waiting until completion or OS
shutdown). If a deadline expires while copying pixels, the call returns `-1`
and the caller must discard destination buffer contents.

## Vendor sequence and the native diff

The startup sequence adapts `cedar_ve.c`, `ccu_gate.c`, `ccu_common.c`,
`ccu-sun60iw2.c`, `pck600_domains.c`, `sun60iw2p1.dtsi` and
`sun60iw2p1-cpu-vf.dtsi` from `linux-orangepi` revision `2ac08e8c`. See
[the PLL design](designs/video-pll.md) and
[the platform binding](video-platform.md) for derivations.

| Vendor step | Reference | OS image |
| --- | --- | --- |
| Power domain 2 on before clock or reset writes | `genpd` attach, delay row and ON command (`pck600_domains.c` lines 126–142, 547–569) | Startup registers a domain-2 row before the scheduler runs. Open requests ON once through the power-domain owner (or adopts an ON domain). The decoder writes no PCK600 word. |
| `VDD-VE` on `DCDC2` at 800 mV | Board schematic v1.2, sheets 2 and 6 | Owner holds a shared `DCDC2` rail lease and requires the power owner's verified bit. No PMIC write. |
| Critical MBUS gates (`0x5c0` bit 0, `0x5e0` bit 14, `0x5e4` bit 18) | `CLK_IS_CRITICAL` (`ccu-sun60iw2.c` lines 622, 663, 688–692, `ccu_gate.c` lines 213–240) | Reads `0x5c0` and `0x5e0` set and opens `0x5e4` once with key `0x40302` ([MBUS clock gate](video-platform.md#cold-startup-identifies-a-fixed-rom-profile-before-power-on)). |
| Release reset (`0xa8c` bit 18), open bus gate (`0xa8c` bit 2) | `cedar_ve.c` lines 368–386, 416–472 | Releases reset then opens bus gate with readback after each step. |
| Select `PLL_VE0` (mux 1), divider 1, gate closed | `cedar_ve.c` line 1789, `ccu-sun60iw2.c` lines 965–981 | Writes `0x01000000` into `0xa88` with gate closed. |
| Bring `PLL_VE0` to 624 MHz | `setup_ve_freq` (`cedar_ve.c` lines 351–366), `ccu_gate.c` lines 157–211, `ccu_common.c` lines 47–64 | Writes factors `0x00204d00` (`N = 78`, `P0 = 3`) before enable (manual method 2), qualifies 3 consecutive `LOCK` reads 3 µs apart (up to 100 reads) plus 20 µs, opens output gate and verifies `0xf9204d00`. |
| Open module gate (`0xa88` bit 31) last | `cedar_ve.c` lines 416–472 | Opens bit 31 last and verifies `0xa88 == 0x81000000`. |
| Cold VCU pulse (`0x01c0e804` bits 0 and 4 set then cleared) | `set_vcu_en_regmode_to1_to0` (`cedar_ve.c` lines 388–405) | Runs the vendor read-write-read-write pulse, logs both reads, then reads hardware identity at `+0xf0`, `+0xe0` and `+0xe4`. |
| Close in reverse order | `disable_cedar_hw_clk_module`, `disable_cedar_hw_clk_reset`, `ccu_pll_gate_helper_disable` | Same order under one register-lock hold ([Close](video-platform.md#close)). |

Open verifies reset, gates, `0x1b10` autonomous power status, fabric and
parent clocks, ROM identity words and GIC state before touching hardware.
If a domain-row wait hits the caller's deadline, the binding cancels that
deadline cleanly so a later open can resume the pending row.

## JPEG frames share one open and reuse DMA mappings

JPEG input must be baseline 8-bit YCbCr with one interleaved scan, up to
16 MiB and 16,384 pixels per side, in 4:2:0 or horizontal 4:2:2 sampling.
`VE0` outputs planar `YU12` (`I420`) for both formats (verified on the host
in [4:2:2 programming checks](video-codecs.md#instruction-comparisons-verify-preparation-and-programming)
and on board port 3-1 for a saved 1080p 4:2:2 frame in
[G2D status](status/display-g2d.md#g2d)). Applications supply live
`ss_memory_acquire` source and destination spans (non-overlapping if sharing
one allocation) and keep them live until return. The owner copies the JPEG
into private cached memory and maps only private buffers for DMA.

IOMMU masters 6 and 7 share one page directory, mapping input read-only and
padded luma and chroma outputs write-only, each surrounded by unmapped 4 KiB
guard pages. Buffers are reused across frames and grow only when a larger
frame arrives (retiring the old mapping after drain before freeing pages).
The owner cleans input pages per frame, cleans and invalidates each output
allocation upon creation, enables `INTID 81` for the trigger (masked by the
ISR), checks idle status and both IOMMU masters, invalidates output cache
lines and copies tightly packed active rows into the application's `YU12`
buffer without DMA padding.

Validation refusals leave the decoder open. Failures once register programming
starts put the service into `FAULT`. Close ensures `INTID 81` is masked and
detaches both masters (before gating clocks on clean close, or after reset on
fault close). Reopening must reattach both masters even when private buffers
and IOVAs match the prior session. Ordinary images skip guard poisoning and
output SHA-256 hashing (`done.sha256` stays zero), while diagnostic builds
enable both.

## Faults after the first write

The owner serializes close with open and decode. A fault past the first write
retains hardware leases, marks the service unavailable and runs fault close
before returning `-1` (or during OS quiesce). `ss_video_decode_fault` keeps
the first fault record, and an uncontained failure reports to quiesce at site
`0x941` (`step << 24 | (value & 0xffffff)`). See
[failure-return design](designs/failure-return-audit.md#a-faulted-device-service-closes-before-it-reports)
and [binding close](video-platform.md#close).

[`checks/os-vdec-fault-return.py`](../checks/os-vdec-fault-return.py) verifies
lifecycle serialization, queued calls or stop during close, failed close
readback and uncertain-failure retention on the host. Near a deadline or stop,
a disarm can race an ISR that already cleared `armed` before publishing
completion, causing fault close to run conservatively. Physical fault recovery
under load remains unqualified.

## The programming as batches

The JPEG executor writes word 0, then batches words 2 through 657 in chunks of
64 under single register-lock holds, validating every offset before storing
and wrapping each batch in `DSB SY`. Byte writes at `0x11b` and trigger
`0x118` execute individually. [`checks/video-cold.py`](../checks/video-cold.py)
verifies batch boundaries, values and mutex behavior.

## The board record

Measurement builds (`SUNSTONE_VIDEO_DECODE_MEASURE=1`) fill a 6,120-byte
[`vdec_check_record`](../apps/vdec-check/record.h). The first 560 bytes hold
power-domain transition data, identity and open/close platform words, and the
decode section holds geometry, IOVAs, guard and IOMMU scan results, interrupt
counts, timestamps and all 661 register writes.
[`apps/vdec-check/host.py`](../apps/vdec-check/host.py) verifies the first
frame's pixels, device state and write trace against the cold model.

## Board stages

The `vdec-check` image decodes 64 frames of the 520-byte 48 × 32 JPEG fixture
on one open, verifying every frame matches the first 2,304-byte output while
the host checks frame 0 against an independent decoder. On port 3-1, the first
owner request took 642.0 µs through pixel publication, warm application calls
took a median of 343.8 µs (maximum 369.6 µs), and median trigger-to-IRQ time
was 12.8 µs, including diagnostic guards and hashing
([64-frame video record](evidence/video.jsonl)).

## Decode an H.264 or HEVC sequence

Link `sunstone-a733-os-video-decode` under `LIBRARIES` (JPEG is linked by
default). Call `sunstone_video_decoder(jpeg h264 hevc)` before
`add_sunstone_application` to select the codecs needed. Plain
`ss_video_decode_open` chooses the first linked codec in the order JPEG,
H.264, HEVC. Linking HEVC requires setting `SUNSTONE_HEVC_SOURCE` and
`SUNSTONE_HEVC_READER_SOURCE` to the `hevc-decode` and `h264-high` cache
directories.

Call `ss_video_decode_sequence_until` with complete Annex B pictures in
decoding order (up to 16 MiB input per call) and contiguous output space.
Begin each stream with parameter sets and an Instantaneous Decoder Refresh
(IDR) picture. Subsequent calls on the same open may continue with P pictures
referencing their predecessor. Serialize calls on one stream and close before
changing coded dimensions.

| Codec | Input | Output per picture | `first_picture_bytes` |
| --- | --- | --- | --- |
| H.264 Baseline or High | Up to 16 progressive pictures per call, coded through 1920 × 1088 | Packed visible `YU12`, 1.5 bytes per visible pixel | `0` |
| HEVC Main 8-bit | VPS, SPS, PPS and IDR (with optional P), then one P per continuation call | Packed `NV12`, 1.5 bytes per pixel | Input length for IDR alone, P start-code offset for IDR+P pair, `0` for continuation P |

HEVC uses the sequence parameter set (SPS) to specify which pixels to show.
The engine keeps the entire coded picture for prediction. After DMA drains,
the service copies just the visible rows, first luma and then interleaved Cb
and Cr. Use the returned width and height for each output. A 2038 × 1070
picture takes 3,270,990 bytes. Its packed stride of 2038 bytes needs padding
for [G2D conversion](g2d-os.md#source-format-and-the-job).

H.264 requires one Context-Adaptive Variable-Length Coding (CAVLC) slice per
picture, one short-term reference, consecutive frame numbers, Picture Order
Count (POC) type 2 or type 0 stepping by 2, and optional High-profile 8 × 8
transform (matching the board encoder). Both coded frame slots stay allocated
for prediction. For 1920 × 1080 output, `VE0` decodes 1,088 coded rows and
copies only the 1,080 visible rows (3,110,400 bytes).

[`apps/vdec-check/return-check.c`](../apps/vdec-check/return-check.c) reads
`/input/stream`. For `h264-decode`, it first decodes the embedded 48 × 32
JPEG, closes `VE0`, reopens for H.264 and decodes an IDR and two P pictures
(VGA from `fixture('vga')` in `checks/os-vdec-sequence.py`, 720p High from
the first 74,384 bytes of VE1 run `1796829691347889894-77fe8b17`, or 1080p
Baseline from the first 184,318 bytes of the full-HD fixture). For
`hevc-decode`, [`checks/hevc-decode-model.py`](../checks/hevc-decode-model.py)
builds `/input/stream` with three little-endian 32-bit P start-code offsets
followed by a four-picture 2048 × 1080 Annex B stream. The app submits IDR+P1,
then P2, then P3 across three calls on one open, reusing both reference slots.
[`apps/vdec-check/return-host.py`](../apps/vdec-check/return-host.py) checks
every packed output digest against FFmpeg.
