#ifndef USB_EMPTY_FAIL_OWNER_H
#define USB_EMPTY_FAIL_OWNER_H
#include <stddef.h>
#include <stdint.h>

/* Only this image links the USB owner checkpoints and wake counters. */
struct usb_empty_sample {
    uint64_t wakes[3]; /* Type-C, GPIO power and host */
    unsigned device_id, cc, dropped[5];
};
void usb_empty_start(void);
const void *usb_empty_inventory(uint32_t us, size_t *bytes);
/* Return the mounted port report's length, or zero with the empty-port sample. */
size_t usb_empty_port(void *out, size_t max, struct usb_empty_sample *empty);
#endif
