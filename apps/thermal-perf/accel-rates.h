/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ACCEL_RATES_H
#define ACCEL_RATES_H
#include "sunstone_app.h"
#include <errno.h>

/* The existing per-request bound also covers the performance command and its readback. */
#define REQUEST_LIMIT_US 5000000u
struct accel_perf_sample {
    uint32_t owner_us, wall_us;
    uint16_t mhz, mv;
    uint8_t number, stopped, mode, read_ok;
};
/* 0 requests readback, 1 high and 2 low. A null sample hands commands back
 * to USB. Return 1 on success, otherwise the failure detail for STAGE_RATE. */
int accel_perf_sample(unsigned mode, struct accel_perf_sample *sample, void (*work)(void));

/* The same image and five commands serve both the high control and the low interval. */
static inline unsigned accel_middle_mode(unsigned stage)
{
    int fd = ss_file_open("/input/rates", SS_FILE_READ);
    if (fd == -ENOENT) {
        (void)accel_perf_sample(0, NULL, NULL);
        return 0;
    }
    if (fd < 0) ss_fail_value(stage, (uint32_t)fd);
    char input[2];
    long bytes = ss_file_read(fd, 0, input, sizeof(input));
    if (ss_file_close(fd) || bytes != 1 || (input[0] != 'H' && input[0] != 'L')) ss_fail_value(stage, 0);
    return input[0] == 'H' ? 1 : 2;
}

#endif
