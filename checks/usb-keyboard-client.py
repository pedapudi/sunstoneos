#!/usr/bin/env python3
"""Exercise the OS client's USB storage and keyboard-report mailboxes (apps/os/client.c) under sequential and
concurrent reads: a call with no such device attached answers SS_USB_NO_DEVICE at once, a read is served by the owner,
reports survive a reader's claim, detach and another interface, and one owner publishes while the application reads
on another CPU."""
import argparse
from pathlib import Path
import host_rtos

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    exe = host_rtos.build(out, ['checks/usb-keyboard-client.c', 'drivers/usb/host/hid.c', 'apps/os/quiesce.c', 'runtime/deadline.c'],
                          'keyboard', includes=[ROOT / 'apps/os', ROOT / 'apps/os/config'],
                          flags=['-pthread', '-ffunction-sections', '-fdata-sections'], link=['-Wl,--gc-sections'])
    result = host_rtos.run(exe)
    (out / 'run.log').write_text(result.stdout + result.stderr)
    assert result.returncode == 0, ('run', result.stdout, result.stderr)
    print((out / 'run.log').read_text().strip())


if __name__ == '__main__':
    main()
