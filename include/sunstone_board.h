/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SUNSTONE_BOARD_H
#define SUNSTONE_BOARD_H
#include <stddef.h>
#include <stdint.h>
#include "sunstone_cpu_topology.h"
struct camera_sensor_bus;
struct sunstone_display_port;
/* Wiring and module selection describe a board configuration. They do not
 * establish attachment, electrical compatibility or session authority. */
struct sunstone_usb_port {
    const char *name;
    uint8_t controller, typec_i2c_controller, typec_address;
    uint8_t vbus_bank, vbus_pin, vbus_active_high;
    uint8_t irq_bank, irq_pin, scl_bank, scl_pin, sda_bank, sda_pin, i2c_function;
    uint8_t supplies[2];
    uint32_t supply_uv;
};
/* A two-wire controller routed to the 40-pin header. bus is an enum a733_i2c_bus_id
 * value (include/a733_i2c_bus.h). The header numbers are the physical positions in
 * the board manual V1.0 section 3.16.4 and the V1.2 schematic sheet 17. */
struct sunstone_i2c_route {
    const char *name;
    uint8_t bus, bank, scl_pin, sda_pin, function, header_scl, header_sda;
};
/* A UART the class may grant (include/sunstone_serial.h). port is the number in include/a733_uart_bus.h. A port the board
 * routes alone to the 40-pin header has its pad bank (enum a733_pin_bank), the multiplexing function that selects the UART
 * (manual tables 18-27 to 18-38), the TX and RX pin numbers and their physical header positions (board manual V1.0 section
 * 3.16.4); function 0 means the board does not route it, and that port is granted in loopback mode only, which uses no pin.
 * The console UART0 and the Bluetooth UART1 have no entry, so they are never granted. */
struct sunstone_serial_route {
    const char *name;
    uint8_t port, bank, function, tx_pin, rx_pin, header_tx, header_rx;
};
/* An SPI controller routed to the board's pins (include/sunstone_spi.h). port is the controller's number (SPI0 to SPI4),
 * function the pins' multiplexing function, and the header numbers the physical positions (board manual V1.0 section
 * 3.16.3); a chip select of UINT8_MAX is not routed. */
struct sunstone_spi_route {
    const char *name;
    uint8_t port, bank, function, clock_pin, mosi_pin, miso_pin, cs_pin[2];
    uint8_t header_clock, header_mosi, header_miso, header_cs[2];
};
/* A pin of the 40-pin header that the GPIO and PWM classes offer (include/sunstone_gpio.h, include/sunstone_pwm.h): its physical
 * position in the board manual V1.0 section 3.16.4 and the V1.2 schematic sheet 17, its pad, and the PWM0 channel and pin function
 * that reach it (UINT8_MAX: none). The pad's only other functions are display data lines the board does not use. Position 0 is
 * the fan connector's switch, the one board pad the classes offer that is not on the header (SS_PWM_FAN). */
struct sunstone_header_pin {
    const char *name;
    uint8_t header, bank, pin, pwm_channel, pwm_function;
};
/* The GIC's interrupt IDs: 32 * (GICD_TYPER.ITLinesNumber + 1). ITLinesNumber reads 8 on the board
 * (docs/hardware/a733-facts.json, gic.dist.gicd_typer.itlinesnumber), so INTIDs run 0 to 287 and the SPIs 32 to 287.
 * Tables indexed by SPI take their size from it. */
#define SUNSTONE_BOARD_GIC_LINES 288u
struct sunstone_board_description {
    const char *name;
    const struct ss_cpu_policy *cpu_policy;
    const struct camera_sensor_bus *camera;
    size_t camera_count;
    const char *const *camera_sensors;
    size_t camera_sensor_count;
    const struct sunstone_display_port *display_ports;
    size_t display_port_count;
    const struct sunstone_usb_port *usb_ports;
    size_t usb_port_count;
    const struct sunstone_i2c_route *i2c_routes;
    size_t i2c_route_count;
    const struct sunstone_serial_route *serial_routes;
    size_t serial_route_count;
    const struct sunstone_header_pin *header_pins;
    size_t header_pin_count;
    const struct sunstone_spi_route *spi_routes;
    size_t spi_route_count;
};
extern const struct ss_cpu_policy sunstone_orangepi_zero3w_cpu_policy;
const struct sunstone_board_description *sunstone_board_orangepi_zero3w(void);
#endif
