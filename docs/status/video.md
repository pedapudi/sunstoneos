# Video, image codecs and deinterlacing

**Status: implemented.**

Native JPEG, H.264, HEVC and DI301 paths have host, instruction or device-model evidence. One baseline JPEG decode in the OS image has matched its reference on the board; every other numerical device output is unqualified.

**Software evidence:** source.

**Board-qualified scope:** The OS decoder service's open, cold start and close on port 3-1, and one decode of the 48-by-32 baseline JPEG fixture at the CPU top points: 661 writes equal to the cold model, completion on INTID 81, both IOMMU masters fault-free and the 2,304 output bytes equal to the reference ([video-decode-os.md](../video-decode-os.md#board-stages)). The runner's record of the decode run is `host-error`, because the decoder's answer could not be saved; its measurements are host.py's reading of the run's output.

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| JPEG, H.264, HEVC decode and DI301 deinterlacing | host-tested | none | [video-codecs.md](../video-codecs.md), [video-platform.md](../video-platform.md) |
| Decoder cold start of PLL_VE0 at 624 MHz (N=78, P0=3) | host-tested | 5 writes and at most 109 reads, once per power lifetime | [design](../designs/video-pll.md), `video-pll-host` |
| Encoder cold start (PLL_VE1 at 624 MHz, power domain 3) | board-qualified, one run | PLL lock in 4 reads; 11 open writes and 7 close writes, once per power lifetime | [design](../designs/video-encode.md#the-cold-start-of-the-encoder), `video-encode-cold` |
| Numerical device output, baseline JPEG in the OS image | board-qualified, one fixture | trigger to INTID 81 13.5 us; decode request 4.34 ms with the programming batched (8.06 ms with single writes) | [video-decode-os.md](../video-decode-os.md#board-stages) |
| JPEG encode service (`video-encode` class, venc-check application) | board-run: any size to 1920 by 1080 tried, four 4:2:0 formats, qualities 10 to 99, streaming | 871 pictures per second at 640 by 480 and 296 at 1280 by 720, owner CPU 6 and 3.6 percent of the encode, p99 latency 2.30 and 6.76 ms; the smooth picture's PSNR is within 0.17 dB of a prediction that carries the device's measured DC rounding (luma q=8, 16, 32 and chroma q=9 measured; chroma at other qualities not yet) | [design](../designs/video-encode.md#the-service-and-the-interface) |
| Numerical device output, H.264, HEVC and other JPEG inputs | open | none | open work 1 |

## Open work

1. Qualify physical arithmetic, cache visibility, confinement, interrupts, drain, output and recovery for every codec.
2. Allow more than one decoded frame per image lifetime; OS decode accepts one, and repeated-frame throughput, IRQ completion, CPU cost and idle power are open in the [real-time audit](driver-realtime-audit.md).
3. Add H.264 fields, wider formats, long-term B references and unrestricted streaming; add HEVC Main10, larger geometry, slices, tiles, wavefront parallel processing and B pictures.
4. Add encoder rate control, unique per-picture inputs and wider modes, quality, geometry and repetition.
5. Replace modeled entropy, completion and reference contents with device results; programming matches the pinned vendor-library reference.

## Evidence

Design: [video decoder PLL](../designs/video-pll.md) (`docs/evidence/video-pll.jsonl`).

Board results are records in `docs/evidence/video.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-video-20261101.md).

<!-- evidence-table:begin -->
22 records in `docs/evidence/video.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
