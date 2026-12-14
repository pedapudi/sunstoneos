#ifndef SUNSTONE_A733_BOARD_H
#define SUNSTONE_A733_BOARD_H
/* Orange Pi Zero 3W (Allwinner A733) board facts for the OS image: what the board is wired as and what the stages
 * before the OS leave programmed. They are compile-time constants, each with its source. A driver configures its device
 * from them; none of them is a permission. The standalone bring-up images keep their own session records
 * (include/a733_board_application.h). */
#include <stdint.h>

/* Bus fabric as boot0 and the FEL ROM both leave it: the masked selector words of AHB (CCU 0x500), NSI (0x580) and
 * MBUS (0x588) and the rates they give. Source: the reviewed control session
 * ~/.cache/sunstoneos/evidence/wdt-breadcrumbs-1031/control/offline-proof/prepared/board/session-template.bin
 * (SHA-256 777113d67f5e9da2b8230ef0b3324df4e9bf8b8d70b44af817e013cde828bed7). The clock provider holds these words
 * shared for every bus client, so a driver that needs another rate has a real conflict to report. */
#define A733_BOARD_FABRIC {UINT32_C(0x03000002), UINT32_C(0x83000000), UINT32_C(0x81000000)}
#define A733_BOARD_FABRIC_HZ {200000000u, 600000000u, 600000000u}

/* Owner tokens of the clock, rail and pin providers: one fixed value per driver, distinct from every other, so that a
 * lease names who holds it. 101 to 114 are the identities the reviewed sessions used; the others are the constants
 * their drivers already carried. */
/* The radio's wiring identity: the radio platform matches it against the Bluetooth stop record's (a733_radio_platform.c
 * bluetooth_stop). Type-C and USB2 no longer take a topology or recovery identity. */
#define A733_BOARD_TOPOLOGY UINT64_C(101)
#define A733_BOARD_PMIC_OWNER UINT64_C(105)
#define A733_BOARD_USB0_OWNER UINT64_C(106)
#define A733_BOARD_THERMAL_OWNER UINT64_C(107)
#define A733_BOARD_THERMAL_HANDOFF UINT64_C(108)
#define A733_BOARD_CPU_OWNER UINT64_C(109)
#define A733_BOARD_TYPEC_OWNER UINT64_C(110)
#define A733_BOARD_USB2_OWNER UINT64_C(111)
#define A733_BOARD_LATCH_L_IDENTITY UINT64_C(112)
#define A733_BOARD_LATCH_L_OWNER UINT64_C(113)
#define A733_BOARD_AUDIO_OWNER UINT64_C(114)
#define A733_BOARD_NPU_OWNER UINT64_C(8504805823118237562) /* checks/data/npu-session-template/session.bin */
/* The radio module's pin-latch identity and owner on bank M (tools/radio_scan_prepare.py PM_OWNER). */
#define A733_BOARD_LATCH_M_IDENTITY UINT64_C(115)
#define A733_BOARD_LATCH_M_OWNER UINT64_C(0x5241444f504d)

/* PCK-600 power-controller clients: the USB2 host 2, the NPU 1, the GPU 7 (apps/os/os.h OS_GPU_CLIENT). */
#define A733_BOARD_USB2_PCK_CLIENT 2u
#define A733_BOARD_NPU_PCK_CLIENT 1u

/* PMIC TWI pins PL0 and PL1 in a733_pin_config order (function, pull, drive): function 2 (S_TWI0), pull-up, drive 1.
 * Source: the reviewed control session above (pmic_pins 02 01 01 02 01 01); boot0 programs them to talk to the PMIC. */
#define A733_BOARD_PMIC_PINS {{2, 1, 1}, {2, 1, 1}}
/* USB supplies as the PMIC is programmed at handoff, in microvolts: DCDC1 and DC1SW2 3.3 V, which the SD path reads
 * on every passing storage run; DCDC9 1.24 V (register 0x1a = 0xc8) and ELDO6 0.8 V (0x3f = 0x0c), the PMIC rail
 * probe's reads on the 3-3 board (docs/power.md), which the vendor device tree leaves as the boot firmware set them
 * (sun60i-a733-orangepi-zero3w.dts: 0.5 to 3.4 V, boot-on); CLDO5 1.8 V, the vendor tree's serdes1v8 supply, which
 * the SD path reads enabled at 1.8 V (drivers/storage/a733_mmc_platform.c). No stage before the OS writes them, so a
 * FEL and a card boot hand over the same values, and the OS writes none: the rails are shared by SD0, USB0 and the
 * USB2 host for the whole boot, so no one of them may change a rail the others run on (drivers/usb/a733_usb2_platform.c
 * SUPPLY). Each reads the rails and stops when a PHY's supply is not this value, because enabling a PHY on another
 * voltage is outside what the board was built with. */
#define A733_BOARD_USB_SUPPLY_UV {3300000u, 3300000u, 1240000u, 800000u, 1800000u}
/* USB0's 24 MHz reference comes up cold: the OS enables it (drivers/usb/a733_usb_platform.c A733_USB_COLD_REFERENCE). */
#define A733_BOARD_USB0_COLD_REFERENCE 1u

/* VBUS of the Type-C port as a source. 4750 to 5500 mV: the USB Type-C vSafe5V range of the board's TYPEC16 input,
 * which the SY6280 switches to VBUS_TYPEC (schematic v1.2 sheet 11, docs/typec.md). 500 mA: the USB 2.0 default
 * current; the SY6280's 4.7 kOhm ISET resistor sets a nominal 1.45 A limit (data sheet 1.0E: 6800/RSET). 800 mV: the
 * vSafe0V bound the FUSB302 code-0 VBUS comparator must stay under; its nominal threshold is 420 mV with no published
 * tolerance, so this states the requirement, not a measurement. The FUSB302 Device ID and the DWC_usb31 revision are
 * read, not expected: 0 admits the identities the drivers support and each boot records what it read. */
#define A733_BOARD_SOURCE_MIN_MV 4750u
#define A733_BOARD_SOURCE_MAX_MV 5500u
#define A733_BOARD_SOURCE_MA 500u
#define A733_BOARD_ZERO_THRESHOLD_MAX_MV 800u
#define A733_BOARD_FUSB_DEVICE_ID 0u
#define A733_BOARD_USB2_REVISION 0u

/* Thermal sensor limits as hardware codes for each of the five sensors: hot 1400, hysteresis 1600, critical 1000
 * (a lower code is hotter). Source: the reviewed control session above, whose values are the vendor trip points. Every
 * sensor raises its alarm and its critical interrupt. */
#define A733_BOARD_THERMAL_SENSORS 5u
#define A733_BOARD_THERMAL_LIMITS {1400, 1600, 1000}
#define A733_BOARD_THERMAL_ALARM_MASK 31u
#define A733_BOARD_THERMAL_CRITICAL_MASK 31u
#endif
