# Empty TYPEC24 source diagnostic

This standalone FreeRTOS probe tests the `TYPEC24` connector's VBUS (USB bus power) switch and `FUSB302` Type-C controller on the Orange Pi Zero 3W before any external peripheral is attached. The probe is implemented, host-tested, and physically verified on board port `3-1` with an empty `TYPEC24` connector across all three timing modes (`1793570915607590841-5a219698`, `1793571535501560347-d0b1985c`, and `1793571557988499335-8426c3ed` in [docs/status/usb.md](../../docs/status/usb.md)). In the 1-second and 10-second board runs, `VBUSOK` rose within 6.8 ms and fell within 2.0 ms. Because the probe reads only the `FUSB302` `VBUSOK` and Configuration Channel (`CC`) comparators, those board runs establish neither regulated output voltage nor the USB Type-C `vSafe0V` limit (0.8 V). Loaded current delivery and voltage regulation remain physically unqualified.

## How the probe operates

On the Orange Pi Zero 3W, General-Purpose Input/Output (`GPIO`) pin `PL8` enables the `SY6280` load switch that connects board 5 V to `TYPEC24` `VBUS`, and the `FUSB302` controller sits at Inter-Integrated Circuit (`I2C`) address `0x22` on bus `S_TWI1`. The board coordinator admits an empty `TYPEC24` connector on port `3-1` and verifies `PL8` cutoff ownership before launching any image.

Include `apps/usb-vbus/probe.cmake` through `CMAKE_PROJECT_sunstoneos_INCLUDE` to build three targets.

- `sunstone-a733-usb-vbus-0` (mode 0) verifies `FUSB302` identity, open `CC1` and `CC2` lines, and low `VBUSOK` while keeping `PL8` disabled.
- `sunstone-a733-usb-vbus-1` (mode 1) enables `PL8` for up to 1 second and confirms `VBUSOK` rise and discharge.
- `sunstone-a733-usb-vbus-10` (mode 10) enables `PL8` for up to 10 seconds under the same checks.

Two FreeRTOS tasks run on the boot core using the precise deadline runtime over the ARM virtual timer (`CNTV`, Private Peripheral Interrupt `PPI27`). The main task (`vbus`, priority 2) drives the `FUSB302` state machine, while an independent cutoff task (`vbus-cutoff`, priority 3) wakes every 500 µs and forces `PL8` low if either task exceeds a 2 ms service gap, if the overall 14-second work deadline expires, or if the powered-mode cutoff time arrives. Powered modes set that cutoff 2 ms before the nominal 1-second or 10-second duration so shutdown scheduling completes inside the budget. The report measures `on_us` from the first `PL8`-high write attempt through confirmed `PL8`-low readback, and the decoder accepts 0.980–1.000 seconds for mode 1 and 9.980–10.000 seconds for mode 10.

`I2C` transfers use the shared byte engine (`drivers/i2c/a733_twi.c`) with a 5 ms transaction deadline and 50 µs retry waits. Preparation adopts the shared `APBS1` clock parent (either raw `DCXO` source 0 or normalized 24 MHz `SYS_CLK24M` source 4) without altering `S_TWI0` (the Power Management Integrated Circuit bus) or shared parent clocks, records the inherited clock and controller registers, and resets `S_TWI1` within 20 ms. The vendor driver requests 400 kHz, so the probe chooses the fastest representable clock divider at or below 400 kHz for the actual `APBS1` frequency (`400000`, `384000`, or `371428` Hz). The `S_TWI1` software reset bit must self-clear and the bus lines must become idle before transactions start.

Each `CC` comparator measurement settles for at least 100 µs at the source `Rd`/open threshold (code 38). Both `CC1` and `CC2` must read open, and `STATUS1` thermal or `VCONN` overcurrent bits immediately stop the source. Software cannot observe the `SY6280` hardware current limit directly. `VBUSOK` must rise within 275 ms of enabling `PL8` and fall within 650 ms of disabling `PL8`.

## Shutdown, fault containment, and error codes

Normal completion requires confirmed `PL8` low, `VBUSOK` low, an idle `I2C` engine, masked `FUSB302` interrupts, a parked cutoff task, and a disabled `CNTV`/`PPI27` timer with its original priority restored. The probe then gates and resets `S_TWI1`, restores `PL9`, `PL12`, and `PL13` along with original drive and pull fields, and leaves `PL8` configured as a confirmed-low `GPIO` output for runner readback.

On any fatal fault, Exception Level 3 (`EL3`) runs `sunstone_probe_abort_devices` to clear `PL8` directly without reading Exception Level 1 (`EL1`) memory, because dirty Non-secure cache lines cannot authorize a Secure `EL3` write. A stalled bus interconnect can still block that hardware write, so the board runner independently reads back and recovers `PL8`.

The `FUSB302` register sequence follows `drivers/usb/a733_typec.c` and its pinned references in `docs/typec-pd-sources.json`. Pin and controller wiring come from `drivers/board/orangepi_zero3w.c`. The probe initializes no USB controller, physical-layer transceiver (`PHY`), or Direct Memory Access (`DMA`) engine, writes no Power Management Integrated Circuit (`PMIC`) registers, and makes no claim about measured supply voltage.

The payload decoder is `apps/usb-vbus/decoder.py`, which unpacks the 208-byte (`26` little-endian 64-bit fields) report at `0x42000100`. A nonzero `failure` field in a returned payload reports a controlled mismatch after complete cleanup (`0x10` deadline or service gap, `0x11` invalid mode, `0x12` unexpected `FUSB302` device ID, `0x13` `CC` pin read closed, `0x14` `VBUSOK` dropped while enabled, `0x15` thermal or overcurrent bit set, `0x16` `VBUSOK` rise timeout, `0x17` `VBUSOK` already high before enable, `0x18` insufficient remaining deadline, `0x19` `VBUSOK` fall timeout, `0x20` `I2C` error, `0x21` external guard revocation, `0x22` on-time budget exceeded, `0x30` `PL8` write or readback failure). Fatal probe sites are latched in the retained Real-Time Clock (`RTC`) fault record, with the first failure preserved.

- `0xa0` means native preparation failed (`APBS1`, pins, `S_TWI1` reset, or bus idle check).
- `0xa1` means `PL8` could not be forced low after the state machine exited.
- `0xa2` means the diagnostic exited without confirmed `VBUSOK` discharge or left an `I2C` fault or active transaction.
- `0xa3` means masking `FUSB302` interrupts failed during shutdown.
- `0xa4`–`0xac` cover stack overflow (`0xa4`), task or scheduler startup (`0xa5`–`0xa6`), deadline timer registration or wait failure (`0xa7`–`0xa8`), timer setup or retirement (`0xa9`–`0xaa`), `S_TWI1` retirement (`0xab`), and cutoff task parking timeout (`0xac`).

## Build and verification

Configure and build with `tools/configure.py` and the private CMake hook, then run the host check (`apps/usb-vbus/check.py`) with the configured Python virtual environment. The host check executes the C diagnostic state machine against a host model, runs the linked `vbus-cutoff` task, `EL3` abort hook, and `prepare`/`retire_bus` paths under Unicorn emulation against modeled registers, and validates `decoder.py` against nominal and faulted payloads.

```sh
~/.cache/sunstoneos/venv/bin/python3 tools/configure.py "$PWD" "$VBUS_BUILD" \
  -DCMAKE_PROJECT_sunstoneos_INCLUDE="$PWD/apps/usb-vbus/probe.cmake"
cmake --build "$VBUS_BUILD" -j2 --target sunstone-a733-usb-vbus-0 \
  sunstone-a733-usb-vbus-1 sunstone-a733-usb-vbus-10
~/.cache/sunstoneos/venv/bin/python3 apps/usb-vbus/check.py \
  --image "$VBUS_BUILD/sunstone-a733-usb-vbus-1.elf" --evidence "$VBUS_CHECK"
```

Before submitting any probe image to hardware, the coordinator validates its probe marker, decoder, and mandatory `PL8` admission rules offline with `tools/board.py check`.

```sh
~/.cache/sunstoneos/venv/bin/python3 tools/board.py check \
  "$VBUS_BUILD/sunstone-a733-usb-vbus-0.elf" --kind probe --port 3-1 \
  --approved-by coordinator --decoder apps/usb-vbus/decoder.py \
  --evidence "$VBUS_PREFLIGHT"
```
