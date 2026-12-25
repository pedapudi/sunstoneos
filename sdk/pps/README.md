# Relate recorded samples to a pulse per second

Include [`pps.h`](pps.h) to map 24 MHz system-counter sample timestamps onto whole seconds from an external Pulse-Per-Second (PPS) time source. Configure one GPIO input for a single edge per pulse with `events = 0`, which tracks edge counts and the latest interrupt-entry timestamp without allocating an event ring.

## Usage

After a pin wake, read the edge tally with `ss_gpio_count`, pair it with the whole second supplied separately by the time source (a PPS pulse carries no date or second label), and call `ss_pps_update`. Keep one `struct ss_pps` per pulse source across consecutive pulses.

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

Verify through the external time protocol that the latest pulse matches `known_second`, especially after a delayed wake. Call `ss_pps_at` for all samples inside the latest interval before advancing `source` with the next pulse. Zero `source` (`source = (struct ss_pps){0};`) after reopening the pin or restarting the time source and collect two fresh pulses.

## Validation rules and uncertainty

`ss_pps_update` returns `SS_PPS_FIRST` on the initial anchor, `SS_PPS_PAIR` when consecutive counts and seconds advance by 1 within `tolerance_ticks` of 24,000,000 ticks, `SS_PPS_GAP` when a skipped pulse, skipped second, or out-of-tolerance span resets the anchor, and `SS_PPS_REJECTED` on stale or duplicate inputs without altering state. `ss_pps_at` interpolates only inside the most recent pair and checks `age_ticks` against `max_age_ticks` in 24 MHz ticks. The helper never alters OS clocks or deadlines.

Because `ticks` captures GPIO interrupt entry, supply `uncertainty_ns` covering source error, interrupt latency, counter drift across the interval, and sample timestamp error (or `UINT64_MAX` if unknown). Fractional nanoseconds truncate downward and increment `uncertainty_ns` by 1 ns when nonzero. Physical timing accuracy remains unmeasured.

Run the [host check](check.c) from the repository root with `OUT` set to an existing scratch directory.

```sh
clang-21 -std=c11 -Iinclude -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-sanitize-recover=all sdk/pps/check.c -o "$OUT/pps"
"$OUT/pps"
```
