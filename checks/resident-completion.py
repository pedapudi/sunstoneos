#!/usr/bin/env python3
"""Check completion and failure discrimination in resident supervision: a finished application does not stop the OS."""
import argparse
import json
from pathlib import Path
import subprocess

import host_rtos
from harness import environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--out', '{output}']]
CHECK_INPUTS = ['apps/os/services.c', 'apps/os/usb-service.c', 'apps/os/os-services.h', 'checks/resident-completion.c']


def build(output):
    definitions = ['SUNSTONE_BOARD_USB2_DUAL=1', 'configUSE_APPLICATION_TASK_TAG=1',
                   'SUNSTONE_A733_OS=1', 'SUNSTONE_A733_FAULT_PAGE=1',
                   'SERVICES_SOURCE="%s"' % (ROOT / 'apps/os/services.c')]
    return host_rtos.build(output, ['checks/resident-completion.c', 'runtime/deadline.c', 'apps/os/sd_owner.c',
                                    'apps/os/usb-service.c',
                                    'apps/os/quiesce.c', 'drivers/storage/a733_storage_fence.c',
                                    'drivers/storage/a733_storage_bounds.c', 'drivers/storage/storage_digest.c'],
                           'production', defines=definitions,
                           flags=['-ffunction-sections', '-fdata-sections', '-fsanitize-address-globals-dead-stripping'],
                           link=['-Wl,--gc-sections'],
                           includes=[ROOT / 'platform/a733-smp-cached', ROOT / 'apps/os', ROOT / 'apps/os/config'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', '--out', dest='out', type=Path, required=True)
    args = parser.parse_args()
    rows = []
    binary = build(args.out)
    for mode, name in enumerate(('liveness-bypass', 'silent-services', 'failed-result',
                                 'fault-before-stop', 'stale-service', 'successful-completion', 'open-while-supervised',
                                 'radio-after-volume', 'worker-stall', 'worker-after-finish', 'confirm',
                                 'changed-header', 'stop-after-grant', 'late-dispatch', 'readback', 'close-failure')):
        subprocess.run([str(binary), str(mode)], check=True, env=environment())
        rows.append({'case': name, 'passed': True})
    (args.out / 'results.json').write_text(json.dumps({'physical_access': False, 'rows': rows}, indent=2) + '\n')
    print('PASS %d resident completion cases; no device access' % len(rows))


if __name__ == '__main__':
    main()
