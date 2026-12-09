#!/usr/bin/env python3
"""Check the encoder's stream path: a picture after the first writes the job's words, the trigger and the acknowledgment, and the
register file it leaves is the full sequence's.

checks/a733-video-encode-stream.c runs the actual binding and executor (the model of checks/a733-video-encode-cold.c) three ways:
the full sequence on job 2, the full sequence on job 3, and the full sequence on job 1 followed by the stream start on job 2 and on
job 3. It requires the register file after each stream start to equal the one the full sequence makes for that job, register for
register, so that no constant word, the quantiser included, is missing and no address is stale; the offsets written to be exactly
the ones whose values differ between two jobs' full sequences (derived from the two sequences, not listed) plus the trigger, then
the acknowledgment; and one batch hold and one finish hold per picture.

The barrier is in AArch64 code that a host model cannot run, so this check compiles apps' unit core for AArch64 and reads the
batch write's assembly: one DSB SY, the stores in a loop with none between them, and one DSB SY after the last. The first orders
the cleaned picture and the CPU's header before the first device store; the last completes the stores, the trigger among them,
before the owner continues. Stores to the Device-nGnRnE mapping are ordered among themselves, so a barrier per store adds only
cost.

Each mutant changes sources of the stream path and must fail the model or the assembly check."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

from harness import CLANG, SANITIZE, environment

sys.dont_write_bytecode = True
GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]
ROM = Path.home() / '.cache/sunstoneos/sources/brom/ns-brom.bin'
ROM_SHA256 = '95be69c916846a8259578565f3193a6b9ab0625294d5374f3dc6c2f667fc6169'
SOURCES = ['drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c',
           'drivers/video/a733_video_encode_platform.c', 'drivers/video/a733_video_unit.c',
           'drivers/gpu/a733_gpu_resources.c', 'drivers/clock/a733_clock_leases.c', 'drivers/power/a733_pmic.c',
           'drivers/power/a733_rail_leases.c', 'drivers/pinctrl/a733_pins.c', 'drivers/pinctrl/a733_pin_tables.c',
           'drivers/power/a733_pmic_consumer.c', 'drivers/gpu/a733_gpu_power.c', 'drivers/power/a733_power_domains.c']
CHECK_INPUTS = ['drivers/video/a733_video_jpeg_encode.c', 'drivers/video/a733_video_jpeg_encode_tables.c',
                'drivers/video/a733_video_encode_platform.c', 'drivers/video/a733_video_unit.c',
                'drivers/gpu/a733_gpu_resources.c', 'drivers/clock/a733_clock_leases.c', 'drivers/power/a733_pmic.c',
                'drivers/power/a733_rail_leases.c', 'drivers/pinctrl/a733_pins.c', 'drivers/pinctrl/a733_pin_tables.c',
                'drivers/power/a733_pmic_consumer.c', 'drivers/gpu/a733_gpu_power.c', 'drivers/power/a733_power_domains.c',
                'checks/a733-video-encode-stream.c', 'checks/a733-video-encode-cold.c', 'checks/power-domains-model.h',
                'checks/a733-pmic.c', 'include/a733_pll_lock.h', 'include/a733_video_jpeg_encode.h',
                'include/a733_video_encode_platform.h', 'include/a733_video_unit.h', 'include/a733_power_domains.h',
                'include/a733_power_domain_row.h', 'include/a733_power_domains_native.h', 'include/a733_mmio.h']
JPEG = 'drivers/video/a733_video_jpeg_encode.c'
UNIT = 'drivers/video/a733_video_unit.c'
HEADER = 'include/a733_video_jpeg_encode.h'
PLATFORM = 'drivers/video/a733_video_encode_platform.c'
BATCH = ('    a733_mmio_dsb_sy();\n    for(unsigned i=0;i<n;++i)a733_mmio_write32(base+pairs[i][0],pairs[i][1]);\n'
         '    a733_mmio_dsb_sy();return 1;')
# Each mutant: a name and the edits (path, old, new) that make it.
MUTANTS = [
    ('no barrier at all', [(UNIT, BATCH, BATCH.replace('a733_mmio_dsb_sy();', '').replace('return 1;', 'return 1;'))]),
    ('no barrier after the last store', [(UNIT, 'pairs[i][1]);\n    a733_mmio_dsb_sy();return 1;', 'pairs[i][1]);\n    return 1;')]),
    ('no barrier before the first store', [(UNIT, '    a733_mmio_dsb_sy();\n    for(unsigned i=0;i<n;++i)a733_mmio_write32(base',
                                            '    for(unsigned i=0;i<n;++i)a733_mmio_write32(base')]),
    ('a barrier after every store', [(UNIT, 'a733_mmio_write32(base+pairs[i][0],pairs[i][1]);\n    a733_mmio_dsb_sy();return 1;',
                                       '{a733_mmio_write32(base+pairs[i][0],pairs[i][1]);a733_mmio_dsb_sy();}\n    a733_mmio_dsb_sy();return 1;')]),
    ('a stale address: the first job\'s words reused', [(JPEG, '        programmed_job(j,i,&o,&v);\n        int take=0;',
        '        static struct a733_jpeg_encode_job first;static int have;if(!have){first=*j;have=1;}\n        programmed_job(&first,i,&o,&v);\n        int take=0;')]),
    ('the output bit position left out (the board stream\'s failure)', [(JPEG, '{0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c}', '{0xa78,0xa7c,0xa80,0xb80,0xb84,0xb8c}')]),
    ('the output start left out', [(JPEG, '{0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c}', '{0xa78,0xa7c,0xa80,0xb84,0xb88,0xb8c}')]),
    ('the output capacity left out', [(JPEG, '{0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c}', '{0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88}')]),
    ('a constant word rewritten', [(JPEG, '{0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c}', '{0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c,0xa38}')]),
    ('the quantiser rewritten for every picture', [(JPEG, 'const int quality=!prev||prev->quality!=j->quality;', 'const int quality=1;')]),
    ('the size words rewritten for every picture', [(JPEG, 'const int geometry=!prev||prev->width!=j->width||prev->height!=j->height||prev->stride!=j->stride||prev->format!=j->format;', 'const int geometry=1;')]),
    ('a change of size ignored', [(JPEG, 'const int geometry=!prev||prev->width!=j->width||prev->height!=j->height||prev->stride!=j->stride||prev->format!=j->format;', 'const int geometry=!prev;')]),
    ('a change of format ignored', [(JPEG, '||prev->stride!=j->stride||prev->format!=j->format;', '||prev->stride!=j->stride;')]),
    ('a change of quality ignored', [(JPEG, 'const int quality=!prev||prev->quality!=j->quality;', 'const int quality=!prev;')]),
    ('the trigger first', [(JPEG, '    pairs[n][0]=0xb18;pairs[n][1]=0x10008;\n    return n+1;',
                            '    for(unsigned k=n;k>0;--k){pairs[k][0]=pairs[k-1][0];pairs[k][1]=pairs[k-1][1];}\n    pairs[0][0]=0xb18;pairs[0][1]=0x10008;\n    return n+1;')]),
    ('the batch written as separate holds', [(PLATFORM, '    if(a733_video_unit_write_batch(u,VE,pairs,n)!=1)return -1;\n    return unlock(u);',
        '    for(unsigned i=0;i<n;++i){if(a733_video_unit_write_batch(u,VE,pairs+i,1)!=1)return -1;if(unlock(u)!=1)return -1;if(i+1<n&&lock(u)!=1)return -1;}\n    return 1;')]),
]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
out = args.output
out.mkdir(parents=True, exist_ok=False)
assert hashlib.sha256(ROM.read_bytes()).hexdigest() == ROM_SHA256, 'published nonsecure ROM differs'
flags = ['-std=c11', '-Wall', '-Wextra', '-O1', '-g', *SANITIZE]
runtime = {**environment(), 'UBSAN_OPTIONS': 'halt_on_error=1', 'ASAN_OPTIONS': 'detect_leaks=0', 'TMPDIR': str(out)}


def build(root, binary, log):
    include = ['-I', root / 'include'] if root != ROOT else []
    units = [root / s if (root / s).exists() else ROOT / s for s in SOURCES]
    strict = ['-Werror'] if root == ROOT else []
    result = subprocess.run(list(map(str, [CLANG, *flags, *strict, *include, '-I', ROOT / 'include', '-I', ROOT / 'checks', *units,
                                           ROOT / 'checks/a733-video-encode-stream.c', '-o', binary])),
                            capture_output=True, text=True, env=runtime)
    log.write_text(result.stdout + result.stderr)
    assert result.returncode == 0, log.read_text()[-2000:]


def model(binary):
    return subprocess.run([str(binary), str(ROM)], capture_output=True, text=True, env=runtime)


def barriers(root, work):
    """The batch write's events in AArch64: 'dsb', 'store' in order, as the compiler emits them."""
    include = ['-I', str(root / 'include')] if root != ROOT else []
    asm = work / 'unit.s'
    result = subprocess.run([str(CLANG), '--target=aarch64-none-elf', '-O2', '-S', '-ffreestanding', '-mgeneral-regs-only',
                             *include, '-I', str(ROOT / 'include'), str(root / UNIT if (root / UNIT).exists() else ROOT / UNIT),
                             '-o', str(asm)], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr[-1500:]
    text = asm.read_text()
    body = re.search(r'^a733_video_unit_native_write_batch:.*?-- End function', text, re.S | re.M)
    assert body, 'the batch write is not in the AArch64 assembly'
    events = []
    for line in body[0].splitlines():
        op = line.split('//')[0].split()
        if op and op[0] == 'dsb':
            events.append('dsb ' + ' '.join(op[1:]))
        elif op and op[0] in ('str', 'stlr', 'stp') and '[x' in line:
            events.append('store')
    return events


def check_barriers(events):
    """One DSB SY, then the stores of the loop, then one DSB SY, and nothing else."""
    collapsed = [e for i, e in enumerate(events) if i == 0 or e != events[i - 1]]
    return events.count('dsb sy') == 2 and collapsed == ['dsb sy', 'store', 'dsb sy']


binary = out / 'stream'
build(ROOT, binary, out / 'build.log')
result = model(binary)
(out / 'stream.log').write_text(result.stdout + result.stderr)
assert result.returncode == 0, result.stdout[-1500:] + result.stderr[-1500:]
lines = result.stdout.splitlines()
assert lines[-1].startswith('PASS: encoder stream path equals the full sequence'), lines[-1]
(out / 'asm').mkdir()
events = barriers(ROOT, out / 'asm')
assert check_barriers(events), f'the batch write\'s barriers are {events}'
refused = []
for i, (name, edits) in enumerate(MUTANTS):
    root = out / 'mutants' / str(i)
    for path, old, new in edits:
        base = root / path if (root / path).exists() else ROOT / path
        text = base.read_text()
        assert text.count(old) == 1, (name, old[:80])
        (root / path).parent.mkdir(parents=True, exist_ok=True)
        (root / path).write_text(text.replace(old, new))
    work = root / 'work'
    work.mkdir(parents=True, exist_ok=True)
    caught = ''
    try:
        mutant = root / 'stream'
        build(root, mutant, root / 'build.log')
        run = model(mutant)
        (root / 'run.log').write_text(run.stdout + run.stderr)
        if run.returncode != 0:
            caught = 'model'
    except AssertionError:
        caught = 'build'
    if not caught:
        if not check_barriers(barriers(root, work)):
            caught = 'assembly'
    assert caught, ('mutant survived', name)
    refused.append(dict(mutant=name, refused_by=caught))
record = dict(rom_sha256=ROM_SHA256, model=lines[:-1], batch_write_events=events, mutants_refused=refused,
              inputs={name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in CHECK_INPUTS})
(out / 'result.json').write_text(json.dumps(record, indent=1) + '\n')
print(f'PASS video encoder stream path: register file equals the full sequence, one hold and one barrier pair per batch, {len(refused)} mutants refused')
