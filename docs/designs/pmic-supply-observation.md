# Preserve uncertain supply observations before electrical admission

**Status.** The conservative decoder is implemented and host-tested (`checks/pmic-supply-decode.py`). The standalone observation diagnostic (`apps/power-supply-observe`) was removed on 2026-12-13 without a board run, so per-board observation of `BLDO5` and the companion rails remains **open**.

Because pinned U-Boot and Linux tables conflict on `DCDC8` and `DCDC9` selectors 88 through 127 ([pmic-reference-reconciliation.md](pmic-reference-reconciliation.md)), `a733_pmic_decode()` leaves those selectors undecoded (`decoded = 0`, `programmed_uv = 0`) while keeping full raw bytes and enable state at zero extra MMIO, lock, barrier, or allocation cost. Consumers requiring a decoded voltage must refuse undecoded codes.

## Per-board observation scope

An observation through the shared [runtime PMIC provider](../pmic-runtime.md) reads six rails sequentially under one stable rail lease without writing any PMIC register.

- **Rails read.** `DCDC1`, `DCDC8`, `DCDC9`, `BLDO5` (selector register `0x2e`, absent from the earlier second-board capture), `CLDO1`, and `CLDO3`.
- **Execution contract.** One six-byte snapshot is outstanding at a time under a 1.5 s client deadline (within a 2 s returning-monitor budget). Every request is reaped before releasing the client rail lease. A failed transfer faults the provider and records stage, phase, and bus status without reset or retry.
- **What readbacks prove.** Readbacks confirm programmed PMIC bytes and reference agreement alone. Electrical supply admission still requires an authoritative transfer function for the fitted PMIC and verified board wiring.

## Validation and open work

- **Host evidence.** Host runs verifying raw byte preservation, disputed and reserved selectors, disabled outputs, request reap, retained faults, and shared decoder linkage across OS builds are recorded in [pmic-supply-observation.jsonl](../evidence/pmic-supply-observation.jsonl) (`tools/evidence.py table pmic-supply-observation`).
- **Open board observation.** Capture the six read-only rail snapshots per board through an OS application or approved probe using the shared PMIC provider. Any future voltage or power-domain write requires its own reviewed design.
