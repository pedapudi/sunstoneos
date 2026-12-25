# One service owns PCK600 domains 0, 1, 2, 3, 4, 5, and 10

Status is implemented and host-modeled across all seven domains. Board runs on
port 3-3 cover PMIC snapshot step timing, read-only adoption of domains 1, 4,
and 5, video cold starts on domains 2 and 3, NPU startup on domain 4, GPU
power transitions on domain 5, and camera and display paths. Transition timing
characterization and fault-recovery qualification remain open.

The Allwinner A733 Power Control Kit 600 (PCK600) controller assigns one 4 KiB
register block per power domain at `0x07060000 + 0x1000 × domain`. Each block
exposes a power policy word (`+0x0`, bits 3:0 request `0` for OFF or `8` for
ON), a status word (`+0x8`), and five delay registers (`+0x170`, `+0x174`,
`+0xc00`, `+0xc04`, `+0xc10`).
[a733_power_domains.c](../drivers/power/a733_power_domains.c)
([a733_power_domains.h](../include/a733_power_domains.h)) is the sole writer of
all seven OS-managed domains and runs every Power Management Integrated Circuit
(PMIC) transaction through one service task. The design rationale and lifecycle
analysis live in [docs/designs/power-domains.md](designs/power-domains.md).

## Owned domains and consumer rows

| Domain | Block | Supply | Master gates checked by owner | OFF supported |
| --- | --- | --- | --- | --- |
| 0 | VI (CSI and ISP) | DCDC2 (VDD-SYS) | None (consumer manages critical gates) | No |
| 1 | DE_SYS (display engine and G2D) | DCDC2 | CCU `0x5c0` bit 5, `0x5e0` bit 11 | No |
| 2 | VE_DEC (video decoder) | DCDC2 (VDD-VE) | None (consumer manages critical gates) | No |
| 3 | VE_ENC (video encoder) | DCDC2 (VDD-VE) | None (consumer manages critical gates) | No |
| 4 | NPU | DCDC2 | CCU `0x5c0` bit 6, `0x5e0` bit 18 | No |
| 5 | GPU_TOP | DCDC4 | CCU `0x5c0` bit 7, `0x5e0` bit 16 (when ON) | Yes |
| 10 | VO1 (HDMI, eDP, TCON TV) | DCDC2 (VDD-SYS) | None (consumer manages critical gates) | No |

Each consumer allocates one static `struct a733_power_domain_row`
([a733_power_domain_row.h](../include/a733_power_domain_row.h)) and registers
it with `a733_power_domain_row_init` before the service starts, supplying its
domain ID, owner ID, and a pointer to its [rail ledger](rail-leases.md) token.
Before requesting ON, the consumer runs its own authorization checks, then
calls `a733_power_domain_request(row, 1)`, which stores the request with
release ordering and wakes the service task. The service publishes
`A733_POWER_ROW_ON`, `OFF`, `REFUSED`, or `FAILED` with release ordering. The
consumer reads the answer through `a733_power_domain_state(row)` in 12 AArch64
instructions with one acquire load and no lock. An optional `wake` callback on
the row notifies the consumer when its row or supply verification publishes.

Consumers that must inspect a domain before touching local resets or clocks
call `a733_power_domain_check(domains, domain, &state)`. That read-only check
verifies the PPU bus clock (`R_CCU+0x1ac` bit 0), any profile master gates, and
matching policy and status words (`0` or `8`), writing no register.

## Admission, transitions, and delay-row programming

When admitting an ON request, the service performs five checks in order.

1. Supply verification has completed (or, in settled-supply mode, the domain's
   own supply verified bit is set), and no provider, clock, ledger, or domain
   fault bit is set in the
   [power-authority state word](power.md#one-state-word-carries-power-readiness-and-revocation).
2. The row's rail token belongs to the row owner and covers the domain's supply.
3. `R_CCU+0x1ac` bit 0 is set and, for domains whose profile requires them
   before ON (domains 1 and 4), the CCU `0x5c0` and `0x5e0` master gates are
   open. Domain 5 checks those gates only when found ON because a TOP5 OFF on
   the board closes the GPU AHB master gate.
4. Policy and status bits 3:0 agree at `0` (OFF) or `8` (ON). The first
   admission adopts that state. Later admissions require it unchanged.
5. `a733_rail_pin` pins the consumer's rail token so it cannot be released
   while the row is counted.

Adopting an already-ON domain writes no PCK600 register. For an OFF-to-ON
transition, or before the first OFF of an adopted ON domain, the service writes
and reads back all five delay words (`+0x170 = 0x1f1f1f`, `+0x174 = 0x1f1f`,
`+0xc00 = 0x08080808`, `+0xc04 = 0x0808`, `+0xc10 = 8`, masking `+0xc10`
readback to its low 16 bits because bits 23:16 remain `0xff` after a domain
OFF). It then writes the policy word with `DSB SY` through
[a733_power_domains_native.c](../drivers/power/a733_power_domains_native.c)
(which verifies outer-shareable Device-nGnRnE mappings once at init) and polls
status because the `pck-600@7060000` device-tree node defines no interrupt.

Status polling spins for `A733_POWER_PCK_SPIN_US` (50 µs provisional), then
checks once per scheduler tick up to `A733_POWER_PCK_BOUND_US` (10 ms strict
deadline, checked before and after reading the target value). Calling
`a733_power_domains_measure_transitions` before the service starts switches to
back-to-back polling and records timestamps and status masks into
`struct a733_power_transition` (copied into each row before publishing an
answer) so board runs can size the 50 µs spin.

Only domain 5 supports OFF at reference count zero. After the GPU proves
quiescence, closes local gates, and asserts external reset, the owner checks
domain gates and coherence, transitions policy to `0`, waits for status `0`,
and calls `a733_rail_unpin`.

## Accelerator quiescence and domain 4

PCK600 status alone does not prove an accelerator has stopped DMA. The GPU
controller completes firmware idle and OFF handshakes, queue drain, and BIF,
MMU, cache, and CORE6 (`0x07066000`) shutdown before requesting domain 5 OFF.
Because GPU startup clears CORE6 `PWCR` (`+0x20`), CORE6 status zero occurs
without a hardware handshake and relies on the firmware stop proof.

The [NPU startup sequencer](npu-startup.md) calls `a733_power_domain_check` for
domain 4, configures `PLL_NPU` and local clocks and resets, requests ON on its
row, and waits 2,000 µs to settle. NPU local CLOSE retains domain 4 ON and
keeps its rail pin because shared SRAM (`0x00074000`–`0x000f3fff`) requires NPU
power while in use and no caller proves exclusion of all SRAM users. See
[designs/power-domains.md#accelerator-lifecycle-assessment](designs/power-domains.md#accelerator-lifecycle-assessment).

## Once-per-boot supply verification

When at least one row is registered, the service verifies `DCDC2` (enabled at
800 mV, selector 30) and `DCDC4` (enabled at 800 mV selector 30 or GPU 960 mV
selector `0x2e`) once per boot by taking a shared rail token and submitting two
PMIC snapshots (12 register transactions total). Verification starts
`A733_POWER_SUPPLY_SETTLE_US` (5,160 µs, matching the board device tree's
1,000 µs enable delay plus 1,040 mV ramp at 250 µV/µs) after the service's
first step, or immediately when `a733_power_domains_settled_supply()` is called
before the service starts. Verification has a 100 ms budget
(`A733_POWER_SUPPLY_BUDGET_US`) once the PMIC provider is READY and publishes
`A733_POWER_DCDC2_VERIFIED`, `A733_POWER_DCDC4_VERIFIED`, and
`A733_POWER_SUPPLY_DONE` in the state word, along with `verified_at` (DCDC2
timestamp) and the boot `dcdc4` snapshot for diagnostics. Images with no rows
skip verification and issue zero PMIC reads.

Because the GPU platform may raise `DCDC4` after boot, the
[GPU PMIC consumer](pmic-consumers.md) takes its own live snapshot and does not
reuse the boot `dcdc4` record.

## Service task and fault retention

In the integrated OS image ([apps/os/main.c](../apps/os/main.c)), the
`board-pmic` task runs on core 0 at `OS_PRIORITY_BOARD_PMIC` with
`tick_us = 1000000 / configTICK_RATE_HZ` and `idle_us = 500000` (500 ms idle
cap for the 1 s supervisor progress window). Each loop calls
`a733_power_service_step()` and blocks in `ulTaskNotifyTake(pdTRUE, ticks)`.
The step advances PMIC startup, queued PMIC transfers (spinning on the raw
counter up to `A733_POWER_PMIC_SPIN_US`, 1 ms, and 256 polls per step per
[pmic-access.md](designs/pmic-access.md)), supply verification, and pending
domain transitions. The owner code enters no critical section, scheduler lock,
or wait, so higher-priority tasks preempt it at any point.

| Failure | Row answer | State word and retention |
| --- | --- | --- |
| Unverified supply, fault bit set, wrong token, or failed gate read | `REFUSED` before any write | Nothing retained |
| Policy and status disagree at adoption | `REFUSED` (domain marked `FAILED`, no write) | Domain fault bit set (bits 11–17), later rows refused |
| Delay readback mismatch, unexpected status, or 10 ms deadline expiry | `FAILED` | Domain fault bit set, counted rows and rail pins retained |
| `a733_rail_unpin` fails after domain-5 OFF | `FAILED` | Row stays counted and pinned |
| Clock read failure or regression | Active transitions `FAILED`, later rows `REFUSED` | Service marked failed |

## Checks and board evidence

- `checks/power-domains-owner.py` builds and runs `checks/power-domains-pck.c`
  and `checks/power-domains-service.c` under sanitizers, verifies register
  traces against `checks/data/power-domains-traces.txt` and pinned
  `pck600_domains.c`, and runs 16 owner mutants.
- `checks/power-domains-tree.py` verifies one delay-row writer
  (`drivers/power/a733_power_domains.c`), zero delay allowlists, single-writer
  ownership of domains 1, 2, and 5, no blocking calls in the owner, and OS
  service wiring.
- `checks/accelerator-shared-owner.py` composes NPU startup, GPU power, rail
  ledger, clock registry, PMIC provider, and domain owner in single-threaded
  and three-thread AddressSanitizer and ThreadSanitizer runs.

Board measurements (bundle 6 snapshot steps of 779–784 µs median, 123.7–124.4%
of 630 µs wire time, provisional bound 1,268 permille plus 40 µs first step)
and open board measurements (PCK600 transition durations, `+0xc00`–`+0xc10`
readbacks, intermediate status traces, and S_TWI0 INTID 235 delivery) are
tracked in [docs/evidence/power-domains.jsonl](evidence/power-domains.jsonl)
(`tools/evidence.py table power-domains`).
