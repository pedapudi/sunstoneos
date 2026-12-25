#include "control.h"
#include "../accel-overlap/wake.h"
#include "sunstone_app.h"
#include "sunstone_adc.h"
#include "FreeRTOS.h"
#include "task.h"

static void record_max(uint32_t *maximum, uint64_t ticks)
{
    if (ticks > *maximum) *maximum = ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks;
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
        const uint64_t store = ss_counter_ticks() - due * TICKS_US;
        record_max(&c->store_max_ticks, store);
        c->late += store >= PERIOD;
        ++c->samples;
        /* Report a committed command once per supervisor interval. */
        if (due >= next_report) {
            healthy = ss_worker_progress(&watch, token) == 0;
            next_report = due + 20000;
        }
        if (code[0] < c->min_code) c->min_code = code[0];
        if (code[0] > c->max_code) c->max_code = code[0];
    }
    c->closed = ss_adc_close() == 1;
    if (token && ss_worker_watch_disarm(&watch, token)) healthy = 0;
    return healthy && c->closed && !c->sleep_failed && !c->read_failures ? 1 : -1;
}
