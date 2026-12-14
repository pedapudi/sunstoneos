#ifndef SUNSTONE_A733_FAULT_ORDER_H
#define SUNSTONE_A733_FAULT_ORDER_H
/* Device faults numbered in the order they happen, on any core.
 *
 * Purpose: the first fault must be told from its consequences. When one device faults, others that used what it held
 * may fault after it; the record has to name the first by time, not by the order in which owners report (on 3-3 a
 * radio's knock-on fault took the record from the SD fault that caused it). A driver takes a number once, at its first
 * fault, and keeps it with its fault record; whoever reports faults reports them in number order.
 *
 * The counter is a weak definition so that every image and host check that includes this header links one copy
 * without a separate source file. Numbers start at 1; 0 means "no fault". The counter wraps only after 2^32 faults. */
#include <stdatomic.h>
#include <stdint.h>

__attribute__((weak)) atomic_uint a733_fault_order_counter;

/* Take the next fault number; call once per fault, at the first fault only. */
static inline uint32_t a733_fault_order_next(void)
{
    return atomic_fetch_add_explicit(&a733_fault_order_counter, 1u, memory_order_relaxed) + 1u;
}
/* Keep the first number: *order is the driver's own field, zero until its first fault. */
static inline uint32_t a733_fault_order_take(uint32_t *order)
{
    if (!*order) *order = a733_fault_order_next();
    return *order;
}
#endif
