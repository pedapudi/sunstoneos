/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_TRANSPORT_H
#define SUNSTONE_USB_TRANSPORT_H
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
/* Operations return 1 when accepted and 0 on refusal. Completion result is
 * 0 for success, 1 for endpoint stall, 2 for failure and 3 for a transfer
 * ended by cancel; actual is the completed byte count (for a cancelled OUT,
 * the bytes the device took). A transfer has no deadline of its own: a device
 * may NAK for as long as it likes, and only its caller's cancel or the
 * device's disconnect ends it. A refused submission never produces a completion.
 * acquire returns an identity-mapped, coherent Normal NC controller buffer,
 * with capacity and an immutable token bound to that buffer and attachment.
 * A buffer stays acquired through completion and application use; release
 * refuses an on-ring buffer. Stale tokens cannot release a reused address.
 * One transfer per endpoint may be outstanding; held completed buffers do
 * not prevent a new acquire while pool capacity remains.
 * Operations run under the native execution gate; completions run in the USB
 * owner task. Control/open and class changes stay in that task. A successful
 * submission borrows its buffer until completion. A timeout or disconnect
 * does not authorize reuse of memory still owned by the controller. */
struct sunstone_usb_transport;
typedef void (*sunstone_usb_complete)(void *context,unsigned result,size_t actual);
struct sunstone_usb_endpoint {
    uint8_t address,attributes,interval;
    uint16_t packet;
};
struct sunstone_usb_transport_ops {
    int (*control)(struct sunstone_usb_transport *,uint8_t address,const uint8_t setup[8],
        uint8_t *buffer,sunstone_usb_complete,void *);
    int (*open)(struct sunstone_usb_transport *,uint8_t address,const struct sunstone_usb_endpoint *);
    int (*submit)(struct sunstone_usb_transport *,uint8_t address,uint8_t endpoint,
        uint8_t *buffer,size_t bytes,sunstone_usb_complete,void *);
    int (*acquire)(struct sunstone_usb_transport *,uint8_t address,uint8_t endpoint,
        uint8_t **buffer,size_t *capacity,uint64_t *token);
    int (*release)(struct sunstone_usb_transport *,uint8_t address,uint8_t endpoint,uint64_t token);
    /* Optional dedicated data endpoint submission from a serialized caller.
     * Completion is deferred to the owner after the matched hardware event. */
    int (*submit_direct)(struct sunstone_usb_transport *,uint8_t address,uint8_t endpoint,
        uint8_t *buffer,size_t bytes,sunstone_usb_complete,void *);
    /* End the transfer pending on endpoint (0 for the control request) for its caller's timeout. The controller
     * stops it and gives the buffer back before the completion, which reports 3 or the transfer's own result if it
     * finished first. For EP0 the owner supplies a host-lifetime flag cleared on completion, so a queued abort
     * cannot cancel the next transfer to the same address. 1 accepted, 0 nothing pending. */
    int (*cancel)(struct sunstone_usb_transport *,uint8_t address,uint8_t endpoint,const bool *control_busy);
    /* A new control needs both the stack slot and this device's idle EP0. */
    bool (*control_ready)(struct sunstone_usb_transport *,uint8_t address);
    /* The device's endpoint halts this attachment, as struct ss_usb_serial_identity describes them: out[0] the count,
     * [1] the last completion code, [2] its endpoint address, [3] the endpoint context state, [4] the clears the device
     * accepted. 1 when the device is attached. */
    int (*halts)(struct sunstone_usb_transport *,uint8_t address,uint32_t out[5]);
};
struct sunstone_usb_transport {
    const struct sunstone_usb_transport_ops *ops;
    void *context;
    uint64_t generation;
};
#endif
