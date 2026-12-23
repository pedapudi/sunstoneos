# Task notifications: who gives what to whom

An application's tasks own their notification index 0. The OS never ends an application's wait on it. This page
lists every wait that can run in an application task, the index plan, and the check that enforces the rule.
The indices are defined in [include/sunstone_notify.h](../include/sunstone_notify.h).

## Index plan (`configTASK_NOTIFICATION_ARRAY_ENTRIES` is 3)

| Index | Name | Users |
| --- | --- | --- |
| 0 | `SS_NOTIFY_OWN` | The owning task. For an application task, the application alone: no OS, SDK or runtime code takes it, and none gives it except the calls whose headers say so (the TCP and UDP calls give it for the caller's next try). For an OS service task, that service. The video decoder owner takes it only where it blocks for an input: the application's request and the quiesce. A device owner of apps/os/device-owner.h (the G2D among them) takes it for every wait: its calls, the stop, its device interrupt and its power row's wake all give it, and an input that a wait takes on its way out only starts another look at the queue |
| 1 | `SS_NOTIFY_REQUEST_WAIT` | A caller sleeping for a request that an OS service serves for it: the SD owner's callers (`apps/os/sd_owner.c`); legacy GPU diagnostic tasks also use this index |
| 2 | `SS_NOTIFY_DEADLINE` | The waits of an application task inside the runtime and the OS: the deadline wait (timer interrupt and device hints) and the OS waits that register with `os_wake`. Native GPU fence and lifecycle waits also use it. The video decoder owner's deadline waits use it too, given by its device interrupt and its power row's wake. A wait takes only this index on its way out |

The deadline wait obtains its index from `sunstone_deadline_notify_index()`. The default is index 0 (an OS service
task keeps its own); `apps/os/application.c` returns index 2 for a task that carries the application tag, which the
main task receives when the application starts and every task it creates inherits. The SD owner is an OS task that
the OS start list creates, and it carries no application tag.
The trusted GPU peer is created by the OS without that address-space tag.
An OS service task that registers with `sunstone_deadline_register_index` uses the index it names in every deadline
wait instead. The video decoder owner names index 2: each blocks on index 0 with no timeout for its next
input, and a deadline wait on index 0 inside a close or an operation would take an input's notification on its way
out and leave the owner blocked with the input unserved.
Its explicit task identity selects index 2 for startup and fence waits; the
startup-ready publication also gives index 2. OS service tasks keep index 0.

## What the OS gives to an application task

| Source | Target | Before | Now |
| --- | --- | --- | --- |
| `os_application_usb_ready`, `os_application_usb_changed`, `os_application_host_observed` (`apps/os/application.c`) | main task, index 2 | Always. It ended any index 0 wait of the main task, including the application's deadline wait (status "notified" after microseconds) | Only while the main task sleeps in an OS wait that registered (`application_wait_until`: `main_entry`, `ss_usb_wait`, `ss_host_recv`); that wait removes what the OS gave |
| `os_host_offer` (mailbox) | the task in `ss_host_recv` | Always | Same gating |
| SD owner request and ready waits (`apps/os/sd_owner.c`) | the caller | Index 1 for both waits; the ready wait repeated until the owner answered or its time bound passed | A request wait (`post`) repeats on index 1 until the owner has finished the request. The ready wait (`wait_ready`) waits for an event-group bit that the owner sets once the open's result is stored and never clears, so no task notification ends it. The main task first waits in its OS wait on index 2 (`os_application_wait_unless`), which the owner ends through `os_application_wake_task` |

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
| `ss_serial_wait` | 2 | A UART interrupt, TX completion or timeout | All registered serial waiters recheck their ports |
| `ss_ble_event_wait_until` | 2 | A queued event, service failure or the deadline | The reader rechecks the queue after registering and on wake |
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
`checks/event-gpu-peer.py` executes the real selector, peer startup and fence
deadline wait for an untagged peer. It checks readiness before and during
wait registration. Its modeled delivery uses indices captured from the linked
GPU IRQ, transport-unlock and startup publishers, and rejects an independently
changed signaling index. All three producers and the peer selector derive their
native index from `SS_NOTIFY_DEADLINE`.


`checks/qemu-os-boot.py`:
- `os-notifications-do-not-end-waits`: a worker of the application gives the main task the usb-ready and live-state notifications every millisecond while it sleeps in the deadline wait and in `ss_host_recv`; each ends at its own condition.
- `application-give-survives-os-wait`: a task of the application gives the main task index 0 during `ss_host_recv`; the give is still pending when the call returns (it was cleared before the OS used its own index).
- `application-give-does-not-end-deadline-wait`: the same give during the deadline wait; the wait expires and the give is pending afterwards.
- `deadline-hint-leaves-index-0-alone`: a hint at index 2 ends the deadline wait early, and the application's next wait on index 0 times out.
