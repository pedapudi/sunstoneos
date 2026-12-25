# Design for one power-domain owner and one PMIC service task

Status is implemented and host-tested across PCK600 domains 0, 1, 2, 3, 4, 5,
and 10 and the OS PMIC service task, with read-only board qualification for
PMIC snapshot step times (bundle 6). Transition timing and recovery across all
domains remain open on hardware. Operational details and the row API live in
[docs/power-domains.md](../power-domains.md). The rail ledger and state word
live in [power-authority.md](power-authority.md). Section numbers cite
[docs/performance-architecture.md](../performance-architecture.md). Evidence
records live in [docs/evidence/power-domains.jsonl](../evidence/power-domains.jsonl)
(`tools/evidence.py table power-domains`).

## Memory placement, concurrency, and synchronization

Owner state (`struct a733_power_domains`) and consumer rows live in static
kernel `.bss` (Normal write-back memory), so no DMA cache maintenance applies.
[a733_power_domains_native.c](../../drivers/power/a733_power_domains_native.c)
checks outer-shareable Device-nGnRnE mappings once during init before the
scheduler starts for all seven PPU blocks plus CCU and R_CCU.

- **Single writer per field.** A consumer writes only its row's `request` word.
  The service task writes domain state, row `state`, and supply verified bits,
  and is the sole writer of owned PCK600 blocks, avoiding an owner lock.
- **Lock-free consumer polls.** Consumers read `a733_power_domain_state` with
  one acquire load (12 instructions, zero exclusive accesses). `a733_pmic_live`
  similarly takes no lock.
- **No PPU clock lease in the owner.** The owner reads `R_CCU+0x1ac` bit 0 at
  every admission and transition while consumers hold stable PCK leases in the
  GPU resource manager.
- **Preemptible service task.** The OS `board-pmic` task runs on core 0 below
  USB0 (`apps/os/main.c`) and uses no critical sections or scheduler
  suspension. The PMIC try-lock is held only inside a single `a733_pmic_poll`,
  never across a counter spin.

## Register sequences and failure classes

Delay-row values (`+0x170`, `+0x174`, `+0xc00`, `+0xc04`, `+0xc10`), ON/OFF
policy commands, and master-gate masks follow pinned `pck600_domains.c`,
`ccu-sun60iw2.c`, `ccu-sun60iw2-r.c`, `pvr_power.c`, and
`vip_drv_device_platform.c` (tabulated in record
`power-domains-register-sequences`). Offsets `0xc00`–`0xc10` are absent from
the Arm PCK-600 TRM and require board readback evidence. Writes complete with
`DSB SY` (section 1.2) so the 50 µs spin and 10 ms deadline begin once the
command reaches the PPU.

Failure handling follows section 1.8. Consumer authorization refusals,
unverified supplies, wrong tokens, failed gate checks, and incoherent adoption
are Class 1 (refused before any hardware write with nothing retained, while
incoherent adoption marks the domain `FAILED` so later rows are refused). A delay readback
mismatch, unexpected status, or 10 ms timeout is Class 3 (domain fault bit set,
counted rows and rail pins retained).

## Accelerator lifecycle assessment

Primary-source anchors and limits live in record
`power-domains-accelerator-assessment`. PCK600 status alone cannot prove that
an accelerator has drained memory transactions, and the Arm PCK-600 TRM defines
no A733 isolation register.

- **GPU (domain 5).** Healthy shutdown closes admission, verifies fresh
  firmware idle/OFF handshakes, retires queues, checks BIF/MMU/cache/wrapper
  idle, writes CORE6 (`0x07066000`) policy zero, asserts external reset, closes
  local gates, and requests domain 5 OFF. Reopen requests domain 5 ON with gates
  closed and reset asserted.
- **NPU (domain 4).** Orderly CLOSE drains accepted jobs, stops interrupts,
  closes local gates, and asserts local resets while retaining domain 4, SRAM
  reset state, `PLL_NPU`, and leases. Shared SRAM (`0x00074000`–`0x000f3fff`)
  requires NPU power while active, and `vip_drv_device_platform.c` does not
  specify when `pm_runtime_put()` completes OFF, so domain 4 OFF stays refused.

## Qualified figures

| Metric | Value | Evidence |
| --- | --- | --- |
| Snapshot step on board (base vs access changes) | 917 µs (146%) vs 779–796 µs (124–126% of 630 µs wire) | `power-domains-bb6-service-steps`, [pmic-access.jsonl](../evidence/pmic-access.jsonl) |
| Provisional acceptance bound | Median at most 1,268 permille of measured wire time, first step +40 µs | `pmic-access-bound-selection` |
| Host model at 200 ns/access, 400 kHz | Snapshot 687 µs, selector write 885 µs (1 step each) | `power-domains-merge-base-comparison` |
| PMIC transactions per row request | 0 (12 per boot for verification) | `power-domains-merge-base-comparison` |
| Row-state read | 12 instructions, 1 acquire load | `power-domains-merge-base-comparison` |
| Register accesses per domain-5 ON | 14 PPU accesses + 5 domain-level reads | `power-domains-merge-base-comparison` |
| Slow acknowledgement timeout | `FAILED` at 10,092 µs after command | `power-domains-merge-base-comparison` |

Reaching 110% of wire time (693 µs) requires fewer serial accesses than
per-phase polling permits. See [pmic-access.md](pmic-access.md).

## Deferred items and open work

Deferred from this owner are `CLDO2`/`CLDO5` verification (checked by display
and storage consumers directly), power-off of multi-master domains 0–4 and 10,
and the S_TWI0 packet engine or interrupt-driven phases (INTID 235 is
unqualified).

Open work tracked in record `power-domains-board-evidence-required` includes
measuring PCK600 transition durations and back-to-back status traces for
domains 1, 2, 4, and 5 to size `A733_POWER_PCK_SPIN_US`, recording `+0xc00`–`+0xc10`
readbacks, qualifying DCDC3 selector-write step duration and S_TWI0 INTID 235
delivery, moving deinterlace onto a domain-1 row, and qualifying complete GPU
OFF/ON recovery and any future NPU OFF/ON SRAM-exclusion protocol.
