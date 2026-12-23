#ifndef SUNSTONE_BOARD_SLOTS_H
#define SUNSTONE_BOARD_SLOTS_H

/* Creation order and indices into struct board_application. The supervisor
 * uses its own task IDs in os-services.h. */
enum board_task_slot {
    BOARD_SLOT_PMIC,
    BOARD_SLOT_USB0,
    BOARD_SLOT_TYPEC,
    BOARD_SLOT_POWER,
    BOARD_SLOT_USB2,
#ifndef SUNSTONE_OMIT_RADIO
    BOARD_SLOT_RADIO,
    BOARD_SLOT_NETWORK,
#endif
    BOARD_SLOT_SUPERVISOR,
    BOARD_SLOT_COUNT
};

#endif
