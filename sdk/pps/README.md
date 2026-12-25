# Relate recorded samples to a pulse per second

Include [pps.h](pps.h) from the application. Use one GPIO input configured
for a single edge per pulse. With `events = 0`, the driver keeps a count and
the latest interrupt timestamp without allocating an event ring.

For example, a recording task can read the tally after a pin wake. Match
the snapshot to the second supplied by the external time source before
calling `ss_pps_update`. The pulse alone carries no date or second number.
Keep the same record across pulses.

```c
#include "pps.h"
#include "sunstone_app.h"

static struct ss_pps source;

int correlate(unsigned pin, uint64_t known_second, uint64_t sample_ticks,
              uint32_t tolerance_ticks, uint64_t max_age_ticks,
              uint64_t uncertainty_ns, struct ss_pps_time *result)
{
    struct ss_gpio_tally pulse;
    if (ss_gpio_count(pin, &pulse) != 1) return -1;
    if (ss_pps_update(&source, &pulse, known_second, tolerance_ticks) != SS_PPS_PAIR)
        return 0;
    return ss_pps_at(&source, sample_ticks, ss_counter_ticks(),
                     max_age_ticks, uncertainty_ns, result);
}
```

The example assumes the latest pulse corresponds to `known_second`.
Check that association in the source protocol, especially after a delayed
wake. For multiple samples in the same interval, call `ss_pps_at` for each
before updating the pair. On a pin reopen or source restart, clear the
record with `source = (struct ss_pps){0};` and collect two new pulses.

The helper checks the count, the second labels and the measured period.
A skipped count or second, or a period outside the supplied tolerance,
starts a new interval at the latest pulse. An older or duplicate input
leaves the pair unchanged. Age measures time since the latest interrupt
in 24 MHz ticks. The helper leaves OS clocks and deadlines unchanged.

The GPIO timestamp records interrupt entry. Allow for source error,
interrupt delay, counter variation within the interval and the way the
sample was timestamped. Supply their combined uncertainty in nanoseconds
or `UINT64_MAX` if unknown. Fractional nanoseconds round down, adding 1 ns
to the uncertainty when needed. Physical timing accuracy is unmeasured.

Run the [host check](check.c) from the repository root with an existing
scratch directory in `OUT`.

```sh
clang-21 -std=c11 -Iinclude -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-sanitize-recover=all sdk/pps/check.c -o "$OUT/pps"
"$OUT/pps"
```
