# Shared pin ownership and GPIO for banks B–M

The [pin manager](../include/a733_pins.h) arbitrates exclusive pin leases, mux selection, General-Purpose Input/Output (GPIO) levels, and external interrupt configuration across both A733 pin controllers. The [native adapter](../include/a733_pins_native.h) performs ordered AArch64 memory-mapped I/O (MMIO) through a restricted register allowlist.

One manager and one scheduling-aware register mutex serialize every writer to shared words in the main PIO controller and the always-on (R_PIO) controller. The OS header service (`apps/os/hio.c`) exposes GPIO and PWM through this manager and has unloaded board evidence for PD-bank outputs, pulls, and edge interrupts ([header GPIO and PWM design](designs/header-gpio-pwm.md), [buses and RTC status](status/buses-rtc.md#pins)). Banks B, E, and L, external signals, drive under load, and electrical thresholds remain physically unqualified. Peripheral controllers still require their own clock, reset, DMA, and controller ownership.

## The bank-qualified API shares ownership with the PB API

`a733_pins_init_banks` accepts a platform-authenticated handoff of authorized pins without touching hardware. Bank indices map letters sequentially (bank B is 1 through bank M at 12). The platform must verify compatible pad voltages, Device-nGnRnE mappings, clocks, security attribution, and hardware-watchdog recovery before handing off pins, because register state alone cannot prove a pin is idle.

The tables in `drivers/pinctrl/a733_pin_tables.c` define 201 pins across B0–10, C0–16, D0–23, E0–15, F0–6, G0–14, H0–19, I0–16, J0–27, K0–25, L0–13, and M0–5. Every lease request specifies expected and desired mux, pull, and drive codes. Pull codes are 0 (disabled), 1 (pull-up), and 2 (pull-down). Drive codes are 0 through 3 (the reference maps these to 10–40 mA, which is unverified electrically, and values 4–15 are refused).

A bank-qualified lease holds an owner ID, generation, and per-bank pin masks covering up to 32 pins. The manager validates every requested field and interrupt-enable bit before reserving the lease, refusing duplicate, unauthorized, conflicting, or stale requests. Privileged services must authenticate callers separately and protect manager memory.

The older PB4–PB8 helpers kept for the [I2S platform binding](i2s-platform.md) delegate directly to the bank-qualified path, sharing its validation, register locking, and generation counter. PB and bank-qualified tokens are distinct and cannot release each other's leases. Builds linking the manager must also link `drivers/pinctrl/a733_pin_tables.c`.

## Board routes and UART controllers have explicit exclusions

Board wiring and pinned tables establish these routes.

| Function | Pins and mux codes |
| --- | --- |
| Bluetooth UART1 | PG6–PG9, mux 2 |
| Header UART1 | PE12/PE13 TX/RX, PE10/PE11 RTS/CTS, mux 8 |
| Header UART2 | PB0/PB1, mux 2 |
| Header UART6 and SPI3 | PE0/PE1 use UART6 mux 8 or SPI3 mux 5 |
| Camera 1 | PK0–PK9 mux 2, PE5 MCLK mux 2, PE6 GPIO control, PE7/PE8 TWI11 mux 8 |
| Camera 2 | PK10–PK19 mux 2, PE9 MCLK mux 2, PE10 GPIO control, PE14/PE15 TWI9 mux 8 |
| DSI1 | PD10–PD19, mux 4 |
| LCD control | PJ22 enable, PJ23 reset, PJ27 TE input |
| Touch control | PK22 reset, PK23 interrupt, PK24/PK25 TWI12 mux 5 |
| I2S0 | PB4–PB8, mux 3 |
| Always-on header GPIO | PL2/PL3, and PL4/PL5 (also S_TWI2 mux 3) |
| Radio control inputs | PM0 WLAN wake, PM4 Bluetooth wake |

A lease reserves every UART controller referenced by either its inherited or requested muxes, preventing two leases from routing the same controller to different pins (such as Bluetooth UART1 and header UART1). Each configuration permits only one documented signal group per controller (for example, PF2/PF4 for UART0, and separate pairs PM2/PM3 or PM4/PM5 for S_UART1). Restoration keeps the inherited controller reservation until release completes. Physical pin overlap also excludes UART6 and SPI3 on PE0/PE1.

The pinned Linux table lists UART muxes on PI0–PI16 and PJ16–PJ21 without matching signal maps in the cached A733 manual. The manager refuses UART claims on those pins until signal maps are established while keeping their GPIO and other admitted muxes usable.

## Configuration preserves neighbors and primes output latches

The main PIO controller starts at `0x02000000` with bank offset `0x80 + bank_index * 0x80` (bank B at `0x100`). The always-on controller starts at `0x07025000` with bank L at `0x00` and bank M at `0x30`.

| Register group | Main bank offset | Always-on bank offset |
| --- | --- | --- |
| Mux (8 pins/word) | `0x00` | `0x00` |
| DATA | `0x10` (read-only in adapter) | `0x10` (shadow-controlled writes) |
| SET / CLR aliases | `0x14` / `0x18` | Unavailable |
| Drive (8 pins/word) | `0x20` | `0x14` |
| Pull (16 pins/word) | `0x30` | `0x24` |
| IRQ cfg / enable / status / debounce | `0x40` / `0x50` / `0x54` / `0x58` | `0x200` / `0x210` / `0x214` / `0x218` from base, bank stride `0x20` |

Acquisition disables the target muxes, updates drive and pull, prepares output latches or interrupt fields, and then writes the final muxes. Every write preserves neighboring pin fields and checks full-word readback. Main-bank outputs prime latches before switching to output mode using per-bit `SET`/`CLR` aliases.

Because the always-on controller lacks `SET`/`CLR` aliases, every PL or PM output write updates the entire bank word and therefore requires a platform-authenticated latch record (identity, owner, known-pin mask, and initial value) plus exclusive DATA/mux ownership. Two handoff modes exist.

- **Complete latch record (returning diagnostics).** Supply a full mask to preserve dormant latch values across all pins.
- **Active-output initialization ([`apps/os/main.c`](../apps/os/main.c)).** Supply a nonzero identity and owner with mask and value zero. Before the first write, the manager scans bank muxes under the shared lock, preserves the current latch level of every active GPIO output, initializes inactive latches to 0, applies the requested bits, and updates its shadow. Later writes refresh active output levels from hardware, pull inactive bits from the shadow, and modify only leased bits.

GPIO input reads verify mux, pull, drive, and interrupt state and mask the result to leased pins. Output writes verify DATA readback, which reports the software output latch rather than external pad voltage. Release requires quiescent peripherals and handlers, disables muxes, restores saved drive/pull/output-latch fields for originally output pins, and restores original muxes.

## Interrupt leases own lines and coordinate bank-wide debounce

Function 14 configures external interrupt inputs. New claims require masked lines with no pending status, and inherited function 14 is refused because a raw mux code does not transfer interrupt ownership. The handoff must grant exclusive control over the bank's interrupt lines and shared debounce register.

Trigger codes are 0 (rising edge), 1 (falling edge), 2 (high level), 3 (low level), and 4 (both edges). Debounce bit 0 selects `RTC32K` (0) or `SYS24M` (1), and bits 6:4 choose a power-of-two divider. Every interrupt lease in a bank must request the same debounce setting. The first lease saves the inherited debounce word and the last release restores it once no unmanaged interrupt remains enabled.

Acquisition writes trigger and debounce registers while lines stay masked. The caller binds the Generic Interrupt Controller (GIC) handler before calling `a733_pins_irq_enable`. Acknowledge writes owned bits directly to the write-one-to-clear status register without read-modify-write and without requiring a zero readback, because a fresh edge or level can immediately re-assert status. Release masks and clears only its own lines and restores saved triggers.

Because every manager call takes the scheduling-aware register mutex, callers must invoke manager functions from task context and never from an Interrupt Service Routine (ISR). Device-tree GIC Shared Peripheral Interrupt (SPI) numbers are 69, 71, 73, 75, 77, 79, 81, 83, 85, and 87 for banks B–K, and 198/200 for banks L/M (add 32 for GIC interrupt IDs).

## Uncertain operations retain ownership

Reservation precedes every register write. A failed access, unexpected owned field, readback mismatch, or post-write deadline expiry returns `RECOVERY` and marks that lease failed, retaining its pins permanently so uncertain hardware state is never silently reused. Unaffected leases continue normally because writes preserve unleased fields. There is no automatic rollback, forced release, or timeout-based token expiry.

A deadline reached before any write returns `BUSY` and drops the provisional reservation. Calls take absolute monotonic microsecond deadlines and reject regressing clock reads. Because a stalled synchronous MMIO bus access can block CPU execution before software observes a deadline, hardware-watchdog recovery remains mandatory.

## Validation and pinned sources

The manager, pin tables, and native adapter compile cleanly for freestanding AArch64 and are exercised by the I2S platform models, the OS header service (`apps/os/hio.c`), and the board PD-bank GPIO fixture ([buses and RTC status](status/buses-rtc.md#pins)). Exhaustive host comparison of all 201 mux entries against Linux tables, physical tests on banks B/E/L, and electrical qualification of voltage domains remain open. Pin operations modify no PMIC, rail, clock, or security register.

Linux sources use revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` and remain outside Git.

| Source | SHA-256 |
| --- | --- |
| [Common pin controller (`pinctrl-sunxi.c`)](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/pinctrl/pinctrl-sunxi.c) | `3bc32a1fd6be151be68979a7c44fe400adb657f21cb66f4e043d31aea4273406` |
| [Register helpers (`pinctrl-sunxi.h`)](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/pinctrl/pinctrl-sunxi.h) | `cd345d552621857017e5a34c6c182c3fcc630d2394174c99edd9f2c135e9cab8` |
| [Main pin table (`pinctrl-sun60iw2.c`)](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/pinctrl/pinctrl-sun60iw2.c) | `ab05ddccecd152edf3fafd238ade22299aebe3448646f02f0551edef0c6e1ec7` |
| [Always-on pin table (`pinctrl-sun60iw2-r.c`)](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/pinctrl/pinctrl-sun60iw2-r.c) | `431fac7b767f5be39015cdf67fdd3dec230cbc1ebeb2fa0c0de08ca0f6e223a1` |
| Source device tree `sun60iw2p1.dtsi` | `1c7313f655bdc4d018201664adcb1fa1d100280388b8975e193ebbfc6ad4ddfa` |
| A733 User Manual V1.00, §§18.14.3 and 18.14.6–7 | `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d` |
| Orange Pi Zero 3W schematic v1.2 | `4e0e92afbb1cca97a9c8593b8f2679178d9738f242ea431ed3650e893fe28ed0` |

Manual tables 18-29 through 18-39 define admitted UART route groups. Main `DATA`/`SET`/`CLR` behavior comes from §§18.14.6.6–8, and always-on `DATA` behavior comes from §18.14.7.3. Hardware profiles 4 and 10 define the main fields, and profile 1 defines the always-on layout.
