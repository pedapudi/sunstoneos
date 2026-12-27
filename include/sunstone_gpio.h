#ifndef SUNSTONE_GPIO_H
#define SUNSTONE_GPIO_H
/* Header GPIO class (docs/designs/header-gpio-pwm.md). An application opens a pin of the 40-pin header by its physical position
 * (the board description, drivers/board/orangepi_zero3w.c, lists the positions the class offers) as an input, an output or an
 * edge-interrupt input. The OS takes the pin lease and the pin's configuration at open and gives the pin back, in the state it
 * inherited, at close. A pin another function owns (a PWM output, a UART) is not offered to GPIO at the same time.
 *
 * A call returns when it is done: 1, or -1 refused or failed. The calling task sleeps meanwhile; the register work runs in the OS
 * owner task, which serves the calls of several tasks in order. An edge interrupt is stamped with the system counter in its handler and the handler wakes the
 * application. Nothing polls except ss_gpio_watch, a bounded diagnostic that samples a pad in a loop. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum ss_gpio_mode { SS_GPIO_INPUT = 0, SS_GPIO_OUTPUT = 1, SS_GPIO_EDGE = 2 };
enum ss_gpio_pull { SS_GPIO_PULL_NONE = 0, SS_GPIO_PULL_UP = 1, SS_GPIO_PULL_DOWN = 2 };
enum ss_gpio_edge_kind { SS_GPIO_RISING = 0, SS_GPIO_FALLING = 1, SS_GPIO_BOTH = 4 };
struct ss_gpio_config {
    uint32_t mode;      /* enum ss_gpio_mode */
    uint32_t pull;      /* enum ss_gpio_pull */
    uint32_t drive;     /* 0 to 3, the pad's drive strength code */
    uint32_t level;     /* the first output level, for SS_GPIO_OUTPUT */
    uint32_t edge;      /* enum ss_gpio_edge_kind, for SS_GPIO_EDGE */
    uint32_t events;    /* SS_GPIO_EDGE ring capacity. Zero counts edges without allocating a ring. */
};
/* The pin, the function the config asks for, and any requested event store from the memory ledger (read-write for the
 * application). -1 if the header position is not offered, another class holds the pin, or its inherited state is not one the OS
 * can restore, or the ledger cannot supply the requested event storage. On an open pin, only an identical
 * configuration returns 1. This preserves the event ring, output level and any pending deadline.
 * The comparison uses the current pull and the opening level. One close releases the pin. */
int ss_gpio_open(unsigned header, const struct ss_gpio_config *config);
/* Like open, but returns -1 for any open pin. Use this when a library will close the pin itself. */
int ss_gpio_claim(unsigned header, const struct ss_gpio_config *config);
/* The pad's level (0 or 1) through the pin's data register: an input or edge pin reads the pad, an output pin the level it
 * drives. Returns 1 and the level in *level. */
int ss_gpio_read(unsigned header, unsigned *level);
/* A successful ordinary write cancels any pending expiry. */
int ss_gpio_write(unsigned header, unsigned level);
/* Drive a header output until an absolute deadline in ss_counter_ticks()/24
 * microseconds. The pin manager checks expiry under the lock immediately
 * before the latch write. Verification can finish after expiry.
 * The owner restores the opening level at expiry or before releasing the
 * pin at close. A successful renewal replaces the deadline. A refused write
 * leaves the prior deadline in force. An uncertain write or failed restore
 * faults the service and retains the pin with its level unconfirmed.
 * Scheduling and pin contention can delay the transition. GPIO watch and
 * PWM capture diagnostics are unavailable while an output is timed. */
int ss_gpio_write_until(unsigned header, unsigned level, uint64_t until_us);
/* Change the pull of an input or edge pin: with nothing driving the pad, the pad follows the pull. */
int ss_gpio_pull(unsigned header, unsigned pull);
/* Snapshot an open SS_GPIO_EDGE pin without consuming records. Each pending bit serviced since open
 * counts once. Multiple physical transitions can share one pending bit. The last interrupt entry time
 * uses the 24 MHz system counter. All fields start at zero. A full ring still updates edges and last_ticks.
 * lost counts dropped records and stays zero when no ring was requested. */
struct ss_gpio_tally { uint64_t edges, last_ticks, lost; };
int ss_gpio_count(unsigned header, struct ss_gpio_tally *tally);
/* One edge: the system counter (24 MHz) in the interrupt handler, and the pad's level when the handler read the status. */
struct ss_gpio_event {
    uint64_t ticks;
    uint32_t level;
    uint32_t sequence;   /* the number of the event since open, from 0 */
};
/* Take event number index (from 0, in the order the edges came) from the ring of the open edge pin: 1 filled, 0 no such event yet,
 * -1 if the pin has no open ring or the event was already taken. Taking an event gives its place, and the place of every
 * event before it, back to the ring, so edges are recorded for as long as the application takes them; read the events in order
 * (index, index + 1, ...). An application that skips ahead discards the events it skipped. */
int ss_gpio_event(unsigned header, uint32_t index, struct ss_gpio_event *event);
/* Low 32 bits of the dropped record count. Returns -1 without an open ring. */
int ss_gpio_lost(unsigned header, uint32_t *lost);
/* A pad watch samples the initial level and each change in the caller's array of count entries. The owner stops when the array
 * fills, window_us elapses, or the service shuts down. *taken receives the number stored.
 * This diagnostic occupies the owner task on core 0 while sampling. */
struct ss_gpio_edge { uint64_t ticks; uint32_t level, reserved; };
int ss_gpio_watch(unsigned header, struct ss_gpio_edge *edges, uint32_t count, uint32_t window_us, uint32_t *taken);
/* The state of the slot and the registers that decide an edge: the first failure, each pin-manager result (0 ok, 1 busy, 2 conflict,
 * 3 invalid, 4 recovery, 255 not called), the interrupts and strays the handler counted, and the bank's
 * mux, pull, data and EINT configuration, enable and status registers as read. For a pin that is open or has failed. */
struct ss_gpio_info {
    uint32_t phase, fault, fault_detail;
    uint32_t acquire, write, irq, release;
    uint32_t interrupts, strays, events, lost;
    uint32_t mux, pull, dat, eint_cfg, eint_ctl, eint_sta;
};
int ss_gpio_info(unsigned header, struct ss_gpio_info *info);
/* Restore a GPIO pin to its state before open. Refuses a PWM pin. */
int ss_gpio_close(unsigned header);

/* Sample ss_pin_events() before checking the pins. If no work is ready, pass that value to ss_pin_wait.
 * Each GPIO edge interrupt advances the count once and wakes every waiting task, even when a ring is full.
 * The wait returns immediately if the count has changed. Otherwise it waits up to wait_us microseconds
 * (1 if zero). Recheck after each return because wakes can coalesce or come early.
 * Tasks that share a pin must coordinate reads from its single event ring. */
uint32_t ss_pin_events(void);
void ss_pin_wait(uint32_t seen, uint32_t wait_us);

#ifdef __cplusplus
}
#endif
#endif
