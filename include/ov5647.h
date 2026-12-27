/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SUNSTONE_OV5647_H
#define SUNSTONE_OV5647_H

#include <stdint.h>
#include "camera_sensor.h"

#define OV5647_I2C_ADDR 0x36u
#define OV5647_CHIP_ID 0x5647u

/* One serialized privileged owner. Initialize fresh zeroed storage once.
 * Callbacks are bounded by the absolute microsecond deadline and return 1 on
 * success, 0 only for acquire/receiver/release pending, -1 on uncertainty.
 * Fault is terminal and issues no further callbacks. */
enum ov5647_state {
    OV5647_NEW, OV5647_ACQUIRE, OV5647_POWER_WAIT, OV5647_PWDN,
    OV5647_BUS_WAIT, OV5647_IDENTIFY, OV5647_QUIET, OV5647_READY,
    OV5647_RECEIVER, OV5647_CONFIGURE, OV5647_STARTING, OV5647_STREAMING,
    OV5647_STOPPING, OV5647_RELEASING, OV5647_CLOSED, OV5647_FAULT
};
enum ov5647_size { OV5647_VGA, OV5647_BINNED, OV5647_1080P, OV5647_QSXGA, OV5647_SIZES };

/* Nominal RAW10 timing. Linux v6.12 admits only 25 MHz. At 24 MHz,
 * 1080p uses dedicated 30 Hz timing and other modes scale the reference rates.
 * Returns 1, or -1 without writing *mode. */
int ov5647_mode_get(struct camera_mode *mode, enum ov5647_size size, uint32_t xclk_hz);

struct ov5647_ops {
    int (*now_us)(void *context, uint64_t *now);
    int (*acquire)(void *context, uint64_t deadline, uint64_t *token);
    /* asserted=1 powers the sensor down, 0 releases power-down; adapter handles
     * module polarity (bare OV5647 PWDN is active high, RPi Camera v1.3
     * CAM_GPIO is active-high enable / active-low power-down). */
    int (*pwdn)(void *context, uint64_t token, int asserted, uint64_t deadline);
    /* Sensor SCCB/I2C at 7-bit address 0x36, 16-bit big-endian register, 8-bit value. */
    int (*read)(void *context, uint64_t token, uint8_t address,
                uint16_t reg, uint8_t *value, uint64_t deadline);
    int (*write)(void *context, uint64_t token, uint8_t address,
                 uint16_t reg, uint8_t value, uint64_t deadline);
    int (*receiver)(void *context, uint64_t sensor_token,
                    uint64_t receiver_token, const struct camera_mode *mode,
                    uint64_t deadline);
    int (*release)(void *context, uint64_t token, uint64_t deadline);
};

struct ov5647 {
    struct ov5647_ops ops;
    void *context;
    uint64_t token, receiver_token, deadline, now, wait_until;
    struct camera_mode mode;
    enum ov5647_state state;
    uint16_t index, exposure_lines, gain_x16;
    uint8_t phase, saved, test_pattern, automatic, initialized, group_open;
};

/* The four-line blanking margin and ten-bit gain field follow Linux v6.12. */
static inline int ov5647_valid_exposure(const struct camera_mode *mode, uint32_t lines, uint32_t gain_x16)
{
    return lines >= 4 && lines <= (unsigned)mode->vtotal - 4 && gain_x16 >= 16 && gain_x16 <= 1023;
}

int ov5647_init(struct ov5647 *, const struct ov5647_ops *, void *context,
                enum ov5647_size size, uint32_t xclk_hz, int color_bars,
                uint32_t lines, uint32_t gain_x16);
int ov5647_open(struct ov5647 *, uint64_t deadline);
int ov5647_start(struct ov5647 *, uint64_t receiver_token, int automatic, uint64_t deadline);
/* Synchronous streaming controls. After a failed transfer the owner must
 * stop. Stop exits an unfinished group without launching it. */
int ov5647_set_exposure(struct ov5647 *, uint32_t lines, uint32_t gain_x16, uint64_t deadline);
int ov5647_get_exposure(struct ov5647 *, uint32_t *lines, uint32_t *gain_x16, int *automatic, uint64_t deadline);
int ov5647_stop(struct ov5647 *, uint64_t deadline);
int ov5647_close(struct ov5647 *, uint64_t deadline);
int ov5647_poll(struct ov5647 *);

#endif
