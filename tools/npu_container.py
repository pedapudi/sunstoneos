"""Run the offline NPU compiler or simulator with caller-owned host output."""
import os
from pathlib import Path


def sdk_command(image, work, memory, *command, options=()):
    if not os.getuid():
        raise SystemExit('Run the NPU tools as the user who owns the working directory.')
    # The SDK lives below /root in the image. Permit traversal there only inside
    # this container, then drop privileges before any compiler or simulator runs.
    return ['docker', 'run', '--rm', '--pull', 'never', '--network', 'none',
            '--memory', memory, '--memory-swap', memory, '--log-driver', 'none',
            '--cap-drop', 'ALL', '--cap-add', 'SETUID', '--cap-add', 'SETGID',
            '--security-opt', 'no-new-privileges', '-e', 'HOME=/tmp',
            '-v', f'{Path(work).resolve(strict=True)}:/work', '-w', '/work',
            '-v', f'{Path(__file__).resolve().parent}:/tools:ro', *options,
            image, 'bash', '-c',
            'chmod o+x /root && exec setpriv --reuid "$1" --regid "$2" --clear-groups "${@:3}"',
            '_', str(os.getuid()), str(os.getgid()), *command]
