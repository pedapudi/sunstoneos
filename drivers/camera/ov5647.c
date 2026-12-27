/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Native control for OmniVision OV5647 cameras.
 * Register table and stream sequences adapted from Linux v6.12
 * drivers/media/i2c/ov5647.c (pinned in drivers/camera/sensor-sources.json).
 * Based on Samsung S5K6AAFX SXGA 1/6" 1.3M CMOS Image Sensor driver
 * Copyright (C) 2011 Sylwester Nawrocki <s.nawrocki@samsung.com>
 * Based on Omnivision OV7670 Camera Driver
 * Copyright (C) 2006-7 Jonathan Corbet <corbet@lwn.net>
 * Copyright (C) 2016, Synopsys, Inc.
 */
#include "ov5647.h"
#include "a733_camera_common.h"
#include <stddef.h>
#include <stdint.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
struct regval { uint16_t reg; uint8_t value; };

/* Move the Linux tables' final stream-on to the end of on[]. Software reset
 * can undo the frame mask in quiet[]. Stay in software sleep until VTS and
 * MIPI framing are final so the receiver sees a complete first frame
 * (OV5647 sections 2.6 and 2.7). */
static const struct regval vga[] = {
    {0x0100, 0x00}, {0x0103, 0x01}, {0x3035, 0x11}, {0x3036, 0x46},
    {0x303c, 0x11}, {0x3821, 0x07}, {0x3820, 0x41}, {0x370c, 0x03},
    {0x3612, 0x59}, {0x3618, 0x00}, {0x5000, 0x06}, {0x5003, 0x08},
    {0x5a00, 0x08}, {0x3000, 0xff}, {0x3001, 0xff}, {0x3002, 0xff},
    {0x301d, 0xf0}, {0x3a18, 0x00}, {0x3a19, 0xf8}, {0x3c01, 0x80},
    {0x3b07, 0x0c}, {0x380c, 0x07}, {0x380d, 0x3c}, {0x3814, 0x35},
    {0x3815, 0x35}, {0x3708, 0x64}, {0x3709, 0x52}, {0x3808, 0x02},
    {0x3809, 0x80}, {0x380a, 0x01}, {0x380b, 0xe0}, {0x3800, 0x00},
    {0x3801, 0x10}, {0x3802, 0x00}, {0x3803, 0x00}, {0x3804, 0x0a},
    {0x3805, 0x2f}, {0x3806, 0x07}, {0x3807, 0x9f}, {0x3630, 0x2e},
    {0x3632, 0xe2}, {0x3633, 0x23}, {0x3634, 0x44}, {0x3620, 0x64},
    {0x3621, 0xe0}, {0x3600, 0x37}, {0x3704, 0xa0}, {0x3703, 0x5a},
    {0x3715, 0x78}, {0x3717, 0x01}, {0x3731, 0x02}, {0x370b, 0x60},
    {0x3705, 0x1a}, {0x3f05, 0x02}, {0x3f06, 0x10}, {0x3f01, 0x0a},
    {0x3a08, 0x01}, {0x3a09, 0x2e}, {0x3a0a, 0x00}, {0x3a0b, 0xfb},
    {0x3a0d, 0x02}, {0x3a0e, 0x01}, {0x3a0f, 0x58}, {0x3a10, 0x50},
    {0x3a1b, 0x58}, {0x3a1e, 0x50}, {0x3a11, 0x60}, {0x3a1f, 0x28},
    {0x4001, 0x02}, {0x4004, 0x02}, {0x4000, 0x09}, {0x3000, 0x00},
    {0x3001, 0x00}, {0x3002, 0x00}, {0x3017, 0xe0}, {0x301c, 0xfc},
    {0x3636, 0x06}, {0x3016, 0x08}, {0x3827, 0xec}, {0x3018, 0x44},
    {0x3035, 0x21}, {0x3106, 0xf5}, {0x3034, 0x1a}, {0x301c, 0xf8},
    {0x4800, 0x34}, {0x3503, 0x03},
};

static const struct regval binned[] = {
    {0x0100, 0x00}, {0x0103, 0x01}, {0x3034, 0x1a}, {0x3035, 0x21},
    {0x3036, 0x62}, {0x303c, 0x11}, {0x3106, 0xf5}, {0x3827, 0xec},
    {0x370c, 0x03}, {0x3612, 0x59}, {0x3618, 0x00}, {0x5000, 0x06},
    {0x5002, 0x41}, {0x5003, 0x08}, {0x5a00, 0x08}, {0x3000, 0x00},
    {0x3001, 0x00}, {0x3002, 0x00}, {0x3016, 0x08}, {0x3017, 0xe0},
    {0x3018, 0x44}, {0x301c, 0xf8}, {0x301d, 0xf0}, {0x3a18, 0x00},
    {0x3a19, 0xf8}, {0x3c01, 0x80}, {0x3b07, 0x0c}, {0x3800, 0x00},
    {0x3801, 0x00}, {0x3802, 0x00}, {0x3803, 0x00}, {0x3804, 0x0a},
    {0x3805, 0x3f}, {0x3806, 0x07}, {0x3807, 0xa3}, {0x3808, 0x05},
    {0x3809, 0x10}, {0x380a, 0x03}, {0x380b, 0xcc}, {0x380c, 0x07},
    {0x380d, 0x68}, {0x3811, 0x0c}, {0x3813, 0x06}, {0x3814, 0x31},
    {0x3815, 0x31}, {0x3630, 0x2e}, {0x3632, 0xe2}, {0x3633, 0x23},
    {0x3634, 0x44}, {0x3636, 0x06}, {0x3620, 0x64}, {0x3621, 0xe0},
    {0x3600, 0x37}, {0x3704, 0xa0}, {0x3703, 0x5a}, {0x3715, 0x78},
    {0x3717, 0x01}, {0x3731, 0x02}, {0x370b, 0x60}, {0x3705, 0x1a},
    {0x3f05, 0x02}, {0x3f06, 0x10}, {0x3f01, 0x0a}, {0x3a08, 0x01},
    {0x3a09, 0x28}, {0x3a0a, 0x00}, {0x3a0b, 0xf6}, {0x3a0d, 0x08},
    {0x3a0e, 0x06}, {0x3a0f, 0x58}, {0x3a10, 0x50}, {0x3a1b, 0x58},
    {0x3a1e, 0x50}, {0x3a11, 0x60}, {0x3a1f, 0x28}, {0x4001, 0x02},
    {0x4004, 0x04}, {0x4000, 0x09}, {0x4837, 0x16}, {0x4800, 0x24},
    {0x3503, 0x03}, {0x3820, 0x41}, {0x3821, 0x07}, {0x350a, 0x00},
    {0x350b, 0x10}, {0x3500, 0x00}, {0x3501, 0x1a}, {0x3502, 0xf0},
    {0x3212, 0xa0},
};
static const struct regval full_hd[] = {
    {0x0100, 0x00}, {0x0103, 0x01}, {0x3034, 0x1a}, {0x3035, 0x21},
    {0x3036, 0x62}, {0x303c, 0x11}, {0x3106, 0xf5}, {0x3821, 0x06},
    {0x3820, 0x00}, {0x3827, 0xec}, {0x370c, 0x03}, {0x3612, 0x5b},
    {0x3618, 0x04}, {0x5000, 0x06}, {0x5002, 0x41}, {0x5003, 0x08},
    {0x5a00, 0x08}, {0x3000, 0x00}, {0x3001, 0x00}, {0x3002, 0x00},
    {0x3016, 0x08}, {0x3017, 0xe0}, {0x3018, 0x44}, {0x301c, 0xf8},
    {0x301d, 0xf0}, {0x3a18, 0x00}, {0x3a19, 0xf8}, {0x3c01, 0x80},
    {0x3b07, 0x0c}, {0x380c, 0x09}, {0x380d, 0x70}, {0x3814, 0x11},
    {0x3815, 0x11}, {0x3708, 0x64}, {0x3709, 0x12}, {0x3808, 0x07},
    {0x3809, 0x80}, {0x380a, 0x04}, {0x380b, 0x38}, {0x3800, 0x01},
    {0x3801, 0x5c}, {0x3802, 0x01}, {0x3803, 0xb2}, {0x3804, 0x08},
    {0x3805, 0xe3}, {0x3806, 0x05}, {0x3807, 0xf1}, {0x3811, 0x04},
    {0x3813, 0x02}, {0x3630, 0x2e}, {0x3632, 0xe2}, {0x3633, 0x23},
    {0x3634, 0x44}, {0x3636, 0x06}, {0x3620, 0x64}, {0x3621, 0xe0},
    {0x3600, 0x37}, {0x3704, 0xa0}, {0x3703, 0x5a}, {0x3715, 0x78},
    {0x3717, 0x01}, {0x3731, 0x02}, {0x370b, 0x60}, {0x3705, 0x1a},
    {0x3f05, 0x02}, {0x3f06, 0x10}, {0x3f01, 0x0a}, {0x3a08, 0x01},
    {0x3a09, 0x4b}, {0x3a0a, 0x01}, {0x3a0b, 0x13}, {0x3a0d, 0x04},
    {0x3a0e, 0x03}, {0x3a0f, 0x58}, {0x3a10, 0x50}, {0x3a1b, 0x58},
    {0x3a1e, 0x50}, {0x3a11, 0x60}, {0x3a1f, 0x28}, {0x4001, 0x02},
    {0x4004, 0x04}, {0x4000, 0x09}, {0x4837, 0x19}, {0x4800, 0x34},
    {0x3503, 0x03},
};
static const struct regval qsxga[] = {
    {0x0100, 0x00}, {0x0103, 0x01}, {0x3034, 0x1a}, {0x3035, 0x21},
    {0x3036, 0x69}, {0x303c, 0x11}, {0x3106, 0xf5}, {0x3821, 0x06},
    {0x3820, 0x00}, {0x3827, 0xec}, {0x370c, 0x03}, {0x3612, 0x5b},
    {0x3618, 0x04}, {0x5000, 0x06}, {0x5002, 0x41}, {0x5003, 0x08},
    {0x5a00, 0x08}, {0x3000, 0x00}, {0x3001, 0x00}, {0x3002, 0x00},
    {0x3016, 0x08}, {0x3017, 0xe0}, {0x3018, 0x44}, {0x301c, 0xf8},
    {0x301d, 0xf0}, {0x3a18, 0x00}, {0x3a19, 0xf8}, {0x3c01, 0x80},
    {0x3b07, 0x0c}, {0x380c, 0x0b}, {0x380d, 0x1c}, {0x3814, 0x11},
    {0x3815, 0x11}, {0x3708, 0x64}, {0x3709, 0x12}, {0x3808, 0x0a},
    {0x3809, 0x20}, {0x380a, 0x07}, {0x380b, 0x98}, {0x3800, 0x00},
    {0x3801, 0x00}, {0x3802, 0x00}, {0x3803, 0x00}, {0x3804, 0x0a},
    {0x3805, 0x3f}, {0x3806, 0x07}, {0x3807, 0xa3}, {0x3811, 0x10},
    {0x3813, 0x06}, {0x3630, 0x2e}, {0x3632, 0xe2}, {0x3633, 0x23},
    {0x3634, 0x44}, {0x3636, 0x06}, {0x3620, 0x64}, {0x3621, 0xe0},
    {0x3600, 0x37}, {0x3704, 0xa0}, {0x3703, 0x5a}, {0x3715, 0x78},
    {0x3717, 0x01}, {0x3731, 0x02}, {0x370b, 0x60}, {0x3705, 0x1a},
    {0x3f05, 0x02}, {0x3f06, 0x10}, {0x3f01, 0x0a}, {0x3a08, 0x01},
    {0x3a09, 0x28}, {0x3a0a, 0x00}, {0x3a0b, 0xf6}, {0x3a0d, 0x08},
    {0x3a0e, 0x06}, {0x3a0f, 0x58}, {0x3a10, 0x50}, {0x3a1b, 0x58},
    {0x3a1e, 0x50}, {0x3a11, 0x60}, {0x3a1f, 0x28}, {0x4001, 0x02},
    {0x4004, 0x04}, {0x4000, 0x09}, {0x4837, 0x19}, {0x4800, 0x24},
    {0x3503, 0x03},
};

static const struct {
    const struct regval *registers;
    unsigned count;
    uint16_t width, height, htotal, vtotal;
    uint32_t pixel_hz_25mhz;
} modes[OV5647_SIZES] = {
    [OV5647_VGA] = {vga, COUNT(vga), 640, 480, 1852, 504, 55000000},
    [OV5647_BINNED] = {binned, COUNT(binned), 1296, 972, 1896, 1435, 81666700},
    [OV5647_1080P] = {full_hd, COUNT(full_hd), 1920, 1080, 2416, 1104, 81666700},
    [OV5647_QSXGA] = {qsxga, COUNT(qsxga), 2592, 1944, 2844, 1968, 87500000},
};

/* At 24 MHz use the Raspberry Pi 1080p multiplier, also used by QSXGA.
 * Reset 0x3037 = 3 divides XCLK by 3 with no root divider. The 0x3035,
 * 0x3034 and 0x3106 fields divide the PLL by 2, 5/2 and 2 (i.MX
 * ov5647_get_sysclk). At 84 MHz, 2500 clocks by 1120 lines give 30 Hz
 * with both blanking intervals above the Pi minima of 2416 and 1104 totals.
 * Keep 0x4837 at the same 0x19 as Pi 1080p and QSXGA. */
enum {
    HD24_MULT = 105, HD24_PIXEL = 24000000 / 30 * HD24_MULT,
    HD24_HTS = 2500, HD24_ROWS_HZ = HD24_PIXEL / HD24_HTS, HD24_VTS = HD24_ROWS_HZ / 30,
    HD24_B50 = HD24_ROWS_HZ / 100, HD24_B60 = HD24_ROWS_HZ / 120
};

static int hd24(enum ov5647_size size, uint32_t xclk_hz)
{
    return size == OV5647_1080P && xclk_hz == 24000000u;
}

/* Substitute the changed bytes in standby. The high bytes of HTS and
 * both half-cycle line counts stay unchanged. Limit automatic exposure
 * to complete steps within VTS - 4 as in i.MX ov5647_set_bandingfilter. */
static uint8_t hd24_value(const struct regval *e)
{
    switch (e->reg) {
    case 0x3036: return HD24_MULT;
    case 0x380d: return (uint8_t)HD24_HTS;
    case 0x3a09: return (uint8_t)HD24_B50;
    case 0x3a0b: return (uint8_t)HD24_B60;
    case 0x3a0d: return (HD24_VTS - 4) / HD24_B60;
    case 0x3a0e: return (HD24_VTS - 4) / HD24_B50;
    default: return e->value;
    }
}

/* Quiet LP11 idle after power-up and stream-off; stream-on clears clock gate
 * and channel mask (Linux ov5647_stream_on / ov5647_stream_off). */
static const struct regval quiet[] = {
    {0x3000, 0x0f}, {0x3001, 0xff}, {0x3002, 0xe4},
    {0x4800, 0x25}, {0x4202, 0x0f}, {0x300d, 0x01},
};
static const struct regval on[] = {
    {0x4800, 0x04}, {0x4202, 0x00}, {0x300d, 0x00}, {0x0100, 0x01},
};
static const struct regval off[] = {
    {0x4800, 0x25}, {0x4202, 0x0f}, {0x300d, 0x01},
};

int ov5647_mode_get(struct camera_mode *mode, enum ov5647_size size, uint32_t xclk_hz)
{
    if (!mode || (unsigned)size >= COUNT(modes) || (xclk_hz != 25000000u && xclk_hz != 24000000u)) return -1;
    /* Two DDR lanes carry four bits per link clock, ten bits per Bayer sample. */
    const int is_hd24 = hd24(size, xclk_hz);
    const uint32_t pixel = is_hd24 ? HD24_PIXEL : modes[size].pixel_hz_25mhz / 25u * (xclk_hz / 1000000u);
    *mode = (struct camera_mode){
        .xclk_hz = xclk_hz, .link_hz = pixel * 10u / 4u, .pixel_hz = pixel,
        .width = modes[size].width, .height = modes[size].height,
        .htotal = is_hd24 ? HD24_HTS : modes[size].htotal, .vtotal = is_hd24 ? HD24_VTS : modes[size].vtotal,
        .lanes = 2u, .virtual_channel = 0u, .csi_data_type = 0x2bu,
        .bytes_per_pixel = 2u, .size = size, .format = CAMERA_SBGGR10,
    };
    return 1;
}

static int fault(struct ov5647 *s) { s->state = OV5647_FAULT; return -1; }
static int time_ok(struct ov5647 *s)
{
    uint64_t n;
    return s->ops.now_us(s->context, &n) == 1 &&
           a733_deadline_admit(n, &s->now, s->deadline) ? 1 : fault(s);
}
static int delay(struct ov5647 *s, uint64_t us)
{
    if (us == UINT64_MAX || !a733_deadline_after(s->now, us + 1, &s->wait_until))
        return fault(s);
    return 0;
}
static int read_reg(struct ov5647 *s, uint16_t reg, uint8_t *v)
{
    return s->ops.read(s->context, s->token, OV5647_I2C_ADDR, reg, v, s->deadline);
}
static int write_reg(struct ov5647 *s, uint16_t reg, uint8_t v)
{
    return s->ops.write(s->context, s->token, OV5647_I2C_ADDR, reg, v, s->deadline);
}

/* Manual exposure uses sixteenths of a line. Share the wire encoding
 * between the standby sequence and a live group write. */
static const uint16_t exposure_regs[] = {0x3500, 0x3501, 0x3502, 0x350a, 0x350b};
static int write_exposure(struct ov5647 *s, unsigned i, uint32_t lines, uint32_t gain)
{
    const uint8_t value[] = {(uint8_t)(lines >> 12), (uint8_t)(lines >> 4), (uint8_t)(lines << 4),
                             (uint8_t)(gain >> 8), (uint8_t)gain};
    return write_reg(s, exposure_regs[i], value[i]);
}
static int control_time(struct ov5647 *s)
{
    return a733_camera_clock(s->ops.now_us, s->context, &s->now, s->deadline);
}

/* OV5647 section 6.3. Group access is write-only. Do not launch a
 * partial group, even when an ACK was lost on the very first write. */
int ov5647_set_exposure(struct ov5647 *s, uint32_t lines, uint32_t gain, uint64_t deadline)
{
    const int automatic = !lines && !gain;
    if (!s || s->state != OV5647_STREAMING || s->group_open ||
        (!automatic && !ov5647_valid_exposure(&s->mode, lines, gain))) return -1;
    s->deadline = deadline;
    uint8_t v;
    if (!control_time(s)) return -1;
    if (automatic && (read_reg(s, 0x3a00, &v) != 1 || (v & 5u) || !control_time(s))) return -1;
    s->group_open = 1;
    if (write_reg(s, 0x3208, 0) != 1 || !control_time(s)) return -1;
    if (write_reg(s, 0x3503, automatic ? 0 : 3) != 1 || !control_time(s)) return -1;
    for (unsigned i = 0; !automatic && i < COUNT(exposure_regs); ++i)
        if (write_exposure(s, i, lines, gain) != 1 || !control_time(s)) return -1;
    if (write_reg(s, 0x3208, 0x10) != 1) return -1;
    s->group_open = 0;
    return control_time(s) && write_reg(s, 0x3208, 0xa0) == 1 && control_time(s) ? 1 : -1;
}

int ov5647_get_exposure(struct ov5647 *s, uint32_t *lines, uint32_t *gain, int *automatic, uint64_t deadline)
{
    if (!s || s->state != OV5647_STREAMING || s->group_open || !lines || !gain || !automatic) return -1;
    s->deadline = deadline;
    uint8_t v[COUNT(exposure_regs)], mode;
    for (unsigned i = 0; i < COUNT(exposure_regs); ++i)
        if (!control_time(s) || read_reg(s, exposure_regs[i], &v[i]) != 1) return -1;
    if (!control_time(s) || read_reg(s, 0x3503, &mode) != 1 || !control_time(s)) return -1;
    if ((mode & 3u) != 0 && (mode & 3u) != 3) return -1;
    *lines = (v[0] & 15u) << 12 | v[1] << 4 | v[2] >> 4;
    *gain = (v[3] & 3u) << 8 | v[4];
    *automatic = !(mode & 3u);
    return 1;
}

int ov5647_init(struct ov5647 *s, const struct ov5647_ops *ops, void *context,
                enum ov5647_size size, uint32_t xclk_hz, int color_bars,
                uint32_t lines, uint32_t gain_x16)
{
    struct camera_mode mode;
    if (!s || !ops || ov5647_mode_get(&mode, size, xclk_hz) != 1 || s->initialized || s->state != OV5647_NEW ||
        (color_bars != 0 && color_bars != 1) ||
        a733_ranges_overlap_or_wrap(s, sizeof(*s), ops, sizeof(*ops)) ||
        (context && a733_ranges_overlap_or_wrap(s, sizeof(*s), context, 1)) ||
        !ops->now_us || !ops->acquire || !ops->pwdn || !ops->read ||
        !ops->write || !ops->receiver || !ops->release) return -1;
    if (!lines && !gain_x16) {
        lines = mode.vtotal - 4u;
        if (lines > 1000u) lines = 1000u;
        gain_x16 = 32;
    }
    if (!ov5647_valid_exposure(&mode, lines, gain_x16)) return -1;
    *s = (struct ov5647){
        .exposure_lines = (uint16_t)lines, .gain_x16 = (uint16_t)gain_x16,
        .ops = *ops, .context = context, .mode = mode,
        .test_pattern = (uint8_t)color_bars, .initialized = 1,
    };
    return 1;
}

static int begin(struct ov5647 *s, enum ov5647_state state, uint64_t deadline)
{
    if (!deadline || deadline <= s->now) return -1;
    s->state = state; s->deadline = deadline; s->index = 0; s->phase = 0;
    s->wait_until = 0;
    return 1;
}
int ov5647_open(struct ov5647 *s, uint64_t deadline)
{
    if (!s || !s->initialized || s->state != OV5647_NEW) return -1;
    return begin(s, OV5647_ACQUIRE, deadline);
}
int ov5647_start(struct ov5647 *s, uint64_t receiver, int automatic, uint64_t deadline)
{
    if (!s || !s->initialized || s->state != OV5647_READY || !receiver ||
        (s->receiver_token && s->receiver_token != receiver) ||
        !deadline || deadline <= s->now) return -1;
    s->receiver_token = receiver;
    s->automatic = !!automatic;
    return begin(s, OV5647_RECEIVER, deadline);
}
int ov5647_stop(struct ov5647 *s, uint64_t deadline)
{
    if (!s || !s->initialized || s->state != OV5647_STREAMING) return -1;
    return begin(s, OV5647_STOPPING, deadline);
}
int ov5647_close(struct ov5647 *s, uint64_t deadline)
{
    if (!s || !s->initialized || s->state != OV5647_READY) return -1;
    return begin(s, OV5647_RELEASING, deadline);
}

int ov5647_poll(struct ov5647 *s)
{
    int r;
    uint8_t v;
    uint64_t token;
    if (!s || !s->initialized || s->state == OV5647_FAULT) return -1;
    if (s->state == OV5647_READY || s->state == OV5647_STREAMING ||
        s->state == OV5647_CLOSED) return 1;
    if (s->state == OV5647_NEW) return -1;
    if (time_ok(s) != 1) return -1;
    if (s->wait_until) {
        if (s->now < s->wait_until) return 0;
        s->wait_until = 0;
    }
    switch (s->state) {
    case OV5647_ACQUIRE:
        token = s->token;
        r = s->ops.acquire(s->context, s->deadline, &token);
        if (s->token && token != s->token) return fault(s);
        if (!s->token) s->token = token;
        if (r < 0 || r > 1 || (r == 1 && !s->token) || time_ok(s) != 1)
            return fault(s);
        if (!r) return 0;
        s->state = OV5647_POWER_WAIT;
        return delay(s, 5000);
    case OV5647_POWER_WAIT:
        s->state = OV5647_PWDN;
        return 0;
    case OV5647_PWDN:
        r = s->ops.pwdn(s->context, s->token, 0, s->deadline);
        if (r != 1 || time_ok(s) != 1) return fault(s);
        /* Linux PWDN_ACTIVE_DELAY_MS = 20 ms before SCCB access. */
        s->state = OV5647_BUS_WAIT;
        return delay(s, 20000);
    case OV5647_BUS_WAIT:
        s->state = OV5647_IDENTIFY;
        return 0;
    case OV5647_IDENTIFY:
        r = read_reg(s, (uint16_t)(0x300a + s->index), &v);
        if (r != 1 || time_ok(s) != 1 || v != (s->index ? 0x47u : 0x56u))
            return fault(s);
        if (++s->index == 2) { s->index = 0; s->state = OV5647_QUIET; }
        return 0;
    case OV5647_QUIET:
        if (s->index == COUNT(quiet)) {
            s->index = 0; s->state = OV5647_READY;
            return 1;
        }
        r = write_reg(s, quiet[s->index].reg, quiet[s->index].value);
        if (r != 1 || time_ok(s) != 1) return fault(s);
        ++s->index;
        return 0;
    case OV5647_RECEIVER:
        r = s->ops.receiver(s->context, s->token, s->receiver_token,
                            &s->mode, s->deadline);
        if (r < 0 || r > 1 || time_ok(s) != 1) return fault(s);
        if (!r) return 0;
        s->index = 0; s->phase = 0; s->state = OV5647_CONFIGURE;
        return 0;
    case OV5647_CONFIGURE: {
        if (s->index < modes[s->mode.size].count) {
            const struct regval *e = &modes[s->mode.size].registers[s->index++];
            r = write_reg(s, e->reg, hd24(s->mode.size, s->mode.xclk_hz) ? hd24_value(e) : e->value);
            if (r != 1 || time_ok(s) != 1) return fault(s);
            /* Software reset completion has no readable self-clear bit in the
             * reference driver; hold 5 ms before the next register access. */
            if (e->reg == 0x0103) return delay(s, 5000);
            return 0;
        }
        /* All tables select manual exposure and gain (0x3503 = 3). As in Linux
         * ov5647_stream_on, apply the controls after the mode table, including
         * the binned 0x3212 write. Leave four lines before the frame ends.
         * Exposure is in sixteenths of a line, analogue gain in sixteenths of 1x. */
        const uint32_t lines = s->exposure_lines;
        switch (s->phase++) {
        case 0:
            r = read_reg(s, 0x0100, &v);
            if (r == 1 && (v & 1u)) r = -1;
            break;
        case 1: r = read_reg(s, 0x4814, &s->saved); break;
        case 2: r = write_reg(s, 0x4814, (uint8_t)(s->saved & ~0xc0u)); break;
        case 3: case 4: case 5: case 6: case 7:
            r = write_exposure(s, s->phase - 4u, lines, s->gain_x16); break;
        case 8: r = write_reg(s, 0x380e, (uint8_t)(s->mode.vtotal >> 8)); break;
        case 9: r = write_reg(s, 0x380f, (uint8_t)s->mode.vtotal); break;
        case 10: r = write_reg(s, 0x503d, s->test_pattern ? 0x80u : 0u); break;
        case 11:
            r = read_reg(s, 0x503d, &v);
            if (r == 1 && v != (s->test_pattern ? 0x80u : 0u)) r = -1;
            break;
        /* OV5647 sections 4.5 and 4.6. Before enabling automatic exposure and
         * gain, check that the control loop is unfrozen and night mode
         * cannot extend the frame. The mode tables set 0x3503 to 3, so
         * clearing both manual bits together preserves the other bits. */
        case 12:
            if (!s->automatic) goto configured;
            r = read_reg(s, 0x3a00, &v);
            if (r == 1 && (v & 0x05u)) r = -1;
            break;
        case 13: r = write_reg(s, 0x3503, 0); break;
        case 14:
            r = read_reg(s, 0x3503, &v);
            if (r == 1 && (v & 3u)) r = -1;
            break;
        default:
        configured:
            s->state = OV5647_STARTING; s->index = 0;
            return 0;
        }
        if (r != 1 || time_ok(s) != 1) return fault(s);
        return 0;
    }
    case OV5647_STARTING:
    case OV5647_STOPPING: {
        const int starting = s->state == OV5647_STARTING;
        if (s->group_open) {
            if (write_reg(s, 0x3208, 0x10) != 1 || time_ok(s) != 1) return fault(s);
            s->group_open = 0;
            return 0;
        }
        const unsigned count = starting ? COUNT(on) : COUNT(off);
        const struct regval *e = &(starting ? on : off)[s->index % count];
        if (s->index < count) r = write_reg(s, e->reg, e->value);
        else {
            r = read_reg(s, e->reg, &v);
            if (r == 1 && v != e->value) r = -1;
        }
        if (r != 1 || time_ok(s) != 1) return fault(s);
        if (++s->index == 2 * count) {
            s->state = starting ? OV5647_STREAMING : OV5647_READY;
            return 1;
        }
        return 0;
    }
    case OV5647_RELEASING:
        r = s->ops.release(s->context, s->token, s->deadline);
        if (r == 1) s->token = 0;
        if (r < 0 || r > 1 || time_ok(s) != 1) return fault(s);
        if (!r) return 0;
        s->state = OV5647_CLOSED;
        return 1;
    default:
        return fault(s);
    }
}
