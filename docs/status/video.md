# Video, image codecs and deinterlacing

An image can link any combination of JPEG, H.264 and HEVC decoders.
Applications [select one codec per open](../video-decode-os.md) and close
the decoder before switching. On port 3-1, one boot decoded a JPEG,
closed the session and reopened the engine for three 720p High H.264
pictures. All four matched the reference pixels.
Applications can also encode JPEG and H.264 and use the DI301 deinterlacer.

## Capabilities

| Capability | Board-demonstrated scope | Measurement or limit |
| --- | --- | --- |
| JPEG to G2D | [Frame 32](display-g2d.md#g2d) from a saved 1080p USB capture. Luma was within one code of the software decode. Chroma was within one code of the paired source row range. | Decode 13.667 ms, scale to 480 × 270 in 7.406 ms, handoff and CRC 12.084 ms. This single frame gives no sustained rate. |
| VE0 JPEG resolution changes | One session on 3-1 decoded 48×32, 1920×1080 and 48×32 images. All three matched the reference output. | [Captured stream](../evidence/video.jsonl), `1797996480035962783-c33fec40`. The corrected host decoder verified the closed state offline. |
| VE0 restart with G2D open | Port 3-1 converted 60 alternating 1080p JPEGs across two decoder sessions. G2D reused the same YU12 and RGB surfaces. All guards and checksums matched. | [Replay](display-g2d.md#g2d) measured 33.12 frames/s including validation. |
| VE0 cold start | Port 3-1 at the vendor 624 MHz operating point | Open configures PLL_VE0 with N=78 and P0=3. A clean close permits a new JPEG open on the board. [PLL design](../designs/video-pll.md) |
| Baseline JPEG decode | 64 exact 48-by-32 frames under one public API open on port 3-1 | The first owner request took 642.0 µs. Warm application requests took a median of 343.8 µs through pixel publication, with a median of 12.8 µs from trigger to IRQ. Host checks cover larger images and portrait geometry. [Decoder service](../video-decode-os.md#board-stages) |
| H.264 decode | On 3-1, the IDR and two P pictures matched FFmpeg byte for byte for 720p High from the board encoder and 1080p Constrained Baseline with eight cropped rows. | [Video evidence](../evidence/video.jsonl) `1798051384249629973-d643f36a` and `1798051450904449385-9ed985ec`. Continuation across calls needs board verification. |
| HEVC decode | Main 8-bit 2048 × 1080 on port 3-1. Three calls decoded an IDR and three dependent P pictures, reusing both reference slots. | All four NV12 frames matched FFmpeg. With only the input cleaned on continuation, the third and fourth pictures reached the trigger 684 and 651 µs after the preceding copy, including time between calls. [Video evidence](../evidence/video.jsonl) `1798073035111524763-d35a3473`. |
| DI301 WEAVE | Standalone diagnostic on port 3-1 with one exact 640-by-480 NV12 frame | All 460,800 bytes matched. START to IRQ took 1.710 ms. Programming through output copy took 12.138 ms. [DI301 evidence](../evidence/deinterlace-native.jsonl) |
| DI301 WEAVE and MOTION service | Public API check on port 3-3 with 640-by-480 NV12 inputs and a moving bar | WEAVE recombined alternating rows. MOTION preserved top-field rows, interpolated bottom-field chroma and interpolated bottom-field luma where motion was detected. With fresh history it interpolated all bottom-field luma rows. Output field timing remains open. [OS deinterlacer](../os-device-services.md#di301-deinterlacer) |
| VE1 cold start | Port 3-1 at the vendor 624 MHz operating point | Open acquires power domain 3 and programs PLL_VE1. [Encoder design](../designs/video-encode.md#the-cold-start-of-the-encoder) |
| JPEG encode | Public API on port 3-1 with NV12, NV21, I420 and YV12 inputs across a test grid through 1080p | Quality 75 streaming reached 871 pictures/s at VGA and 296 pictures/s at 720p. [Encoder design](../designs/video-encode.md#the-service-and-the-interface) |
| H.264 encode | Fixed-QP High at VGA, 720p and 1080p on 3-1. FFmpeg decoded all 36 pictures at 1080p with minimum luma PSNR of 41.69 dB. | The 1080p queue delivered 143.3 pictures/s during encoding. [Video evidence](../evidence/video.jsonl) `1798051547635271126-36a00f5c`. This excludes source generation, capture and transport. |

The [encoder API](../../include/sunstone_video_encode.h) provides blocking
open and close and an ordered submit/reap queue for one producer task. The
encoder maps the application's input directly for both codecs. It writes
JPEG entropy data into the application's output and stages H.264 access units
in a private bitstream ring before copying them out. Reap all answers before
closing a stream to finish every picture. An early close reports any
unstarted pictures as failures after shutdown. After a clean close, reap all
remaining results before opening another stream. A device fault blocks further
opens until reboot. The host model switched from JPEG to H.264. On 3-1,
[run `1798134385447803059-bb266f51`](../evidence/video.jsonl) encoded
36 VGA H.264 pictures, closed the stream and reopened VE1 for JPEG.
The 14,054-byte JPEG matched the standalone capture byte for byte.

The [DI301 API](../../include/sunstone_deinterlace.h) provides blocking open,
run and close. It accepts NV12 up to 2048 by 1280 and maps application planes
for master 9. Host checks exercise job admission and compare register
programming. DI301 keeps the job's allocations mapped if interrupt masking
fails or an active engine cannot be reset. An idle engine can detach before
its gates close. If local shutdown fails, the service keeps its DE_SYS use
and parent clocks and refuses jobs. The [service check](../../checks/deinterlace-service.c)
covers retries after failed interrupt masking, reset and lease returns.

Keep both encoder allocations alive from the first
submission through close. The encoder takes ledger holds when it prepares
the first picture. A failed job becomes available to reap after the owner
has stopped DMA and returned the output to the CPU.

## Open work

1. Qualify sustained live JPEG decoding with varying lengths, dimensions
   and buffer growth. Check fault recovery on the board.
2. Qualify longer HEVC and H.264 groups, sustained
   decode, broader profiles and recovery under load.
3. Establish the MOTION output's field timing and behavior for both field
   orders. Temporal noise reduction and film detection need service
   interfaces and physical qualification.
4. Exercise encoder shutdown under load, then qualify distinct per-picture
   inputs, wider geometry and rate control.
5. Verify DI301 shutdown on the board with an interrupt in flight.
   Check DMA retirement and shared clock ownership through failure and
   recovery while another DE_SYS user remains active.

## Evidence

The [video decoder PLL design](../designs/video-pll.md) links to the PLL evidence.

Board results are records in `docs/evidence/video.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
45 records in `docs/evidence/video.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1794709569136470404-9a7b6a30` | 2026-11-15 | 3-1 | `34e7e5471665` | returned | failed | run_total 46.175 s |
| `1794712072331160946-bd447f26` | 2026-11-15 | 3-1 | `c1a4e4fcdd0b` | watchdog-reset | failed | run_total 23.471 s |
| `1794714415147688285-6b3ec3f5` | 2026-11-15 | 3-1 | `7d63776e0424` | returned | passed | run_total 21.826 s, entry_hold 75 us, hold_a 59 us, lock_wait 12 us, hold_b 99 us, owner_row_wait 7858 us, close 248 us |
| `1794742351867366265-ef057195` | 2026-11-15 | 3-1 | `ada5dab1fd38` | host-error | passed | cpu_l 1794 MHz, cpu_b 2002 MHz, dsu 1274 MHz, clock_wait 128955 us, writes 661 count, intid81_count 1 count, trigger_to_irq 13.5 us, irq_to_drained 42.1 us, to_trigger 4338.7 us, drained_to_written 3661.4 us, decode_request 8055.7 us, lock_reads 4 count |
| `1796819264526353770-c5a09965` | 2026-12-09 | 3-1 | `b8bf0d491c4d` | host-error | failed | run_total 18.318 s |
| `1796819447733440205-86e48741` | 2026-12-09 | 3-1 | `86fdea06bf95` | returned | failed | run_total 18.35 s |
| `1796819756193140099-a852ff17` | 2026-12-09 | 3-1 | `336399d0a5de` | returned | failed | run_total 18.248 s |
| `1796819813940715768-5a3698f8` | 2026-12-09 | 3-1 | `01e044fea3cf` | returned | passed | run_total 18.357 s |
| `1796819897856236995-4ca9133a` | 2026-12-09 | 3-1 | `931e722cc605` | returned | passed | run_total 18.553 s |
| `1796820439367476694-a5bd70ae` | 2026-12-09 | 3-1 | `e2e847241c9d` | returned | passed | run_total 18.97 s |
| `1796820822249137963-ae482e6a` | 2026-12-09 | 3-1 | `c77e4eccdaa0` | host-error | failed | run_total 20.761 s |
| `1796821147316476800-94b338c7` | 2026-12-09 | 3-1 | `57c9929cbb9c` | returned | passed | run_total 27.269 s |
| `1796824310868305956-27320de3` | 2026-12-09 | 3-1 | `cc5b6663b217` | host-error | passed | run_total 21.99 s |
| `1796824409619545820-6fd9fb67` | 2026-12-09 | 3-1 | `b68cfc7da746` | returned | passed | run_total 22.388 s |
| `1796825653925532711-6a3ca539` | 2026-12-09 | 3-1 | `2b5e517f8735` | returned | passed | run_total 18.272 s |
| `1796827255391715849-b5022301` | 2026-12-09 | 3-1 | `abae5a41cab6` | returned | failed | run_total 23.828 s, encode_time 1000 us, pictures 36 |
| `1796827667786622794-539caec8` | 2026-12-09 | 3-1 | `526cca50900f` | returned | failed | run_total 23.91 s, encode_time 1000 us, pictures 36 |
| `1796828064590632531-81b03e91` | 2026-12-09 | 3-1 | `f5fbf56e2128` | returned | passed | run_total 23.916 s, pictures_per_second 628, encode_time 1000 us, latency_p99 3179 us, owner_cpu_median 589 us, luma_psnr_min 45.67 dB |
| `1796828405693091129-3f2a7810` | 2026-12-09 | 3-1 | `324f8499cce2` | returned | passed | run_total 24.359 s, pictures_per_second 277, encode_time 2966 us, latency_p99 6502 us, owner_cpu_median 634 us, luma_psnr_min 44.23 dB |
| `1796829227791472139-ee95ad72` | 2026-12-09 | 3-1 | `29183c6c89a4` | returned | failed | run_total 23.888 s, pictures 36 |
| `1796829333865379295-f33c688f` | 2026-12-09 | 3-1 | `1dd9e2f58945` | returned | passed | run_total 23.999 s, pictures_per_second 871, owner_cpu_median 104 us, device_idle_gap 147 us, latency_p99 3217 us |
| `1796829691347889894-77fe8b17` | 2026-12-09 | 3-1 | `385eebdd4053` | returned | passed | run_total 24.259 s, pictures_per_second 316, owner_cpu_median 149 us, device_idle_gap 193 us, latency_p99 6563 us |
| `1796969422728745780-6a6ec6ed` | 2026-12-11 | 3-1 | `120b313d081f` | returned | passed | run_total 24.022 s, frames 64 count, before_owner_request 4341 us, first_owner_request 641.958 us, first_application_request 647.792 us, warm_application_median 343.792 us, warm_application_max 369.583 us, first_trigger_to_irq 13.458 us, warm_trigger_to_irq_median 12.833 us, first_irq_to_drain 41.292 us, first_drain_to_written 117.917 us, total 24.022 s |
| `1796979006008981193-2b06cdd5` | 2026-12-11 | 3-1 | `cc1c082ce246` | returned | passed | run_total 22.482 s, pictures 2 count, picture_bytes 2304 bytes, stray_irq 0 count, idr_trigger_to_irq 8.25 µs, p_trigger_to_irq 6.875 µs, idr_request 1821.21 µs, p_request 1179.21 µs, idr_completion_to_copy 77.208 µs, p_completion_to_copy 73.167 µs |
| `1796979061469368822-34925c2e` | 2026-12-11 | 3-1 | `b863bd9e1ec4` | returned | passed | run_total 26.043 s, pictures 2 count, picture_bytes 460800 bytes, stray_irq 0 count, idr_trigger_to_irq 414.208 µs, p_trigger_to_irq 390.25 µs, idr_request 2087.12 µs, p_request 936.917 µs, idr_completion_to_copy 208.833 µs, p_completion_to_copy 227.5 µs |
| `1797043960463492016-1ad88f26` | 2026-12-12 | 3-1 | `d9c26a31bb10` | returned | passed | run_total 22.761 s, idr_trigger_to_irq 8.208 µs, p_trigger_to_irq 6.458 µs |
| `1797043995395227495-7c445d49` | 2026-12-12 | 3-1 | `86020129a1fa` | returned | passed | run_total 24.33 s, idr_trigger_to_irq 416 µs, p_trigger_to_irq 389.7 µs |
| `1797255642790784268-baf0766c` | 2026-12-14 | 3-3 | `96a265ac6891` | returned | failed | run_total 46.38 s, weave_mismatches 0 bytes, motion_first 9357 bytes, motion_second 7504 bytes |
| `1797255878073446650-5c806405` | 2026-12-14 | 3-3 | `3168c718af60` | returned | failed | run_total 34.421 s, weave_mismatches 0 bytes, motion_first 9357 bytes, motion_second 7504 bytes, first_luma_rows 240, second_luma_rows 44, chroma_rows_each 120 |
| `1797996480035962783-c33fec40` | 2026-12-23 | 3-1 | `a49b48328ecd` | returned | passed | run_total 18.66 s, frames 3, first_request 526.083 µs, large_request 50190.1 µs, last_request 7907.5 µs, large_trigger_to_irq 11243.5 µs |
| `1798002867455070511-de06eb5d` | 2026-12-23 | 3-1 | `5159b33db0ea` | returned | passed | run_total 18.353 s, pictures 2 frames, idr_irq 8.5 µs, p_irq 6.542 µs |
| `1798002898887961672-00657ced` | 2026-12-23 | 3-1 | `b1f29dbf0277` | returned | passed | run_total 18.75 s, pictures 2 frames, idr_irq 414.625 µs, p_irq 388.5 µs |
| `1798005258372224324-57bb7421` | 2026-12-23 | 3-1 | `008ed95fd990` | returned | passed | run_total 18.442 s, sequences 2, pictures 4 frames, stray_irq 0 |
| `1798005297827132139-993a98db` | 2026-12-23 | 3-1 | `a5e692dffd6c` | returned | passed | run_total 19.279 s, sequences 2, pictures 4 frames, stray_irq 0 |
| `1798006386039714287-8a437e2a` | 2026-12-23 | 3-1 | `36f440eaaace` | returned | passed | run_total 19.091 s, pictures 3 frames, idr_irq 663.5 µs, p1_irq 685.167 µs, p2_irq 691.75 µs, request_to_copy 6841.54 µs, stray_irq 0 |
| `1798045092125268868-b68b4da4` | 2026-12-23 | 3-1 | `f27ade8fb5ee` | returned | passed | run_total 19.329 s, pictures 2, picture_bytes 460800, first_request_to_copy 1830.88 µs, stray_irqs 0 |
| `1798051384249629973-d643f36a` | 2026-12-23 | 3-1 | `d62276a3d134` | returned | passed | run_total 22.628 s, pictures 3 frames, picture_bytes 1.3824e+06 B, request_to_final_copy 12092.4 us, stray_irqs 0 |
| `1798051450904449385-9ed985ec` | 2026-12-23 | 3-1 | `d62276a3d134` | returned | passed | run_total 22.789 s, pictures 3 frames, picture_bytes 3.1104e+06 B, request_to_final_copy 23237.5 us, stray_irqs 0 |
| `1798051493169353219-1565e609` | 2026-12-23 | 3-1 | `2d8cad6a4d1d` | returned | passed | run_total 24.246 s, pictures 4 frames, picture_bytes 3.31776e+06 B, request_to_final_copy 21464.4 us, stray_irqs 0 |
| `1798051547635271126-36a00f5c` | 2026-12-23 | 3-1 | `410940c4c0f3` | returned | passed | run_total 21.214 s, pictures 36 frames, output_bytes 1.49197e+06 B, stream_rate 143.3 fps, luma_psnr_min 41.69 dB, latency_median 6962.7 us |
| `1798054389978516901-10542414` | 2026-12-23 | 3-1 | `5f686b647123` | returned | passed | run_total 23.196 s, pictures 3 frames, submissions 2 calls, pixel_bytes 9.95328e+06 B, stray_irq 0 |
| `1798061181610252670-8509e804` | 2026-12-23 | 3-1 | `b8e51bae4c0a` | returned | passed | run_total 22.763 s, pictures 4 frames, pixel_bytes 4.1495e+06 B |
| `1798063963247093642-f9ae2f69` | 2026-12-23 | 3-1 | `96e5816be54c` | returned | passed | run_total 24.736 s, pictures 4, calls 3, pixels 1.3271e+07 bytes, stray_irq 0 |
| `1798073035111524763-d35a3473` | 2026-12-24 | 3-1 | `24de8a1b31c5` | returned | passed | run_total 24.815 s, pictures 4, calls 3, pixels 1.3271e+07 bytes, stray_irq 0, p2_copy_to_trigger 684.042 µs, p3_copy_to_trigger 651.333 µs |
| `1798134385447803059-bb266f51` | 2026-12-24 | 3-1 | `3910271c8145` | returned | passed | run_total 20.202 s, h264_frames 36, h264_bytes 186204, jpeg_bytes 14054, jpeg_luma_db 48.36 |
<!-- evidence-table:end -->
