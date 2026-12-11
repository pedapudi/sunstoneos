#ifndef SUNSTONE_OS_GIC_WAIT_H
#define SUNSTONE_OS_GIC_WAIT_H

#include "gicv3_spi.h"
#include "sunstone_deadline.h"

/* Task context. A successful ICENABLER write still needs an RWP observation
 * before teardown releases resources the handler can reach. */
static inline int os_gic_mask_wait(const struct gicv3_spi *spi)
{
    if (gicv3_spi_mask(spi) != 1) return -1;
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        const int masked = gicv3_spi_masked(spi);
        if (masked != 0) return masked;
        const uint64_t retry = sunstone_deadline_now_us() + 10;
        while (sunstone_deadline_now_us() < retry)
            (void)sunstone_deadline_wait_until(retry);
    }
    return 0;
}

#endif
