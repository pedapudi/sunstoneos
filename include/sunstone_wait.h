#ifndef SUNSTONE_WAIT_H
#define SUNSTONE_WAIT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { SS_WAIT_USB = 1u, SS_WAIT_SERIAL = 2u, SS_WAIT_GPIO = 8u };
struct ss_wait_set {
    uint64_t usb;
    uint32_t serial;
    unsigned sources;
    uint32_t gpio;
};

/* Snapshot before checking USB devices, board UARTs or GPIO edge inputs.
 * If none is ready, pass the snapshot to ss_wait_set_until. Clear a bit
 * in sources to drop a class. Take a fresh snapshot to add it back.
 * USB covers gs_usb and SLCAN. GPIO covers a wired MCP2515 INT pin.
 * Check ss_mcp2515_wait(0) before sleeping in case INT is already low. */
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
