# Application completion waits for published events

Status is **implemented and host-tested**, with `apps/event-waits` board records in [`docs/evidence/other-owner-events.jsonl`](../evidence/other-owner-events.jsonl). Physical USB return, SDIO interrupt, and hardware idle-power qualification remain open.

## Application waits and `ss_wait_until`

The main task waits for GPU peer completion, USB diagnostic checkpoints, and USB application-buffer retirement using registered precise deadlines (`runtime/deadline.c`). Each waiter rechecks its predicate after registering its notification slot to close publish-vs-sleep races. GPU peers publish their release flag before notifying main, USB diagnostics notify on each new checkpoint, and the USB buffer broker publishes one retirement notification only after the final lease releases (transfer completion, controller halt, or application exit alone never retires a borrowed buffer).

`ss_wait_until(deadline_us)` accepts an absolute microsecond timestamp in the `ss_counter_ticks() / 24` epoch (`UINT64_MAX` waits indefinitely), so preemption before entering the wait cannot drift the deadline. Relative `ss_usb_wait` calls preserve their interval contract.

`checks/event-misc-application.py` runs production wait functions on the host FreeRTOS port, verifying zero spurious wakes during a 1-second idle window, wake on a 2-second event, mid-certification publication, and source-specific multi-task serial/GPIO wakes. `checks/app-usb-service.py` verifies single retirement publication after final lease release.

<a id="background-measurement-sleeps-use-their-declared-time"></a>

## Periodic TLBI and background-load timers

- **Periodic TLBI (`include/sunstone_tlbi.h`).** The optional Translation Lookaside Buffer Invalidation measurement task wakes on absolute microsecond deadlines so early notifications cannot trigger premature invalidations. Its control form (`SUNSTONE_TLBI_ISSUER=0`) preserves the exact cadence with zero invalidations. `checks/event-misc-tlbi.py` verifies blocking at 5 ms, two 10 ms periods by 21 ms, phase retention after a delayed alarm, and failure under a tick-polling mutation.
- **Background CPU load (`include/sunstone_bg_count.h`).** All 24 worker tasks register deadline slots for staggered starts and 1–6 ms sleeps (while retaining counter-bounded busy loops for synthetic CPU bursts). Stop publishes the stop flag before notifying each worker (using the runtime notification index on application-tagged tasks so application notifications stay intact), and the final worker publishes a stop acknowledgment before statistics are read. `checks/event-misc-background.py` verifies blocking, early stop cancellation, and failure under tick polling.

[`apps/event-waits`](../../apps/event-waits/README.md) runs both fixtures natively on hardware under the [vendor operating-point sequence](cpu-top-opp.md#the-driver-and-the-vendor-sequence), verifying clocks, two 600 ms phases, all 24 worker stops, and zero control invalidations ([evidence](../evidence/other-owner-events.jsonl)).

## USB return and radio/SDIO waits

- **USB host return.** The USB host owner registers its deadline slot at startup, blocks until the supervisor publishes the shared return deadline, and waits for Type-C provider and GPIO-power stop proofs. Unfinished xHCI halt or GIC interrupt retirement polls on a 50 µs absolute deadline capped by the return deadline (matching `apps/os/host_irq.c`, [USB2 host interrupts](../usb2-host.md)), parking with retained failure on expiry. `checks/event-misc-usb-return.py` and `checks/os-quiesce-usb-radio.py` verify idle silence, publication wakes, 50 µs retries, and retirement order. The un-routed polling host path (`apps/os/client.c`, 1 ms cadence) and legacy `drivers/usb/a733_usb.c` diagnostic retain separate polling loops.
- **Radio and SDIO.** The radio owner (`apps/os/board-radio.c`, `board_radio_owner_wait`, [network task](../network-task.md)) blocks on task notifications, client posts, shared Bluetooth deadlines, and GIC interrupt ID 194 (command, FIFO, and card-function events), retiring interrupts before closing clocks on normal or faulted stop. Physical SDIO interrupt timing and 25 MHz FIFO margin remain open.
