# Native radio platform ownership

The radio platform layer (`include/a733_radio_platform.h`, `drivers/net/a733_radio_platform.c`) owns the A733 hardware resources behind the AIC8800D80 module for one uninterrupted device lifetime. It coordinates SDC1 clocks, PG and PM pins, AXP8191 power rails, INTID 194 interrupt masking, and the `sunxi_sdio` controller and `sdio_card` enumeration state machines. Once enumeration and bus-speed selection reach `A733_RADIO_READY`, one downstream owner ([radio-station.md](radio-station.md)) borrows the enumerated card while the platform keeps resource ownership.

Board runs have qualified power-on, four-bit 25 MHz bootstrap, 200 MHz SDR104 operation with CMD19 tuning, descriptor DMA, and orderly shutdown readbacks on ports 3-1 and 3-3 ([status/radio.md](status/radio.md)). CMD11 voltage switching, the fitted R61/R1130 population on PM2, the PM2 Bluetooth reset contract, and suspend/resume remain open.

## SDC1 clocks, fabric prerequisites, and address isolation

SDC1 sits at MMIO base `0x04021000` with GIC interrupt INTID 194. The platform reserves PG0 (clock), PG1 (command), and PG2–PG5 (data 0–3) on mux function 2, plus PM0 (Wi-Fi wake input) and PM1 (Wi-Fi enable output). Its native register filter excludes the SDC0 and SDC2 storage apertures and the eMMC reset register.

Main CCU (Clock Control Unit) base is `0x02002000`. SDC1 uses module clock register `0xd10` (source in bits 26:24, gate in bit 31, linear divisor M in bits 4:0, linear divisor N in bits 12:8, each encoded as `divisor - 1`) and bus gate/reset register `0xd1c` (gate bit 0, reset bit 16).

- **Initial clock.** At admission, the SDC1 local bus gate must be off and reset asserted. With the module gate off, the platform selects `SYS_CLK24M` divided by 30 (800 kHz module clock, producing a 400 kHz card clock through the controller's divide-by-two path), enables the bus and module gates, holds reset for 10 µs, and releases reset.
- **Inherited fabric checks.** Before touching SDC1, the platform verifies that the boot-inherited AHB, NSI, and MBUS clock snapshots match the board profile, that `STORE` AHB gate (`0x5c0` bit 24), `STORE` MBUS gate (`0x5e0` bit 30), and `MSI_LITE1` gate/reset (`0x59c` bits 0, 16, 17) are enabled, and that automatic SD-monitor gating (`0x5c0` bit 29) is off. It observes these shared gates without toggling them.
- **Parent checks.** Four-bit operation adds a shared lease on `PERI0` and checks the `PERI0` PLL controls, enable gates, and effective status for the 400 MHz branch (and 300 MHz when available). Parent PLL writes are refused.

## Four-bit widening and SDR104 speed selection

Card enumeration starts at one bit and 400 kHz. Calling `a733_radio_platform_four_bit()` before the first poll requests four-bit widening and on-board speed selection once a full-speed card (CCCR capability bit 6 clear) finishes enumeration.

First, the platform writes four-bit bus width to CCCR address `0x07` with read-after-write, widens the controller, switches SMHC1 under the shared register lock to `PERI0 400 MHz / 8` (50 MHz module clock, 25 MHz card clock), and rereads CCCR `0x07` to confirm four-bit mode. It then evaluates these bus operating points (`a733_radio_platform.c`, `points[]`), where the card clock is half the module clock.

| Bus point | CCCR `0x13` speed select | SMHC1 module clock | Controller timing |
| --- | --- | --- | --- |
| 25 MHz default speed | 0 | `PERI0 400 MHz / 8` | Old timing mode, phases 0 |
| 50 MHz high speed | 1 | `PERI0 400 MHz / 4` | New timing mode, sample phase 1 (`mmc_clk_52M`) |
| 150 MHz SDR104 | 3 | `PERI0 300 MHz / 1` | Old timing mode, tuned sample delay |
| 200 MHz SDR104 | 3 | `PERI0 400 MHz / 1` | Old timing mode, tuned sample delay |

200 MHz matches the vendor's AIC8800D80 rate (using the leased `PERI0 400 MHz` branch instead of `PERI1 400 MHz`), and 150 MHz is offered only when `PERI0 300 MHz` is already running. At SDR104, reads use old timing mode at the tuned sample delay, while each CMD53 write temporarily switches to new timing mode with zero phases and delay (`sunxi_sdio.c`, `tuned_write`).

The speed-selection sequence runs five steps after widening to 25 MHz.

1. **Reference check.** At 25 MHz, the platform runs a FIFO CMD53 reference check (a 512-byte common CIS read, a 4-byte CCCR `0x10..0x13` read, write-back, and reread). If the card refuses function-0 CMD53, the platform falls back to relying on the tuning sweep alone.
2. **Card capabilities.** The platform reads CCCR `0x13` (high-speed SHS bit 0), `0x14` (SDR104 bit 1), and `0x15` (driver strengths). CMD5 carries S18R (bit 24) and records the card's S18A answer from OCR bit 24.
3. **Target selection.** With S18A clear (already running at 1.8 V) and SDR104 offered, the target is 200 MHz. With S18A set, the platform skips CMD11 and targets 50 MHz high speed when SHS is set, or stays at 25 MHz.
4. **Retiming and CMD19 tuning.** The platform writes CCCR `0x13` with read-after-write before raising the clock (and after lowering it), switches SMHC1 under the register lock (`sunxi_sdio_retime`), and at SDR104 runs the 64-delay CMD19 sweep (`sunxi_sdio_tune`, 20 matching 64-byte tuning blocks per delay, choosing the midpoint of the first longest passing run of at least 12 delays). It then repeats the CMD53 bus check against the 25 MHz reference.
5. **Fallback.** Any failed trial step (or 10 ms trial timeout) resets the controller and steps down in order from 200 MHz to 150 MHz, 50 MHz, and 25 MHz. Failure at 25 MHz retains the platform.

No CMD11 switch is issued and no rail voltage changes because `VCCIO_1V8_WIFI` already runs at 1.8 V. The settled frequency, tried/passed masks, tuning windows, and any first failed check are recorded in `struct a733_radio_result_head` (`include/a733_radio_result.h`). Normal OS firmware owners refuse a low-speed card that stays at 1-bit 400 kHz before borrowing it.

## Power rails, PMIC access, and wake pins

The topology map admits only the vendor supply assignments, with VBAT on DCDC1 (3.3 V, shared), PG on BLDO5 (1.8 V, exclusive), PM on CLDO1 (1.8 V, shared), and module VDDIO on BLDO5 or CLDO1. DCDC8 is refused. All PMIC observations and BLDO5 power transitions go asynchronously through the shared PMIC provider (`a733_pmic`, I2C address `0x36`, AXP8191 page 0 chip 3 rev 0). The platform never writes DCDC1 or CLDO1 (which also supplies LPDDR 1.8 V). See [radio-vendor-power-sequence.md](designs/radio-vendor-power-sequence.md) for the exact register addresses, first-run guard checks, and the 10 ms and 50 ms settling intervals around PM1.

Card OCR (Operating Conditions Register) admission allows bits 20 and 21 (the 3.2–3.4 V window). `a733_radio_platform_wake()` samples PM0 and `a733_radio_platform_bluetooth_wake()` samples PM4 through the shared pin manager without inferring edge detection or interrupt acknowledgement.

## Published startup and inherited boot state

The pinned Linux kernel (`CONFIG_AW_RFKILL=y`) initializes PM1 low in its Wi-Fi helper and PM2 low (active-low Bluetooth reset) in its Bluetooth helper (`sunxi-rfkill.c`, `sunxi-bluetooth.c`, pinned in `sources.lock.json` under `radio-platform-bluetooth-power`, `radio-platform-rfkill-build`, and `radio-platform-rfkill-config`, GPL-2.0 reference only). Because schematic sheet 14 connects PM2 through zero-ohm resistors to both `BT_RST_N` (R61) and `LPO` (R1130) with unconfirmed board population, SunstoneOS preserves PM2's configuration and output level during normal operation unless an explicit Bluetooth stop contract authorizes asserting it.

Normal OS ownership initializes dormant PM output latches while preserving every live output in the PM bank ([pin contract](pins.md#configuration-preserves-neighbors-and-primes-output-latches)). The OS image supplies a compile-time zero-mask PM record (`known_mask = 0`, `value = 0` in `apps/os/main.c`).

| Pin | Role | Behavior during another PM pin's DATA write |
| --- | --- | --- |
| PM0 | Wi-Fi wake input | Mux and pull preserved, input samples do not alter latches |
| PM2 | Reset and LPO net | Live output level, mux, and pull preserved |
| PM3 | Host wake to Bluetooth | Live output level, mux, and pull preserved |
| PM4 | Bluetooth wake input | Mux and pull preserved, input samples do not alter latches |
| PM5 | Unconnected on sheet 9 | Live output level and configuration preserved |

## Single-owner lifetime, interrupts, and fault containment

One designated EL1 FreeRTOS task owns every platform and transport call. Callbacks (`struct a733_radio_platform_ops`) check task identity, scheduler state, interrupt nesting, and monotonic time. Clock, pin, and GIC writes share the platform register mutex, while checked controller loops can use the optional `read_owned`, `write_owned`, and `now_owned` fast paths once per-call ownership is verified, and `dma_sync` plus `dma` descriptors enable SDC1 descriptor DMA.

Startup masks INTID 194 and confirms it disabled and inactive before configuring pins or clocks. When the image installs an event binding (`a733_radio_events_init`, [network-owner-events.md](designs/network-owner-events.md)), the platform uses `a733_radio_platform_event_prepare()` for wait planning and calls the `interrupt_retire` hook before gating SDC1 clocks on shutdown or fault.

After `a733_radio_platform_borrow()` issues the generation-bound `struct a733_radio_borrow` token, the bring-up deadline no longer applies and each host operation carries its own deadline. On a request timeout (`host_time`), the platform captures live controller registers into `struct a733_radio_host_timeout` before stopping the host so post-mortem decoding can distinguish a stalled bus from a late owner poll.

On any fault, the platform attempts failure shutdown (2 s budget when the module is powered) followed by containment (`A733_RADIO_CONTAINED`, 2 ms lock budget). Containment drives PM1 low, retires INTID 194, gates SDC1 module and bus clocks, asserts SDC1 reset with readback, and releases only the radio's own clock token while keeping its rail lease marked retained. Other OS services continue running on the shared clock registry, rail ledger, and PMIC. `a733_radio_platform_clean()` returns true when the guard refused before any write or when every failure-shutdown readback matched, allowing the board to keep running with the failure record without triggering a watchdog reset.

## Shutdown reads back every step

`a733_radio_platform_shutdown()` requires the active borrow token, `READY` state, and an idle controller. `a733_radio_platform_stop()` handles both steady-state shutdown and partial-startup cancellation by draining the single accepted PMIC or SDIO operation within one non-extensible absolute deadline and admitting no new commands. Both execute these steps in order, retaining the platform on any readback mismatch.

1. Drive PM1 low and verify it in the PM DATA latch.
2. Stop the SDC1 card clock, clear the controller interrupt mask and DMA interrupt enable, and retire INTID 194, verifying each register.
3. Gate the SDC1 module clock, clear the bus gate and reset bits (`0xd1c` bits 0 and 16), and verify INTID 194 stays masked and inactive.
4. If BLDO5 was powered on (or confirmed enabled on the stop path), clear its enable bit (`0x21` bit 2) through the PMIC provider without altering selector code 13, and verify readback.

When every step matches, the platform enters `A733_RADIO_DOWN`. Neither shutdown nor fault provides a reinitialization API.

An optional 56-byte `struct a733_radio_bluetooth_stop` contract separately authorizes asserting PM2 low after Bluetooth releases the module (`a733_radio_platform_stop_release()`). Without that contract, PM2 stays untouched and `peer_stopped` stays false even after WLAN reaches `DOWN`.

## Host and board validation

Host sanitizer composition (`docs/evidence/radio-platform.jsonl`) verifies resource acquisition, power/reset settling delays, single-borrower and forged-token refusal, wrong-voltage refusal, and register-mutex retention. [checks/radio-native-clock.py](../checks/radio-native-clock.py) verifies the native AArch64 clock-write callback across 24 instruction-level cases. Board results for enumeration, 200 MHz SDR104 tuning, and shutdown readbacks live in `docs/evidence/radio.jsonl` (`tools/evidence.py table radio`).

[radio build rules](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/misc/sunxi-rf/Makefile) · [sunxi-bluetooth.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/misc/sunxi-rf/sunxi-bluetooth.c) · [sunxi-rfkill.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/misc/sunxi-rf/sunxi-rfkill.c)
