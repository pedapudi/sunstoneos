# Returning DCDC2 observation

`npu-supply.c` reads one snapshot of the DCDC2 power rail from the Power Management Integrated Circuit (PMIC) through the returning PMIC provider, reaps the request, parks the provider, and returns to the host for classification. Unexpected programmed values (a disabled rail, different voltage, or undecodable selector) still return status 0 once the read succeeds cleanly.

The image initializes the returning PMIC bundle through `bb_power_snapshot_init` without a power-domain row. The service therefore skips automatic DCDC2 and DCDC4 verification and performs no Power Policy Unit (PPU) accesses, voltage writes, clock writes, or access-cost measurements.

After the provider reports ready, the client waits at least 5,160 µs (`A733_POWER_SUPPLY_SETTLE_US`), acquires a shared DCDC2 rail token, submits one snapshot request, waits for `A733_PMIC_COMPLETE`, reaps the request, and calls `bb_power_park()`. Parking requires an idle service, no active PMIC transfer or request, no failed or retained provider state, and both provider mutexes free. The client then prints the raw and decoded snapshot lines, prints the completion line, and exits with status 0.

All waits share a 1.5 s session deadline (`BB_POWER_SESSION_US`) inside the returning monitor's 2 s limit. Transport, provider, timeout, or park failures exit non-zero and must retain the failed session under the host recovery rules. The rail token and provider ownership remain active until the returning image exits, with no voltage register modified.

## Required physical admission

Before running the probe, confirm that pins PL0 and PL1 use function 2, pull 1, and drive 1, matching `bb_power_snapshot_init`. Pin configuration alone does not prove exclusive ownership. The platform must separately establish exclusive authority over PL0, PL1, the always-on Two-Wire Interface (`S_TWI0`), and its `APBS0`/`APBS1` clock route, excluding legacy, secure, remote-core, interrupt, DMA, and autonomous PMU users for the probe's lifetime. The pin-acquire sequence temporarily disables and restores the mux under this exclusive ownership.

Before allowing memory-mapped I/O (MMIO) to `S_TWI0`, verify four registers from the always-on clock controller (`R_CCU`) and pin controller through the protected configuration-read transport in the same powered lifetime.

| Address | Required state |
| --- | --- |
| `0x0701019c` | `S_TWI0` gate and reset open (`(word & 0x10001) == 0x10001`). |
| `0x0701000c` | `APBS0` masked by `0x0700001f` has clock source bits 26:24 equal to 0 or 4. Retain divider bits 4:0. |
| `0x07010010` | `APBS1` masked by `0x0700001f` equals 0 or `0x04000000`. |
| `0x07025210` | PL interrupt enable bits 1:0 are clear. |

No gate or route register is written. Checking the gate beforehand is required because the provider's `route()` reads the TWI clock divider before `baseline()` verifies gate and reset state. The provider also checks the route, inherited divisor, idle bus, interrupt state, and disabled autonomous engines. Bind the returning monitor's DDR, cache-off, platform-survey, and warm-return prerequisites separately. The probe has no NPU Phase-Locked Loop (PLL) dependency and accesses no NPU registers.

## Host classification

Require a validated normal return with status 0 and the line `COMPLETE DCDC2 snapshot: reaped and provider parked`, and preserve the raw and decoded lines. An NPU-compatible 800 mV programmed supply satisfies these predicates.

- `page_before == 0`, `chip == 3`, `revision == 0`, and `page_after == 0`.
- Enable bit 1 is set and `(selector & 0x7f) == 0x1e`.
- Decoded fields report `enabled == 1`, `decoded == 1`, and `programmed_uv == 800000`.

Unmasked bits in the enable byte and selector bit 7 may vary. An unexpected value blocks NPU supply admission without authorizing a corrective write. This observation establishes programmed configuration only. Physical rail voltage and analogue settling remain unmeasured, and exclusive ownership over supply writers must continue until any later NPU admission.

The snapshot sequence and decoder live in [`drivers/power/a733_pmic.c`](../../drivers/power/a733_pmic.c). The supply predicate and settle budget live in [`drivers/power/a733_power_domains.c`](../../drivers/power/a733_power_domains.c) and [`include/a733_power_domains.h`](../../include/a733_power_domains.h). Provider limits remain documented in [PMIC access](../../docs/designs/pmic-access.md).
