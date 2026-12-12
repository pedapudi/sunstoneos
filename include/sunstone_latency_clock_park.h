/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_LATENCY_CLOCK_PARK_H
#define SUNSTONE_LATENCY_CLOCK_PARK_H

#include "a733_cpu_clock.h"

/* First completed oscillator park per clock domain. Each pair bounds the
 * park in system counter ticks, with an exclusive end. Both values are zero
 * if the measurement did not capture a completed park. */
void ss_latency_clock_park_snapshot(uint64_t intervals_ticks[A733_CPU_DOMAINS][2]);

#endif
