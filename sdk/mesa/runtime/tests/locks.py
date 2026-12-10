#!/usr/bin/env python3
"""Exercise the Mesa locks on three vCPUs of the partitioned QEMU OS."""
import argparse
import importlib.util
from pathlib import Path
import struct
import sys

RUNTIME = Path(__file__).resolve().parents[1]
ROOT = RUNTIME.parents[2]
sys.path.insert(0, str(ROOT / 'checks'))
spec = importlib.util.spec_from_file_location('os_boot', ROOT / 'checks/qemu-os-boot.py')
os_boot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(os_boot)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
include = ('-I' + str(RUNTIME / 'include'),)
alloc = args.output.resolve() / 'test-alloc.h'
alloc.write_text('#include <stddef.h>\nvoid *mutex_test_alloc(size_t);\nvoid mutex_test_free(void *);\n')
# The A733 SMP-newlib image enables recursive mutexes. Enable that same branch
# in this one virtual-board image, whose normal profile has no newlib.
libgcc = next((os_boot.CACHE / 'host').glob('arm-gnu-toolchain-*/lib/gcc/aarch64-none-elf/14.3.1/libgcc.a'))
image = os_boot.Image(args.output / 'image', extra_units=[
    (RUNTIME / 'locks.c', (*include, '-include', str(alloc), '-Dmalloc=mutex_test_alloc', '-Dfree=mutex_test_free')),
    (RUNTIME / 'time.c', include), (RUNTIME / 'tests/locks.c', include)], extra_libraries=[libgcc])
app = image.application('mesa-locks', [])
(app[0] / 'FreeRTOSConfig.h').write_text(
    '#include "' + str(ROOT / 'platform/qemu-os/FreeRTOSConfig.h') + '"\n'
    '#undef configUSE_RECURSIVE_MUTEXES\n#define configUSE_RECURSIVE_MUTEXES 1\n')
elf = image.build(app)
session, contract, run = os_boot.session_for(elf, bytes(16))
log = args.output / 'run.log'
output, status, seconds = os_boot.boot(elf, session, contract, os_boot.scenario(), run['inputs'], log)
case = os_boot.Case('mesa-locks', output, status, seconds, log)
case.clean()
assert bytes.fromhex(case.finished['result']) == struct.pack('<5I', 0, 1, 2, 1, 2), case.finished
print('PASS Mesa pthread mutex, once, condition, timeout, reader/writer lock and barrier on three guest CPUs')
