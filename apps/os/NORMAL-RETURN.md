# Retired: recorded CPU recognition with ROM return

This page described the returning lifetime's recorded recognition run of 2026-10-29 and its approval procedure, removed with the session on 2026-12-13. Evidence records cite it by this path. The record is [docs/history/cpu-recognition-return-20261029.md](../../docs/history/cpu-recognition-return-20261029.md). The breadcrumb formats that `apps/os/cpu.c` writes are current and stay here.

## CPU clock failure breadcrumbs

Before the driver retains either shared manager, its optional observer records
the first fault statement as breadcrumb group `cpu_retained`. Later owner
refusals preserve that record. The auxiliary word contains state in bits 0–3,
domain in 4–5, transition origin in 6–7, owner phase in 8–9, request cursor in
10–11 and the prior stored driver result in 12–14. A prior COMPLETE describes
the preceding stored result, not completion of the active transition.

The value contains provider status in bits 0–7 (`0xff` for a local check),
and target MHz in 8–18. Bits 19–31 contain flags. In order, these are
inspection, closing, counter failure,
clock-manager failure, rail-ledger failure, PMIC failure, clock lease, rail
lease, PMIC request, expired request deadline, expired state timer, parked
consumer and critical thermal state. The observer performs no device writes
except the existing breadcrumb SVC and starts no voltage or clock operation.

A raw mismatch record uses group `cpu_pll`: the value is the unmodified PLL
control word; auxiliary bits 0–7 hold expected N, 8–9 domain, 10–13 driver
state and 14 closing. It precedes the generic retained record and survives
subsequent owner refusals. [docs/cpu-clock.md](../../docs/cpu-clock.md) describes the failure it found.
