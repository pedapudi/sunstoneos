#ifndef VISION_H
#define VISION_H

#include <stdint.h>

enum { VISION_SIDE = 224, VISION_BYTES = 3 * VISION_SIDE * VISION_SIDE };

enum { REPLAY, UVC, CSI_FIXED, CSI_AUTO, CSI_1080P, CSI_1080P_24MHZ };

static inline int vision_is_csi(int mode)
{
    return mode == CSI_FIXED || mode == CSI_AUTO || mode == CSI_1080P || mode == CSI_1080P_24MHZ;
}

/* One session per run. Close once after any open attempt. Stop on the first failure.
 * Each call returns 1 on success or a negative error code. */
int vision_open(int live);
/* Replace JPEG 0 (USB) or fill the tensor directly (CSI).
 * Use USB assembly time or CSI frame-done IRQ time in [from_us, until_us).
 * Return 0 at the end of the window. Release the frame before returning. */
struct capture {
    uint64_t sequence, completed_us, dropped, received_ticks;
};
int vision_capture(struct capture *capture, uint8_t *dst, uint64_t from_us, uint64_t until_us);
/* Index 0 selects /input/jpeg and 1 selects /input/jpeg2.
 * Supply VISION_BYTES for contiguous row-major R, G and B planes.
 * The timestamps are system counter ticks on return from VE0 and G2D. */
int vision_frame(unsigned index, uint8_t *dst, uint64_t *decoded_at, uint64_t *scaled_at);
int vision_close(uint64_t *drops);

#endif
