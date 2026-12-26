#include "control.h"
#include "../accel-overlap/wake.h"
#include "sunstone_app.h"
#include "sunstone_adc.h"
#include "sunstone_gpio.h"
#include "sunstone_wait.h"
#include "FreeRTOS.h"
#include "task.h"

static void record_max(uint32_t *maximum, uint64_t ticks)
{
    if (ticks > *maximum) *maximum = ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks;
}

/* Optional bench jumper. Each completed store toggles a strobe. Measure
 * the return interrupt, including the output owner's scheduling delay. */
enum { STROBE = 36, SENSE = 32 };

static int strobe(struct control_report *c, uint64_t due, uint64_t stored)
{
    const unsigned level = c->samples & 1u;
    if (ss_gpio_write(STROBE, level) != 1) return 0;
    /* Allow a late edge to be counted. Stop on a missing edge so that
     * subsequent samples cannot be paired with the wrong command. */
    const uint64_t end = ss_now_us() + ACCEL_OVERLAP_PERIOD_US;
    struct ss_gpio_event e;
    for (;;) {
        struct ss_wait_set set = ss_wait_snapshot(SS_WAIT_GPIO);
        int r = ss_gpio_event(SENSE, c->edges, &e);
        if (r == 1) break;
        if (r < 0 || ss_now_us() >= end || ss_wait_set_until(set, end) < 0) return 0;
    }
    if (e.level != level || e.ticks < stored) return 0;
    uint64_t elapsed = e.ticks - due * 24;
    record_max(&c->edge_max_ticks, elapsed);
    c->edge_late += elapsed >= ACCEL_OVERLAP_PERIOD_US * 24;
    ++c->edges;
    return 1;
}

int control_run(uint64_t start_us)
{
    enum { TICKS_US = 24, PERIOD = ACCEL_OVERLAP_PERIOD_US * TICKS_US };
    struct control_report *c = control_result;
    struct pi_state pi = {0};
    c->core = portGET_CORE_ID();
    c->min_code = 4096;
    /* GPADC0 channel 0 observes the onboard boot divider (at most 10.1 kOhm). */
    if (c->core != CONTROL_CORE || !start_us || ss_adc_open(1, 10100) != 1) return -1;
    c->opened = 1;
    /* Use the application's 100 ms device timeout (infer.c) for stalls.
     * This allows the 10 ms launch lead and is separate from release timing. */
    static struct ss_worker_watch watch;
    const uint32_t token = ss_worker_watch_arm(&watch, 100000);
    int healthy = token != 0;
    int out = 0, in = 0;
    if (healthy && c->loopback) {
        in = ss_gpio_claim(SENSE, &(struct ss_gpio_config){
            .mode = SS_GPIO_EDGE, .edge = SS_GPIO_BOTH, .pull = SS_GPIO_PULL_DOWN, .events = 2}) == 1;
        out = in && ss_gpio_claim(STROBE, &(struct ss_gpio_config){.mode = SS_GPIO_OUTPUT}) == 1;
        healthy = out;
    }
    uint64_t due = start_us, next_report = start_us;
    for (unsigned i = 0; healthy && i < ACCEL_OVERLAP_RELEASES; ++i, due += ACCEL_OVERLAP_PERIOD_US) {
        if (!ss_sleep_until(due)) {
            c->sleep_failed = 1;
            break;
        }
        const uint64_t wake = ss_counter_ticks() - due * TICKS_US;
        record_max(&c->wake_max_ticks, wake);
        if (wake >= PERIOD) {
            ++c->skipped;
            continue;
        }
        uint16_t code[SS_ADC_CHANNELS];
        if (ss_adc_read_fresh(1, code) != 1 || code[0] > 4095) {
            c->read_failures = 1;
            break; /* A conversion timeout closes the converter. */
        }
        c->pi[i] = pi_step(&pi, i, code[0]);
        /* Complete the RAM store before reading the counter. */
        __asm__ volatile("dsb ishst" ::: "memory");
        const uint64_t stored = ss_counter_ticks(), store = stored - due * TICKS_US;
        record_max(&c->store_max_ticks, store);
        c->late += store >= PERIOD;
        ++c->samples;
        if (code[0] < c->min_code) c->min_code = code[0];
        if (code[0] > c->max_code) c->max_code = code[0];
        if (c->loopback && !strobe(c, due, stored)) {
            healthy = 0;
            break;
        }
        /* Report a committed command once per supervisor interval. */
        if (due >= next_report) {
            healthy = ss_worker_progress(&watch, token) == 0;
            next_report = due + 20000;
        }
    }
    if (in) {
        struct ss_gpio_tally tally;
        if (ss_gpio_count(SENSE, &tally) != 1 || tally.edges != c->edges || tally.lost) healthy = 0;
    }
    if (out && ss_gpio_close(STROBE) != 1) healthy = 0;
    else if (in && ss_gpio_close(SENSE) != 1) healthy = 0;
    c->closed = ss_adc_close() == 1;
    if (token && ss_worker_watch_disarm(&watch, token)) healthy = 0;
    return healthy && c->closed && !c->sleep_failed && !c->read_failures ? 1 : -1;
}
