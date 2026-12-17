/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_CAMERA_SENSOR_H
#define SUNSTONE_CAMERA_SENSOR_H
#include <stddef.h>
#include <stdint.h>

enum camera_pixel_format { CAMERA_UYVY, CAMERA_YUYV, CAMERA_SBGGR8, CAMERA_SBGGR10 };
struct camera_mode {
    uint32_t xclk_hz,link_hz,pixel_hz;
    uint16_t width,height,htotal,vtotal;
    uint8_t lanes,virtual_channel,csi_data_type,bytes_per_pixel;
    uint8_t size,format; /* Driver mode index; enum camera_pixel_format. */
};
struct camera_pin { uint8_t bank,pin,function; };
struct camera_gpio { uint8_t bank,pin,active_high,present; };
/* Electrical wiring belongs to the board/module description. Regulator IDs
 * name existing platform supplies; this class never programs their voltage.
 * acquire establishes stable rails/XCLK, PWDN asserted and RESET asserted if
 * present. power/reset/bus holds are minimum microseconds after each effect.
 * i2c_address is the one admitted module address: no bus-wide address scan. */
struct camera_sensor_bus {
    uint8_t port,parser,lanes,virtual_channel;
    uint8_t i2c_controller,i2c_address,mclk;
    uint32_t xclk_hz;
    struct camera_gpio pwdn,reset;
    uint16_t regulator[3];
    uint32_t power_hold_us,reset_hold_us,bus_hold_us;
    struct camera_pin csi[10],mclk_pin,i2c_scl,i2c_sda;
};
#endif
