# CPU clock failure breadcrumbs

Every SunstoneOS image runs until a stop request or a fault ends it. This file
remains at `apps/os/NORMAL-RETURN.md` because committed evidence records link
to this path, and it documents the Real-Time Clock (RTC) failure breadcrumbs
that `apps/os/cpu.c` writes when a CPU clock or voltage transition fails.

An RTC breadcrumb is a 32-bit word stored in the always-on RTC register bank
(`0x07090100..0x0709011c`). Unlike DRAM, those words survive a watchdog reset,
so the host runner can read them after the board returns to the USB loader. The
CPU clock driver's observer writes its failure record through the quiesce fault
recorder (`os_quiesce_record`), which issues the breadcrumb Supervisor Call
(`SVC #0x5c0e`) without writing any voltage or clock hardware registers.

## Retained driver record (`cpu_retained`)

Before the CPU clock driver retains either shared manager (the clock registry
or the Power Management Integrated Circuit (PMIC) rail ledger),
`a733_cpu_clock_retained_note` in `apps/os/cpu.c` records the first failing
statement under breadcrumb group `cpu_retained` (`0x8`). Later owner refusals
leave this first record intact.

The auxiliary field sits in bits 16–30 of the RTC `ESR` word (shifted left by
16 above the group and source line). Its bit layout is below.

| Auxiliary bits | Meaning |
| --- | --- |
| 0–3 | Driver state (`c->state`) |
| 4–5 | Clock domain (`c->cluster`, naming CPU-L, CPU-B, or DSU) |
| 6–7 | Transition origin (`c->thermal`) |
| 8–9 | Owner phase (`START`, `INSPECT`, `REQUEST`, or `FOLLOW`) |
| 10–11 | Request cursor (`owner.cluster`) |
| 12–14 | Prior stored driver result (`c->result`) |

A prior stored result of `COMPLETE` means the previous transition finished
successfully while the active transition failed.

The value word is stored in the RTC `FAR` register. Bits 0–7 hold the provider
status (`0xff` for a local check inside the driver) and bits 8–18 hold the
target frequency in MHz. Bits 19–31 hold 13 status flags in ascending bit order.

| Value bit | Flag |
| --- | --- |
| 19 | Inspection-only request (`inspect_only`) |
| 20 | Stop requested (`os_stop_requested()`) |
| 21 | System counter uninitialized |
| 22 | Shared clock registry failed |
| 23 | Rail ledger fault |
| 24 | PMIC provider fault |
| 25 | Active clock lease held |
| 26 | Active rail lease held |
| 27 | Active PMIC request pending |
| 28 | Request deadline expired |
| 29 | State timer expired |
| 30 | Consumer parked on the oscillator |
| 31 | Critical thermal state active |

## Phase-Locked Loop mismatch record (`cpu_pll`)

When a Phase-Locked Loop (PLL) control register fails verification,
`a733_cpu_clock_pll_mismatch_note` records breadcrumb group `cpu_pll` (`0x9`).
It runs before the generic `cpu_retained` record and survives later owner
refusals.

The value word (`FAR`) holds the unmodified 32-bit PLL control register word
read from hardware. The auxiliary field (`ESR` bits 16–30) holds the expected
multiplier `N` in bits 0–7, the domain in bits 8–9, the driver state in bits
10–13, and the closing flag (`os_stop_requested()`) in bit 14.
[docs/cpu-clock.md](../../docs/cpu-clock.md) describes the clock hardware and
the mismatch this record captures.
