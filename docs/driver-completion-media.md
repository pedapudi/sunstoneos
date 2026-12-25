# Media register completion audit

The [original audit](driver-completion-audit.md) covered camera, display,
video, deinterlacing and G2D. A command can finish before the output is safe
to reuse. The owner must also check for errors and retire DMA access.
See [camera](status/camera-isp.md), [display and G2D](status/display-g2d.md)
and [video](status/video.md) for board results.

## Minimum waits account for rounded-down timestamps

Each minimum hold below adds one reported microsecond per
[the counter-rounding rule](driver-validation.md) while keeping its outer
deadline.

| Site | Required or source-selected interval | Audited treatment |
| --- | --- | --- |
| `a733_dsi_phy.c:wait_for` | 5 µs lock spacing, 20 µs lock settle, 1 µs analog settle | Targets use 6, 21 and 2 reported µs. |
| `ov5640.c:delay` | 5 ms power, 1 ms PWDN, 20 ms reset, table delays, 500 µs final timing | Checks overflow and adds 1 reported µs after each triggering callback completes. |
| `a733_dp_cadence.c` via the retired `wait_io` adapter | 5 µs, 10 µs, 1 ms, 10 ms and AUX/training intervals | Requires elapsed reported time strictly greater than request and refuses if no room remains before the deadline. |
| `a733_video_platform.c:prep_step` | 10 µs external reset hold (`ccu_reset.c:ccu_reset_reset`) | Checked 11 reported µs. |

The original fixture tracked true time in 24 MHz ticks, tested starting phases 0,
1 and 23 with 37-tick callbacks, and exercised deadline refusals.

## References identify the completion contract

Short source names map to cached roots under `~/.cache/sunstoneos/sources/`.

| Name | Cached root | Pin |
| --- | --- | --- |
| Camera | `camera/bsp/drivers/vin/` | [Camera](camera.md), [ISP0 manifest](../drivers/camera/isp0-sources.json) |
| Display | `display/bsp/drivers/drm/` | [sources.lock.json](../sources.lock.json) |
| HDMI | `hdmi-research/kernel/bsp/drivers/drm/sunxi_device/hardware/lowlevel_hdmi20/` | [sources.lock.json](../sources.lock.json) |
| DP | `displayport-native/bsp/drivers/` | [DisplayPort manifest](../drivers/display/displayport-sources.json) |
| Cedrus | `hevc-decode/cedrus_regs.h`, `hevc-decode/cedrus_h265.c`, `h264-native/cedrus_h264.c` | [HEVC manifest](../drivers/video/hevc/sources.json), [H.264 manifest](../drivers/video/h264-sources.json) |
| Encoder | Binary-derived register inventories | [JPEG encoder manifest](vendor-firmware/jpeg-encode-sources.json), [H.264 encoder manifest](vendor-firmware/h264-encode-sources.json) |
| DE | `display/bsp/drivers/drm/sunxi_device/hardware/lowlevel_de/de_top.c` | [sources.lock.json](../sources.lock.json) |
| G2D | `g2d-assessment-20261020/g2d_rcq/` | [G2D manifest](../drivers/g2d/sources.json) |
| DI | `deinterlace-native/bsp/drivers/di/drv_div3x/lowlevel_v3x/di301/` | [DI manifest](../apps/deinterlace/sources.json) |

## How the owners issue commands

The [OS register helpers](../apps/os/device-owner.c) bracket reads and writes
with `DSB SY`. The standalone DisplayPort and ISP0 adapters in the original
audit have retired. Neither component has an OS owner for those operations.

| Completion-sensitive sites | Effective native provider and barrier | Pinned source order and delay |
| --- | --- | --- |
| DP reset, clock/power requests, swing/pre-emphasis, AUX/training | `a733_dp_cadence.c` → `a733_dp.c` → retired `raw_write` (`DSB both`) | `sunxi-cadence-combophy.c`: 1 ms resets, 5 µs polls, 10 µs levels, 10 ms AUX analog settle via `wait_io`. |
| Sensor power/reset/PWDN lines and register writes | `apps/os/camera.c` (`s_line`, `s_read`, `s_write`, `s_block`) return after pin or TWI completion | Upstream `ov5640.c`: 5 ms power, 1 ms PWDN, 20 ms reset, table delays, 500 µs settle via `ov5640.c:delay`. |
| Live capture | [Camera owner](../apps/os/camera.c) | Both sensors feed capture DMA directly. Stop disables the path and checks DMA idle before releasing mappings. |
| ISP0 memory replay (historical) | `a733_isp0.c` and retired IRQ adapter | `top_reg.c`, `sunxi_isp.c`, `isp600_reg_cfg.c`. ISP/VIPP load and TOP START clear are separate checks. |
| VE PLL, module clocks, external/local reset | `a733_video_platform.c`, `a733_video_encode_platform.c` → `a733_video_unit_native_write` (`DSB both`) | Three LOCK samples (4 µs reported spacing), 21 µs settle (`a733_pll_lock.h`), 11 µs external reset hold. |
| H.264/HEVC flush/trigger, JPEG/H.264 encode reset/trigger/header | `a733_video_unit_native_write` brackets each write. `a733_video_unit_native_write_batch` brackets the whole batch. | Cedrus helpers and encoder register inventories. Binary-derived tables cannot prove absence of undocumented delays. |
| G2D command queue and rotation | [G2D owner](../apps/os/g2d.c) | The interrupt must match the armed block. A stray finish from the other block cannot complete the job. |
| Deinterlacing | [Deinterlace owner](../apps/os/deinterlace.c) | Clears stale FINISH before START. Requires fresh FINISH with BUSY and START clear. |
| Page tables, parameter RAM and input publication | `aarch64_device_cache` (camera) or `DSB SY` adapters before triggers | Completes CPU publication only (never replaces mapping or engine drain). |

## Display completion sites

| File and function | Register or operation | Reference and required observation | Finding |
| --- | --- | --- | --- |
| `a733_dsi_phy.c:a733_dsi_phy_poll` | Inherited PLL LOCK `0xe0[26]`, analog `0x118` | `displl_clk_enable`, `sunxi_dsi_io_open` | Three samples at 6 µs spacing, 21 µs settle, 2 µs analog target. |
| `a733_dsi.c:a733_dsi_poll` | DSI `0x10[0]` instruction enable | `dsi_v1.c:dsi_start`, `dsi_inst_busy` | Writes low then high and polls self-clear under deadline. |
| `a733_dsi_video.c:a733_dsi_video_poll` | DSI `0x4c[28]` jump, `0x10[0]` | `dsi_close`, `dsi_inst_busy` | Stop triggers exit graph and polls enable clear. Start checks enable and debug errors. |
| `a733_tcon_lcd.c:a733_tcon_lcd_poll` | LCD CPU IF `0x60`, global/channel enable | Manual §§15.1.10.15, 29–33, `tcon_lcd.c` | Excludes read-only FIFO counters and W1 trigger from RMW check. Checks underflow and keeps external drain requirement. |
| `a733_dp_cadence.c:combo0_dp_phy_reset` | Reset release, READY `0x900[0]`, clock ACK `[4]`, power ACK `[13:8]` | `combo0_dp_phy_reset`, manual §§18.2.6.9–10 pp1159–1160 | 1 ms resets, 5 µs READY/clock polls (1000 tries), A0 ack == 1 (100000 tries, rejecting stale A2 = 4). |
| `a733_dp_cadence.c:combo0_dp_set_sw_pre`, `prepare` | Swing/pre-emphasis, AUX analog setup | Same DP source | Preserves 10 µs level holds and 10 ms analog settle. |
| `a733_dp.c:aux` | AUX command, status, reply counter, byte count | Manual §15.4.7, `trilinear_dp14.c` | Checks incremented counter, reply received and both busy bits clear (20 µs poll, 2 ms limit, up to eight 400 µs DEFER retries). |
| `a733_dp.c:training` | Receiver training status | Manual §15.4.5.1, `sunxi_edp.c` | Honors DPCD interval or 100/400 µs minimum across all lanes and alignment. |

## Camera and codec completion sites

| File and function | Register or operation | Reference and required observation | Finding |
| --- | --- | --- | --- |
| `a733_isp0.c:poll/trigger/complete/rearm` | ISP `0x20` READY, VIPP READY, TOP `+4[4]` START | `isp600_reg_cfg.c`, `top_reg.c`, manual §16.1.9.2 | Excludes auto-clearing READY from readback. Completion checks ISP `0xc`, VIPP `0x100`, START clear and no unexpected flags. Retained rearm refreshes addresses and READY. |
| `ov5640.c:ov5640_poll`, `configure` | Power/reset lines, `0x3008`, `0x4202` stream | `ov5640.c` BSP/upstream | Rounded-safe power/reset/table/500 µs holds and stream readbacks (does not prove in-flight frame drain). |
| `a733_video_unit.c:pll_start/wait/open` | CCU PLL_VE0 `0x220`, LOCK bit 28 | Manual §§4.1.4.1–2, 4.1.6.36 | Masks LOCK from writes/readback and uses shared `a733_pll_lock.h`. |
| `a733_video_platform.c:cold`, `prep_step` | PCK request/status, local/CCU reset | `cedar_ve.c` | Polls ON ack under deadline and uses 11 µs reported reset hold after drain. |
| `a733_video_h264.c:a733_h264_poll` | Trigger `0x224`, status `0x228` | Cedrus H.264 helpers | Flushes wait VLD idle. Decode requires success, all busy bits clear and macroblock count (error/data-req wins). |
| `a733_video_hevc.c:a733_hevc_poll` | Trigger `0x534`, status `0x538` | Cedrus H.265 helpers | Flush waits bit 8 clear. Decode requires success, busy clear and CTB count 80 after clearing stale flags. |
| `a733_video_jpeg_run.c:a733_video_jpeg_poll` | Trigger byte `0x118`, status `0x11c` | JPEG trace, Cedrus MPEG status | Refuses stale flags and errors, waits for success. Does not check all busy fields clear (documented busy contract remains a gap). |
| `a733_video_jpeg_encode.c:poll` | ENC reset `0x804[24]`, trigger `0xb18`, status `0xb1c`, bit count `0xb90` | `JpegEncEncode`/ENCPP inventory | Resets, clears stale flags, triggers once, waits status low nibble == 1 and checks byte count (no writeback-drain bit). |
| `a733_video_h264_encode.c:poll` | Same reset/status, header-ready `0xb1c[9]`, header cmd `0xb18 = 0x601` | `h264EncFrame` inventory | Later pictures wait header-ready before `0x601`. All wait success and valid ring cursor. |

## What the models establish

The original display fixtures simulated loss of PLL lock, delayed command
queue completion and a fresh finish before frame end. Immediate register
readback in a model cannot reveal a missing barrier. See the
[validation rules](driver-validation.md) and [archived DisplayPort checks](evidence/driver-completion-media.jsonl).

The audit's source list and hashes are in
`~/.cache/sunstoneos/build/model-fidelity-1031/ordering-followup/media/source-inspection.json`.
