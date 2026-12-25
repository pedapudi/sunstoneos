# I/O register completion audit

The [original audit](driver-completion-audit.md) reviewed 63 files at
`298c5a34` with the ordering fix in `1e15e490`. The tables below point to
the OS owners for operations that moved. For example, opening
[GPADC0](os-device-services.md#gpadc0) waits for each selected channel's
first conversion. Reading the latest value does not request another one.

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
| [GPADC0](../apps/os/adc.c) | Conversion interrupt (manual §18.12.6.1) | A fresh read clears old flags and waits for all requested channels. See [board wiring](board-wiring.md#pwm-outputs-and-analog-inputs-have-specific-board-uses) for the separate LRADC inputs. |
| [Audio owner](../apps/os/audio.c) | PLL_AUDIO0 or PLL_AUDIO1 (manual §4.1.4.1–2) | Starts the selected clock family on demand. Checks three consecutive LOCK samples and waits for the output gates. |
| Same | `FCTL.FRX/FTX` bits 24/25 (manual §17.1.8.6) | Requests a FIFO flush and waits for self-clear before zeroing counters and arming DMA. |
| Same | `FSTA.TX_CNT`, `TXCNT` and interrupt status | DMA queue end can leave data in the FIFO. After the drain interval, checks FIFO space, frame count and error status. |
| `i2c/a733_i2c.c`, `step`, `a733_i2c_read8` | `S_TWI0.CNTR.INT_FLAG`, `M_STP`, status `+0x10` (manual 18.11.5.1, 18.11.9.4–.5, pp1474–1481) | Bounded 10 ms protocol wait for `INT_FLAG` and exact status, then `M_STP` clear and `0xf8` idle (arbitration loss skips STOP). |
| `i2c/a733_twi.c`, `a733_twi_poll` | `CNTR.INT_FLAG`, `CNTR.M_STP`, status `+0x10` | Preserves the same predicates across bounded polling calls. |
| `i2c/a733_twi_native.c`, `a733_twi_native_prepare` | TWI software reset `+0x18` (manual 18.11.9.7, p1490) | Observes reset clear at adoption without requesting software reset. |
| `net/a733_radio_platform.c` | Supply/module enable, bus gate/reset `+0xd1c` | Waits 10 ms after supply, 50 ms after REGON and 10 µs reset hold. SDHC command completion delegates to `sunxi_sdio`. |
| `net/aic8800_sdio_transport.c`, `completed` | CCCR `IOEx` `+2` / `IORx` `+3`, AIC pads `+0xf1/+0xf2` | Polls `IORx` function 1 ready under deadline, and waits 1 ms after pad write/restore (`aicsdio.c:1670–1685`). |
| `net/aic8800_firmware.c`, `advance`, `step` | Bluetooth patch-table type 4 power entry | Waits at least 500 µs (rounded up plus one provider tick) after write confirmation. |
| `spi/a733_spi.c`, `begin`, `poll` | `GCR.SRST` bit 31, `FCR.TF_RST/RF_RST` bits 31/15, `TCR.XCH`, `ISR.TC`, FIFOs (manual 18.9.8.1/.2/.4/.5/.6/.27) | Waits for `SRST` and FIFO reset self-clear, then requires `TC`, `XCH` clear and empty FIFOs/buffers before completion. |
| `apps/os/spi.c`, `open_op`, `stop` | CCU SPI gate/reset | Holds reset 10 µs with gate closed at open, with CCU readbacks. |
| `uart/a733_uart.c`, `begin`, `poll`, `dma_release` | `HALT.CHANGE_UPDATE` bit 2, write-only `FCR.XFIFOR/RFIFOR`, `LSR.TEMT`, `USR.BUSY/RFNE/TFE` (manual 18.10.6.4/.5, 18.10.9) | Polls `CHANGE_UPDATE` self-clear before clearing DLAB. Writes `FCR` without invalid readback (reading returns `IIR`). Drain requires empty serializer/FIFOs and `BUSY` clear. |
| `apps/os/serial.c` | CCU UART gate/reset | Holds reset 10 µs and checks GIC propagation. |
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
| GPADC0 and I2S0/I2S3 | [OS register helpers](../apps/os/device-owner.c) (`DSB both`) | The ADC owner waits for conversion. The audio owner waits for PLL lock and FIFO flush. |
| HDMI sampler | [Display owner](../apps/os/display-audio.h) (`DSB both`) | Mute before gating. Allow time for sampler reset and automatic clock regeneration. |
| Legacy S_TWI0 and leased TWI | `i2c/a733_i2c.c` and `i2c/a733_twi_native.c` (`DSB both`) | Manual 18.11.5.1, 18.11.9.4–.5. No fixed inter-byte delay. |
| Radio supply, REGON, clocks/reset, GPIO | `net/a733_radio_platform_native.c` and `pinctrl/a733_pins_native.c` (`DSB both`) | `sunxi-wlan.c:160` (10 ms), `aicsdio.c:430` (50 ms), 10 µs local SDHC reset hold. |
| AIC function enable, pad writes, BT power entry | `net/aic8800_sdio_transport.c` (via SDIO provider) | `aicsdio.c:1685` (1 ms), `aic_bsp_driver.c:719–720` (500 µs + one provider tick). |
| GPIO latch/mux/drive/pull/SET/CLR | `pinctrl/a733_pins_native.c` (`DSB both`) | No apply/busy bit or fixed hold in manual. |
| RTC calendar and alarm | [RTC owner](../apps/os/rtc.c) (`DSB both`) | `a733_rtc.c` waits for busy clear. The owner restores alarm registers before waking callers. |
| SPI local reset, GCR/FCR reset, XCH, setup/hold | `apps/os/spi.c` via shared owner | Manual 18.9, `spi-sunxi.c:347–378/543–555`. Vendor 100 µs ready-GPIO holds are slave-only. Master uses caller minima. |
| UART local reset, HALT/LCR/UPDATE, FCR, drain | `apps/os/serial.c` | Manual 18.10.6.4, `sunxi-uart-ng-core.c:sunxi_uart_force_lcr`. 10 µs local reset hold. |
| Watchdog and ROM redirect | `watchdog/a733_watchdog.c`, `watchdog/a733_rom_return.c`, `platform/a733/maintenance_watchdog.c` (`DSB both`) | Manual 8.3.6.4–.7, `sunxi_wdt.c`, [boot ROM inventory](vendor-firmware/boot-rom-and-boot0.md). Vendor 5 ms reset loop follows restart. |

The original posted-write model delayed TWI FLAG and STOP by 30 µs.
Removing `DSB` broke the test. The original SPI, UART, PWM and I2S results
are under `~/.cache/sunstoneos/build/model-fidelity-1031/io/`.
For current results see [buses and RTC](status/buses-rtc.md),
[audio](status/audio.md) and [radio](status/radio.md).

## Source minimum intervals account for clock rounding

Every minimum hold below adds one counter unit per [the counter-rounding rule](driver-validation.md).

| Sequencer | Source minimum and reference | Implemented threshold and origin |
| --- | --- | --- |
| I2S PLL | 3 µs lock spacing, 20 µs settle (manual 4.1.4.1–.2, pp25–27) | > 3 and > 20 reported µs after completed access. |
| RTC calendar | 2 ms after access-busy clear (`rtc-sunxi.c:319–337`) | Requests a pause until 2001 µs after the status read. |
| HDMI audio | 5 µs sampler reset, 5 ms CTS (`dw_avp.c:148,297`) | Sleeps 6 µs and 5001 µs after the respective writes. |
| Radio power | 10 ms supply, 50 ms REGON (`sunxi-wlan.c:160`, `aicsdio.c:430`) | > 10000 and > 50000 µs after completed pin ops. |
| AIC pads | 1 ms after pad writes (`aicsdio.c:1685`) | +1 provider tick after SDIO command completion. |
| BT patch power | 500 µs after type 4 write (`aic_bsp_driver.c:719–720`) | Round 500 µs up to provider ticks, then +1 tick post-write. |
| SPI chip select | Caller setup/hold minima ([a733_spi.h](../include/a733_spi.h)) | Strict `>` for nonzero minima, anchored after CS write and controller completion. |

The 10 µs local reset holds for I2S, UART, SPI and SDHC are implementation
choices. The [radio owner](../drivers/net/a733_radio_platform.c) records
DCDC8 for observation. It checks BLDO5 at 1.8 V before enabling the module.
