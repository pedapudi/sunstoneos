# Shared runtime PMIC observations and writes

The runtime power management integrated circuit (PMIC) provider (`include/a733_pmic.h`, `drivers/power/a733_pmic.c`, `drivers/power/a733_pmic_native.c`) owns the always-on I2C controller `S_TWI0` and pins `PL0`/`PL1` once for the platform lifetime. Clients submit bounded rail snapshots and permitted regulator updates to the provider's worker task and retrieve copied results.

**Status.** Implemented, host-tested, and board-exercised for read snapshots (`pmic-provider-probe-20261018/physical/runtime/session.json` reading `DCDC1` enabled at selector `0x17` for 3.3 V, plus bundle 6 snapshot runs in [pmic-access.jsonl](evidence/pmic-access.jsonl)) and for CPU/GPU/radio paths in OS boots. The current barrier placement (`DSB SY` after every `DATA` and `CNTR` write) and standalone `DCDC3` write timing have host evidence and await dedicated bundle-6/rank-9 requalification ([designs/pmic-access.md](designs/pmic-access.md)).

The provider composes the shared [clock registry](clock-leases.md), pin manager, [rail ledger](power.md), and platform I2C mutex.

## Controller, clock, and pin ownership

At startup, the provider acquires an exclusive `S_TWI0` lease and stable shared leases on `APBS0` (always-on GPIO clock for `PL0`/`PL1`), `APBS1` (`S_TWI0` clock), `PLL_REF`, and the oscillator.

- **Clock route validation.** Before touching GPIO or I2C registers, startup reads `APBS0` (`0x0701000c`, admitting source 0 `DCXO` or source 4 `SYS_CLK24M` with divider 1 through 32) and `APBS1` (`0x07010010`, admitting source 0 or source 4 with divider field 0, matching `boot0` offsets `0x49314` to `0x49328` and A733 User Manual V1.00 section 4.2.5.3). When either bus uses source 4, `PLL_REF` (`0x02002000`) must have bits 31:27 set, `N` in 80 through 116, and `DCXO_Hz * N == 24,000,000 * M`. The oscillator must be enabled and stable (19.2, 24, or 26 MHz).
- **Cold open and bus checks.** If `registers_enter`/`registers_leave` callbacks are bound and `S_TWI0` is found gated or in reset (`R_CCU` `0x0701019c`), startup releases reset (bit 16) then opens the gate (bit 0) under the platform register lock (`A733_PMIC_CONTAIN_US = 2000 us`) without altering `S_TWI1` or `S_TWI2` bits. Startup verifies that the legacy engine, enhanced packet engine (`TWI_DRV`), DMA enables, FIFOs, autonomous PMU engines, and GIC interrupt 235 are idle or masked, confirms the inherited TWI divisor yields 10 to 400 kHz, and acquires `PL0`/`PL1` at mux 2 through the pin manager (without ever nesting the register lock and the I2C mutex).
- **Privileged admission boundary.** Boot admission must exclude legacy readers, remote firmware, DMA, and IRQ handlers for the full lifetime, and must establish Device memory mappings, pin pullups, and watchdog recovery.

## Request queue, snapshots, and bus timing

The provider holds a fixed queue of 8 copied request slots (`A733_PMIC_REQUESTS`). Every request binds an owner, monotonic request ID, and a rail-ledger borrow ticket that prevents release of the caller's parent rail lease until the caller calls `a733_pmic_reap()`.

Each snapshot reads six bytes from AXP8191 address `0x36` under one hold of the `S_TWI0` mutex (`START`, write address, register index, repeated `START`, read address, `NACK`, `STOP`).

| Byte | AXP8191 register | Verification rule |
| --- | --- | --- |
| 1 | `0xff` | Register page must be `0x00` (normal page) |
| 2 | `0x0e` | Chip identity must be `0x03` |
| 3 | `0x0f` | Revision must be `0x00` |
| 4 | Rail enable register | Raw enable byte |
| 5 | Rail selector register | Raw voltage selector byte |
| 6 | `0xff` | Register page must remain `0x00` |

**Admission deadline against transfer stall bound.** Admission validates the `S_TWI0` clock lease, rail borrow, unchanged `APBS0`/`APBS1`/divisor route, idle bus lines, and the caller's `deadline`. A request whose deadline passes before admission expires cleanly with no bus access. Once admitted, a transfer runs to completion even if the caller's deadline passes while on the wire, preventing a late client from faulting the provider for other clients. Each waiting bus phase is bounded by `A733_PMIC_PHASE_STALL_US` (35 ms, matching SMBus `tTIMEOUT,MAX`), measured from the write that started the phase using lock-free `a733_counter_clock_now()`.

**Polling, STOP checks, and barriers.** Each `a733_pmic_poll()` advances up to eight completed bus phases, checking the atomic [power-authority](power.md) state word before each phase. After every `STOP`, the provider waits for `M_STP` (bit 4 of `CNTR`) to clear, requires `CNTR == 0x40`, and waits for status `0xf8` (A733 User Manual V1.00 sections 18.11.10.4 and 18.11.10.5), checking line-control idle (`+0x20`) at admission and after the final `STOP`. The native adapter (`drivers/power/a733_pmic_native.c`) uses plain `S_TWI0` reads (`a733_mmio_read32`), follows every `DATA` and `CNTR` write with `DSB SY` (`a733_mmio_write32_dsb_sy_after`), and keeps `DSB SY` on both sides of `R_CCU`, `CCU`, `GIC`, and `R_PIO` reads.

In OS and standalone power-service images, the power service task ([power-domains.md](power-domains.md)) polls `a733_pmic_work()` and spins on the counter until the next wire-phase estimate (up to 1 ms per step) before blocking for one tick. On port 3-3 (bundle 6, CPU-L at 494 MHz, 400 kHz bus), a snapshot takes 779 to 796 µs at the median against 630 µs of wire time ([designs/pmic-access.md](designs/pmic-access.md)).

To avoid lock-order inversion between `REGISTER_LOCK` (checked during private pin-lease admission) and the provider object lock, `a733_pmic_poll()` drops the provider lock before waiting on `REGISTER_LOCK` or the I2C mutex and re-acquires it afterward. `a733_pmic_identity()` and `a733_pmic_live()` take no lock and read only immutable lifetime fields and the atomic power-authority state word.

## Supported rails and voltage decoding

`a733_pmic_decode()` parses 16 AXP8191 rails from the pinned U-Boot (`b791be84`) and Linux (`2ac08e8c`) tables. Out-of-range or disputed selectors preserve raw bytes and enable state with `decoded = 0` and `programmed_uv = 0`. A snapshot reports programmed register fields and never proves physical wiring, measured voltage, or output settling.

| Rail | Enable reg and bit | Selector reg and bits | Valid codes and decoded range |
| --- | --- | --- | --- |
| `DCDC1` | `0x10` bit 0 | `0x12` bits 4:0 | 0–28 (1.0–3.8 V in 100 mV steps) |
| `DC1SW2` | `0x11` bit 4 | `0x12` bits 4:0 (shared with `DCDC1`) | 0–28 (1.0–3.8 V in 100 mV steps, aliased in rail ledger) |
| `DCDC2` | `0x10` bit 1 | `0x13` bits 6:0 | 0–70 (500–1200 mV, 10 mV steps), 71–87 (1220–1540 mV, 20 mV steps) |
| `DCDC3` | `0x10` bit 2 | `0x14` bits 6:0 | 0–87 (same profile as `DCDC2`, CPU-B supply) |
| `DCDC4` | `0x10` bit 3 | `0x15` bits 6:0 | 0–87 (same profile as `DCDC2`, GPU supply) |
| `DCDC5` | `0x10` bit 4 | `0x16` bits 6:0 | 0–87 (same profile as `DCDC2`, CPU-L and DSU supply) |
| `DCDC8`, `DCDC9` | `0x10` bit 7, `0x11` bit 0 | `0x19`, `0x1a` bits 6:0 | 0–87 (same profile as `DCDC2`). 88–127 undecoded (U-Boot/Linux conflict, [pmic-reference-reconciliation.md](designs/pmic-reference-reconciliation.md)) |
| `BLDO1`, `BLDO2`, `BLDO5` | `0x20` bits 6, 7, `0x21` bit 2 | `0x2a`, `0x2b`, `0x2e` bits 4:0 | 0–29 (0.5–3.4 V in 100 mV steps, code 13 = 1.8 V) |
| `CLDO1`, `CLDO2`, `CLDO3`, `CLDO5` | `0x21` bits 3, 4, 5, 7 | `0x2f`, `0x30`, `0x31`, `0x33` bits 4:0 | 0–29 (0.5–3.4 V in 100 mV steps) |
| `ELDO6` | `0x23` bit 3 | `0x3f` bits 5:0 | 0–40 (0.5–1.5 V in 25 mV steps, code 12 = 0.8 V). 41–63 undecoded |

Schematic sheet 6 wires `DCDC9` to `ELDO-INPUT`, `ELDO6` to `VDD-CPUS` and `VDD-USB`, and `SWOUT2` to USB analog supplies, while sheet 2 gives conflicting labels, so USB admission verifies board wiring separately. The PCIe service (`apps/os/pcie.c`) reads `DC1SW2` because the PD bank driving `PERST#` and slot power enable runs at 3.3 V ([board-wiring.md](board-wiring.md#the-40-pin-header-uses-33-v-logic)).

## Permitted PMIC write requests

Besides read-only `a733_pmic_submit()`, the provider admits three bounded write operations, each requiring an exclusive rail lease and executing under a single `S_TWI0` mutex hold.

1. **Rail selector write (`a733_pmic_submit_write`).** Admits `DCDC3` and `DCDC5` (800 to 1,050 mV, called only by [the CPU clock driver](cpu-clock.md)) and `DCDC4` (GPU OPP voltages in `include/a733_gpu_opp.h`, called only by `drivers/gpu/a733_gpu_platform.c`). The sequence runs the six-byte snapshot, requires the output enabled with selector equal to the caller's `expected` code, writes `target` while preserving bit 7 (`START`, address `0x6c`, register, byte, `STOP`), and reads back the selector to confirm an exact match. Callers wait for regulator ramp settling afterward.
2. **Radio I/O power-on (`a733_pmic_submit_power_on`).** Admits only `BLDO5` at 1.8 V (selector code 13, [radio-vendor-power-sequence.md](designs/radio-vendor-power-sequence.md)). It runs the six-byte snapshot, requires `BLDO5` disabled, writes selector 13 preserving bits 7:5, reads it back, sets the enable bit via read-modify-write, and reads it back (10 bytes total).
3. **Radio I/O power-off (`a733_pmic_submit_power_off`).** Reverses `BLDO5` power-on. It runs the six-byte snapshot, requires `BLDO5` enabled at `target`, clears its enable bit via read-modify-write without altering the selector, and reads it back.

Any pre-write mismatch retains the request without writing to the PMIC. Any fault after a data byte or on readback retains the request and faults the provider because output state is uncertain.

## Fault containment and hardware isolation

When an active transfer stalls past 35 ms, hits unexpected status, loses arbitration, sees a clock-route change, or detects an authority fault, the provider latches `A733_POWER_PROVIDER_FAULT` and runs `contain()` on the provider task.

- **Mutex release and hardware reset.** The provider gives back its `S_TWI0` platform mutex (`a733_platform_lock_retain`) so no task deadlocks on it, acquires the platform register lock (up to `A733_PMIC_CONTAIN_US = 2000 us`), and clears `S_TWI0` gate (bit 0) then reset (bit 16) in `R_CCU+0x19c` (`A733_PMIC_CONTAINED`) without touching `S_TWI1` or `S_TWI2`. No PMIC register is written, and a byte interrupted by reset is ignored by the AXP8191 because writes latch only on data-byte `ACK`.
- **Client visibility.** `a733_pmic_live()`, `submit()`, `result()`, and `reap()` return `RETAINED`. Request tickets and leases stay retained. Because `S_TWI0` has its own platform mutex separate from `S_TWI1` (Type-C) and `TWI11` (camera), a fault on another I2C bus never blocks PMIC traffic.
- **Client-detected faults.** A fault detected by a client sets `A733_POWER_PROVIDER_FAULT` immediately, and `a733_pmic_work()` reports `A733_PMIC_WORK_FAILED | A733_PMIC_WORK_RETAIN` so the provider task polls once more to release its mutex and reset `S_TWI0`.

## Sources and host validation

Controller registers come from A733 User Manual V1.00 sections 4.2.5.3, 4.2.5.16, and 18.11.8 through 18.11.10. Routing comes from board Linux `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, and AXP8191 tables and I2C helper order come from U-Boot `b791be842935b27268ae3d00e943a9075495f30a` ([power.md](power.md)).

- `checks/a733-pmic.c` tests the provider composed with the real clock registry, pin manager, rail ledger, and GPU guard under AddressSanitizer and UndefinedBehaviorSanitizer (covering snapshots, writes, `BLDO5` power-on/off, arbitration loss, stall timeouts, `STOP` checks, and containment).
- `checks/a733-pmic-parent.c` validates `APBS1` source 4 (`PLL_REF`) and `APBS0` adoption and route-change faults.
- `checks/pmic-supply-decode.py` verifies `a733_pmic_decode()` against both U-Boot and Linux tables.
- `checks/pmic-tree.py` enforces adapter call boundaries, lock-free counter reads, and `DATA`/`CNTR` barrier placement.

Archived initial verification bundles live under `~/.cache/sunstoneos/evidence/pmic-runtime-20261016/initial/` (sanitizer SHA-256 `e74651afe48d8c210f6ae9c5cfc5b54f873116fceff209154f9c3e964401fb45`, rail commit `4ae15a55b51b4b654a6a5f3de660a67b30da6bc3`), `pmic-mmc-20261016/initial/`, `pmic-parent-20261017/batch1/`, and `pwm-service-20261018/prerequisite/`.
