/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_measure.h"
#include <stdatomic.h>

struct measured_span {
    _Atomic uint64_t count, interrupted, ticks, largest;
};

/* The radio task alone writes the sequence and the protected counts. The
 * masked UART ISR writes its own count independently. */
static struct {
    atomic_uint sequence, core, baud;
    _Atomic uint64_t irq, rx, tx, events, acl, payload;
    struct measured_span path[SS_BT_MEASURE_PATHS];
} measurements;

#ifdef __aarch64__
uint64_t bt_measure_ticks(void)
{
    uint64_t ticks;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(ticks) :: "memory");
    return ticks;
}
#endif

void bt_measure_setup(unsigned core, unsigned baud)
{
    atomic_store_explicit(&measurements.core, core, memory_order_relaxed);
    atomic_store_explicit(&measurements.baud, baud, memory_order_release);
}

static void add(_Atomic uint64_t *field, uint64_t amount)
{
    /* Each field has a single writer. */
    const uint64_t value = atomic_load_explicit(field, memory_order_relaxed);
    atomic_store_explicit(field, value + amount, memory_order_relaxed);
}

void bt_measure_interrupt(void)
{
    add(&measurements.irq, 1);
}

static void begin_update(void)
{
    const unsigned previous = atomic_load_explicit(&measurements.sequence, memory_order_relaxed);
    atomic_store_explicit(&measurements.sequence, previous + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
}

static void end_update(void)
{
    const unsigned previous = atomic_load_explicit(&measurements.sequence, memory_order_relaxed);
    atomic_store_explicit(&measurements.sequence, previous + 1u, memory_order_release);
}

static void account(struct measured_span *span, struct bt_measure_start start,
                    uint64_t end, unsigned generation)
{
    add(&span->count, 1);
    if (generation != start.generation || (generation & 1u)) {
        add(&span->interrupted, 1);
        return;
    }
    const uint64_t elapsed = end - start.ticks;
    add(&span->ticks, elapsed);
    if (elapsed > atomic_load_explicit(&span->largest, memory_order_relaxed))
        atomic_store_explicit(&span->largest, elapsed, memory_order_relaxed);
}

void bt_measure_fifo(struct bt_measure_start start, size_t rx, size_t tx)
{
    if (!rx && !tx)
        return;
    const uint64_t end = bt_measure_ticks();
    const unsigned generation = ss_account_core0_generation();
    begin_update();
    add(&measurements.rx, rx);
    add(&measurements.tx, tx);
    account(&measurements.path[SS_BT_MEASURE_FIFO], start, end, generation);
    end_update();
}

void bt_measure_record(struct bt_measure_start start, unsigned type, size_t bytes, int owner)
{
    const uint64_t end = bt_measure_ticks();
    const unsigned generation = ss_account_core0_generation();
    if (type != 4u && type != 2u)
        return;
    const unsigned event = type == 4u;
    const unsigned path = owner ? (event ? SS_BT_MEASURE_OWNER_EVENT : SS_BT_MEASURE_OWNER_ACL)
                                : (event ? SS_BT_MEASURE_HCI_EVENT : SS_BT_MEASURE_HCI_ACL);
    begin_update();
    if (!owner) {
        if (event)
            add(&measurements.events, 1);
        else {
            add(&measurements.acl, 1);
            add(&measurements.payload, bytes - 4u); /* HCI ACL header */
        }
    }
    account(&measurements.path[path], start, end, generation);
    end_update();
}

int bt_measure_snapshot(struct ss_bluetooth_measurement *out)
{
    const unsigned sequence = atomic_load_explicit(&measurements.sequence, memory_order_acquire);
    struct ss_bluetooth_measurement sample;
    sample.baud = atomic_load_explicit(&measurements.baud, memory_order_acquire);
    if ((sequence & 1u) || !sample.baud)
        return 0;
    sample.core = atomic_load_explicit(&measurements.core, memory_order_relaxed);
    sample.rx_bytes = atomic_load_explicit(&measurements.rx, memory_order_relaxed);
    sample.tx_bytes = atomic_load_explicit(&measurements.tx, memory_order_relaxed);
    sample.hci_events = atomic_load_explicit(&measurements.events, memory_order_relaxed);
    sample.acl_packets = atomic_load_explicit(&measurements.acl, memory_order_relaxed);
    sample.acl_payload_bytes = atomic_load_explicit(&measurements.payload, memory_order_relaxed);
    for (unsigned i = 0; i < SS_BT_MEASURE_PATHS; ++i) {
        const struct measured_span *span = &measurements.path[i];
        sample.path[i] = (struct ss_bluetooth_measure_span){
            .count = atomic_load_explicit(&span->count, memory_order_relaxed),
            .interrupted = atomic_load_explicit(&span->interrupted, memory_order_relaxed),
            .cpu_ticks = atomic_load_explicit(&span->ticks, memory_order_relaxed),
            .max_ticks = atomic_load_explicit(&span->largest, memory_order_relaxed),
        };
    }
    atomic_thread_fence(memory_order_acquire);
    if (sequence != atomic_load_explicit(&measurements.sequence, memory_order_relaxed))
        return 0;
    sample.uart_interrupts = atomic_load_explicit(&measurements.irq, memory_order_relaxed);
    *out = sample;
    return 1;
}
