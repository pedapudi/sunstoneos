# I/O register completion audit

This inventory audits `drivers/adc`, `audio`, `bluetooth`, `i2c`, `net`,
`pinctrl`, `pwm`, `rtc`, `spi`, `uart` and `watchdog` (61 C files and two
non-C files at revision `298c5a34`, with the ordering fix in `1e15e490`) under
[the driver validation rules](driver-validation.md) and
[shared primary references](driver-completion-audit.md#shared-primary-references).
The ADC rows describe the audited revision. See [GPADC0](os-device-services.md#gpadc0)
for current conversion completion and [board wiring](board-wiring.md#pwm-outputs-and-analog-inputs-have-specific-board-uses)
for LRADC electrical limits. All conclusions are source review or host models.

## Primary references

Manual citations refer to printed pages of the pinned A733 User Manual V1.00.
Linux BSP references use revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`
and U-Boot comparisons use `b791be842935b27268ae3d00e943a9075495f30a`.

- **RTC.** [drivers/rtc/sources.json](../drivers/rtc/sources.json),
  `rtc-sunxi.c` (`wait_bits_cleared`, `sunxi_rtc_settime`).
- **I2S.** Source-lock keys `board-audio-snd-sunxi-i2s-c` and
  `board-audio-snd-sun60iw2-i2s-c`, plus audio CCU helpers under `i2s-platform/`
  ([I2S0 streams](i2s.md)).
- **SPI.** Source-lock keys `a733-spi-ng-c` and `a733-spi-ng-h`.
- **UART.** Source-lock keys `a733-sunxi-uart-ng-core-c` and
  `a733-sunxi-uart-ng-h`.
- **Radio.** [radio-sdio-reference-sources.json](../drivers/net/radio-sdio-reference-sources.json)
  and source-lock keys `radio-platform-power-delay` and `radio-data-aicwf_sdio-c`.
- **Watchdog.** [`bsp/drivers/watchdog/sunxi_wdt.c`](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/watchdog/sunxi_wdt.c)
  (SHA-256 `0fdde1b27191be41604a7a529ddbcfc53dbd88f81009eb683fd9b691d5c335a9`,
  cached at `board-kernel/sunxi_wdt.c`).

## Completion sites and dependent operations

| Driver and function | Register and reference | Current behavior and assessment |
| --- | --- | --- |
| `adc/a733_lradc.c`, `startup`, `a733_lradc_read`, `clear_data` | `LRADC_CTRL.EN`, `LRADC_INTS.DATA0` (manual 18.13.6.2, 18.13.8.1/.3, pp1549–1553) | Clears inherited pending data before enable, publishes only fresh pending samples and reads back W1C. |
| `audio/a733_i2s_platform.c`, `a733_audio_parent_poll` | `PLL_AUDIO1_CTRL` `+0x280` (manual 4.1.4.1–.2, pp25–27, 4.1.6.51) | Waits > 3 µs between three consecutive LOCK samples and > 20 µs before output enable. Adoption checks LOCK without editing the PLL. |
| Same | AUDIO gate config `+0x191c` and effective status `+0x199c` (manual 4.1.6.254) | Waits for both effective output status bits before publishing the lease. |
| `audio/a733_i2s_platform.c`, `local_poll` | I2S0 bus gate/reset `+0x120c` | Conservative 10 µs reset hold (no documented completion bit). |
| `audio/a733_i2s_stream.c`, `start`, `poll` | `FCTL.FRX/FTX` bits 24/25 (manual 17.1.8.6, p1058) | Writes flush once and waits for self-clear before arming DMA. Vendor playback preparation and stop delays remain unimplemented (noted below). |
| Same | `FSTA.TX_CNT` (manual 17.1.8.7, p1059) | EOF waits for DMA retirement and FIFO free count 128, keeping platform resources until stop/close because FIFO empty alone is not a serializer fence. |
| `i2c/a733_i2c.c`, `step`, `a733_i2c_read8` | `S_TWI0.CNTR.INT_FLAG`, `M_STP`, status `+0x10` (manual 18.11.5.1, 18.11.9.4–.5, pp1474–1481) | Bounded 10 ms protocol wait for `INT_FLAG` and exact status, then `M_STP` clear and `0xf8` idle (arbitration loss skips STOP). |
| `i2c/a733_twi.c`, `a733_twi_poll` | `CNTR.INT_FLAG`, `CNTR.M_STP`, status `+0x10` | Preserves the same predicates across bounded polling calls. |
| `i2c/a733_twi_native.c`, `a733_twi_native_prepare` | TWI software reset `+0x18` (manual 18.11.9.7, p1490) | Observes reset clear at adoption without requesting software reset. |
| `net/a733_radio_platform.c` | Supply/module enable, bus gate/reset `+0xd1c` | Waits 10 ms after supply, 50 ms after REGON and 10 µs reset hold. SDHC command completion delegates to `sunxi_sdio`. |
| `net/aic8800_sdio_transport.c`, `completed` | CCCR `IOEx` `+2` / `IORx` `+3`, AIC pads `+0xf1/+0xf2` | Polls `IORx` function 1 ready under deadline, and waits 1 ms after pad write/restore (`aicsdio.c:1670–1685`). |
| `net/aic8800_firmware.c`, `advance`, `step` | Bluetooth patch-table type 4 power entry | Waits at least 500 µs (rounded up plus one provider tick) after write confirmation. |
| `spi/a733_spi.c`, `begin`, `poll` | `GCR.SRST` bit 31, `FCR.TF_RST/RF_RST` bits 31/15, `TCR.XCH`, `ISR.TC`, FIFOs (manual 18.9.8.1/.2/.4/.5/.6/.27) | Waits for `SRST` and FIFO reset self-clear, then requires `TC`, `XCH` clear and empty FIFOs/buffers before completion. |
| `apps/os/spi.c`, `open_op`, `stop` | CCU SPI gate/reset | Holds reset 10 µs with gate closed at open, with CCU readbacks. |
| `uart/a733_uart.c`, `begin`, `poll`, `dma_release` | `HALT.CHANGE_UPDATE` bit 2, write-only `FCR.XFIFOR/RFIFOR`, `LSR.TEMT`, `USR.BUSY/RFNE/TFE` (manual 18.10.6.4/.5, 18.10.9) | Polls `CHANGE_UPDATE` self-clear before clearing DLAB. Writes `FCR` without invalid readback (reading returns `IIR`). Drain requires empty serializer/FIFOs and `BUSY` clear. |
| `apps/os/serial.c` (replacing removed `uart/a733_uart_platform.c`) | CCU UART gate/reset | Holds reset 10 µs and checks GIC propagation. |
| `watchdog/a733_watchdog.c` | `WDT_CTRL.RESTART`, mode/config/output (manual 8.3.6.4–.7, pp379–381) | Keyed write-one `RESTART` has no completion status bit. Mode/config/output use readback and `DSB both`. |
| `watchdog/a733_rom_return.c` | Redirect entry/flag SRAM words | Checks each write and orders entry before publication and invalidation before restore with `DSB both`. |

Ordinary configuration writes (thresholds, formats, dividers, PWM counters,
RTC alarms, GPIO mux/drive/pull/data) validate retained bits via readback and
have no separate completion handshake.

## Native write ordering and vendor inter-write delays

All native providers below follow [the barrier rules](driver-validation.md)
(none substitutes `DMB` for `DSB SY`). Legacy returning payloads inherit the
ROM's memory attributes without independent mapping admission.

| Sequence | Executing provider and barrier | Reference, delay and assessment |
| --- | --- | --- |
| GPADC/LRADC configure, W1C, enable, pending poll | `adc/a733_adc_native.c` (`DSB both`) | Manual 18.12.6.1, 18.13.6.2. U-Boot `sunxi_gpadc.c:19–38` excludes its 2 µs reset hold for SUN60IW2. Native returns `AGAIN` until pending. |
| Audio PLL and I2S0 local reset/format/flush/DRQ | `audio/a733_i2s_platform_native.c` (`DSB both`, reached by `apps/i2s/main.c` and `apps/os/audio.c`) | Manual 4.1.4.1–.2, 17.1.8.6–.7, `ccu_gate.c:180–205`. Strict 3 µs and 20 µs PLL guards, 10 µs reset hold. Playback divergences noted below. |
| I2S3 stream/module/reset/flush/DRQ | `apps/hdmi-audio/native.c` (`DSB both`, adoption-only parent) | Same I2S predicates. Internal HDMI route does not require external pop workaround. |
| Legacy S_TWI0 and leased TWI | `i2c/a733_i2c.c` and `i2c/a733_twi_native.c` (`DSB both`) | Manual 18.11.5.1, 18.11.9.4–.5. No fixed inter-byte delay. |
| Radio supply, REGON, clocks/reset, GPIO | `net/a733_radio_platform_native.c` and `pinctrl/a733_pins_native.c` (`DSB both`) | `sunxi-wlan.c:160` (10 ms), `aicsdio.c:430` (50 ms), 10 µs local SDHC reset hold. |
| AIC function enable, pad writes, BT power entry | `net/aic8800_sdio_transport.c` (via SDIO provider) | `aicsdio.c:1685` (1 ms), `aic_bsp_driver.c:719–720` (500 µs + one provider tick). |
| GPIO latch/mux/drive/pull/SET/CLR | `pinctrl/a733_pins_native.c` (`DSB both`) | No apply/busy bit or fixed hold in manual. |
| RTC oscillator, calendar, alarm, boot bus/GIC | `apps/rtc/*.c` (`DSB both` reads, `DSB after` writes), `apps/rtc-*-returning/main.c` (`DSB after`) | Manual 9.1.7, `rtc-sunxi.c:319–337`, 2001 µs post-busy guard, GIC check. |
| SPI local reset, GCR/FCR reset, XCH, setup/hold | `apps/os/spi.c` via shared owner | Manual 18.9, `spi-sunxi.c:347–378/543–555`. Vendor 100 µs ready-GPIO holds are slave-only. Master uses caller minima. |
| UART local reset, HALT/LCR/UPDATE, FCR, drain | `apps/os/serial.c` (replaced removed `uart/a733_uart_platform_native.c`) | Manual 18.10.6.4, `sunxi-uart-ng-core.c:sunxi_uart_force_lcr`. 10 µs local reset hold. |
| Watchdog and ROM redirect | `watchdog/a733_watchdog.c`, `watchdog/a733_rom_return.c`, `platform/a733/maintenance_watchdog.c` (`DSB both`) | Manual 8.3.6.4–.7, `sunxi_wdt.c`, [boot ROM inventory](vendor-firmware/boot-rom-and-boot0.md). Vendor 5 ms reset loop follows restart. |

Adding `DSB both` to legacy TWI, watchdog and ROM redirect increased AArch64
Clang 21 `-O2` text by 456 bytes total (TWI 860 → 1120 B, watchdog 652 → 724 B,
redirect 264 → 388 B). The AArch32 watchdog expiry image stayed within its
2048 B SRAM limit at 1720 B (configuration diagnostic 1096 B). A posted-write
AArch64 instruction test with 30 µs deferred TWI FLAG/STOP passed all three
subsystems and failed immediately when `DSB` was replaced by `NOP` (evidence in
`~/.cache/sunstoneos/build/model-fidelity-1031/ordering-followup/io/`).

**I2S playback divergences.** In `snd_sunxi_i2s.c:sunxi_i2s_dai_prepare:1493–1511`,
the vendor BSP issues ten 1 ms TX flushes before clearing `TXCNT`, whereas
native startup issues one flush after clearing the counter. In
`sunxi_i2s_dai_tx_route:1525–1543`, the BSP waits 250 µs after FIFO drain
before disabling TX/SDOUT for pop avoidance, which native stop omits. Both
require route-specific review before implementation. Optional
`clk-en-post-delay` defaults to 0 when absent (`lines 2394–2399`).

## Files with no additional completion protocol

- **Forwarding adapters.** `adc/a733_adc_native.c`, `audio/a733_audio_leases.c`,
  `audio/a733_i2s_platform_native.c`, `net/a733_radio_platform_native.c`,
  `pinctrl/a733_pins_native.c`.
- **Direct R/W without busy protocol.** `pinctrl/a733_pins.c`, `rtc/a733_rtc.c`
  (alarm registers, manual 9.1.7.7–.12).
- **No register writes.** `audio/a733_i2s.c`, `audio/dma_service_i2s_irq.c`,
  all `bluetooth/bt_*.c` (11 files), `net/a733_radio.c`, all
  `net/aic8800_{data,dispatch,openssl,openssl_libc,runtime,sae,sdio_codec,security,supplicant,supplicant_os,wifi}.c`,
  `pinctrl/a733_pin_tables.c`, `watchdog/a733_maintenance_watchdog.c`,
  `i2c/README.md`, `net/radio-sdio-reference-sources.json`.

## Models preserve pending hardware state

C fixtures use [`register_latency.h`](../checks/register_latency.h) so pending
status bits stay set until virtual time advances, rejecting dependent writes
while active. SPI covers delayed/stuck controller and FIFO reset, UART anchors
`CHANGE_UPDATE` at the write, I2S covers delayed/interrupted LOCK, 20 µs
settle, delayed gate status and stuck FIFO flush (plus a QEMU FreeRTOS stuck-flush
case), and PWM tracks `configure_step` to block PPR/pin/waveform start while
PCR bit 11 (`0x800`) is busy or foreign bits appear.

## Focused verification

Clang 21 ASan/UBSan checks pass for SPI, UART, PWM, I2S platform and composed
PWM continuous service, plus QEMU FreeRTOS I2S duplex/stuck-flush cases.
Removing SPI controller-reset or FIFO-reset waits fails the fixture's pending-write
assertions (`wait-removal/` under `~/.cache/sunstoneos/build/model-fidelity-1031/io/`).
PWM readiness timeouts preserve phase 10, error 1, the last `report.pcr`
(`0x800` or planned PCR with bit 11) and error 11 for foreign bits.

## Source minimum intervals account for clock rounding

Every minimum hold below adds one counter unit per [the counter-rounding rule](driver-validation.md).

| Sequencer | Source minimum and reference | Implemented threshold and origin |
| --- | --- | --- |
| I2S PLL | 3 µs lock spacing, 20 µs settle (manual 4.1.4.1–.2, pp25–27) | > 3 and > 20 reported µs after completed access. |
| RTC calendar | 2 ms after access-busy clear (`rtc-sunxi.c:319–337`) | Checked 2001 µs post-status read, fails after 4096 unchanged samples. |
| HDMI audio | 5 µs sampler reset, 5 ms CTS (`dw_avp.c:148,297`) | Checked 6 µs and 5001 µs from post-write sample, refused if past deadline. |
| Radio power | 10 ms supply, 50 ms REGON (`sunxi-wlan.c:160`, `aicsdio.c:430`) | > 10000 and > 50000 µs after completed pin ops. |
| AIC pads | 1 ms after pad writes (`aicsdio.c:1685`) | +1 provider tick after SDIO command completion. |
| BT patch power | 500 µs after type 4 write (`aic_bsp_driver.c:719–720`) | Round 500 µs up to provider ticks, then +1 tick post-write. |
| SPI chip select | Caller setup/hold minima ([a733_spi.h](../include/a733_spi.h)) | Strict `>` for nonzero minima, anchored after CS write and controller completion. |

Local 10 µs CCU reset holds (I2S, UART, SPI, SDHC) have no cited hardware
minimum and stay unchanged. Fractional 24 MHz tests (charging 17 µs callback
cost) reject exact rounded endpoints across all sequencers, and the radio
negative case preserves the undecoded DCDC8 selector 100 blocker alongside a
constructed BLDO5 1.8 V positive fixture.

Host closure wall times include process and sanitizer startup
(`~/.cache/sunstoneos/build/model-fidelity-1031/io/`).

| Closure | Baseline ms | Corrected ms |
| --- | ---: | ---: |
| SPI | 4.754 | 4.742 |
| UART | 4.243 | 4.669 |
| PWM | 4.268 | 4.774 |
| I2S platform | 4.318 | 4.542 |

Combined host cost with fractional-time cases was 18.727 ms against 17.583 ms
baseline. All six modified driver units compile for AArch64, and RTC, HDMI
audio, radio and AIC sanitizer checks pass. Physical timing and peripheral
qualification remain open.
