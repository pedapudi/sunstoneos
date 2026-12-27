#ifndef SUNSTONE_SLCAN_H
#define SUNSTONE_SLCAN_H

#include <stddef.h>
#include "sunstone_can.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One task owns a zero-initialized array, one slot per serial attachment.
 * Use ss_usb_serial_open and configure the serial lines first. The adapter
 * must stream classic frames and support L for listen-only operation. */
struct ss_slcan {
    uint64_t attachment, sequence;
    uint32_t rx_sequence;
    uint8_t state, listen_only, tx_size, rx_size;
    uint8_t tx[1 + 8 + 1 + 16 + 1]; /* type, ID, DLC, data, CR */
    uint8_t rx[1 + 8 + 1 + 16 + 4]; /* optional four-digit timestamp */
};

/* Return 1 queued, 0 busy or -1 refused. Use increasing nonzero USB write
 * sequences across all ports. Open sends C, S speed and O or L together.
 * Some adapters reject C when already closed. Check replies separately. */
int ss_slcan_open(struct ss_slcan *port, uint64_t attachment,
                  const struct ss_can_config *config, uint64_t sequence);
int ss_slcan_write(struct ss_slcan *port, const struct ss_can_frame *frame, uint64_t sequence);
int ss_slcan_close(struct ss_slcan *port, uint64_t sequence);

/* Return 0 pending, 1 for a full serial write, 2 cancelled or -1 on failure
 * or no request. On timeout call ss_usb_serial_write_cancel(port->sequence).
 * Keep the slot until this call returns a terminal result, even on detach.
 * A write can finish before cancellation. A short, failed or cancelled
 * write blocks all commands, including close and open. Reset the adapter's
 * command parser before zeroing the slot and reopening. USB completion
 * alone cannot prove CAN delivery. */
int ss_slcan_result(struct ss_slcan *port);

struct ss_usb_serial_buffer;
/* The serial consumer starts offset at zero for each acquired view. Repeat
 * until 0 (exhausted), then release the view. The view identifies the source.
 * Return 1 for a frame, 2 for CR or z/Z acknowledgment, -1 for malformed
 * input, -2 for adapter rejection (BEL). Replies carry no sequence number.
 * Unknown attachments consume no decoder state. Adapter timestamps are validated
 * and discarded. Close retains the attachment for trailing replies. */
int ss_slcan_read(struct ss_slcan *ports, size_t count, const struct ss_usb_serial_buffer *view,
                  size_t *offset, struct ss_can_frame *frame);

#ifdef __cplusplus
}
#endif
#endif
