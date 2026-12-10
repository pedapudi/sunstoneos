#!/usr/bin/env python3
"""Compare the linked stack walk of a synthetic AArch64 task with clang's text report."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['tools/task-stack-depth.py']
GATE_RUNS = [['--output', '{output}', '--clang', '/usr/lib/llvm-21/bin/clang',
              '--lld', '{cache}/host/usr/lib/llvm-21/bin/ld.lld']]

SOURCE = '''
typedef unsigned (*callback)(unsigned);
static volatile unsigned sink;

static unsigned large(unsigned n)
{
    volatile unsigned data[1024];
    data[n % 1024] = n;
    return data[n % 1024];
}

static unsigned small(unsigned n)
{
    volatile unsigned data[8];
    data[n % 8] = n;
    return data[n % 8];
}

callback const callbacks[] = {large, small};
unsigned apply(callback run, unsigned n) { return run(n) + 1; }

unsigned entry(unsigned n)
{
    volatile unsigned data[64];
    data[n % 64] = n;
    return apply(callbacks[n % 2], data[n % 64]) + data[n % 64];
}

unsigned cycle(unsigned n) { return n ? cycle(n - 1) + sink : sink; }
unsigned dynamic(unsigned n)
{
    if (!n) return 0;
    volatile unsigned data[n];
    data[n - 1] = n;
    return data[n - 1];
}
'''


def check(args):
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    source = output / 'task.c'
    source.write_text(SOURCE)
    obj = output / 'task.o'
    image = output / 'task.elf'
    subprocess.run([args.clang, '--target=aarch64-none-elf', '-O2', '-ffreestanding', '-fno-inline',
                    '-fno-optimize-sibling-calls', '-fstack-size-section', '-fstack-usage',
                    '-c', source, '-o', obj], check=True)
    subprocess.run([args.lld, '-e', 'entry', obj, '-o', image], check=True)

    frames = {}
    for line in obj.with_suffix('.su').read_text().splitlines():
        location, size, _ = line.split('\t')
        frames[location.rsplit(':', 1)[1]] = int(size)

    dump = subprocess.check_output([str(Path(args.clang).with_name('llvm-objdump')), '-d',
                                    '--disassemble-symbols=apply', image], text=True)
    start = int(re.search(r'^([\da-f]+) <apply>:', dump, re.M)[1], 16)
    instruction = int(re.search(r'^\s*([\da-f]+):.*\bblr\b', dump, re.M)[1], 16)
    site = hex(instruction - start)
    targets = [{'table': 'callbacks', 'offset': offset} for offset in (0, 8)]
    spec = output / 'spec.json'

    def run(name, symbol, transfers=None, error=None):
        spec.write_text(json.dumps({'roots': {'task': symbol}, 'indirect': transfers or {}}))
        result = output / (name + '.json')
        command = [sys.executable, str(ROOT / 'tools/task-stack-depth.py'), image,
                   '--spec', spec, '--output', result]
        process = subprocess.run(command, capture_output=True, text=True)
        if error:
            assert process.returncode == 1 and error in process.stderr, process.stderr
            return None
        if process.returncode:
            raise RuntimeError(process.stderr)
        return json.loads(result.read_text())['task']

    report = run('valid', 'entry', {'apply': {site: targets}})
    assert report['bytes'] == sum(frames[name] for name in ('entry', 'apply', 'large'))
    assert report['path'][-1] == ['large@task.c', frames['large']]
    assert report['bytes'] > 4096
    run('missing-targets', 'entry', error='unresolved blr')
    run('stale-site', 'entry', {'apply': {site: targets, '0x0': targets}}, error='no indirect transfer')
    run('bad-field', 'entry', {'apply': {site: [{'table': 'callbacks', 'offset': 16}]}},
        error='outside symbol extent')
    run('recursion', 'cycle', error='recursion through cycle -> cycle')
    run('dynamic', 'dynamic', error='no stack size')
    print(f'PASS task-stack-depth: {report["bytes"]} bytes through the linked callback table')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--clang', default='/usr/lib/llvm-21/bin/clang')
    parser.add_argument('--lld', default=str(Path.home() / '.cache/sunstoneos/host/usr/lib/llvm-21/bin/ld.lld'))
    check(parser.parse_args())
