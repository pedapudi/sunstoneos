# Board power architecture and early PMIC probe

The Orange Pi Zero 3W board uses an AXP8191 Power Management Integrated Circuit
(PMIC) at I²C address `0x36` on the always-on `S_TWI0` controller (`0x07083000`,
pins `PL0` and `PL1`). SunstoneOS separates power authority across three
components that coordinate through one atomic state word.

- **[Rail ledger](rail-leases.md)** (`drivers/power/a733_rail_leases.c`) owns
  shared and exclusive leases over the 15 active PMIC outputs.
- **[PMIC provider](pmic-runtime.md)** (`drivers/power/a733_pmic.c`) serializes
  all `S_TWI0` transactions, snapshots, CPU/GPU selector writes, and radio
  `BLDO5` power control.
- **[Power-domain owner](power-domains.md)** (`drivers/power/a733_power_domains.c`)
  owns PCK600 domains 0, 1, 2, 3, 4, 5, and 10 and runs the OS PMIC service
  task.

See [designs/power-authority.md](designs/power-authority.md) for the cross-owner
design and [status/power-thermal.md](status/power-thermal.md) for current board
status.

## One state word carries power readiness and revocation

The power-authority state word ([a733_power_authority.h](../include/a733_power_authority.h),
extended in [a733_power_domains.h](../include/a733_power_domains.h)) is a
single 64-byte cache line embedded in the rail ledger. Every bit is set once
per boot with `atomic_fetch_or` and never cleared, so a readiness flag can
never overwrite a fault raised on another core. Readers issue one acquire load
and test a mask.

| Bits | Constants | Meaning |
| --- | --- | --- |
| 0 | `A733_POWER_PROVIDER_READY` | PMIC provider admitted `S_TWI0` |
| 1–3 | `SUPPLY_DONE`, `DCDC2_VERIFIED`, `DCDC4_VERIFIED` | Once-per-boot supply verification results |
| 8–10 | `PROVIDER_FAULT`, `CLOCK_FAULT`, `LEDGER_FAULT` | Global transport, clock-registry, or ledger fault (`A733_POWER_PMIC_TRANSFER`) |
| 11–17 | `DOMAIN1`, `4`, `5`, `2`, `3`, `0`, `10_FAULT` | Per-domain PCK600 fault bits (in bit order 11 through 17) |

## Early read-only PMIC probe

The standalone returning probe `a733-power-probe` ([checks/power-probe.c](../checks/power-probe.c))
uses the single-owner polling reader [drivers/i2c/a733_i2c.c](../drivers/i2c/a733_i2c.c)
with a 10 ms transfer deadline and a 10 ms STOP deadline on inherited `S_TWI0`
clocks and pins. It sends no register writes, omits STOP on arbitration loss,
and restores inherited control bits on normal close.

On 2026-10-16 (port 3-1, raw log `~/.cache/sunstoneos/evidence/power-read-20261016/`),
the probe read 17 registers in 2.12 ms (inherited divisor `0x28`) and returned
to ROM with `PASS PMIC identity and rail reads` (ELF SHA-256
`c4680a483028893f726b4406d112529db676ecdda98a122c7b132fccb5638b85`, binary
`1f446f5ed607da455448d908b9951b986e378b033157b509abe9d617a4c4db31`). It read
normal page `0x00`, chip ID `0x03`, revision `0x00`, `DCDC1` `0x12 = 0x17`
(3.3 V, `DC1SW2` enabled in `0x11 = 0x17`), `DLDO6` `0x39 = 0x14` (2.5 V,
enabled in `0x22 = 0xe1`), and `DCDC8` `0x19 = 0xe4` (code 100, enabled in
`0x10 = 0xff`). Because U-Boot decodes `DCDC8` code 100 as 1.8 V while Linux
decodes it as 3.1 V, the runtime decoder leaves codes 88–127 raw
([pmic-reference-reconciliation.md](designs/pmic-reference-reconciliation.md)).

An expanded 19-read run on port 3-3 (`second-board-20261018-3-3/pmic-rail-probe/runtime/`)
additionally read enabled `DCDC9` `0x1a = 0xc8` (code 72, programmed 1,240 mV)
and enabled `ELDO6` `0x3f = 0x0c` (code 12, programmed 800 mV). Selector bytes
record programmed register values and do not measure analog voltages.
References are the [pinned board sources](sources.md) (`pmu_axp8191.c`,
`sunxi_i2c.c`, `ccu-sun60iw2-r.c`, `pinctrl-sun60iw2-r.c`, and the board DTS).

## Host USB supply remains unqualified under load

The [board manual V1.0](https://drive.google.com/file/d/1R1MC9erKTztd87GvJ_UFE132x6KgPATe/view)
(cached text `~/.cache/sunstoneos/sources/board-documents/manual-v1.0.txt`,
section 2.12) specifies a 5 V / 3 A supply and warns that computer USB power
can be unstable under load. Port 3-1 uses a 5 V / 3 A port with working USB
data (`first-board-independent-power-20261018/connection-5v3a.json`), while
port 3-3 remains powered from host USB. Available port current, cable voltage
drop, and input voltage under CPU, GPU, and NPU load are unmeasured. The boot
ROM's 300 mA USB descriptor value is a static declaration and provides no
supply-capacity guarantee.

## Board evidence still needed for power authority

- Measured `S_TWI0` SCL frequency for divisor `0x28` and bus capture confirming
  no second `S_TWI0` master across PSCI `CPU_ON`.
- Physical analog rail voltage and settling measurements during `DCDC3`,
  `DCDC4`, and `DCDC5` transitions.
- PCK600 transition durations and status traces for domains 1, 2, 4, 5, and 10.
- Confirmed schematic and physical supply source for `DE_SYS`, G2D, and
  deinterlacing.
