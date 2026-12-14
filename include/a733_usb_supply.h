#ifndef SUNSTONE_A733_USB_SUPPLY_H
#define SUNSTONE_A733_USB_SUPPLY_H
#include <stdint.h>
#include "a733_rail_leases.h"

/* Whether a PMIC output's programmed voltage (uv) is one its USB consumers are specified for. USB0 (platform/a733/
 * native_usb.c), the USB2 host (drivers/usb/a733_usb2_platform.c) and the Type-C controller (platform/a733/
 * typec_native.c) read the outputs and write none, since every one is shared with a service that holds it for the
 * whole boot. Which pins each output feeds is the board schematic v1.2, sheet 6 (AXP318). The ranges are the published
 * ones, and where none is published the check is the typical value, not a margin of our own:
 * - DC1SW2 (and DCDC1, its source) feeds VCC33-USB, VCC33-18-USB and VCC-PL, which also powers the FUSB302 (VDD_3/4,
 *   sheet 11). The A733 datasheet V0.93, table 5-2 (recommended operating conditions), gives these 3.3 V typical with
 *   minimum and maximum TBD; table 5-1 gives only the absolute maximum, 3.63 V. The FUSB302 data sheet Rev. 2 gives
 *   VDD 3.0 to 5.5 V for its electrical parameters (recommended operating conditions, note 3). 3.3 V is the one value
 *   both publish.
 * - ELDO6 feeds VDD08-USB: 0.744 to 0.88 V (table 5-1, which gives this one rail a range rather than -0.3 V). DCDC9 is
 *   ELDO6's input (ELDO-INPUT) and feeds no USB pin: it must be above ELDO6's output. The AXP318 dropout is not in the
 *   pinned sources, so no margin is claimed. eldo_in_uv is DCDC9's reading, taken before ELDO6's.
 * - CLDO5 feeds AVDD-H-COMB0, the combo PHY's high-voltage supply: 1.8 V typical, minimum and maximum TBD (table 5-2).
 * - DCDC2 feeds VDD-COMB0 with VDD-SYS: 0.8 V typical, minimum and maximum TBD (table 5-2). The schematic's VDD-COMB0
 *   has no row of that name; AVDD-D-COMB0 (0.744 to 0.88 V, table 5-1) is the likely ball, which is unconfirmed. */
static inline int a733_usb_supply_ok(enum a733_rail rail, uint32_t uv, uint32_t eldo_in_uv)
{
    switch (rail) {
    case A733_RAIL_DCDC1: case A733_RAIL_DC1SW2: return uv == 3300000u;
    case A733_RAIL_DCDC9: return 1;
    case A733_RAIL_ELDO6: return uv >= 744000u && uv <= 880000u && eldo_in_uv > uv;
    case A733_RAIL_CLDO5: return uv == 1800000u;
    case A733_RAIL_DCDC2: return uv == 800000u;
    default: return 0;
    }
}
#endif
