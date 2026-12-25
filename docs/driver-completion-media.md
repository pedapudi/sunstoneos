# Media register completion audit

This inventory audits `drivers/camera` (14 files), `drivers/display` (17
files), `drivers/video` (10 files), `drivers/deinterlace` (2 files) and
`drivers/g2d` (2 files), totaling 45 files, under
[the driver validation rules](driver-validation.md) and
[shared primary references](driver-completion-audit.md#shared-primary-references).
All conclusions are source inspection or host models. Physical completion and
pixel output remain unqualified.

## Minimum waits account for rounded-down timestamps

Each minimum hold below adds one reported microsecond per
[the counter-rounding rule](driver-validation.md) while keeping its outer
deadline.

| Site | Required or source-selected interval | Current treatment |
| --- | --- | --- |
| `a733_dsi_phy.c:wait_for` | 5 µs lock spacing, 20 µs lock settle, 1 µs analog settle | Targets use 6, 21 and 2 reported µs. |
| `ov5640.c:delay` | 5 ms power, 1 ms PWDN, 20 ms reset, table delays, 500 µs final timing | Checks overflow and adds 1 reported µs after each triggering callback completes. |
| `a733_dp_cadence.c` via `apps/displayport/native.c:wait_io` | 5 µs, 10 µs, 1 ms, 10 ms and AUX/training intervals | Requires elapsed reported time strictly greater than request and refuses if no room remains before the deadline. |
| `a733_video_platform.c:prep_step` | 10 µs external reset hold (`ccu_reset.c:ccu_reset_reset`) | Checked 11 reported µs. |

The focused fixture tracks true time in 24 MHz ticks, tests starting phases 0,
1 and 23 with 37-tick callbacks, and exercises deadline refusals.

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

## Native providers complete writes before dependent operations

Every listed native callback completes its writes with `DSB SY` under
[the barrier rules](driver-validation.md).

| Completion-sensitive sites | Effective native provider and barrier | Pinned source order and delay |
| --- | --- | --- |
| DP reset, clock/power requests, swing/pre-emphasis, AUX/training | `a733_dp_cadence.c` → `a733_dp.c` → `apps/displayport/native.c:raw_write` (`DSB both`) | `sunxi-cadence-combophy.c`: 1 ms resets, 5 µs polls, 10 µs levels, 10 ms AUX analog settle via `wait_io`. |
| Sensor power/reset/PWDN lines and register writes | `apps/os/camera.c` (`s_line`, `s_read`, `s_write`, `s_block`) return after pin or TWI completion | Upstream `ov5640.c`: 5 ms power, 1 ms PWDN, 20 ms reset, table delays, 500 µs settle via `ov5640.c:delay`. |
| ISP0 prepare and retained rearm | `apps/isp0/native.c` (`DSB after` writes, `DSB both` reads) | `top_reg.c`, `sunxi_isp.c`, `isp600_reg_cfg.c` (`isp0-replay-sources.json`). ISP/VIPP load and TOP START clear are independent completions. |
| ISP0 device IRQ enables and GIC rearm | `apps/isp0/irq.h` (`DSB after`) → `gicv3_spi_rearm` (`DSB SY`) | Waits for GIC `RWP`/inactive state, clears pending and sets enables before rearm. |
| VE PLL, module clocks, external/local reset | `a733_video_platform.c`, `a733_video_encode_platform.c` → `a733_video_unit_native_write` (`DSB both`) | Three LOCK samples (4 µs reported spacing), 21 µs settle (`a733_pll_lock.h`), 11 µs external reset hold. |
| H.264/HEVC flush/trigger, JPEG/H.264 encode reset/trigger/header | Codec adapters → `a733_video_unit_native_write` (`DSB both`) | Cedrus helpers and encoder register inventories. Binary-derived tables cannot prove absence of undocumented delays. |
| G2D RCQ submit, task-end ack, mixer reset, copy | `apps/g2d/native.c` (`DSB after` writes, `DSB both` reads) | `g2d_top.c`. `drivers/g2d` builds RAM commands only. No independent fabric-drain proof. |
| DI finish ack, masked config, START | `apps/deinterlace/native.c` (`DSB after` writes, `DSB both` reads) | `di_driver.c:894–920`. `drivers/deinterlace/di-port.h` writes RAM images only and refuses source delays via `di_port_violation`. |
| Page tables, parameter RAM and input publication | `aarch64_device_cache` (camera) or `DSB SY` adapters before triggers | Completes CPU publication only (never replaces mapping or engine drain). |

No missing native barrier or lost source delay was found in these implemented
paths. Unsupported shutdown, LVDS, SSC, binary codec timing and drain gaps
remain outside this review.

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

## Files without a separate hardware completion site

| Directory | Files and boundary |
| --- | --- |
| `drivers/camera` | `isp0-sources.json`, `isp0-replay-sources.json`, `isp0-reference-sources.json`, `isp0-replay.h`, `isp600_default.h`, `ov5640_tables.h`. |
| `drivers/display` | `a733_dp_internal.h`, `a733_dp_regs.h`. |
| `drivers/video` | `a733_video_jpeg.c`, `a733_video_jpeg_encode_tables.c`, `a733_video_encode_platform.c`. |
| `drivers/g2d` | `a733_g2d.c`, `g2d_mixer_type.h` (RAM RCQ builders only. MMIO belongs to the application owner). |
| `drivers/deinterlace` | `a733_deinterlace.c`, `di-port.h` (RAM register images only. MMIO belongs to the application owner). |

## Host models must expose delayed and stale status

Many media host callbacks still publish register writes immediately rather than
queuing posted stores until `DSB SY`. High-value targets for deferred-write
models are DISPLL (`N` → 20 µs → divider/UPDATE), ISP0 load/READY/GEN/START,
DE RCQ submit, codec flush/trigger and G2D ack/reset/copy.

The DISPLL fixture drops LOCK on UPDATE and restores it after modeled time
(without inventing UPDATE auto-clear), and covers permanent lock failure. The
DE fixture covers read-as-zero READY, 1/30 µs self-clear and fresh RCQ finish
before frame end. DSI, camera calibration and H.264/HEVC fixtures inject busy
and error states, though read-count delays should migrate to monotonic virtual
time. No active host check models DisplayPort PHY write-armed READY, clock ACK
and A0-over-A2 transitions.

## Validation remains host-only

All 45 filenames and cached source hashes are recorded in
`~/.cache/sunstoneos/build/model-fidelity-1031/ordering-followup/media/source-inspection.json`.
Focused sanitizer and build results sit under
`~/.cache/sunstoneos/build/model-fidelity-1031/media/` (`pll/`, `de/`,
`holds-final3/`, `pll-holds/`, `capture-holds/`). Retired DisplayPort host
check results remain in
[driver-completion-media.jsonl](evidence/driver-completion-media.jsonl).
