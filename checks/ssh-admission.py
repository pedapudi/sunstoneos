#!/usr/bin/env python3
"""Run the native SSH application-command adapter with deterministic acceptors and real pipe rings."""
import argparse
from pathlib import Path

import host_rtos

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/ssh.c', 'apps/os/ssh-settings.c', 'apps/os/ssh-settings.h', 'apps/os/storage.h', 'apps/os/python-service.h', 'apps/os/owner-memory.h', 'apps/ssh-shell/main.c',
                'apps/os/board-name.c', 'include/sunstone_board_name.h', 'drivers/storage/storage_digest.c',
                'include/umem.h', 'include/sunstone_ssh.h', 'include/sunstone_fs.h',
                'include/sunstone_file_request.h', 'include/sunstone_storage.h',
                'network/ssh', 'network/sockring.c', 'network/sockring.h',
                'apps/os/ssh-status.h', 'apps/os/wifi-probe.c', 'apps/os/wifi-status.h',
                'checks/ssh-admission.c', 'checks/host_rtos.py', 'checks/host']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    # The host runs the adapter and the pipe only. Discard the board's socket,
    # radio and startup sections, including their sanitizer metadata.
    exe = host_rtos.build(args.output,
                          ['checks/ssh-admission.c', 'apps/os/board-name.c', 'apps/os/wifi-probe.c', 'drivers/storage/storage_digest.c',
                           'network/ssh/ssh_pipe.c', 'network/sockring.c'],
                          'ssh-admission', shim=False,
                          includes=[ROOT / 'network/ssh', ROOT / 'network', ROOT / 'apps/os',
                                    host_rtos.CACHE / 'sources/monocypher-4.0.2/src', ROOT / 'platform/a733-smp-cached'],
                          defines=['SUNSTONE_A733_OS=1', 'SUNSTONE_MICROPYTHON=1', 'SSH_FILES=1'],
                          flags=['-ffunction-sections', '-fdata-sections', '-fsanitize-address-globals-dead-stripping'],
                          link=['-Wl,--gc-sections,-z,start-stop-gc'])
    result = host_rtos.run(exe)
    print(result.stdout, end='')
    if result.returncode:
        raise SystemExit(result.stderr or f'adapter exited with status {result.returncode}')


if __name__ == '__main__':
    main()
