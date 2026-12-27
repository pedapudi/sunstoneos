#!/usr/bin/env python3
"""Exercise the Mesa locks on three vCPUs of the partitioned QEMU OS."""
import argparse
import importlib.util
from pathlib import Path
import struct
import sys

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / 'sdk/mesa/runtime'
CHECK_INPUTS = ('sdk/mesa/runtime/include',)
spec = importlib.util.spec_from_file_location('os_boot', ROOT / 'checks/qemu-os-boot.py')
os_boot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(os_boot)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--jobs', type=int, default=1)
args = parser.parse_args()
if args.jobs < 1:
    parser.error('--jobs must be positive')
args.output.mkdir(parents=True, exist_ok=True)
include = ('-I' + str(RUNTIME / 'include'),)
image = os_boot.Image(args.output / 'image', extra_units=[
    (RUNTIME / 'locks.c', include), (RUNTIME / 'time.c', include)])
app = image.application('mesa-locks', [])
app[1].append((RUNTIME / 'tests/locks.c', include))
elf = image.build(app, workers=args.jobs)
volume = os_boot.bench_volume([])
contract = os_boot.contract_for(elf, volume)
log = args.output / 'run.log'
output, status, seconds = os_boot.boot(elf, contract, volume, os_boot.scenario(), log)
case = os_boot.Case('mesa-locks', output, status, seconds, log)
case.clean()
assert bytes.fromhex(case.finished['result']) == struct.pack('<5I', 0, 1, 2, 1, 2), case.finished
print('PASS application constructor TLS and Mesa pthread synchronization on three guest CPUs')
