#!/usr/bin/env python3
"""Check the local GIC sequencing of the CPU continuation state machine on the host.

Builds checks/a733-cpu-continue.c with platform/a733/cpu_continue.c and platform/a733/cpu_start.c under
AddressSanitizer and UBSan and runs it; the program drives the state machine against a modeled GIC-600 and counter.
The EL3 and EL1 entry code the OS image runs is apps/os/continue.S; no instruction emulation covers it.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--evidence', '{output}']]
SOURCES = ['include/a733_cpu_coherence.h', 'include/a733_cpu_continue.h', 'platform/a733/cpu_continue.c',
           'include/a733_cpu_entry.h', 'include/a733_cpu_start.h', 'platform/a733/cpu_start.c',
           'checks/a733-cpu-continue.c', 'checks/a733-cpu-continue.py']


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--evidence', type=Path, required=True)
    p.add_argument('--gic-power-only', action='store_true', help='Run the GIC-600 power cases only')
    args = p.parse_args()
    out = args.evidence.resolve()
    assert ROOT not in [out, *out.parents]
    out.mkdir(parents=True, exist_ok=False)
    commands = []

    def run(command, log):
        commands.append(command)
        result = subprocess.run(command, capture_output=True, text=True)
        (out / log).write_text(result.stdout + result.stderr)
        result.check_returncode()

    run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(ROOT / 'include'),
         *[str(ROOT / p) for p in ['checks/a733-cpu-continue.c', 'platform/a733/cpu_continue.c', 'platform/a733/cpu_start.c']],
         '-o', str(out / 'host-check')], 'host-build.log')
    run([str(out / 'host-check')] + (['--power'] if args.gic_power_only else []), 'host-run.log')
    result = {'passed': True, 'scope': 'Host GIC and descriptor sequencing of the continuation state machine against modeled '
              'registers; the assembly entry code is not executed.',
              'commands': commands, 'inputs': {s: digest(ROOT / s) for s in SOURCES}}
    (out / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
    print('PASS host sanitizer build and run of the continuation state machine')


if __name__ == '__main__':
    main()
