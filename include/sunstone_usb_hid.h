#ifndef SUNSTONE_USB_HID_H
#define SUNSTONE_USB_HID_H
#include <stddef.h>
#include <stdint.h>

/* ATTACH/DETACH usage bits describe decoded capabilities. */
#define SUNSTONE_HID_KEYBOARD 1u
#define SUNSTONE_HID_POINTER 2u
enum sunstone_hid_event_type {
    SUNSTONE_HID_ATTACH=1, SUNSTONE_HID_KEY, SUNSTONE_HID_BUTTON,
    SUNSTONE_HID_MOTION, SUNSTONE_HID_DETACH
};
struct sunstone_hid_event {
    uint64_t generation;
    uint8_t address, instance, type, report_id;
    uint16_t usage;
    int32_t value, x, y, wheel;
};
typedef void (*sunstone_hid_emit)(void *,const struct sunstone_hid_event *);
struct sunstone_hid_layout;
/* Caller-owned, zero-initialized state; all operations run on one USB owner task.
 * emit copies the event before returning and must not reenter this interface.
 * The transport owns TinyUSB and DMA buffers; no pointer into a report survives.
 */
struct sunstone_usb_hid {
    uint64_t generation;
    sunstone_hid_emit emit;
    void *context;
    uint8_t address, instance, mounted, numbered, capabilities;
    struct sunstone_hid_layout *layout;
    size_t input_bytes;
    uint8_t *input;
};
/* Return 1 on success, 0 for malformed/unsupported descriptor or stale identity.
 * Mount requires Report protocol and allocates from the descriptor.
 * input_limit is the largest transfer the transport can receive. Unmount
 * releases the input buffer after the transport retires the endpoint.
 */
int sunstone_usb_hid_mount(struct sunstone_usb_hid *,uint8_t address,uint8_t instance,
    uint64_t generation,const uint8_t *descriptor,size_t bytes,size_t input_limit,sunstone_hid_emit,void *);
/* Return 1 for an accepted report, 0 for invalid/stale input, 2 for keyboard
 * rollover (state is preserved). Length must match the selected report exactly.
 */
int sunstone_usb_hid_report(struct sunstone_usb_hid *,uint64_t generation,
    const uint8_t *report,size_t bytes);
/* Emits held key/button releases before DETACH; stale generations do nothing. */
int sunstone_usb_hid_unmount(struct sunstone_usb_hid *,uint64_t generation);
#endif
