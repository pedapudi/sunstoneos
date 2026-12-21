---
name: sunstone-a733-board
description: Prepare and coordinate SunstoneOS physical tests on Orange Pi Zero 3W A733 boards, including FEL access, RAM-only boot, per-board evidence and failure recovery. Use for board operations or offline preparation of a board-test proposal.
---

# Run one observable A733 experiment through the current queue

Read [AGENTS.md](../../../AGENTS.md), the affected
[subsystem status](../../../docs/handoff.md) and the
[board runner](../../../docs/board-runner.md). This is the A733-based Zero 3W;
H618/H616 Zero 3 procedures are not interchangeable. Board population, memory
capacity and attached peripherals require evidence for the selected board.

## Use the maintained build and submission path

Use `tools/configure.py`, the configured build target and
`tools/board.py submit --wait`. The runner builds the bench volume from the
`--input NAME=PATH` files; the queue freezes the image and its inputs and runs
preflight before admission. Follow the
[host build rules](../../../AGENTS.md#host-builds-and-ssd-writes).
If only the input changes, verify the image hash and submit the same image.
Use the queue's frozen copies and cite its run ID and capture paths. Avoid
copying the entire run into each worker's directory. Keep required backups,
raw evidence and failure records intact.
Add a missing option to these tools rather than creating another configure,
packaging or submission script. Use the configured host virtualenv.

Workers prepare and submit images without opening USB. The coordinator owns
physical runs. `board.py` holds the selected port lock and rechecks its identity
through device operations. Different ports have independent queues and locks;
unrelated application boards are outside this ownership.

State the device operation, known baseline image and input, one changed variable,
source-backed prediction and expected result. Supply the reference required by
`submit`; keep hardware sequences in the component's maintained documentation.
The [reference index](../../../docs/reference-index.md) routes to cached sources.
A passing host check or a new diagnostic profile is not physical qualification.

## Let the runner own preparation and recovery

The current runner resets into fresh FEL and initializes DRAM for each run.
Do not build manual warm-return chains or issue separate preparation commands
around it. Default development mode retires its private DRAM without promising
old contents. Use `--preserve-dram` only for the preservation claims and
predecessors described in the runner documentation.

Returning images use host-armed WDT0 and
[RTC breadcrumbs](../../../include/sunstone_crumb.h). Read progress with
`tools/a733-crumbs.py` through the runner's result. Native probes follow the
[probe contract](../../../docs/board-probe-contract.md); `board.py check` checks
an image offline. A failed run must identify the last observed stage rather than
only report a timeout. Watchdog reset and normal software return are distinct
results; neither by itself establishes device retirement.

A visible FEL descriptor does not prove ROM commands work. Respect the
failed-instance records in `tools/usb-access.py`, current permissions and the
queue's paused state. Live node numbers belong in results, not reusable skills.
Preserve both microSD cards under [goal section 4](../../../docs/goal.md).
Neither current board has populated eMMC or UFS.

## Protect the transport and accessible register boundaries

Read-only MMIO can stall a processor when its block lacks power, clock or reset
release. Establish access before reading device registers; an exception handler
or host timeout cannot recover a stalled bus. Also check read semantics: reads
can acknowledge interrupts or clear status.

ROM owns the USB controller during FEL communication. Reading its endpoint or
interrupt registers can disrupt result capture. Start with documented accessible
clock/reset status. `sunxi-fel readl` executes a helper at `0x71000`; preserve its
scratch through the existing reader rather than invoking it around the runner.
Direct FEL reads of ROM are not equivalent to that helper.

After a return, SRAM belongs to the new ROM. Never restore old bytes over its
live stack or scratch. The runner owns its separate SRAM and DRAM rules. The
normal RVBAR `0x20`/`RMR_EL3=2` path enters FEL directly; it does not imply the
same boot-input requirements as a watchdog or full reset. Trace the selected
image's actual reset path before imposing wiring requirements.

## Finish or stop host ownership explicitly

On the first transfer failure or disappearance, stop communication with that
instance. Never loop retries or reset another board to repeat an unchanged
failure. The result records the failure and recovery state.

Use `board.py stop PORT --reason TEXT` to pause a port and retire verified host
workers and helpers. It releases host ownership while preserving unresolved
hardware state. Unknown or stale process identity is a refusal, not authority to
kill another process. A stopped host job does not prove DMA completion, restored
rails or a recovered board. Follow the runner's recovery procedure before reuse.

Record each prediction and result with `tools/evidence.py` under
[the evidence rules](../../../docs/evidence.md). Update subsystem status only
when its supported behavior changes. Missing camera, display, microphone or
other accessories block their physical qualification; continue independent work.
