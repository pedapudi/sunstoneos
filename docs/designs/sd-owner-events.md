# SD owners wait for requests and controller completion

Status: implemented and host-tested. One native read-only workload passes with
interrupt completion, exact file verification and zero retired-loader wakes.
Open-device idle, storage writes and fault recovery remain unqualified. The
[owner evidence](../evidence/sd-owner-events.jsonl) defines the measured scope.
The intended readers are FreeRTOS driver developers familiar with the SD
platform and its retained-fault
contract in [the card reference](../sd-card.md).

The SD service owns all controller access. Its idle task waits indefinitely for
a request notification. A caller opening that service waits for an event-group
bit that the owner sets once the open's result is stored and never clears; a
task notification cannot end that wait, and a call made after the open returns
at once. The open itself is bounded by the owner's own deadlines, and a caller
waits at most `OS_SD_OPEN_BOUND_US` for it: 1,530 s in the OS image, which
selects 200 MHz SDR104, and 1,035 s without that option (`apps/os/sd_hw.h`). The
bound is the sum of every step's worst case, not a time an open takes; on 3-3
the open takes about 0.16 s. Its terms, with 1.032 ms for each owner pause:
the PMIC wait, 10,001 pauses (10.3 s); the interrupt mask, 100 pauses twice
(0.2 s); two identifications, 168.4 s each, which are almost all three tuning
sweeps of 54.5 s (SDR104 at 200 and 150 MHz, then SDR50; each sweep's longest
path is one CMD19 at each of 64 delays, twenty at each of 12, then twenty at
each of 64, with 11.03 ms for an attempt and a recovery of 26 such waits per
failed delay); the reopen's one-sector read, 1,182 s, which is eight attempts
with a re-identification after each of the first seven; and the close, 0.27 s.
The main task waits in its OS wait instead, which declares it blocked to the
service supervisor up to a
bound derived for the open and for each request kind, so a wait longer than its
progress window does not stop the watchdog's renewal ([the card
reference](../sd-card.md#2-layers-and-ownership)). A request wait uses
notification index 1, so application index zero remains available to the
application. Asynchronous loader requests notify the loader
when they finish; their poll callback blocks until that publication.

The read-only loader owns the controller directly. It uses the existing SMHC0
interrupt handler for completed DMA reads. INTID 193 is level high; the handler
accumulates masked status, acknowledges the same raw bits and notifies the
owner. This is the sequence of the pinned board kernel's `sunxi_mmc_irq`, as
cited in [the card reference](../sd-card.md#2-layers-and-ownership). The loader
rechecks completion after each notification. Its read deadline remains 500 ms.
A missing completion notification ends at that deadline and preserves the
platform's existing fault and descriptor ownership rules.

PMIC startup publishes a notification to the subscribing loader. Identification,
shared-provider requests, GIC register-write propagation, controller reset, FIFO
retirement and card busy use precise timer deadlines where the current driver
interface exposes no completion notification. Core-declared timer
holds retain their duration. Other register checks use 100-microsecond retry
deadlines, matching the core's initial busy-retry cadence and bounded by the
operation deadline. They never form a tight poll loop.
The platform stops its bounded core-step batch as soon as an interrupt or timer
hint appears. GIC propagation retains its existing 100 ms availability budget.
Each loader remains suspended after completion because the deadline facility
retains its registered task handle.

No periodic wake is required while either owner is idle. The host regression
observes zero idle wakes over one second and no completion wake before an
injected interrupt. Before the first storage call the owner stays asleep: the
host regression bounds its context switches across the first second, and a
50 ms timeout in that phase alone fails it. The PMIC startup wait has one timer
deadline and no 50 ms health polls. Host models establish software wait behavior; physical
evidence applies only to the recorded image, card input and conditions.

The read-only loader publishes the existing storage statistics interface after
its close proof. The statistics include completed waits, sleep duration, owner
placement, interrupt entries and interrupt waits that expire. Time after the
loader retires counts as asleep. Reading this record performs no device access.

The short region diagnostic uses the existing 40-second session bound with the normal
application source. It returns the normal success tag after the file passes its
digest check, the memory and task-switch measurements finish, and the retired
loader completes a one-second idle observation. Two storage-statistics snapshots
occupy reserved bytes of its existing 512-byte result. The diagnostic decoder
checks both snapshots and the interrupt totals. The public application ABI and
runner capture geometry are unchanged.

`checks/event-sd.py` exercises the production waits and retirement statistics
with FreeRTOS and the precise deadline facility. `checks/event-sd-app.py` checks
the application control flow, native result layout and decoder with modeled
storage and memory effects. These checks establish no physical qualification.
