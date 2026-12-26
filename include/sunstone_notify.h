#ifndef SUNSTONE_NOTIFY_H
#define SUNSTONE_NOTIFY_H
/* Task notification indices (configTASK_NOTIFICATION_ARRAY_ENTRIES is 3).
 *
 * Index 0 belongs to the task that owns it. For a task of an application, the main task and every task the
 * application creates, it is the application's alone: the FreeRTOS calls without an index. No OS, SDK or runtime
 * code takes it for such a task, and none gives it except where a call documents that it does: a call that returns 0
 * for its caller to try again (the TCP and UDP calls, include/sunstone_tcp.h; the events of a Bluetooth reader that is
 * not the main task, include/sunstone_ble.h) gives the calling task's index 0 when the call may succeed, so that the
 * task sleeps in ulTaskNotifyTake and tries again on any wake-up. That wake-up is an extra one, harmless to a task that
 * counts none, and the application's own waits on index 0 stay its own. An OS service task owns its own index 0 for
 * its own waits. The OS's waits inside an application's call (ss_net_lookup, ss_tcp_close, ss_npu_queue_wait) are on
 * index 2, and their wake-ups reach the task through os_wake only while it sleeps in them. Device owners
 * (apps/os/device-owner.c) use their own index 0 for calls, device hints and stop requests.
 *
 * Index 1 is the completion wait of a caller on a request that an OS service serves for it: the SD owner's
 * callers (apps/os/sd_owner.c) and the memory service's callers (apps/os/memory.c). Legacy GPU diagnostic tasks
 * also use index 1.
 * A task sleeps on index 1 for one such request at a time.
 *
 * Index 2 is the wait of an application task inside the runtime and the OS: the deadline wait
 * (runtime/deadline.c, whose timer interrupt and device hints give it), ss_large_wait and the OS waits that
 * register with os_wake (apps/os/application.c). Native GPU fence and lifecycle waits share this index with
 * their precise timeout. SS_NOTIFY_DEADLINE is the shared definition for the native GPU completion producers,
 * the GPU peer's deadline wait and its startup-ready producer.
 * Each wait takes only this index on its way out. */
#define SS_NOTIFY_OWN 0u
#define SS_NOTIFY_REQUEST_WAIT 1u
#define SS_NOTIFY_DEADLINE 2u
#endif
