# Display and G2D

**Status: implemented.**

The native display paths implement HDMI, DSI and DisplayPort scanout.
Physical display timing and sink output are open. The retained images need
a reviewed return path. No MIPI panel is attached or selected.

**Software evidence:** host, source.

**Board-qualified scope:** the OS-image G2D service on port 3-1: open and close (run `1794705812820143004-c987f8e7`), one ARGB8888 fill through IOMMU master 10 with INTID 83 completion (run `1794714427314630502-a44050c7`), two copies in one session, one converting ARGB8888 to BGRA8888 (run `1794725199336568290-5c9e9da6`), exact ARGB8888 rotates at 0, 90, 180 and 270 degrees through the rotate module (run `1794743298175050163-4ed14c80`), and NV16-to-ARGB8888 conversion of a 640 by 480 frame with all four derived tables through csc0, plus scaling to 320 by 240 and 224 by 224 (run `1794754244027087094-2256ed85`).

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| G2D command builder and display-ring CPU span validation | host-tested | accepted pages byte-identical to the earlier builder | [design](../designs/display-command-admission.md), `display-command-admission-host` |
| DisplayPort, four lanes at 5.4 Gb/s, 1280 by 720 at 60 Hz | implemented | 22 matching PHY traces and 1483 preparation operations in archived models | [design](../designs/displayport-top-rate.md), `displayport-top-rate-host` |
| OS-image G2D fill through IOMMU master 10, INTID 83 completion ([g2d-os.md](../g2d-os.md#operations)) | board-qualified on 3-1 | 420 by 271 surface, CRC as predicted; launch to interrupt 11.5 us | `1794714427314630502-a44050c7` |
| OS-image G2D copy, unconverted and ARGB8888 to BGRA8888, two operations in one session ([g2d-os.md](../g2d-os.md#operations)) | board-qualified on 3-1 | 395 by 257 surfaces, CRC and 12 samples as predicted; alpha-0 pixels written as 0; launch to interrupt 130.5 us for 32,148 pixels | `1794725199336568290-5c9e9da6` |
| OS-image G2D copy of alpha-0 pixels on four alternative blender configurations ([g2d-os.md](../g2d-os.md#copy-paths)) | board-measured on 3-1 | none copies exactly: three write 0x00000000 like the vendor path, and the premultiplied words multiply colour by alpha | `1794732202569746479-c9b5e324` |
| OS-image G2D rotate of ARGB8888 at 0, 90, 180 and 270 degrees through the rotate module ([g2d-os.md](../g2d-os.md#first-rotate-stage)) | board-qualified on 3-1 | 96 by 40 rectangle, every CRC as predicted, alpha-0 pixels copied exactly; 90 turns clockwise; launch to interrupt 16 to 23 us | `1794743298175050163-4ed14c80` |
| OS-image G2D convert of NV16 camera frames to RGB with scaling, four YUV-to-RGB tables derived from the BT.601 and BT.709 matrices ([g2d-os.md](../g2d-os.md#third-conversion-stage)) | board-qualified on 3-1 | 640 by 480 in 1050 us (292 Mpixel/s) with every table, every CRC as predicted; luma 0 to 255 kept through csc0, rounding to nearest; scales to 320 by 240 and 224 by 224 in 1039 us, equal to the scaler model; one A76 in scalar C without NEON 2478 us | `1794754244027087094-2256ed85`, `1794752244516494656-bd8feb22`, `1794749218366895381-6f184f31` |
| OS-image G2D convert of packed 4:2:2 frames (YUYV, UYVY, YVYU, VYUY) to RGB with vertical scaling through the vendor's linear vertical bank ([g2d-os.md](../g2d-os.md#packed-conversion-stage)) | board-measured on 3-1 | 640 by 480 YUYV and UYVY in 1050 us (292 Mpixel/s), every CRC as predicted, codes 0x20 and 0x21 are YUYV and UYVY; the 224 by 250 linear scale equals the model, edge rows included; the Lanczos vertical variant never finished (100 ms timeout); the random-frame scales did not run | `1794764737608773205-864354f2` |
| HDMI output controller and retained G2D images | implemented | archived host results | [HDMI framebuffer](../history/hdmi-framebuffer-20261213.md), [G2D](../history/g2d-20261213.md) |
| Immutable DE replay and DSI scanout composition | host-tested | ordered RCQ replay and separate frame-end observation in register models | [display engine](../display-engine.md), [scanout](../display-scanout.md) |
| Visible sink output and physical pixels | open | none | open work 1 and 2 |

## Display outputs

**Board-qualified scope:** None.

**Software evidence:** host, source.

The display engine check compares register images with the vendor source.
The native DSI host fixture models ownership, PHY and timing setup.
HDMI and DisplayPort output lack physical timing or sink evidence.
The current GPU-to-HDMI replay image needs an admitted HDMI link and a
run with whole-board power removal.
[Display engine](../display-engine.md), [native DisplayPort](../history/displayport-native-20261213.md),
[GPU-to-HDMI preparation](../history/gpu-display-preparation-20261213.md).

## G2D

**Board-qualified scope:** the OS-image G2D service on port 3-1: open and close (run `1794705812820143004-c987f8e7`), one ARGB8888 fill through IOMMU master 10 with INTID 83 completion (run `1794714427314630502-a44050c7`), two copies in one session, one converting ARGB8888 to BGRA8888 (run `1794725199336568290-5c9e9da6`), exact ARGB8888 rotates at 0, 90, 180 and 270 degrees through the rotate module (run `1794743298175050163-4ed14c80`), and NV16-to-ARGB8888 conversion of a 640 by 480 frame with all four derived tables through csc0, plus scaling to 320 by 240 and 224 by 224 (run `1794754244027087094-2256ed85`).

The two 395 by 257 blits on port 3-1 use 282 by 114 and 172 by 48 rectangles. With rectangle cache maintenance, the first owner request took 1,031 µs, including 359 µs to attach the IOMMU. The second took 106 µs with the mapping warm. G2D ran at 300 MHz and completed the operations in 131 and 38 µs from launch to interrupt. Both output and source CRCs matched. [Paired board records](../evidence/display-g2d.jsonl)

**Software evidence:** host, source.

The OS-image service is described in [g2d-os.md](../g2d-os.md). Exact copies of camera frames and packed sensor data use a rotate at 0 degrees; the blit treats alpha as coverage. NV16-to-RGB conversion and scaling are board-qualified: the builder converts with csc0 at pipe 0's input, the blender in RGB, and tables derived from the BT.601 and BT.709 matrices that round to nearest (run `1794754244027087094-2256ed85`, [third conversion stage](../g2d-os.md#third-conversion-stage)). Behaviour change from the vendor's path: luma below 16 now reaches the table unchanged, so limited-range pixels with luma below 16 and non-neutral chroma convert to the matrix's value instead of the value for luma 16, full-range BT.709 no longer subtracts 16, and every table rounds to nearest instead of down. Blending, flipped rotates, YUV rotates, the X-byte formats and the retained native paths are host-tested or open.

## Open work

1. Show visible sink output and physical pixels; qualify DMA visibility, IRQ delivery, electrical timing and recovery.
2. Establish DisplayPort negotiation: analog and SERDES authority, AUX clock, board revision, orientation, link training and sink output.
3. Obtain panel-bound electrical, PLL, rail and wiring evidence, and the DSI read transactions.
4. Add per-access ownership checks to the G2D command path.
5. Finish the packed conversion stage ([g2d-os.md](../g2d-os.md#packed-conversion-stage), apps/g2d-convert). Run `1794764737608773205-864354f2` qualified the byte orders and the linear vertical bank; the Lanczos vertical variant timed out, which stopped the run before the random-frame scales.
   - Next: remove the Lanczos variant (`A733_G2D_CONVERT_LANCZOS_VERTICAL`, `SUNSTONE_G2D_CONVERT_VARIANTS` for g2d-convert) and ops 4 and 6 from apps/g2d-convert, then run the frame-Q linear scale.
   - Then add to that application a 1920 by 1080 YUYV frame scaled to 224 by 224 and a 1280 by 720 frame scaled to 640 by 360, generated on the board, each predicted by apps/g2d-convert/host.py, with the engine time reported (about 7 ms at 1080p at 296 Mpixel/s).
   - Then make a USB camera frame one surface for the engine. drivers/usb's UVC path (uvc.c) delivers a frame as up to 1024 payload spans in transfer buffers. Measure a CPU gather into a large-region surface against a descriptor chain of the DMA controller (drivers/dma) copying each span, on the board, and keep the faster.
   - Then parse the UVC colour-matching descriptor through the camera class interface, so that the matrix and range come from the camera.
   - Then convert MJPEG frames, which ss_usb_camera_decode turns into I420 (code 0x2a), through the engine.
6. Close the window in which an application request posted just before a quiesce opens the device after the quiesce closed it, for the video decoder (`call` in apps/os/video_decode.c tests `quiesce_wanted` and then posts; a quiesce that sets it between the test and the post finds no request, and the owner's next `serve` opens the device). The G2D has no such window since it uses the shared device owner, whose queue answers a call that arrives after the stop with -1 (checks/device-owner.py). Next step for the decoder: refuse an OPEN in `serve` while `quiesce_wanted` is set, and add the interleaving to checks/os-vdec-fault-return.py.
7. Measure a SIMD conversion on one A76. The existing board comparison used scalar C. RGB888 output, NV12 input, YUV rotation, flips, mixed mixer and rotation jobs and translucent solid backgrounds still need physical evidence.

## Evidence

Designs: [command span validation](../designs/display-command-admission.md) (`docs/evidence/display-command-admission.jsonl`) and [DisplayPort top rate](../designs/displayport-top-rate.md) (`docs/evidence/displayport-top-rate.jsonl`).

Board results are records in `docs/evidence/display-g2d.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-display-g2d-20261101.md).

<!-- evidence-table:begin -->
15 records in `docs/evidence/display-g2d.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1794711214889069759-0a9ae5d4` | 2026-11-14 | 3-1 | `46ba128398d1` | watchdog-reset | failed | run_total 22.425 s, run_total 22.42 s |
| `1794705812820143004-c987f8e7` | 2026-11-15 | 3-1 | `6708922d8244` | returned | passed | run_total 46.225 s, version 0 x10112114raw, open_time 7945 us, row_request_to_on 39 us, close_after_open 133 us, status_reads 2, pck_command 0 us, run_total 46.2 s |
| `1794714427314630502-a44050c7` | 2026-11-15 | 3-1 | `4bc97e09e7b6` | returned | passed | run_total 22.072 s, open_time 212 us, attach 197 us, submit_to_launch 688 us, launch_to_irq 11.5 us, irq_to_done 116 us, submit_to_done 815 us |
| `1794722460072814405-2b77c3eb` | 2026-11-15 | 3-1 | `b660bab97963` | returned | failed | run_total 22.382 s, attach 332 us, launch_to_irq 130.2 us, submit_to_done 1112.4 us |
| `1794723622887180087-445859c1` | 2026-11-15 | 3-1 | `58fa4183c75c` | returned | failed | run_total 22.545 s, attach 332 us, launch_to_irq 129.9 us, submit_to_done 1112.4 us |
| `1794725199336568290-5c9e9da6` | 2026-11-15 | 3-1 | `916988f84c39` | returned | passed | run_total 23.279 s, attach 332 us, launch_to_irq_op1 130.5 us, launch_to_irq_op2 36.4 us |
| `1794732202569746479-c9b5e324` | 2026-11-15 | 3-1 | `8e5cdd4c6929` | returned | passed | run_total 34.691 s, reset 12.956 s, launch 6.516 s, launch_to_irq_vendor 20.875 us, launch_to_irq_no_fill 18.833 us |
| `1794743298175050163-4ed14c80` | 2026-11-15 | 3-1 | `7a078999890f` | returned | passed | run_total 25.468 s, launch_to_irq_max 23.46 us, launch_to_irq_min 16.25 us |
| `1794749218366895381-6f184f31` | 2026-11-15 | 3-1 | `31ab76340302` | returned | failed | run_total 22.405 s, launch_to_irq_601_limited 1050.46 us, launch_to_irq_709_full 1049.08 us, engine_rate 292.4 Mpixel/s, cpu_first 2717.96 us, cpu_best 2695.96 us |
| `1794752244516494656-bd8feb22` | 2026-11-15 | 3-1 | `40ef88476734` | returned | passed | run_total 24.082 s, launch_to_irq_vendor 1050.79 us, launch_to_irq_csc0 1049.21 us, launch_to_irq_scale_320 1039.33 us, launch_to_irq_scale_224 1038.38 us, engine_rate 292.4 Mpixel/s, cpu_first 2670.5 us, cpu_best 2646.46 us |
| `1794754244027087094-2256ed85` | 2026-11-15 | 3-1 | `5157921030ce` | returned | passed | run_total 28.557 s, launch_to_irq_bt709_full 1050.54 us, launch_to_irq_bt601_full 1049.13 us, launch_to_irq_bt709_limited 1049 us, launch_to_irq_bt601_limited 1049.04 us, launch_to_irq_scale_320 1039.63 us, launch_to_irq_scale_224 1037.88 us, engine_rate 292.4 Mpixel/s, cpu_first 2478 us, cpu_best 2478 us |
| `1794764737608773205-864354f2` | 2026-11-15 | 3-1 | `1fcf2fb55387` | returned | failed | run_total 24.331 s, op1_engine_us 1050.4 us, op2_engine_us 1048.3 us, op3_engine_us 1038.8 us, op1_mpixel_per_s 292.5, cpu_best_us 2536.5 us, total_run_s 24.33 s |
| `1796968959550030953-49f5315a` | 2026-12-11 | 3-1 | `2246fbdc42a8` | returned | passed | run_total 23.088 s, first_owner 1147 us, first_attach 358 us, warm_owner 294.5 us, first_engine 131.458 us, warm_engine 38.167 us |
| `1796969589177965052-4ea1af11` | 2026-12-11 | 3-1 | `3eae07efae40` | returned | passed | run_total 24.57 s, first_owner 1149.12 us, first_attach 360 us, warm_owner 297.458 us, first_engine 130.958 us, warm_engine 38.333 us |
| `1796969668721552047-b4090851` | 2026-12-11 | 3-1 | `d3918e51fa7e` | returned | passed | run_total 22.95 s, first_owner 1031.25 us, first_attach 359 us, warm_owner 105.708 us, first_engine 131.167 us, warm_engine 37.917 us |
<!-- evidence-table:end -->
