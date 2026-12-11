/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_MEASURE_H
#define SUNSTONE_BT_MEASURE_H

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
#include "core_load.h"
#include "sunstone_ble.h"
#include <stddef.h>

struct bt_measure_start {
    unsigned generation;
    uint64_t ticks;
};

uint64_t bt_measure_ticks(void);
static inline struct bt_measure_start bt_measure_begin(void)
{
    const unsigned generation = core_load_generation();
    return (struct bt_measure_start){generation, bt_measure_ticks()};
}

void bt_measure_setup(unsigned core, unsigned baud);
void bt_measure_interrupt(void);
void bt_measure_fifo(struct bt_measure_start, size_t rx, size_t tx);
void bt_measure_record(struct bt_measure_start, unsigned type, size_t bytes, int owner);
int bt_measure_snapshot(struct ss_bluetooth_measurement *);
#else
#define bt_measure_setup(core, baud) ((void)0)
#define bt_measure_interrupt() ((void)0)
#define bt_measure_fifo(start, rx, tx) ((void)0)
#define bt_measure_record(start, type, bytes, owner) ((void)0)
#endif

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
#define BT_MEASURE_BEGIN(name) const struct bt_measure_start name = bt_measure_begin()
#else
#define BT_MEASURE_BEGIN(name) ((void)0)
#endif
#endif
