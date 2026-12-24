/* SPDX-License-Identifier: GPL-2.0-only */
#include "sunstone_board.h"
#include "camera_sensor.h"
#include "sunstone_display.h"
#include "a733_pins.h"
#include "a733_twi.h"
#include "a733_rail_leases.h"
#include "a733_i2c_bus.h"

/* V1.2 schematic sheets 13 and 17, recorded in docs/board-wiring.md.
 * The reference camera module uses two of each connector's four lanes.
 * Module supplies and optional RESET wiring require the module's own
 * description: UINT16_MAX denotes an unspecified supply, never rail zero. */
static const struct camera_sensor_bus cameras[] = {
    {.port=0,.parser=0,.lanes=2,.virtual_channel=0,
     .i2c_controller=A733_TWI_MAIN11,.i2c_address=0x3c,.mclk=1,.xclk_hz=24000000,
     .pwdn={A733_PIN_E,6,1,1},.reset={0,0,0,0},
     .csi={{A733_PIN_K,0,2},{A733_PIN_K,1,2},{A733_PIN_K,2,2},{A733_PIN_K,3,2},
           {A733_PIN_K,4,2},{A733_PIN_K,5,2},{A733_PIN_K,6,2},{A733_PIN_K,7,2},
           {A733_PIN_K,8,2},{A733_PIN_K,9,2}},
     .mclk_pin={A733_PIN_E,5,2},.i2c_scl={A733_PIN_E,7,8},.i2c_sda={A733_PIN_E,8,8},
     .regulator={UINT16_MAX,UINT16_MAX,UINT16_MAX},
     .power_hold_us=5000,.reset_hold_us=1000,.bus_hold_us=20000},
    {.port=1,.parser=1,.lanes=2,.virtual_channel=0,
     .i2c_controller=A733_TWI_MAIN9,.i2c_address=0x3c,.mclk=2,.xclk_hz=24000000,
     .pwdn={A733_PIN_E,10,1,1},.reset={0,0,0,0},
     .csi={{A733_PIN_K,10,2},{A733_PIN_K,11,2},{A733_PIN_K,12,2},{A733_PIN_K,13,2},
           {A733_PIN_K,14,2},{A733_PIN_K,15,2},{A733_PIN_K,16,2},{A733_PIN_K,17,2},
           {A733_PIN_K,18,2},{A733_PIN_K,19,2}},
     .mclk_pin={A733_PIN_E,9,2},.i2c_scl={A733_PIN_E,14,8},.i2c_sda={A733_PIN_E,15,8},
     .regulator={UINT16_MAX,UINT16_MAX,UINT16_MAX},
     .power_hold_us=5000,.reset_hold_us=1000,.bus_hold_us=20000}
};
static const char *const sensors[] = {"ov5640"};
/* NULL panels describe the unpopulated connector, not a selected accessory. */
static const struct sunstone_display_port displays[] = {
    {.name="mini-HDMI",.connector=SUNSTONE_DISPLAY_HDMI,.controller=0},
    {.name="TYPEC24",.connector=SUNSTONE_DISPLAY_DP,.controller=0,
     .lanes=4,.lane_map={0,1,2,3},.resource_id=1},
    {.name="LCD",.connector=SUNSTONE_DISPLAY_DSI,.controller=1,
     .lanes=4,.lane_map={0,1,2,3}}
};
static const struct sunstone_usb_port usb[] = {
    {.name="TYPEC24",.controller=2,.typec_i2c_controller=A733_TWI_R1,
     .typec_address=0x22,.vbus_bank=A733_PIN_L,.vbus_pin=8,.vbus_active_high=1,
     .irq_bank=A733_PIN_L,.irq_pin=9,.scl_bank=A733_PIN_L,.scl_pin=12,
     .sda_bank=A733_PIN_L,.sda_pin=13,.i2c_function=3,
     .supplies={A733_RAIL_DCDC1,A733_RAIL_DC1SW2}}
};
/* Header I2C. The function numbers are the manual's multiplexing tables 18-29,
 * 18-31 and 18-38: TWI0 and TWI1 are function 8 on PB, TWI2 and TWI3 are
 * function 2 on PE (shared with SPI3), and S_TWI2 is function 3 on PL4 and PL5.
 * The device tree places S_TWI2 on PL10 and PL11, which the schematic routes to
 * the Type-C sideband pins; the schematic's header pins 27 and 28 use PL5 and PL4.
 * No device is attached; the port enables the SoC pull-up because this record
 * holds no external pull-up for these nets. */
static const struct sunstone_i2c_route i2c[] = {
    {"i2c0",A733_I2C_TWI0,A733_PIN_B,2,3,8,5,3},
    {"i2c1",A733_I2C_TWI1,A733_PIN_B,7,8,8,40,38},
    {"i2c2",A733_I2C_TWI2,A733_PIN_E,1,2,2,23,19},
    {"i2c3",A733_I2C_TWI3,A733_PIN_E,3,4,2,21,26},
    {"s-i2c2",A733_I2C_S_TWI2,A733_PIN_L,4,5,3,28,27}
};
/* Header TX/RX pairs (sheet 18). UART6 uses PE0/PE1 function 8 (PE_CFG0).
 * The pin manager excludes SPI3 while UART6 holds that pair. UART0 and
 * UART1 belong to the console and Bluetooth. Zero function means loopback only. */
static const struct sunstone_serial_route serial[] = {
    {"uart2",2,A733_PIN_B,2,0,1,11,13},
    {"uart3",3,0,0,0,0,0,0},
    {"uart4",4,0,0,0,0,0,0},
    {"uart5",5,0,0,0,0,0,0},
    {"uart6",6,A733_PIN_E,8,0,1,24,23},
    {"s-uart0",7,0,0,0,0,0,0},
    {"s-uart1",8,0,0,0,0,0,0}
};
/* Header GPIO and PWM: the five PD pads the schematic (sheet 18) puts on header pins 22, 32, 36, 33 and 37, which carry PWM0
 * channels 0 to 4 as function 7 (manual tables 18-26 and 18-27). The pads' other functions are LCD0, LVDS0, DSI0 and EINK data
 * lines, which the board does not use. PD0 to PD4 are in the PD bank, supplied from SWOUT2 (DC1SW2) at 3.3 V, the level the
 * SoC's bank detector reports (docs/board-wiring.md, header logic level); no device is attached. */
static const struct sunstone_header_pin header_pins[] = {
    {"PD0",22,A733_PIN_D,0,0,7},
    {"PD1",32,A733_PIN_D,1,1,7},
    {"PD2",36,A733_PIN_D,2,2,7},
    {"PD3",33,A733_PIN_D,3,3,7},
    {"PD4",37,A733_PIN_D,4,4,7},
    /* Other 3.3 V header pads (sheet 18, docs/board-wiring.md). PB9/PB10 stay with the console. */
    {"PB0",11,A733_PIN_B,0,UINT8_MAX,UINT8_MAX},
    {"PB1",13,A733_PIN_B,1,UINT8_MAX,UINT8_MAX},
    {"PB2",5,A733_PIN_B,2,UINT8_MAX,UINT8_MAX},
    {"PB3",3,A733_PIN_B,3,UINT8_MAX,UINT8_MAX},
    {"PB4",7,A733_PIN_B,4,UINT8_MAX,UINT8_MAX},
    {"PB5",12,A733_PIN_B,5,UINT8_MAX,UINT8_MAX},
    {"PB6",35,A733_PIN_B,6,UINT8_MAX,UINT8_MAX},
    {"PB7",40,A733_PIN_B,7,UINT8_MAX,UINT8_MAX},
    {"PB8",38,A733_PIN_B,8,UINT8_MAX,UINT8_MAX},
    {"PE0",24,A733_PIN_E,0,UINT8_MAX,UINT8_MAX},
    {"PE1",23,A733_PIN_E,1,UINT8_MAX,UINT8_MAX},
    {"PE2",19,A733_PIN_E,2,UINT8_MAX,UINT8_MAX},
    {"PE3",21,A733_PIN_E,3,UINT8_MAX,UINT8_MAX},
    {"PE4",26,A733_PIN_E,4,UINT8_MAX,UINT8_MAX},
    {"PE11",15,A733_PIN_E,11,UINT8_MAX,UINT8_MAX},
    {"PE12",29,A733_PIN_E,12,UINT8_MAX,UINT8_MAX},
    {"PE13",31,A733_PIN_E,13,UINT8_MAX,UINT8_MAX},
    {"PL2",16,A733_PIN_L,2,UINT8_MAX,UINT8_MAX},
    {"PL3",18,A733_PIN_L,3,UINT8_MAX,UINT8_MAX},
    {"PL4",28,A733_PIN_L,4,UINT8_MAX,UINT8_MAX},
    {"PL5",27,A733_PIN_L,5,UINT8_MAX,UINT8_MAX},
    /* The fan connector's switch, off the header: PD5 drives Q2's gate through R89 (schematic sheet 5, docs/pwm.md),
     * PWM0-5 at function 7 (manual table 18-31). Position 0 names it (SS_PWM_FAN). */
    {"PD5",0,A733_PIN_D,5,5,7}
};
/* SPI3 on the 40-pin header: PE1 clock (23), PE2 MOSI (19), PE3 MISO (21), PE0 CS0 (24), PE4 CS1 (26), function 5
 * (board manual V1.0 section 3.16.3; vendor device tree spi3_pin_default). */
static const struct sunstone_spi_route spi[] = {
    {"spi3",3,A733_PIN_E,5,1,2,3,{0,4},23,19,21,{24,26}}
};
const struct ss_cpu_policy sunstone_orangepi_zero3w_cpu_policy = {
    .admitted=0xff,.reserved=0,.service=0xff,.application=0xff,.irq=0xff
};
static const struct sunstone_board_description board = {
    .name="Orange Pi Zero 3W V1.2",
    .cpu_policy=&sunstone_orangepi_zero3w_cpu_policy,
    .camera=cameras,.camera_count=sizeof(cameras)/sizeof(cameras[0]),
    .camera_sensors=sensors,.camera_sensor_count=sizeof(sensors)/sizeof(sensors[0]),
    .display_ports=displays,.display_port_count=sizeof(displays)/sizeof(displays[0]),
    .usb_ports=usb,.usb_port_count=sizeof(usb)/sizeof(usb[0]),
    .i2c_routes=i2c,.i2c_route_count=sizeof(i2c)/sizeof(i2c[0]),
    .serial_routes=serial,.serial_route_count=sizeof(serial)/sizeof(serial[0]),
    .header_pins=header_pins,.header_pin_count=sizeof(header_pins)/sizeof(header_pins[0]),
    .spi_routes=spi,.spi_route_count=sizeof(spi)/sizeof(spi[0])
};
const struct sunstone_board_description *sunstone_board_orangepi_zero3w(void)
{ return &board; }
