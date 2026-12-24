# Display and G2D

The OS image drives mini-HDMI through the display service and exposes G2D through
a separate application service. DSI and DisplayPort have component drivers.
The service checks fixed-panel timings and reads DisplayPort hot plug from
the Type-C provider when alternate mode is enabled. Both connectors lack a
scanout path.

For headless deployments, [omit display at build time or skip its task
at boot](../os-image.md#choosing-device-support). On port 3-1 the RAM boot
with `disable=display` returned `-1` for both output enumeration and the
information query. Physical scanout still needs a connected monitor.

## Display outputs

| Output | Implemented and host-checked scope | Physical scope |
| --- | --- | --- |
| Mini-HDMI | One OS owner probes hot plug, requires a complete EDID read and admits 720p and 1080p CTA timings with XRGB8888 or RGB565. The service starts with black and flips an application surface through the display engine's register command queue. The host check covers mode admission, flips, extent remapping, normal shutdown and fault reporting. [Service](../os-device-services.md#display-outputs), [host check](../../checks/display-service.c) | On port 3-3 with no monitor, `display-test` returned normally after listing the three connectors, reporting mini-HDMI disconnected and no fault (queue run `1797259233716568780-09fd7ce7`). Sink EDID, active scanout, field interrupts, flip timing and active-output shutdown still need board evidence. |
| LCD (DSI1) | The board routes four lanes. PHY, commands, video timing and the panel contracts are implemented as components. The [TCON LCD host check](../../checks/a733-tcon-lcd.py) exercises timing, route setup and controller start and stop. The composed standalone image and its fixture are retired. [DSI video](../dsi-video.md), [panel contracts](../display-classes.md#the-selected-panel-remains-separate-from-board-wiring) | No panel is selected or attached. Panel commands, signaling, backlight and returning scanout remain open. |
| TYPEC24 (DisplayPort) | Retained component source programs a four-lane 5.4 Gb/s link for advertised 720p and 1080p timings, reads sink capabilities over AUX and trains the link before starting an armed pixel source. Archived host models cover both orientations and retained fault handling. The display service reads negotiated hot plug only in the opt-in Type-C profile. The standalone image is retired. [Top-rate design](../designs/displayport-top-rate.md), [model evidence](../evidence/displayport-top-rate.jsonl) | Actual board revision, Type-C negotiation, orientation, HPD, AUX and COMB0/SERDES ownership, link training, scanout and return remain open. A suitable Type-C sink is required. |

The HDMI owner holds up to four distinct allocations for IOMMU master 8 and
cleans each frame unless it is uncached. Multiple frames within one allocation
share its mapping. TCON TV0 field interrupts (INTID 89) wake the owner to check
for a fresh command queue completion and verify the layer registers.
A timeout or mismatched register blocks further submissions and retains
the command page and every mapped allocation. Applications keep submitted
frames immutable through shutdown because the register updates do not
establish that earlier pixel reads have finished.

For a connected output with a completed flip, shutdown queues a layer
disable and waits for a later display engine frame end. Unplug or an
unresolved flip skips this step. Even if timing stops during the wait,
the owner proceeds to mute HDMI, retire the field interrupt and stop
the display engine. It waits one frame interval and verifies local reset
before detaching the IOMMU master and releasing allocations. A failed
reset or detach retains the allocations and returns a shutdown failure.
Power domains 1 and 10 stay on.

The owner samples the hot-plug signal when listing outputs, reading modes
and admitting a frame. A low signal clears the saved modes and triggers
shutdown if scanout is active. After reconnection the application must set
a mode again. A disconnect between samples can go undetected.
[HDMI owner](../../apps/os/display.c), [mapping provider](../../apps/os/display-power.c)

The host model covers repeated flips, allocation capacity, stale completion,
incorrect layer address, missing frame interrupts, disconnect and reconnect,
and failed reset and detach. Hot plug
during scanout, physical pixels and buffer retirement
remain unqualified. A connected-sink run needs a monitor preferring 1080p60
to verify the bars, flips and active-output shutdown. DSI and DisplayPort
need OS owners that compose their panel or Type-C provider with scanout and
shutdown.

For [HDMI playback](../../include/sunstone_audio_stream.h), set a video
mode first. Use `ss_hdmi_audio_reserve` for each part of a 48 kHz stereo
stream with signed 16-bit samples. The DMA task borrows the sampler only
when the sink advertises compatible audio. Flips may continue. Stop playback
before changing modes or turning video off. If either task detects unplug,
the display service blocks new flips and keeps the frames until the sampler
returns and video shutdown succeeds. The host model checks audio packet
transmission enables, mute, clock gating and unplug during playback.
Use [the display test with PCM input](../i2s.md#hdmi-output) to verify
the signal and the end of playback at a receiver.

## G2D

The [OS service](../g2d-os.md) submits one job at a time at 300 MHz and waits for
INTID 83. It uses IOMMU master 10. The command builder checks CPU span overlap
and address wrap before construction. [Command admission evidence](../evidence/display-command-admission.jsonl)

| Operation | Board-demonstrated scope on port 3-1 unless noted |
| --- | --- |
| JPEG decode to scaled colour | VE0 decoded a saved 1920 × 1080 4:2:2 JPEG. Packing the active rows into the YU12 buffer read by G2D took 866 µs of the 13.648 ms decode. All 129,600 ARGB words matched the CPU calculation from those planes. [Frame 32](../evidence/display-g2d.jsonl) `1797982055395693644-c9bf8b12`. |
| VE0 restart with G2D active | [Alternating 1080p replay](../g2d-os.md#reusing-both-surfaces-across-a-decoder-restart) verified 60 frames over two opens. Decode through conversion averaged 20.454 ms and peaked at 21.646 ms. Including CRCs and restart, replay took 1.811 s (33.12 frames/s). [Record](../evidence/display-g2d.jsonl) `1797923489883984439-f3efc280`. |
| Open, close and fill | Returning open and close. ARGB8888 fill matched the expected CRC and completed 11.5 µs after launch. |
| Blit | Two jobs in one session, including ARGB8888 to BGRA8888. The blender zeroes fully transparent pixels. With rectangle cache maintenance the measured owner times were 1,031 µs for the first blit, including 359 µs for IOMMU attach, and 106 µs for the warm blit. |
| Padded 1080p blit | Three copies from the center of a 2560 × 1440 source to a 1920 × 1080 output used independent strides of 10,368 and 7,744 bytes. The engine took 7.814–7.817 ms per copy. Every pixel and padding word matched as the physical buffers changed. [Evidence](../evidence/display-g2d.jsonl) `1798052119998292600-731c2db2`. |
| Rotate | Exact 96 by 40 ARGB8888 rectangle at 0, 90, 180 and 270 degrees, including alpha-zero pixels. Use 0 degrees for an exact copy of data carried in 32-bit pixels. On 3-3, [horizontal, vertical and combined flips](../g2d-os.md#first-rotate-stage) at zero degrees preserved every byte. A blit between flips cleared transparent pixels. The application released both allocations after close. |
| Flips after a 90-degree clockwise turn | On 3-3, [horizontal and vertical flips](../g2d-os.md#flips-after-a-clockwise-quarter-turn) reversed output columns and rows respectively. Both 40 by 96 ARGB8888 images matched every pixel. |
| NV16 conversion | All four BT.601/BT.709 range tables matched the model for 640 by 480 NV16 to ARGB8888 at about 1,050 µs. Downscales to 320 by 240 and 224 by 224 matched on a frame with identical rows. On 3-3, [varying rows at 640 by 480](../g2d-os.md#nv16-scaling-with-varying-rows) matched every word at 224 by 224 with Lanczos vertical luma and linear vertical chroma filtering. |
| Planar 4:2:0 conversion | YU12 to ARGB8888 matched both BT.601 full-range colours and all guard bytes at 128 by 128 and 64 by 64. The first job took 336.583 µs including 117 µs for attach. The second took 134.667 µs. See `1797918681502834857-ac16a83e`. |
| Packed 4:2:2 conversion | At 640 by 480, only the requested YUYV, UYVY, YVYU or VYUY order matched every even pixel and both sampled rows. On 3-3, [generated YUYV frames](../g2d-os.md#packed-conversion-stage) from 640 by 480, 1920 by 1080 and 160 by 120 matched every word at 224 by 224. The 160 by 120 enlargement took 224.708 µs from submission to completion. |

[Board records](../evidence/display-g2d.jsonl)

The G2D operation check models refusals, timeouts, cache maintenance and shared
mixer/rotator interrupts. The owner holds each source and destination
allocation in the ledger through completion and cache handback. A failed
stop retains the holds while the hardware may still access the buffers.
Recovery from a fault during mixed operation, more RGB byte orders,
NV16 coarse decimation and live camera conversion still
require physical evidence. The [planar conversion path](../g2d-os.md#camera-frame-conversion)
accepts the JPEG decoder's YU12 (I420) output with an even height and
suitable pitch. Tightly packed rows require a width divisible by eight.
On 3-1 the owner rejected an incomplete JPEG in 529.333 µs before
submission. The previous answer and both guarded surfaces were unchanged.
The full second frame succeeded and all 60 frames passed across two
decoder sessions at 32.95 frames/s including checks and restart.
[Record](../evidence/display-g2d.jsonl) `1797925536772434134-8b7f96a0`.
Qualify additional scale ratios and sustained live input.
NV12 input and YUV rotation remain unsupported.

## Evidence

Designs: [command span validation](../designs/display-command-admission.md) (`docs/evidence/display-command-admission.jsonl`) and [DisplayPort top rate](../designs/displayport-top-rate.md) (`docs/evidence/displayport-top-rate.jsonl`).

Board results are records in `docs/evidence/display-g2d.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
36 records in `docs/evidence/display-g2d.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
| `1797258793203367683-e443d16a` | 2026-12-14 | 3-3 | `5dbeb2a4b7ec` | watchdog-reset | failed | run_total 49.455 s |
| `1797259092521154405-97b538b4` | 2026-12-14 | 3-3 | `0aca74a2da9e` | returned | passed | run_total 34.462 s |
| `1797259233716568780-09fd7ce7` | 2026-12-14 | 3-3 | `ed6f39670b92` | returned | failed | run_total 34.862 s, outputs 3, connected 0, flips 0 |
| `1797918538653446155-82739fd4` | 2026-12-21 | 3-1 | `4db240d29553` | returned | failed | run_total 18.073 s, jobs 2 |
| `1797918681502834857-ac16a83e` | 2026-12-21 | 3-1 | `f191d432116a` | returned | passed | run_total 18.059 s, jobs 2, full_owner 336.583 µs, half_owner 134.667 µs, first_attach 117 µs |
| `1797918820064208758-07f43970` | 2026-12-21 | 3-1 | `470bd0319632` | returned | failed | run_total 18.367 s, jobs 4, random_owner 1112.75 µs |
| `1797919171817707322-e774e994` | 2026-12-21 | 3-1 | `11efcf283e8a` | returned | passed | run_total 18.476 s, jobs 4, checked_pixels 50176, mismatches 0, random_owner 1112.92 µs, random_launch_to_irq 1036.38 µs |
| `1797920440697655134-ae2e65e2` | 2026-12-21 | 3-1 | `96bcf22b8278` | returned | failed | run_total 22.377 s, width 1920 px, height 1080 px, wrong_pixels 5642 pixels, decode 14043.9 µs, convert 7407.67 µs |
| `1797920665544171161-e695ac3f` | 2026-12-21 | 3-1 | `96bcf22b8278` | returned | passed | run_total 22.127 s, pixels 129600 pixels, wrong_pixels 0 pixels, max_y_error 1 code, decode 13667.2 µs, convert 7405.75 µs, handoff_with_crc 12084.2 µs, total 33157.2 µs |
| `1797923082580537391-cb1b6dcd` | 2026-12-21 | 3-1 | `d4f08e3ac886` | watchdog-reset | failed | run_total 23.27 s, completed 30 frames, sessions 1, failed_frame 31, decoder_fault 21, request 250041 µs |
| `1797923489883984439-f3efc280` | 2026-12-21 | 3-1 | `57a4379145dd` | returned | passed | run_total 23.741 s, verified 60 frames, sessions 2, elapsed 1.81136e+06 µs, rate 33.124 fps, pipeline_mean 20454 µs, pipeline_max 21646.2 µs, over_period 0 frames |
| `1797925536772434134-8b7f96a0` | 2026-12-22 | 3-1 | `655f533ca50f` | returned | passed | run_total 23.739 s, completed 60 frames, refusal 529.333 µs, pipeline_mean 20445.4 µs, pipeline_max 21634.7 µs, rate 32.95 fps |
| `1797927718463229219-f34fc304` | 2026-12-22 | 3-1 | `3ad0480d5961` | returned | passed | run_total 18.506 s, formats 4 formats, jobs 6 jobs, yvyu 1048.12 µs, vyuy 1048.67 µs, scaled_words 50176 words, interrupts 6 IRQs, stray 0 IRQs |
| `1797953051433210161-f7230e9b` | 2026-12-22 | 3-3 | `ade02874e35f` | returned | passed | run_total 18.804 s, jobs 8 jobs, interrupts 8 IRQs, stray 0 IRQs, attachments 1 attach, mismatches 0 pixels, released 2 allocations |
| `1797953276779642505-2f8538c8` | 2026-12-22 | 3-3 | `fcad218390bc` | returned | passed | run_total 19.316 s, jobs 7 jobs, interrupts 7 IRQs, stray 0 IRQs, hd_output 50176 words, hd_mismatches 0 words, hd_launch_to_irq 6911.42 µs, hd_submit_to_done 7183.29 µs |
| `1797956143671677583-b61356af` | 2026-12-22 | 3-3 | `e0976fe57af5` | returned | passed | run_total 18.274 s, jobs 10, interrupts 10 IRQs, stray 0 IRQs, horizontal_output_errors 0 pixels, vertical_output_errors 0 pixels, horizontal_input_errors 3840 pixels, vertical_input_errors 3840 pixels, horizontal_launch_to_irq 16.667 µs, vertical_launch_to_irq 16.833 µs |
| `1797957580594210160-3e6f74bb` | 2026-12-22 | 3-3 | `4e291547c0cf` | returned | passed | run_total 19.344 s, jobs 8, interrupts 8 IRQs, stray 0 IRQs, attachments 1, upscale_output 50176 words, upscale_mismatches 0 words, upscale_launch_to_irq 177.667 µs, upscale_submit_to_done 224.708 µs |
| `1797967795111727318-09538317` | 2026-12-22 | 3-3 | `df2087c99cc2` | returned | passed | run_total 18.742 s, jobs 9, interrupts 9 IRQs, stray 0 IRQs, attachments 1, nv16_output 50176 words, nv16_mismatches 0 words, nv16_launch_to_irq 1038.54 µs, nv16_submit_to_done 1124.92 µs |
| `1797982055395693644-c9bf8b12` | 2026-12-22 | 3-1 | `00ee5774379c` | returned | passed | run_total 22.522 s, pack_yu12 866.083 µs, irq_to_publication 1040 µs, decode 13648.1 µs, convert 7405.33 µs, decode_to_convert 33125.9 µs, wrong_pixels 0 |
| `1798052119998292600-731c2db2` | 2026-12-23 | 3-1 | `c3adda2cdea1` | returned | passed | run_total 20.232 s, copies 3 frames, word_mismatches 0, iommu_attachments 1, engine_min 7813.79 us, engine_max 7817.08 us |
| `1798056008477490454-14ed0540` | 2026-12-23 | 3-1 | `36fbd232e6bf` | returned | passed | run_total 18.327 s, refused_calls 2 calls |
<!-- evidence-table:end -->
