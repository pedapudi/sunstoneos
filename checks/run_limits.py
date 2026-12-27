"""Measured hang limits for the checks that run these guests or host binaries."""
import json
from pathlib import Path


def _kill_seconds(table, name):
    limit = json.loads((Path(__file__).resolve().parents[1] / 'tools/gate-slots.json').read_text())[table][name]
    return limit['kill_multiplier'] * limit['slowest_loaded_run_seconds']


def qemu_kill_seconds(name):
    """The wall-clock bound on a QEMU run of the check: kill_multiplier times the slowest run measured at the gate's parallelism
    (tools/measure-kill-limits.py records the measurement in tools/gate-slots.json). A run past it is run again (until_booted)."""
    return _kill_seconds('qemu_checks', name)


def host_kill_seconds(name):
    """The same for a check that runs its own host binaries (host_checks of tools/gate-slots.json)."""
    return _kill_seconds('host_checks', name)
