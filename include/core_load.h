#ifndef SUNSTONE_CORE_LOAD_H
#define SUNSTONE_CORE_LOAD_H
#include <stdint.h>
/* These sizes belong to the radio timeline wire format. Overflow identities
 * share its final slot. The registry itself keeps one identity per object. */
#define CORE_LOAD_TASKS 32u
#define CORE_LOAD_IRQS 16u
#define CORE_LOAD_NAME 12u
struct core_load_report {
    uint32_t span_us; /* since the previous report */
    unsigned tasks, irqs;
    struct { char name[CORE_LOAD_NAME]; uint32_t us; uint8_t index, first; } task[CORE_LOAD_TASKS];
    struct { uint32_t id, us, count; } irq[CORE_LOAD_IRQS];
};
struct core_load_item;
struct core_load_cursor {
    struct core_load_item *task, *irq;
    uint64_t at;
};
void core_load_close(struct core_load_cursor *);
void core_load_take(struct core_load_cursor *, struct core_load_report *);
#endif
