#ifndef VISION_H
#define VISION_H

#include <stdint.h>

enum { VISION_SIDE = 224, VISION_BYTES = 3 * VISION_SIDE * VISION_SIDE };

/* One session per run. Close once after any open attempt. Stop on the first failure.
 * Each call returns 1 on success or a negative error code. */
int vision_open(void);
/* Index 0 selects /input/jpeg and 1 selects /input/jpeg2.
 * Supply VISION_BYTES for contiguous row-major R, G and B planes.
 * The timestamps are system counter ticks on return from VE0 and G2D. */
int vision_frame(unsigned index, uint8_t *dst, uint64_t *decoded_at, uint64_t *scaled_at);
int vision_close(void);

#endif
