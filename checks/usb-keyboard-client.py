#!/usr/bin/env python3
"""Exercise the OS client's single-sector storage and keyboard-report mailboxes (apps/os/client.c) under sequential and
concurrent reads: a call with no such device attached answers SS_USB_NO_DEVICE at once, a read is served by the owner,
reports survive a reader's claim, detach and another interface, and one owner publishes while the application reads
on another CPU. A control that lets the owner publish over a claimed report must fail."""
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
    defines = []
    # The fixture skips os.h; it takes the no-deadline value from it.
    far = next(l for l in (ROOT / 'include/sunstone_deadline.h').read_text().splitlines() if l.startswith('#define OS_NO_DEADLINE_US '))
    (out / 'os-limits.h').write_text('#include <stdint.h>\n' + far + '\n')
    includes = [out, ROOT / 'apps/os', ROOT / 'apps/os/config']
    def build(name, client=None, quiet=False):
        defs = defines + (['KEYBOARD_CLIENT_SOURCE="%s"' % client] if client else [])
        return host_rtos.build(out, ['checks/usb-keyboard-client.c', 'apps/os/quiesce.c', 'runtime/deadline.c'], name, defines=defs, includes=includes,
                               flags=['-pthread', '-ffunction-sections', '-fdata-sections'] + (['-w'] if quiet else []), link=['-Wl,--gc-sections'])
    exe = build('keyboard')
    result = host_rtos.run(exe)
    (out / 'run.log').write_text(result.stdout + result.stderr)
    assert result.returncode == 0, ('run', result.stdout, result.stderr)
    # Negative control: the owner publishing over a claimed report must fail the check.
    mutant = host_rtos.mutated(out, 'apps/os/client.c', 'if(state>1||(state==1&&!keyboard_pending.invalidate)||',
                               'if((state==1&&!keyboard_pending.invalidate)||', 'publish-over-reader.c')
    control = host_rtos.run(build('keyboard-control', mutant, True))
    assert control.returncode != 0, 'control passed: publication over a claimed report'
    print((out / 'run.log').read_text().strip())


if __name__ == '__main__':
    main()
