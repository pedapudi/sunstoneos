#ifndef SUNSTONE_USB_CAMERA_H
#define SUNSTONE_USB_CAMERA_H

#include "sunstone_app.h"
#include <string.h>

/* Copy a borrowed frame into separate application storage. Return 1 for
 * frame->bytes copied, 0 on failure (discard any partial copy). The caller
 * must release the frame on either result. The payload format is unchanged. */
static inline int ss_usb_camera_copy(const struct ss_usb_camera_frame *frame, void *destination, size_t capacity)
{
    if (!frame || !destination || !frame->slices || !frame->bytes || frame->bytes > capacity) return 0;
    size_t used = 0;
    for (size_t i = 0; i < frame->slice_count; ++i) {
        const struct sunstone_camera_span *slice = &frame->slices[i];
        if (!slice->data || !slice->bytes || slice->bytes > frame->bytes - used) return 0;
        memcpy((uint8_t *)destination + used, slice->data, slice->bytes);
        used += slice->bytes;
    }
    return used == frame->bytes;
}

#endif
