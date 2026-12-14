# Video, image codecs and deinterlacing

**Status: implemented.**

The OS exposes baseline JPEG decode and JPEG and H.264 encode. Returning
diagnostics measure H.264 and HEVC decode and DI301 deinterlacing.

**Board-qualified scope:** One returning board run decoded 64 exact 48-by-32 JPEG frames under a single
open on port 3-1. The board also decoded exact 48-by-32 H.264 and 640-by-480
HEVC picture pairs and processed an exact VGA DI301 WEAVE frame. Encoding runs cover JPEG through
1080p and H.264 at VGA and 720p. See the [video evidence](../evidence/video.jsonl)
and [DI301 evidence](../evidence/deinterlace-native.jsonl).

## Capabilities

| Capability | Scope | Measurement or limit |
| --- | --- | --- |
| VE0 cold start | Passed on port 3-1 at the vendor 624 MHz point | The sequence configures PLL_VE0 with N=78 and P0=3 once per power lifetime. [PLL design](../designs/video-pll.md) |
| Baseline JPEG decode | 64 exact frames on one open with INTID 81 and a clean return | The 48-by-32 fixture took 642.0 µs for the first owner request and 343.8 µs median from application submission to pixel publication across warm frames. Median warm trigger-to-IRQ was 12.8 µs. The API admits input up to 1920 by 1080. Larger-frame throughput and idle power remain open. [Decoder service](../video-decode-os.md#board-stages) |
| H.264 decode | Returning diagnostic board-qualified on a 48-by-32 Baseline IDR/P pair | Trigger to IRQ took 8.250 and 6.875 µs. Requests took 1.821 and 1.179 ms with exact packed YU12 output. The retained full-HD profile admits pictures up to 1920 by 1080 under its declared reference limits. [H.264 native](../history/h264-native-20261213.md) |
| HEVC decode | Returning diagnostic board-qualified on a 640-by-480 Main 8-bit IDR/P pair | Trigger to IRQ took 414.208 and 390.250 µs. Requests took 2.087 and 0.937 ms with exact packed NV12 output. [HEVC native](../history/hevc-native-20261213.md) |
| DI301 deinterlacing | Returning 640-by-480 WEAVE diagnostic board-qualified | START to IRQ took 1.710 ms and programming through output copy took 12.138 ms. All 460,800 NV12 bytes matched. [DI301 design](../history/deinterlace-native-20261213.md#the-returning-weave-probe-measures-one-completed-frame) |
| VE1 cold start | Passed on the board at the vendor 624 MHz point | The returning encoder acquires power domain 3 and programs PLL_VE1. [Encoder design](../designs/video-encode.md#the-cold-start-of-the-encoder) |
| JPEG encode | Board-measured YUV 4:2:0 formats and sizes through 1080p | Quality 75 streaming reached 871 pictures/s at VGA and 296 pictures/s at 720p. [Encoder design](../designs/video-encode.md#the-service-and-the-interface) |
| H.264 encode | Board-measured High-profile VGA and 720p streams | The measured streams reached 871 pictures/s at VGA and 316 pictures/s at 720p. FFmpeg decoded the outputs from four passing runs. [Video evidence](../evidence/video.jsonl) |

## Open work

1. Qualify sustained decode at larger JPEG sizes and validate fault recovery on the board.
2. Qualify H.264 and HEVC decode beyond the two-picture fixtures, including sustained execution and fault recovery.
3. Qualify DI301 motion-adaptive and temporal noise reduction output on the board.
4. Add encoder rate control, unique per-picture inputs and wider modes, quality and geometry.

## Evidence

Design: [video decoder PLL](../designs/video-pll.md) (`docs/evidence/video-pll.jsonl`).

Board results are records in `docs/evidence/video.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-video-20261101.md).

<!-- evidence-table:begin -->
27 records in `docs/evidence/video.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
