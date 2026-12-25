# Cold USB0 device preparation

The USB0 platform driver (`drivers/usb/a733_usb_platform.c`) prepares the Allwinner A733 USB0 clock reference, device bus clock, resets, physical-layer transceiver (`PHY`) tuning, and device-mode route. It finishes with the controller detached from the host, interrupt generation disabled, and all sixteen internal Direct Memory Access (`DMA`) channels inactive. In the integrated OS image, `apps/os/usb0.c` invokes this driver through `platform/a733/native_usb.c` before starting the TinyUSB device stack. Source verification, sanitized host composition, native instruction checks, and board OS boots all exercise this path, while standalone cold-clock and `PHY` electrical calibration remain unqualified.

This driver performs full local USB0 block initialization under admitted upstream power and fabric clocks. The separate standalone diagnostic target (`a733-usb-runtime` in [docs/usb.md](usb.md)) still uses the simpler inherited-clock helper in `drivers/usb/a733_usb.c`.

## Board routing constrains the roles

The [Orange Pi Zero 3W V1.2 schematic](https://drive.google.com/file/d/1layhtSvMpQo-z_iMJjNfNVvhPhObpsvW/view) (sheet 11) connects USB0 to `TYPEC16`, the power-input Type-C connector. Both Configuration Channel (`CC`) pins carry fixed 5.1 kΩ sink pull-down resistors, and connector `VBUS` wires directly to board `VCC-5V`. Because `TYPEC16` has neither a software-controlled `VBUS` switch nor a `CC` role controller, USB0 operates exclusively in device role under externally supplied power and cable ownership.

The second Type-C connector, `TYPEC24`, carries USB2 and the `COMB0` SuperSpeed/DisplayPort lanes. Its `FUSB302` controller sits on `S_TWI1`, and a `SY6280` load switch gates `VBUS` from General-Purpose Input/Output (`GPIO`) pin `PL8` (`TYPEC_EN`). Those functions use the separate [Type-C power](typec.md) and [USB2 host](usb2-host.md) drivers. Sheet 10 leaves USB1 data pins unconnected on this board revision, so USB1 has no exposed connector route.

USB0 host mode cannot be qualified on the fixed-sink `TYPEC16` socket, and USB1 EHCI/OHCI or USB2 device/OTG roles require separate drivers and physical routes. Publishing the shared `USB01_REF` clock does not establish USB1 `PHY` or controller operation.

## Ownership precedes every register access

Before touching hardware, the driver acquires an exclusive `USB0` clock lease (`A733_CLOCK_USB0`) and an exclusive `USB01_REF` lease (`A733_CLOCK_USB01_REF`) from the shared clock registry (`drivers/clock/a733_clock_leases.c`). The `USB0` scope covers the device controller, EHCI/OHCI companion bits, shared `PHY`, and role controls. The driver also holds shared leases on `FABRIC`, `REF`, `OSC`, and (when any fabric parent uses it) `PERI0` so no other owner retunes upstream clocks during preparation. The platform register mutex serializes writes to shared register words.

Startup uses one uniform sequence regardless of prior USB0 state. First, `BLOCK_RESET` records the inherited values of Clock Control Unit (`CCU`) registers `0x1300`, `0x1304`, `0x1308`, `0x130c`, and `0x1340` into `found[]`, asserts USB0's device, EHCI, and OHCI resets, gates their buses off, asserts the `PHY` reset, and gates the USB0 clock off. After a 1 ms hold, `BASELINE` verifies that USB0 and USB1 local gates and resets are inactive and checks upstream fabric clocks. A microSD card boot finds USB0 already cold, while a boot-ROM recovery (`FEL`) launch hands over a running device that `BLOCK_RESET` returns to the same cold state.

Reference initialization disables `CCU+0x1340`, selects selector 1 (raw `DCXO`) when the crystal oscillator runs at 24 MHz or selector 0 (`SYS_CLK24M`) when `DCXO` runs at 19.2 MHz or 26 MHz, and re-enables the reference. Because USB1 shares `USB01_REF`, the driver holds `USB01_REF` exclusively until final verification passes, then calls `a733_clock_publish_stable` to replace its exclusive lease atomically with a shared `USB01_REF` lease while keeping `USB0` exclusive. That replacement issues a new clock token and invalidates the old one, allowing a future USB1 owner to acquire its own local scope.

An initialized `struct a733_usb_platform` binds to its own address (`self`) and rejects copied structs. Once preparation finishes (`COMPLETE`), subsequent health polls validate the retained clock token and registry health without repeating hardware register reads.

## Native sequence and admission

Every native OS register access passes through `a733_usb_platform_native_read` and `a733_usb_platform_native_write` (`drivers/usb/a733_usb_platform_native.c`), called via `platform/a733/native_usb.c`. The write guard permits only the exact addresses and bit masks listed below, refusing Power Management Integrated Circuit (`PMIC`), watchdog, host, `DMA` start, and fabric writes. During `BLOCK_RESET`, any of USB0's own resets may be asserted and gates turned off, whereas only the `PHY` reset (`CCU+0x1300` bit 30) and the device reset and bus gate (`CCU+0x1304` bits 24 and 8) may be released or enabled again. Every access uses Device-nGnRnE page mappings and full-system data synchronization barriers (`dsb sy`).

| Register | Operation |
| --- | --- |
| `CCU+0x1304`, `CCU+0x1300` | Block reset asserting USB0 device, EHCI, and OHCI resets, gating their buses, asserting `PHY` reset, and gating the USB0 clock, held for 1 ms |
| `CCU+0x1340` | Disable `USB01_REF`, select a 24 MHz source (selector 0 `SYS_CLK24M` or selector 1 24 MHz `DCXO`), and enable it while preserving other fields |
| `CCU+0x1304` | Deassert USB0 device reset (bit 24), then enable its bus gate (bit 8) while preserving host fields |
| `USB0+0x410` | Clear `PHY` loopback and `SIDDQ` (bits 7 and 3) and set external `VBUS`-valid (bit 5) under admitted sink ownership |
| `CCU+0x1300` | Deassert USB0 `PHY` reset (bit 30) while preserving OHCI clock and selector bits |
| `USB0+0x420` | Select the device controller's `PHY` route (bit 0) |
| `USB0+0x418` | Apply board `phy_range=0x188` encoded as `0x806` (`TXVREF=8`, `RISE=0`, `PREEMP=2`, `RES=1`) under mask `0xf3f` |
| `USB0+0x400` | Force device ID and valid `VBUS` (bits 15:12) while writing zero to write-one-to-clear (`W1C`) edge-status bits `0x70` |

`CCU` sits at `0x02002000` and `USB0` sits at `0x04100000`. The driver sleeps on absolute counter deadlines for 10 µs after enabling `USB01_REF` and 40 µs after enabling the device bus gate, adding 1 µs to protect against floored microsecond sampling. Each poll issues at most one register write and returns `A733_USB_PLATFORM_PENDING` during waits, with no busy-wait loops.

Both before `PHY` setup (`CORE_CHECK`) and at final verification (`VERIFY`), the driver checks that soft-connect (`USB0+0x40` bit 6), `HOSTREQ` (bit 9), `HOSTMODE` (bit 10), endpoint and USB interrupt enables (`0x48`, `0x50`), `DMA` interrupt enables (`0x500`), all sixteen internal `DMA` channel start bits (`0x540 + 16n` bit 31), and interface-status edge interrupt enables (`0x400` bits 3:0) are all clear while preserving pending `W1C` flags.

Upstream admission checks `AHB` (`CCU+0x500`), `NSI` (`CCU+0x580`), and `MBUS` (`CCU+0x588`) selectors and rates, `MSI_LITE2` gate and resets (`CCU+0x5a4`), `USB_SYS` (`CCU+0x5c0` bit 9), and `MSI_LITE2` `MBUS` (`CCU+0x5e0` bit 31). It decodes the active `DCXO` frequency, confirms an exact 24 MHz `PLL_REF`, and verifies any `PERI0` branch used by the fabric. The `FABRIC` lease stays shared and the driver never alters global fabric registers.

Platform startup must hold USB power supplies, sink-session authority, and security permissions throughout, with USB0 Generic Interrupt Controller (`GIC`) `INTID`s 188, 189, and 190 initially disabled and inactive. On any failed read, write, value check, deadline, or token check, the driver records the first failure in `struct a733_usb_failure` (distinguishing momentary metadata `BUSY` with no `MMIO` from actual I/O faults), calls `block_off()` to assert USB0's resets and gate its clocks off without touching shared `USB01_REF`, and permanently retains its clock token and (if held) register mutex.

## A FEL launch hands over the ROM's running device

When an image boots through the Allwinner `FEL` recovery loader, the boot ROM's USB0 device driver is still active. At entry, `CCU+0x1300` reads `0x40000000`, `CCU+0x1304` reads `0x01000100`, `CCU+0x1340` reads `0x80000000`, and the packed word at `USB0+0x40` reads `0x00029940` (soft-connect, `SESSION`, valid `VBUS`, B-device, endpoint index 2). `BLOCK_RESET` records those inherited words and resets USB0, causing the development host to observe a clean disconnect before TinyUSB re-enumerates the OS device. An earlier in-place takeover design (deleted on 2026-12-14) is archived in [USB0 takeover](designs/usb-session-takeover.md) because older evidence records reference it.

Resetting USB0 in place is safe only when no USB `DMA` transfer is active. The ROM provenance below confirms that the matched boot ROM transfers USB0 data strictly by Programmed Input/Output (`PIO`), leaving no internal USB `DMA` running. Completion of external `DMAC` transfers from earlier storage or DRAM initialization remains an independent requirement.

## ROM transfer provenance

The captured secure ROM (`rom-copy-20261016-084055/`, SHA-256 `a8e31821e8a1611d75867825914c58373c732742cb8f2235e8168c1d7e93b5aa`) covers `0x0` through `0x10fff`. Its `FEL` dispatcher loads `0x17000` at `0x2580` and branches through `MOV pc, r0` at `0x1061c`, so the USB `FEL` implementation resides in the nonsecure ROM.

The pinned nonsecure ROM spans `0x17000` through `0x21fff` with SHA-256 `95be69c916846a8259578565f3193a6b9ab0625294d5374f3dc6c2f667fc6169`. The following offsets apply only after a board's full nonsecure-ROM capture matches that digest. At offset `0x850c`, the mode selector reads `0xf355c`, where zero selects USB0 and nonzero selects USB3. Main dispatch (`0x5a8`–`0x5bc`) and transfer dispatch (`0x27f0`–`0x2838`) follow that flag.

For USB0, receive processing calls the CPU FIFO-copy helper at `0x1de4` (byte loop at `0x1e38`/`0x1e3c`, word and halfword variants at `0x1e70`/`0x1e84`), and transmit processing calls `0x1ed8` (loop at `0x1f30`/`0x1f34`). Standard `FEL` read and write commands submit through `0x27e0`. Endpoint setup at `0x18f0` writes control-status constants with `DMA` request enable clear. Execute processing sends its acknowledgment at `0x3118`, waits for transmit packet-ready to clear at `0x312c`, and branches to the payload at `0x3134` while leaving USB0 intact. These anchors confirm a `PIO`-only handoff for the matched ROM and reviewed `FEL` command sequences, without proving the behavior of unreviewed payloads.

Prior storage or DRAM boot steps require separate external `DMA` verification. The secure boot path can call storage dispatch (`0xbd0`) before entering `FEL`, and its disable helper (`0x1090`) clears channel enables without polling `DMAC` status. The pinned DRAM wrapper calls board setup (`0x48fad`) and DRAM training (`0x49bdd`), whose `DMA` activity a host model cannot establish. A733 user manual section 13.1.7.3 places external `DMAC` status at `0x04601030` (bit 31 nonempty `MBUS` FIFO, bits 15:0 busy channels), so checking those fields clear with channel enables off establishes current external `DMAC` quiescence once `DMAC` clocks are admitted.

The returning ROM capture on board port `3-3` (`second-board-20261018-3-3/rom-usb-capture/runtime/session.json`, provenance in `usb-rom-handoff-20261018-native/rom-provenance.json`) matches both ROM SHA-256 digests above with mode word `0xf355c` equal to zero, confirming exact restoration of the DDR buffer and 128-byte helper workspace.

Normal ROM USB0 entry (`0xa20`) asserts device reset and disables its gate (`0x948`), asserts `PHY` reset (`0x9a8`), deasserts device reset and enables the gate (`0x968`), and configures `PHY` and `PIO` endpoints (`0x1cf0`). Because no internal USB `DMA` channel is programmed during `FEL` transfers, verifying all sixteen internal `DMA` start bits clear is the minimal current-state check for a reviewed `PIO` session.

## Sources and focused evidence

The pinned [A733 kernel source](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f) supplies the `CCU` fields, device-tree clock bindings, USB0 reset and `PHY` programming, register map, and sixteen-channel `DMA` layout across `sunxi_udc_board.c`, `sunxi_udc_dma.h`, `usbc.c`, `usbc_phy.c`, `usbc_dev.c`, and `sunxi_usb_bsp.h`. The A733 user manual supplies clock routing and register semantics, while USB0's `W1C` mask comes from the USB0 source definitions because the manual's interface-status register belongs to USB3.

Downloaded references remain cached under `~/.cache/sunstoneos/sources/usb-platform/`, and archived host composition and Unicorn native-guard evidence remain under `~/.cache/sunstoneos/evidence/usb-platform-20261016/` (`batch2` and `native-followup`). Those host checks execute the `PHY` encoding function, ownership and fault paths against modeled registers, and native `MMIO` write guards under Unicorn.

## USB supplies

USB0 (`platform/a733/native_usb.c`), the USB2 host (`drivers/usb/a733_usb2_platform.c`), and the Type-C controller (`platform/a733/typec_native.c`) read their shared `PMIC` outputs through `a733_usb_supply_ok` (`include/a733_usb_supply.h`) and never write `PMIC` registers. Each check enforces the published datasheet range where one exists, or the published typical voltage where minimum and maximum limits are unpublished.

- `DCDC1` and `DC1SW2` supply `VCC33-USB`, `VCC33-18-USB`, and `VCC-PL` (including `FUSB302` `VDD`). The check requires 3.3 V, matching the A733 datasheet V0.93 table 5-2 typical value (3.3 V) and the `FUSB302` Rev. 2 operating range (3.0–5.5 V).
- `ELDO6` supplies `VDD08-USB` and must lie within 0.744–0.88 V (datasheet table 5-1). `DCDC9` feeds `ELDO6` and must read strictly above `ELDO6`.
- `CLDO5` supplies `AVDD-H-COMB0` (combo `PHY` analog supply) and must read 1.8 V typical.
- `DCDC2` supplies `VDD-COMB0` (checked in SuperSpeed mode) and must read 0.8 V typical.

USB0 checks the four rails it depends on (`DCDC1`, `DC1SW2`, `DCDC9`, and `ELDO6`). On both boards, boot firmware hands over `DCDC9` at 1.24 V (`0x1a = 0xc8`) and `ELDO6` at 0.8 V (`0x3f = 0x0c`), as documented in [docs/power.md](power.md).
