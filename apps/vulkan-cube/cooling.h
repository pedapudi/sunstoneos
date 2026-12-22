/* SPDX-License-Identifier: MIT */
#ifndef CUBE_COOLING_H
#define CUBE_COOLING_H
#include "sunstone_app.h"
#include <string.h>

struct observation {
    struct ss_thermal_status sensor;
    char clock[192];
};

/* The thermal owner samples every 25 ms. Its notification covers level
 * changes, but clock completion can follow without another notification. */
static int observe(struct observation *sample, int step, uint64_t budget_us)
{
    const char *prefix = step ? "CLOCK cpu_l_mhz=1196 cpu_b_mhz=1404 cpu_l_mv=800 cpu_b_mv=800 " :
                                "CLOCK cpu_l_mhz=1794 cpu_b_mhz=2002 cpu_l_mv=1000 cpu_b_mv=1050 ";
    const uint64_t until = ss_counter_ticks() / 24 + budget_us;
    struct ss_thermal_status *s = &sample->sensor;
    for (;;) {
        ss_thermal_status(s);
        if (s->now_us >= until || s->seen != 31 || s->stale || (s->cause & 6) ||
            s->level > 1 || (s->passive & ~9u)) return 0;
        if (s->level == (unsigned)step && !!s->passive == step &&
            ss_clock_info(sample->clock, sizeof(sample->clock)) > 0 &&
            !strncmp(sample->clock, prefix, strlen(prefix)) &&
            strstr(sample->clock, step ? " dsu_mhz=910 " : " dsu_mhz=1274 ")) return 1;
        if (step && !ss_throttled()) return 0;
        ss_progress();
        ss_wait_until(s->now_us + 5000);
    }
}
#endif
