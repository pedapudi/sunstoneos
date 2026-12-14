# Network-disciplined UTC

The POSIX clocks use the A733 system counter. `CLOCK_MONOTONIC` reports
counter time. `CLOCK_REALTIME` starts at the Unix epoch plus counter time.
The network task publishes a UTC offset and rate correction after receiving
a valid Simple Network Time Protocol (SNTP) sample. Applications can inspect
synchronization, uncertainty, and sample age through the time status API.
[Application time interface](../../include/sunstone_time.h)

## SNTP uses the radio station's UDP path

The board starts the radio station, associates, and acquires a network
configuration before the network task sends an SNTP request. Servers
supplied by DHCP option 42 come first. A local run can name one more server
in the file `/sunstone/time` on the volume, one line holding an IPv4 address
and a port (`os_time_server` in [the radio owner](../../apps/os/radio.c)). The time client shares the network task's packet and timer
processing. [Radio startup and service stages](radio-service-stages.md)

The client checks the reply's origin against its request token. It computes
offset as half the sum of the two one-way timestamp differences. It
subtracts the server's processing interval from the client-side round trip.
These calculations follow RFC 5905 section 8. The client keeps its transmit
timestamp locally and sends a random token in the transmit field. The
server returns that token in the origin field.
[Client](../../network/sntp.c), [RFC 5905 section 8](https://www.rfc-editor.org/rfc/rfc5905.html#section-8)

The first accepted sample steps UTC. Later accepted corrections below
125 ms slew at a combined rate of at most 500 parts per million, including
the frequency correction. The client can skip a newer measurement when
an older sample still has a smaller delay and age estimate. Half the
network round trip bounds the offset error from path asymmetry. The host's
timestamp precision and the client's reading resolution also contribute to
the offset error. The reply holds the host's precision as a signed base-two
exponent in the fourth octet. Half the host's root delay and its root
dispersion extend the bound to UTC.
[Clock discipline](../../network/sntp.c), [POSIX clock implementation](../../runtime/wallclock.c),
[RFC 5905 section 7.3](https://www.rfc-editor.org/rfc/rfc5905.html#section-7.3)

The `time-check` application records the POSIX readings before
synchronization and at the first observed step. It also records the status
of up to eight accepted samples. The host peer timestamps requests using
the host's chrony-disciplined clock.
[Board application](../../apps/time-check/main.c), [Host peer](../../tools/sntp_peer.py)
