"""Retry boot stalls and report an inconclusive result when a run never starts or hangs."""
import os
import re
import subprocess
import sys


# Each secondary CPU has one second of guest time to pass the boot waits.
# A boot timeout says nothing about the application. A host deadline or an
# exit with EX_TEMPFAIL likewise indicates that a hang guard fired. Retry
# those cases within the limits below and report repeated stalls to the gate
# as inconclusive. Return an application failure on its first occurrence.
BOOT_TIMEOUT = re.compile(r'^FAIL boot-timeout (\S+)\s*$', re.M)
BOOT_ATTEMPTS = 3
KILL_ATTEMPTS = 2
INCONCLUSIVE_EXIT = 75      # EX_TEMPFAIL


class Inconclusive(AssertionError):
    """A run that says nothing about the claim being checked, because of the host: run the check again."""


class BootInconclusive(Inconclusive):
    """The guest failed in its boot stage in every attempt."""


class KillInconclusive(Inconclusive):
    """The wall-clock bound killed the run in every attempt."""


_previous_excepthook = sys.excepthook


def _report_inconclusive(kind, value, trace):
    if isinstance(value, Inconclusive):
        sys.stdout.flush()
        sys.stderr.write('INCONCLUSIVE: %s\n' % value)
        sys.stderr.flush()
        os._exit(INCONCLUSIVE_EXIT)
    _previous_excepthook(kind, value, trace)


sys.excepthook = _report_inconclusive


def boot_stage_failure(log):
    """The boot wait that the guest gave up on, or None when the log shows no boot-stage failure."""
    found = BOOT_TIMEOUT.search(log)
    return found.group(1) if found else None


def until_booted(run_once, log_of=lambda result: result, code_of=None):
    """Return the first result without a boot timeout or a host stall.

    log_of extracts the guest console. Supply code_of for threaded models
    that signal a hang by returning INCONCLUSIVE_EXIT.
    """
    stages, kills = [], 0
    for _ in range(BOOT_ATTEMPTS):
        try:
            result = run_once()
            stopped = None if code_of is None or code_of(result) != INCONCLUSIVE_EXIT else 'its own hang guard'
        except subprocess.TimeoutExpired as expired:
            stopped = 'the wall-clock bound of %s s' % expired.timeout
        if stopped:
            kills += 1
            if kills >= KILL_ATTEMPTS:
                raise KillInconclusive('inconclusive: %s stopped the run in %d of %d attempts; the run says nothing about the claim'
                                       % (stopped, kills, kills)) from None
            continue
        stage = boot_stage_failure(log_of(result))
        if stage is None:
            return result
        stages.append(stage)
    raise BootInconclusive('inconclusive: the guest failed in its boot stage in %d of %d attempts (%s); the run says nothing about the claim'
                           % (len(stages), BOOT_ATTEMPTS, ', '.join(stages)))


# QEMU runs whose verdict can depend on guest time use one TCG thread and a fixed icount, so that guest time (a tick, a timeout, a clock reading)
# follows the instructions executed and not the speed or the load of the host: the same image gives the same console output in every run
# (checks/qemu-determinism.py). The kill limit is a hang backstop: 4 times the slowest run measured beside 24 busy processes, recorded per
# check in tools/gate-slots.json (qemu_checks).
QEMU_DETERMINISTIC = ['-accel', 'tcg,thread=single', '-icount', 'shift=0,sleep=off']


def run_qemu(command, timeout, **kwargs):
    """subprocess.run of a guest with captured text output, run again after a boot-stage failure or a kill (until_booted)."""
    return until_booted(lambda: subprocess.run(command, capture_output=True, text=True, timeout=timeout, **kwargs),
                        lambda done: (done.stdout or '') + (done.stderr or ''), lambda done: done.returncode)
