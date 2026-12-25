# Design: retained per-core fault records and watchdog reboot on faults

**Status.** Implemented and host-tested
([evidence/cpu-fault-reset.jsonl](../evidence/cpu-fault-reset.jsonl)). Board
qualification of watchdog expiry, slot retention across reset and live fault
registers remains open. User-facing behavior is documented in
[fault-capture.md](../fault-capture.md) and [reset.md](../reset.md). Section
numbers below refer to [performance-architecture.md](../performance-architecture.md).

## Architecture and data flow

When `SUNSTONE_A733_FAULT_PAGE` is enabled (set by
`cmake/sunstone-os-core.cmake` for OS images), every core park at EL3 stops
watchdog renewal and every validated EL1 exception or deliberate exit leaves a
128-byte record that the next boot exposes over USB0. Images without this flag
assemble byte-identical `continue.S`, `continue.c` and `tasks.c` objects.

1. **Vector marker (`apps/os/continue.S`).** Cold and runtime EL1 fault vectors
   set `x2 = 0x100 | slot` (`0` EL1t, `4` EL1h, `8` EL0t) before issuing `SMC`
   through `a733_cached_cold_fault`. Deliberate exits (`a733_cached_smc`,
   `a733_cached_el1_fault`) clear `x2 = 0`, separating vector faults from exits.
2. **Stop renewal (`a733_cached_el3_fault`).** Six instructions after decoding
   `MPIDR_EL1` (and before validation checks), every EL3 entry stores `1` to
   `a733_fault_pending[core]` (byte 0 on invalid MPIDR) followed by `DSB SY`.
3. **Slot capture ([platform/a733/fault.S](../../platform/a733/fault.S),
   [include/a733_fault.h](../../include/a733_fault.h)).** For validated EL1
   SMCs, the stackless leaf `a733_fault_capture` writes open marker `A733FLT0`,
   kind, status, detail, vector slot, `CNTPCT_EL0`, epoch, CRC32C and closing
   magic `A733FLT1` to the core's 128-byte slot at `0x42001000 + core * 128`.
   Vector faults also capture `ESR_EL1`, `ELR_EL1`, `FAR_EL1`, `SPSR_EL1`,
   `pxCurrentTCBs[core]` and up to 16 bytes of task name (only if the TCB
   pointer is 8-byte aligned and the name lies inside `0x41200000`–`0x42000000`).
4. **Supervisor refusal (`apps/os/services.c`, `apps/os/main.c`).** Every 20 ms
   `board_resident_renew()` executes one relaxed 64-bit load of
   `a733_fault_pending`. Any nonzero byte (or expired service window) refuses
   WDT0 renewal, revokes Type-C and calls `a733_smp_exit_privileged(5, detail)`.
5. **Reboot path.** On a fault or refused renewal, `a733_smp_stop()` detaches
   USB0 and halts in `WFE` without writing any watchdog register, so the
   pre-armed WDT0 expires and resets the board into a cold boot (preserving the
   single-writer WDT0 contract of [boot-slots.md](../boot-slots.md)). By
   contrast, an explicit OS stop (`OS_STOP_STATUS` for `reboot`, `reboot usb`
   or critical thermal shutdown) calls `resident_reset()` in `apps/os/boot.c`.
6. **Boot rotation ([platform/a733/fault.c](../../platform/a733/fault.c)).** On
   the next boot, `a733_fault_boot()` runs once on core 0 at EL3 with the MMU
   off before `a733_cached_prepare()` publishes image RAM. It copies the
   stage-2 loader's saved previous resident result (from `0x47008200` words
   24–39 when magic and status 6 match) and each CRC-valid slot into
   `a733_fault_previous` in EL1 `.bss`, then clears all eight slots.
7. **Host readback (`apps/os/usb0.c`, [tools/fault-report.py](../../tools/fault-report.py)).**
   USB0 operation 5 returns the 1,160-byte `a733_fault_previous` buffer (8-byte
   header, 128-byte result, eight 128-byte slots), decoded by
   `tools/fault-decode.py` ([cpu-leftovers.md](cpu-leftovers.md)).

Single-core FEL images format the same record on the stack into one log line
via `a733_fault_line()` in `platform/a733/platform.c` and do not touch the
slots.

## Memory, barriers and synchronization

- **Slots (`0x42001000`–`0x42001400`).** Placed inside the 16 KiB `.result`
  reservation (`apps/os/link.ld`) with no EL1 mapping. EL3 accesses them as
  Secure Device memory using aligned 64-bit loads and stores (`fault.S` and
  `volatile uint64_t` loops in `fault.c` compiled with `-mstrict-align`, no
  `memset`/`memcpy`/`DC ZVA`).
- **Pending word and report buffer.** Both live in aligned EL1 `.bss`.
  `a733_cached_prepare()` publishes `a733_fault_previous` to EL1 with image
  RAM. At runtime EL3 accesses `a733_fault_pending` and task names through its
  coherent Non-secure write-back alias.
- **Barriers.** `DSB SY` after storing the pending byte, `DMB OSHST` before
  writing `A733FLT1` and `DSB SY` before parking in `WFE`. The supervisor
  reader uses one relaxed 64-bit load per 20 ms pass with no lock or barrier.

## Qualified figures

All figures come from host checks (`checks/fault-capture.py`,
`checks/reset-latency.py`, `checks/usb0-service-burst.py`).

| Figure | Budget | Result | Evidence |
| --- | --- | --- | --- |
| Modeled parks that end in a reboot | every park on 8 cores | 8,000 of 8,000 | `cpu-fault-reset.jsonl`: `cpu-fault-reset-host-budgets` |
| Park to watchdog expiry | 4.02 s | at most 3.999 s | same |
| MPIDR decode to pending store, capture leaf | 6 and 250 instructions | 6 and 85 | same |
| Supervisor renewal pass | 1 load, no barrier | 52 instructions, 1 plain `ldr` | same |
| USB0 report exchange | 1 tick | 1,160 bytes in 1 tick | same |
| Boot rotation bytes read | 1,152 | 1,248–1,384 (valid slots read twice once per boot) | same |
| `.text` and `.bss` growth | +1 KiB and +1,168 B | +1,024 B and +1,280 B | same |

## Limitations and open work

Every park is section 1.8 class 3, meaning the core holds its locks, buffers
and DMA jobs until WDT0 expires (at most 4.02 s). A stalled supervisor, bus
hang, EL3-origin exception or failed validation stops renewal without writing a
slot, leaving an unexplained reset. No retained reset-cause register separates a
cold boot from a watchdog reset ([watchdog-reset-evidence.md](../watchdog-reset-evidence.md)).
Arm DDI 0487 (SMC preserving `x2` and EL1 fault registers, single-copy
atomicity of byte stores) is unpinned.

Four board runs remain open under record `cpu-fault-reset-board-retention`.

1. Confirm WDT0 expiry during resident operation reboots into a cold boot.
2. Confirm fault slots at `0x42001000` survive WDT0 reset and `boot0` DRAM
   initialization with valid CRCs.
3. Trigger an unmapped load on one Cortex-A55 core and one Cortex-A76 core and
   verify `ESR_EL1`, `ELR_EL1` and `FAR_EL1`.
4. Read the previous-boot report over USB0 operation 5 after reboot.
