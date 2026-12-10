#!/usr/bin/env python3
"""The session a storage-write run needs: its own work, one walk of the SD ladder and the application's progress window.

The SD owner bounds each request by its worst path (apps/os/sd_hw.h; apps/os/sd_owner.c request_bound_us). The platform's recovery
state machine limits what a session can spend on recovery: a step down to a lower mode lasts for the rest of the session and the mode
never rises, an error at the lowest mode is final, and the identification at the same mode follows only the first error since the last
completed read. A session's recovery time is therefore at most one walk of the ladder (OS_SD_SESSION_LADDER_US, 38.56 s), whatever
the number of pieces or sectors; beyond it a piece can only make progress, which is in the test's own work.

    run_us = own work + one ladder walk + the progress window

- own work: what the floor session gave the test before (tools/session_lifetime.py: FLOOR_SECONDS less the startup and setup allowance
  and the return reserve). A healthy run finishes inside it; the ladder is spent only after a request fails.
- one ladder walk: the recovery time of a session, read from the constant that the owner's bounds are built from, so the two cannot drift.
- progress window: past a bound the supervisor stops renewing the watchdog one progress window later (apps/os/sd_owner.c main_wait), so
  the session's deadline must come after that point for a failing request to end at its own bound, and not at the session's end.

A card that alternates between errors and recoveries makes progress, slowly, and stays inside every request's bound; the test then
fails on its total time, which is the right verdict for such a card (apps/os/sd_hw.h). The open (OS_SD_OPEN_BOUND_US) is a wait of its own at the start of the run,
inside the test's own work.

tools/session.py applies this to the storage-write application; the lifetime follows from run_us as for every session
(tools/session_lifetime.py), and the runner's own deadline takes the lifetime from the plan.
"""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
US = 1_000_000
SD_HW = ROOT / 'apps/os/sd_hw.h'
SD_OWNER = ROOT / 'apps/os/sd_owner.c'
# application name -> its source, which defines PROGRESS_WINDOW_US
APPLICATIONS = {'storage-write': ROOT / 'apps/storage-write-test/main.c'}


class StorageSessionError(ValueError):
    pass


def constants(text=None):
    """The OS_SD_* integer macros of apps/os/sd_hw.h, evaluated in order."""
    text = (text if text is not None else SD_HW.read_text())
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S).replace('\\\n', ' ')
    values = {}
    for name, expression in re.findall(r'^#define\s+(OS_SD_\w+)\s+(.+)$', text, flags=re.M):
        python = re.sub(r'UINT64_C\((\d+)\)', r'\1', expression)
        python = re.sub(r'\b(\d+)u\b', r'\1', python).replace('/', '//')
        try:
            values[name] = int(eval(python, {'__builtins__': {}}, values))
        except (NameError, SyntaxError, TypeError):
            continue                       # not an integer expression of earlier macros (a struct field, a prototype)
    return values


def progress_window_us(application):
    """The application's supervision window, from its source."""
    window = re.search(r'#define PROGRESS_WINDOW_US UINT64_C\((\d+)\)', APPLICATIONS[application].read_text())
    if not window:
        raise StorageSessionError('%s defines no PROGRESS_WINDOW_US' % APPLICATIONS[application])
    return int(window.group(1))


def own_work_us(return_reserve_us, lifetime):
    """The run window the floor session gave the test: the floor, less the startup and setup allowance and the return reserve."""
    return max(0, lifetime.FLOOR_SECONDS * US - (lifetime.STARTUP_SECONDS + lifetime.SETUP_SECONDS) * US - return_reserve_us)


def required_run_us(application, return_reserve_us, lifetime):
    """(run_us, detail) a session of `application` needs."""
    ladder = constants()['OS_SD_SESSION_LADDER_US']
    work, window = own_work_us(return_reserve_us, lifetime), progress_window_us(application)
    return work + ladder + window, {'own_work_us': work, 'ladder_us': ladder, 'progress_window_us': window}
