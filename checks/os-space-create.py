#!/usr/bin/env python3
"""Check the task-creation hook of include/os_space.h: space from the creator's tag or the creation call, a direct creation in the init hook refused, and the default affinity of an OS task equal to the build's service mask."""
import argparse
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['include/os_space.h', 'include/a733_smp_placement.h', 'checks/os-space-create.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    def build(name, defines):
        binary = args.output / name
        result = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
                                 *defines, '-I' + str(ROOT / 'include'), str(ROOT / 'checks/os-space-create.c'),
                                 '-o', str(binary)], capture_output=True, text=True, cwd=ROOT, env=harness.environment())
        return binary, result

    # The default service mask is core 0 alone, today's placement; a build that sets cores 0 to 5 gives every OS task that mask.
    for name, defines in (('os-space-create', ['-DEXPECTED_SERVICE_MASK=1u']),
                          ('os-space-create-spread', ['-DA733_SMP_SERVICE_MASK=0x3Fu', '-DEXPECTED_SERVICE_MASK=0x3Fu'])):
        binary, result = build(name, defines)
        print(result.stdout + result.stderr, end='')
        result.check_returncode()
        result = subprocess.run([str(binary)], capture_output=True, text=True, env=harness.environment())
        print(name + ': ' + result.stdout + result.stderr, end='')
        result.check_returncode()
    # A mask without the service core, or with an A76 core, must not compile (include/a733_smp_placement.h).
    for mask in ('0x3Eu', '0xC1u'):
        _, result = build('os-space-create-refused', ['-DA733_SMP_SERVICE_MASK=' + mask, '-DEXPECTED_SERVICE_MASK=' + mask])
        if result.returncode == 0 or 'the service mask must hold the service core' not in result.stderr:
            sys.exit('service mask %s compiled; the placement header must refuse it' % mask)
        print('service mask %s refused' % mask)

if __name__ == '__main__':
    main()
