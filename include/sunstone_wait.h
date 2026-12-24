#ifndef SUNSTONE_WAIT_H
#define SUNSTONE_WAIT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { SS_WAIT_USB = 1u, SS_WAIT_SERIAL = 2u };
struct ss_wait_set {
    uint64_t usb;
    uint32_t serial;
    unsigned sources;
};

/* Take a snapshot before trying the USB class and board UART operations.
 * If both are pending, pass the snapshot to ss_wait_set_until. Clear a bit
 * in sources to drop a device class. Take a fresh snapshot to add it back. */
struct ss_wait_set ss_wait_snapshot(unsigned sources);

/* Main or worker task. Return the bits that changed since the snapshot,
 * 0 on timeout, or -1 on an empty or invalid set or a failed wait.
 * Use an absolute deadline in microseconds as for ss_wait_until.
 * Changes can coalesce. Retry the operations after each wake, including
 * timeout. USB removal wakes the task too. The class call reports disconnect.
 * No subscription survives return. */
int ss_wait_set_until(struct ss_wait_set set, uint64_t until_us);

#ifdef __cplusplus
}
#endif
#endif
