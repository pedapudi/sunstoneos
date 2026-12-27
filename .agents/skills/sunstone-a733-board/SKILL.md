---
name: sunstone-a733-board
description: Prepare and coordinate SunstoneOS physical tests on Orange Pi Zero 3W A733 boards, including FEL access, RAM-only boot, per-board evidence and failure recovery. Use for board operations or offline preparation of a board-test proposal.
---

# Run observable A733 experiments through the queue

Read [AGENTS.md](../../../AGENTS.md), the affected
[subsystem status](../../../docs/handoff.md) and the
[board runner](../../../docs/board-runner.md). This is the A733-based Zero 3W.
H618/H616 Zero 3 procedures are not interchangeable. Board population, memory
capacity and attached peripherals require evidence for the selected board.

## Use the maintained build and submission path

Follow the [host build rules](../../../AGENTS.md#host-builds-and-ssd-writes)
and [hardware access rules](../../../AGENTS.md#hardware-access).
The coordinator controls physical runs. Workers can check and submit approved
jobs through the queue. Only the runner opens USB. It verifies the target
and holds the selected port's lock. Different ports have independent queues
and locks. Leave unrelated boards alone.

Check changed packages with `tools/board.py check` before `submit`.
Use `--no-wait` to continue independent work or `--wait` for the summary. The queue
freezes the image and its `--input NAME=PATH` files. The runner builds the
bench volume from those inputs. Cite the run ID and capture paths. Keep
required backups, raw evidence and failure records intact.

Compare changed hardware sequences with the [pinned references](../../../docs/reference-index.md).
Reuse valid comparisons with `--reference PATH#ANCHOR`. Predict a result in
`--hypothesis`. Isolate the variable against a known image and input for
diagnosis. Use combined workloads for integration.

## Let the runner own preparation and recovery

Let the runner reset into fresh FEL and initialize DRAM for each run.
Do not chain warm returns or issue separate preparation commands.

- **OS bench runs.** The runner halts the OS to read results over USB0, then
  sends `reboot usb` to reset into FEL. The reset loses DRAM, so the runner
  refuses `--preserve-dram`. In the [RTC records](../../../include/sunstone_crumb.h),
  EL3 writes `LAST` at entry and again on stop. Check `FAULT` for the first
  failure. The OS omits EL1 progress writes.
- **Standalone probes.** Follow the [probe contract](../../../docs/board-probe-contract.md).
  Probes record progress in RTC. Normal return disarms WDT0 and enters FEL
  directly via RVBAR `0x20` and `RMR_EL3=2`. Check boot inputs separately
  for full resets. Use `--preserve-dram` for the cases in the
  [runner's DRAM rules](../../../docs/board-runner.md#choose-the-dram-mode).

On failure, report the last observation from the runner's capture and decoded
RTC records. Unexpected watchdog expiry fails the run. Before reuse, follow
[watchdog recovery](../../../docs/goal.md#preserve-recovery-and-storage) including DRAM initialization and
independent PMIC rail checks. Reaching FEL alone cannot prove device cleanup.

A visible FEL descriptor does not prove ROM commands work. Respect the
failed-instance records in `tools/usb-access.py`, current permissions and the
queue's paused state. Record live node numbers only in results.
Apply [storage rules](../../../docs/goal.md#preserve-recovery-and-storage) to the identified microSD card.
Permission to erase one card does not transfer to a replacement on that port.
Neither current board has populated eMMC or UFS. Do not probe either device.

## Protect the transport and accessible register boundaries

Read-only MMIO can stall a processor when its block lacks power, clock or reset
release. Establish access before reading device registers. An exception handler
or host timeout cannot recover a stalled bus. Check whether reads
acknowledge interrupts or clear status.

ROM owns the USB controller during FEL communication. Reading its endpoint or
interrupt registers can disrupt result capture. Start with documented accessible
clock/reset status. `sunxi-fel readl` executes a helper at `0x71000`. Preserve its
scratch through the existing reader rather than invoking it around the runner.
Direct FEL reads of ROM are not equivalent to that helper.

After a return, SRAM belongs to the new ROM. Never restore old bytes over its
live stack or scratch.

## Stop a failed run

Stop communication with the instance at the first transfer failure or
disappearance. Do not retry or reset another board to repeat the failure.

Only the coordinator may use `tools/board.py stop PORT --reason TEXT`.
It pauses the port and retires verified host workers and helpers. If an OS
is serving USB0, the runner then sends `reboot usb` and waits for FEL.
Leave unknown processes alone. Check the recorded board state and follow
the runner's recovery procedure before reuse. Host retirement alone says
nothing about DMA completion, rail restoration or board recovery.

Import each queued prediction and result with `tools/evidence.py` under
[the evidence rules](../../../docs/evidence.md). Update subsystem status only
when its supported behavior changes. Missing camera, display, microphone or
other accessories block their physical qualification. Continue independent work.
