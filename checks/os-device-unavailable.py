#!/usr/bin/env python3
"""Run the host model of a device fault as a "no device" and of fault order (checks/os-device-unavailable.c).

The model links the OS image's quiesce registry (apps/os/quiesce.c) and service table (apps/os/services.c) unchanged,
with the G2D and the video decoder as device owners. It fails when a device fault outside a stop stops the board, leaves
its service open, takes the other service with it, or is noted out of number order; when a fault during a stop is not
held for the stop; or when a fault of an owner that is no device does not return to its caller's board stop.
"""
import argparse
from pathlib import Path
import subprocess

import host_rtos
from harness import environment, save

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/quiesce.c', 'apps/os/quiesce.h', 'apps/os/services.c', 'apps/os/os-services.h',
                'include/a733_fault_order.h', 'checks/os-device-unavailable.c', 'checks/host_rtos.py']
CASES = ('no-device', 'reverse-order', 'gap', 'numbered-by-os', 'in-stop', 'board-owner')
# Each mutant must fail at least one case.
MUTANTS = [
    ('if(!first||(!all&&!earlier_recorded(first->fault_order)))return;',
     'if(!first||(!all&&!earlier_recorded(first->fault_order)&&0))return;',
     'a fault is noted before the fault that caused it'),
    ('    if(q->device!=OS_QUIESCE_DEVICE_ONLY&&os_service_absent)os_service_absent((enum os_service)(q->device-1u));\n', '',
     'the faulted service stays open'),
    ('    if(!stopping&&!q->device)return 0;', '    if(!stopping)return 0;', 'a device fault stops the board'),
]


def build(output, quiesce):
    return host_rtos.build(output, ['checks/os-device-unavailable.c', quiesce, 'apps/os/services.c', 'runtime/deadline.c'],
                           'os-device-unavailable', includes=[ROOT / 'apps/os', ROOT / 'platform/a733-smp-cached'])


def run(exe):
    return {case: subprocess.run([str(exe), case], capture_output=True, text=True, env=environment(), timeout=60)
            for case in CASES}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    results = run(build(args.output / 'model', 'apps/os/quiesce.c'))
    for case, done in results.items():
        assert done.returncode == 0, (case, done.stdout, done.stderr)
    refused = {}
    for index, (old, new, why) in enumerate(MUTANTS):
        directory = args.output / ('mutant-%d' % index)
        source = host_rtos.mutated(directory, 'apps/os/quiesce.c', old, new)
        failed = [case for case, done in run(build(directory, source)).items() if done.returncode != 0]
        assert failed, ('mutant survived', why)
        refused[why] = failed
    save(args.output / 'result.json', {'passed': True, 'cases': {c: d.stdout.strip() for c, d in results.items()},
                                       'mutants': refused})
    for done in results.values():
        print(done.stdout, end='')
    print('PASS device fault as no device, in fault order: %d cases, %d mutants refused' % (len(CASES), len(refused)))


if __name__ == '__main__':
    main()
