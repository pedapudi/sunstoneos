# Task notifications: who gives what to whom

An application's tasks own their notification index 0. The OS never ends an application's wait on it. This page
lists every wait that can run in an application task, the index plan, and the check that enforces the rule.
The indices are defined in [include/sunstone_notify.h](../include/sunstone_notify.h).

## Index plan (`configTASK_NOTIFICATION_ARRAY_ENTRIES` is 3)

| Index | Name | Users |
| --- | --- | --- |
| 0 | `SS_NOTIFY_OWN` | The owning task. Only the application takes its own notifications. Some APIs, including TCP and UDP, give a hint when the caller can retry. Device owners such as G2D and video decode use their own index 0 for calls, stop requests and device hints. |
| 1 | `SS_NOTIFY_REQUEST_WAIT` | Synchronous file and SD callers other than main, main after its SD wait expires or fails, and GPU diagnostic tasks |
| 2 | `SS_NOTIFY_DEADLINE` | Application tasks inside the OS and runtime use this index for deadlines, waits registered with `os_wake`, GPU fences and GPU lifecycle events. |

The scheduler [assigns the application tag](../include/os_space.h) before a
task runs. At registration the [deadline runtime](../runtime/deadline.c)
stores index 2 for a tagged task or index 0 for a service in the task's
slot. A task can choose an explicit index with `sunstone_deadline_register_index`.
Each call to `sunstone_deadline_wait_until` uses the stored index.
`sunstone_deadline_task_wait_until` takes an index for one wait and leaves
the registered index intact.

## What the OS gives to an application task

| Source | Target | Before | Now |
| --- | --- | --- | --- |
| `os_application_usb_changed` | USB waiters, index 2 | Any OS wait on main | Explicit USB subscribers and generic waits on main. A USB change while main waits for another device remains pending for its next USB wait |
| `os_application_usb_ready` | Main task, index 2 | Any OS wait on main | A direct task wake also reaches private waits |
| `os_host_offer` (mailbox) | the task in `ss_host_recv` | Always | Same gating |
| SD and file completions | Requesting task | An indexed notification and a separate main-task hint | Main registers on index 2 and rechecks the result. Early completion needs no saved hint. Other synchronous callers use index 1. Asynchronous file tickets keep index 0. |
| SD startup and supervision | Tasks waiting for the card | Index 1 could end a startup wait | The event-group bit stays set after open. Main can wake on index 2 to recheck readiness or a shortened write deadline. After the bound it switches under lock to index 1 so the expired wait remains visible to the watchdog. |

| TCP and UDP calls that return 0 (`apps/os/tcp.c`) | the calling task, index 0 | Same | Same: the documented wake-up for the task's next try, which it takes in its own `ulTaskNotifyTake` and which any other wake-up makes harmless |
| The network task's completion of a call (`call_done`, `apps/os/board-radio.c`) | the call's task, index 0 and the OS wait of `ss_net_lookup` and `ss_tcp_close` | Index 0 only, which those two calls took and gave back | Index 0 as the TCP calls document, and the task's OS wait (`os_application_wake_task`, index 2); the two calls take no index 0 |
| The NPU queue's events (`apps/os/npu-queue.c`) | the producer, through its OS wait | Index 0, taken by `ss_npu_queue_wait` | `os_application_wake_task` (index 2) and an event count the wait tests after it registers |

`ss_host_recv` also repeats its wait until a request arrives, the OS stops or the timeout has passed, so a wake-up
for another reason does not end the call.

## Waits that run in an application task

| Wait | Index | Ended by | An OS wake-up ends it early? |
| --- | --- | --- | --- |
| `sunstone_deadline_wait_until` (`runtime/deadline.c`) | 2 for an application task | the timer interrupt, or a device hint at index 2 (status "notified") | No: the OS gives index 2 only inside its own waits, and the application's index 0 does not end it |
| `ss_usb_wait`, `ss_host_recv`, the pre-main wait in `main_entry` | 2 | USB or live-state events by design, the deadline | These are the OS waits that register |
| `ss_serial_wait` | 2 | RX, trace or error events, TX completion or timeout | All registered serial waiters recheck their ports |
| `ss_ble_event_wait_until` | 2 | A queued event, `ss_ble_event_wake()`, service failure or the deadline | The reader rechecks the queue after registering and on wake |
| SD owner callers | 1 | the owner | No |
| `ss_net_lookup`, `ss_tcp_close` (`apps/os/tcp.c`), `ss_npu_queue_wait` (`apps/os/npu-queue.c`) | 2 (`os_application_wait_ready`) | the network task's completion of the call (it serves one at each pass and owes the supervisor a report within its window), the NPU job's interrupt (a job ends within its submit timeout, at most 1 s) | The wait rechecks its condition; it is certified to the time its end is due, so that the main task blocked in it does not stop the watchdog's renewal |
| A call to a device owner (`os_owner_call` in `apps/os/device-owner.c`: every call of the header, serial, I2C, SPI, ADC, PCIe, camera, display, deinterlace, RTC, G2D and video services) | 2 (`os_application_wait_ready`) | the owner's finish of the call | The main task's wait is certified to the owner's declared bound (`bound_us`) past the work queued ahead of the call, plus what the caller adds (a transfer's timeout); an owner that has not finished by then is waited for with no certificate (`os_application_wait_overdue`), so that the supervisor stops renewing the watchdogs and the board resets. A caller that gives no deadline to a media job (G2D, video) has no bound |
| Native GPU fence waits | 2 | the completion interrupt, transport-lock release or precise deadline | The wait rechecks its fence after every hint |
| Native GPU lifecycle waits | 2 for an application task | a registered service publication or precise deadline | The wait rechecks its phase or queue predicate; it removes late service hints |
| NPU, DMA, GPU service and Bluetooth waits (`drivers/npu`, `drivers/dma`, `drivers/gpu`, `apps/os/npu*.c`, `apps/os/bluetooth*.c`) | 0 in their own service tasks | their device interrupts and callers | They run in OS service tasks, not in an application task; the application reaches them through queues and flags |

The [GPU owner wait design](designs/gpu-owner-events.md) defines native GPU registration,
sequence rechecks and late-hint removal. GPU lifecycle and direct fence waits run
sequentially in each caller; they never arm both uses of index 2 together.

## Checks

`checks/event-gpu.py` executes native GPU wait registration and verifies that a
service publication uses runtime index 2 and leaves no late service hint.
`checks/event-gpu-peer.py` checks that linked application and service waits use
their registered indices without reading the task tag again. It also checks
GPU peer startup and fence waits, including readiness before and during
wait registration. Its modeled delivery uses indices captured from the linked
GPU IRQ, transport-unlock and startup publishers, and rejects an independently
changed signaling index. All three producers and the peer selector derive their
native index from `SS_NOTIFY_DEADLINE`.


`checks/qemu-os-boot.py`:
- `os-notifications-do-not-end-waits`: a worker of the application gives the main task the usb-ready and live-state notifications every millisecond while it sleeps in the deadline wait and in `ss_host_recv`; each ends at its own condition.
- `application-give-survives-os-wait`: a task of the application gives the main task index 0 during `ss_host_recv`; the give is still pending when the call returns (it was cleared before the OS used its own index).
- `application-give-does-not-end-deadline-wait`: the same give during the deadline wait; the wait expires and the give is pending afterwards.
- `deadline-hint-leaves-index-0-alone`: a hint at index 2 ends the deadline wait early, and the application's next wait on index 0 times out.
