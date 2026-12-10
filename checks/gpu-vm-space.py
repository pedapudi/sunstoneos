#!/usr/bin/env python3
"""Check the live GPU address space and its ledger device space: random maps and unmaps against a model and a whole build, refusals, and the record kept until the MMU flush (checks/gpu-vm-space.c)."""
import argparse
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output / 'gpu-vm-space'
    commands = [
        ['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I' + str(ROOT / 'include'),
         str(ROOT / 'checks/gpu-vm-space.c'), str(ROOT / 'drivers/gpu/pvr_gpu_vm.c'),
         str(ROOT / 'drivers/gpu/pvr_gpu_vm_space.c'), str(ROOT / 'platform/a733/gpu_space.c'), str(ROOT / 'kernel/umem/umem.c'), '-o', str(binary)],
        [str(binary)],
    ]
    results = []
    for index, command in enumerate(commands):
        result = subprocess.run(command, capture_output=True, text=True,
                                env={**harness.environment(), 'ASAN_OPTIONS': 'detect_leaks=0'})
        (args.output / f'{index}.log').write_text(result.stdout + result.stderr)
        results.append({'command': command, 'exit': result.returncode})
        harness.save(args.output / 'result.json', {'physical_access': False, 'steps': results})
        print(result.stdout + result.stderr, end='')
        result.check_returncode()


if __name__ == '__main__':
    main()
