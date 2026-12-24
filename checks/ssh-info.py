#!/usr/bin/env python3
"""Exercise typed shell output, two rate readers and retained/followed logs through a short SSH window."""
import argparse
from pathlib import Path
import subprocess
from harness import CLANG, SANITIZE, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/obs-view.c', 'apps/os/obs-view.h', 'apps/os/obs-text.h', 'apps/os/ssh-status.h', 'checks/deadline-host',
                'apps/os/ssh-info.c', 'apps/os/ssh-info.h', 'apps/os/usb-net.h', 'apps/os/wifi-status.c', 'apps/os/wifi-status.h', 'checks/ssh-info.c', 'checks/console-setup.c',
                'apps/os/hostname.c', 'apps/os/board-name.c', 'drivers/storage/storage_digest.c', 'include/sunstone_board_name.h',
                'apps/os/ssh-wifi-settings.c', 'apps/os/wifi-settings.c', 'apps/os/settings-lock.h', 'apps/os/ssh-settings.h',
                'apps/os/console-setup.c', 'apps/os/wifi-card-format.c', 'apps/os/wifi-card.h', 'runtime/obs.c', 'runtime/obs-log.c', 'include/sunstone_obs.h', 'include/sunstone_obs_owner.h',
                'include/sunstone_log.h', 'include/sunstone_log_owner.h', 'network/ssh/ssh.h',
                'apps/os/storage.h', 'include/sunstone_file_request.h', 'include/sunstone_storage.h']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    exe = out / 'ssh-info'
    subprocess.run([CLANG, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', '-O1', *SANITIZE,
                    '-Wl,--wrap=realloc,--wrap=os_obs_reader_path,--wrap=ss_obs_schema', '-pthread', '-Ichecks/deadline-host',
                    '-Iinclude', '-Inetwork/ssh', '-Iapps/os', 'runtime/obs.c', 'runtime/obs-log.c',
                    'apps/os/obs-view.c', 'apps/os/ssh-info.c', 'apps/os/wifi-status.c', 'checks/ssh-info.c', '-o', exe],
                   cwd=ROOT, check=True, env=environment())
    result = subprocess.run([exe], check=True, capture_output=True, text=True, env=environment())
    (out / 'check.log').write_text(result.stdout)
    print(result.stdout, end='')
    setup = out / 'console-setup'
    subprocess.run([CLANG, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', '-O1', *SANITIZE, '-Ichecks/npu-startup-host',
                    '-Iinclude', '-Inetwork', '-Inetwork/ssh', '-Iapps/os', 'checks/console-setup.c',
                    'apps/os/wifi-card-format.c', 'apps/os/board-name.c', 'drivers/storage/storage_digest.c', '-o', setup],
                   cwd=ROOT, check=True, env=environment())
    subprocess.run([setup], check=True, env=environment())


if __name__ == '__main__':
    main()
