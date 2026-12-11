#!/usr/bin/env python3
"""Session lifetime of an OS session: the default derived from the run, bounds and the refusal terms.

A session's lifetime is the time from the launcher arming the board to the diagnostic deadline, after which
the watchdog returns the board to FEL. An OS session carries it (lifetime_seconds of the board prefix,
include/a733_board_application.h). tools/session.py writes a given lifetime, or by default the one the
run needs:

    lifetime = max(FLOOR_SECONDS, ceil(STARTUP + SETUP + run_us + return_reserve_us))

The OS session decoder (apps/os/session.c) refuses a session whose run deadline ends later than
lifetime - return_reserve_us. The decoder runs in EL3 admission, so a refusal there stops the board with
no application output. This module is the one host-side statement of the rule: tools/session.py derives
and checks the lifetime with it, and the image link check and the runner pre-flight apply it.

The board prefix represents the lifetime in an unsigned 32-bit field. Contract deadlines
are 64-bit ticks of the 24 MHz counter. The OS supervisor renews WDT0 during the session
(apps/os/watchdog.c). Admission reserves the telemetry table from the memory ledger
(apps/os/thermal.c) and checks that its report fits the wire format (apps/os/thermal-report.h).
The raw probe contract has its own timeout rule (docs/board-probe-contract.md).
"""
import argparse
import struct
import sys

US = 1_000_000
# A733_BOARD_STARTUP_SECONDS (include/a733_board_application.h): the EL3 startup window after arming.
STARTUP_SECONDS = 1
# Time from the end of EL3 startup to the application's main(): OS service start, application admission and the input
# digests. Measured with tools/session_setup_time.py on the 2026-11-02 runs in the board queue's evidence
# (~/.cache/sunstoneos/board-queue/entries/*/run/{return-report.bin,breadcrumbs.json,output.bin}, images built from c10eb74e
# and bbb2d08a). The arm-to-ROM-return time of all 301 returned runs has maximum 41.59 s and 99th percentile 27.53 s, but
# that is the applications' own work: a 512 MiB file write (storage-write, 41.59 s), a 512 MiB load from the card inside main
# (large-region, 25 to 31 s), a recognition of the input audio (mimus, up to 25.8 s, median 1.6 s), NPU graph runs
# (npu-graphs, up to 19.6 s against declared runs of 8 to 40 s), a 6 GiB read (large-6g, 8.6 s) and a 1 GiB heap fill
# (heap-test, 0.96 s when it completes, 0.11 s when it fails early). Declared run times cannot be subtracted: the
# applications return when their work ends, before the deadline. Storage-write reports its own elapsed time from inside main,
# so the time outside the application can be separated for it: arm-to-return minus that time is 1.03 to 1.20 s in the six
# runs that report it (startup, setup and the return together). The allowance is that worst case with a margin of 2.5:
# the 1 s EL3 startup bound plus the 2 s below is 3 s. A run longer than the allowance is clipped by the session bound
# (grant->finish_by_us), never extended.
SETUP_SECONDS = 2
# The lifetime of a run that needs less. It leaves the services' own start and the
# runner's failure recovery as they were; it is a floor, not a limit.
FLOOR_SECONDS = 60
UINT32_MAX = (1 << (8 * struct.calcsize('<I'))) - 1
# a733_board_session.lifetime_seconds, include/a733_board_application.h.
MAX_SECONDS = UINT32_MAX
# apps/os/thermal.c allocates an initial and a terminal row plus ten rows per second.
# apps/os/thermal-report.h specifies the 56-byte row, 80-byte header and uint32_t report size.
THERMAL_ROWS_PER_SECOND, THERMAL_EXTRA_ROWS = 10, 2
THERMAL_ROW_BYTES, THERMAL_HEADER_BYTES = 56, 80
THERMAL_MAX_ROWS = (UINT32_MAX - THERMAL_HEADER_BYTES) // THERMAL_ROW_BYTES

# Names of the terms, shared with tools/a733-crumbs.py through include/a733_admission_refusal.h.
TERMS = {
    'return_reserve': 'return_reserve_us is not shorter than the session lifetime',
    'run_deadline': 'run_us ends later than the lifetime minus return_reserve_us',
    'lifetime_range': 'the session lifetime is outside 1..MAX_SECONDS',
}


class LifetimeError(ValueError):
    def __init__(self, term, message):
        super().__init__(message)
        self.term = term


def required_seconds(run_us, reserve_us):
    """Whole seconds a run needs: startup, setup, the run and the return reserve."""
    need_us = (STARTUP_SECONDS + SETUP_SECONDS) * US + run_us + reserve_us
    return -(-need_us // US)


def derive(run_us, reserve_us):
    """The lifetime in seconds for a run of run_us with return_reserve_us reserve_us."""
    seconds = max(FLOOR_SECONDS, required_seconds(run_us, reserve_us))
    if seconds > MAX_SECONDS:
        raise LifetimeError('lifetime_range', 'the run needs a %d s session (startup %d s, setup %d s, run_us %d, '
                            'return_reserve_us %d); the longest session is %d s (tools/session_lifetime.py)' % (
                                seconds, STARTUP_SECONDS, SETUP_SECONDS, run_us, reserve_us, MAX_SECONDS))
    check_thermal(seconds)
    return seconds


def check(run_us, reserve_us, seconds):
    """Raise LifetimeError naming the term the OS session decoder would refuse, as apps/os/session.c does."""
    if not 1 <= seconds <= MAX_SECONDS:
        raise LifetimeError('lifetime_range', 'the session lifetime of %d s is outside 1..%d s' % (seconds, MAX_SECONDS))
    check_thermal(seconds)
    lifetime_us = seconds * US
    if reserve_us >= lifetime_us:
        raise LifetimeError('return_reserve', 'return_reserve_us %d is not shorter than the %d s session lifetime' % (
            reserve_us, seconds))
    if run_us > lifetime_us - reserve_us:
        raise LifetimeError('run_deadline', 'run_us %d plus return_reserve_us %d exceeds the %d s session lifetime '
                            'by %d us; the decoder needs a lifetime of at least %d s, and tools/session.py derives %d s '
                            'with the %d s startup and %d s setup allowance' % (
                                run_us, reserve_us, seconds, run_us + reserve_us - lifetime_us,
                                -(-(run_us + reserve_us) // US), max(FLOOR_SECONDS, required_seconds(run_us, reserve_us)),
                                STARTUP_SECONDS, SETUP_SECONDS))


def thermal_rows(seconds):
    return seconds * THERMAL_ROWS_PER_SECOND + THERMAL_EXTRA_ROWS


def check_thermal(seconds):
    rows = thermal_rows(seconds)
    if rows > THERMAL_MAX_ROWS:
        raise LifetimeError('lifetime_range', 'the session needs %d thermal rows but its 32-bit report byte count holds %d' %
                            (rows, THERMAL_MAX_ROWS))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--run-us', type=int, help='print the lifetime derived for this run_us (with --return-reserve-us)')
    parser.add_argument('--return-reserve-us', type=int, default=5000000)
    parser.add_argument('--get', choices=('floor', 'max', 'startup', 'setup'))
    args = parser.parse_args(argv)
    if args.get:
        print({'floor': FLOOR_SECONDS, 'max': MAX_SECONDS, 'startup': STARTUP_SECONDS, 'setup': SETUP_SECONDS}[args.get])
        return 0
    if args.run_us is not None:
        try:
            print(derive(args.run_us, args.return_reserve_us))
        except LifetimeError as error:
            print('error: %s' % error, file=sys.stderr)
            return 1
        return 0
    parser.error('give --run-us or --get')


if __name__ == '__main__':
    sys.exit(main())
