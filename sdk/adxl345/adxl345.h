#ifndef SUNSTONE_ADXL345_H
#define SUNSTONE_ADXL345_H

#include <stdint.h>

struct adxl345_sample {
    uint64_t ticks; /* 24 MHz counter at the INT1 rising-edge interrupt */
    int16_t xyz[3]; /* signed raw counts, nominally 4 mg per count */
};

/* One task with exclusive use of TWI0 and header pin 36. See README.md
 * for wiring. Returns 1 after count samples and clean shutdown. On -1
 * discard the batch. The sensor may still be active after a bus fault. */
int adxl345_capture(struct adxl345_sample *samples, unsigned count);

#endif
