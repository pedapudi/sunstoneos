# Network-disciplined UTC

SunstoneOS derives both POSIX clocks from the A733 24 MHz system counter
(`cntpct_el0`) in [runtime/wallclock.c](../../runtime/wallclock.c).
`CLOCK_MONOTONIC` (along with its `_RAW`, `_COARSE`, and `CLOCK_BOOTTIME`
aliases) reports monotonic counter nanoseconds since startup and never steps or
slews. `CLOCK_REALTIME` (along with `CLOCK_REALTIME_COARSE`, `time()`, and
`gettimeofday()`) starts at the Unix epoch (1970-01-01) plus counter uptime
because the Orange Pi Zero 3W Real-Time Clock (RTC) has no backup battery and
loses time across power removal. Reading a 1970 timestamp before
synchronization causes Transport Layer Security (TLS) certificate validation to
fail instead of silently trusting an unset clock.

When the network task receives a valid Simple Network Time Protocol (SNTP)
sample, it publishes a Coordinated Universal Time (UTC) offset, a linear slew,
and a frequency correction. Publication uses a double-buffered sequence latch
(two copies indexed by the low bit of a sequence counter) so readers on any CPU
core read `clock_gettime()` and `ss_time_status()` without locking or blocking
on the network task. Applications inspect synchronization state, error bounds,
and sample age through
[include/sunstone_time.h](../../include/sunstone_time.h).

## Application time status and waiting

Code that requires real UTC checks `ss_time_status(&status)`. The
`synchronized` field is `1` when the clock follows a server and `max_error_ns`
stays below 16 seconds (RFC 5905 `MAXDISP`). Before the first accepted sample,
`est_error_ns` and `max_error_ns` are `UINT64_MAX`, `stratum` is `0`, and
`source` is `SS_TIME_SOURCE_NONE`. A task can wait for the next sample or clock
step with `ss_time_wait(generation, until_us)`, which returns `1` once
`status.generation` changes or `0` when `CLOCK_MONOTONIC` reaches `until_us`
microseconds.

```c
#include "sunstone_time.h"
#include <time.h>

int wait_for_utc(uint64_t deadline_us, struct timespec *now_utc)
{
    struct ss_time_status st;
    for (;;) {
        ss_time_status(&st);
        if (st.synchronized)
            return clock_gettime(CLOCK_REALTIME, now_utc) == 0 ? 1 : -1;
        if (!ss_time_wait(st.generation, deadline_us))
            return 0;
    }
}
```

## SNTP uses the radio station's UDP path

The board starts the radio station, associates with Wi-Fi, and acquires an IPv4
lease before the network task sends an SNTP request
([radio startup and service stages](radio-service-stages.md)). Up to two
servers from Dynamic Host Configuration Protocol (DHCP) option 42 come first
(`SS_TIME_SOURCE_DHCP`). A local deployment can append one more server
(`SS_TIME_SOURCE_DECLARED`) in `/sunstone/time` on the storage volume as a
single line holding an IPv4 address and port (`os_time_server` in
[the radio owner](../../apps/os/radio.c)). There is no hardcoded default
server. The time client shares the network task's User Datagram Protocol (UDP)
and one-shot timer processing.

When starting on a server, the client sends an initial burst of 8 requests
spaced 2 seconds apart (`iburst`), then polls every 64 seconds and doubles the
interval up to 1,024 seconds after each accepted adjustment. Eight consecutive
missed polls move to the next configured server. The client handles RFC 5905
Kiss-o'-Death replies (`stratum == 0`) by backing off on `RATE` and retiring
the server on `DENY` or `RSTR`.

Each 48-byte NTPv4 request places a random 64-bit nonce in the transmit field
while keeping the local transmit timestamp private. The server echoes that
nonce in its origin field, which blocks off-path spoofing without exposing the
client's clock. Accepting NTPv3 and NTPv4 server replies (mode 4, stratum 1 to
15, leap indicator other than 3, and root distance under 1 second), the client
computes offset as half the sum of the two one-way timestamp differences and
round-trip delay by subtracting the server's internal interval from the local
round trip, following
[RFC 5905 section 8](https://www.rfc-editor.org/rfc/rfc5905.html#section-8)
([client implementation](../../network/sntp.c)).

An eight-stage clock filter retains recent samples and follows a sample only
when its risk (half its round-trip delay plus 500 parts per million of age
since arrival) is lower than every older sample in the filter. The first
accepted sample and any later offset of 125 ms or more step `CLOCK_REALTIME`
immediately and clear the filter. Smaller offsets slew linearly while bounding
the sum of frequency correction and slew rate to 500 parts per million
(`WALLCLOCK_MAX_PPB`). Across intervals of at least 750 seconds, a
Frequency-Locked Loop (FLL) averaged by 4 updates the counter frequency
correction.

Error bounds follow
[RFC 5905 section 7.3](https://www.rfc-editor.org/rfc/rfc5905.html#section-7.3).
`est_error_ns` sums half the accepted round-trip delay (the path-asymmetry
bound), the server's reading precision (decoded from the signed base-two
exponent in byte 3 of the reply), the client's 1 µs reading resolution, and any
remaining unslewed offset. `max_error_ns` adds half the server's root delay,
its root dispersion, and 500 parts per million of elapsed time since the last
update ([clock discipline](../../network/sntp.c),
[POSIX clock implementation](../../runtime/wallclock.c)).

The `time-check` board application records `CLOCK_REALTIME` and
`CLOCK_MONOTONIC` before synchronization and at the first observed step, then
captures up to eight accepted samples within a 37-second sampling window. Its
host peer timestamps requests from the host's chrony-disciplined clock
([board application](../../apps/time-check/main.c),
[host peer](../../tools/sntp_peer.py)).
