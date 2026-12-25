# Design: running the returning diagnostics on the native image built from bringup

Status is **historical**. The returning diagnostic overlays under `boot/a733` and their builder tools were removed in December 2026 because the OS runs each proved step at every boot. This document preserves the pinned image addresses, model contracts, and evidence pointers in [`docs/evidence/native-refreeze-1025.jsonl`](../evidence/native-refreeze-1025.jsonl). The archived qualification runbooks live in Git history under `docs/history/`.

## Pinned native image and symbol addresses

`tools/prepare-primary-publication-probe.py` pinned `a733-smp-supervised.elf` (SHA-256 `6fd7af86…`, build ID `b6d3e7dc…`) built from bringup with EL2 setup, active-priority zeroing, `SCTLR_EL1.nTWE`, `GICD_CTLR.RWP` waits ([multicore correctness](multicore-correctness-1025.md)), and `a733_el3_security_setup` ([`include/a733_el3_security.h`](../../include/a733_el3_security.h)), replacing the earlier 2026-10-18 image (`762237cd…`). Builders verified these exact pins.

| Pin | Value |
| --- | --- |
| First EL1 interrupt-interface write (`MSR ICC_CTLR_EL1, XZR`) | `a733_cached_enter_el1+0x194` |
| Expected EL1 `SCTLR` (`NATIVE_EL1_SCTLR`) | `0x30d51805` (entry already sets `nTWE`/`nTWI`) |
| `worker` / end of BSS (writable bound `0x41291000`) | `0x41001244` / `0x41290f00` |
| `a733_cached_el1_vectors` / workload completion patch | `0x4100a800` / `worker+0x6c` |

## Archived overlay and model behavior

- **EL3 security setup.** Because returning overlays released secondaries directly without reaching `a733_smp_boot`, the pre-scheduler overlay called native `a733_el3_security_setup` after releasing all seven secondaries and before CPU0 entered EL1. Models required all 31 security writes once from CPU0 at EL3.
- **Native entry modeling.** Instruction models tracked sealed EL1 table hashing/cleaning before MMU enable, Secure priority mask 255 at EL3, and EL0 idle `DSB; WFI` waits (which the tickless task-switch profile patched to `SVC #0x69` at `prvIdleTask+0x1c` and `prvPassiveIdleTask+0x10` so idle yielded without blocking forever).
- **Deadline diagnostics.** On a reason-1 return, host decoders checked `ELR_EL3` against `identity_park` to distinguish a timed-out completion barrier from an arbitrary hang.

Host-model runs at archive `22501205` passed all 15 profiles, 32 model runs, 4 CPU0 models, 15 host checks, the 8-core scheduler model, and 12 offline bundle bindings (record `native-refreeze-1025-el3-security`). Board refreeze runs were never executed before the returning overlays were retired.
