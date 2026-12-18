#!/usr/bin/env python3
"""The application's TCP calls over the real socket rings, with the check as the network task."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
output = parser.parse_args().output.resolve()
output.mkdir(parents=True, exist_ok=False)
program = output / 'app-tcp'
subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                '-I', 'checks/npu-startup-host', '-I', 'include', '-I', 'network', '-I', 'network/ssh',
                'checks/app-tcp.c', 'network/sockring.c', '-o', program], cwd=ROOT, check=True)
subprocess.run([program], check=True)
