#!/usr/bin/env python3
"""Check the native G2D diagnostic and decoder with simulated device completions."""
import argparse
import importlib.util
import json
import shutil
import subprocess
import sys
from pathlib import Path

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]


def decoder():
    spec = importlib.util.spec_from_file_location('g2d_rotate_host', ROOT / 'apps/g2d-rotate/host.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build(out):
    cc = shutil.which('clang-21') or shutil.which('clang') or shutil.which('gcc')
    binary = out / 'g2d-rotate'
    command = [cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
               '-fno-sanitize-recover=all', '-Iinclude',
               'apps/g2d-rotate/main.c', 'checks/g2d-rotate-host/sdk.c', '-o', str(binary)]
    done = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    if done.returncode:
        sys.exit(done.stderr)
    return binary


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    host = decoder()
    problems = []
    binary = build(a.output)

    def run(name):
        result = a.output / (name + '.bin')
        subprocess.run([str(binary), str(result), name], check=True)
        decoded = host.decode(result.read_bytes())
        errors = host.failures(decoded)
        if bool(errors) != (name != 'predicted'):
            problems.append(f'{name} gave unexpected verdict {errors}')
        return decoded

    record = run('predicted')
    crc, ops = record['crc'], record['ops']
    reference = host.predicted()
    if record['status'] != 'done' or record['stage'] != 16 or not record['plan']['matches']:
        problems.append(f"status {record['status']}, stage {record['stage']}, plan {record['plan']}")
    if not (record['predicted'] and record['exact'] and record['inverse_90_270']) or not crc.get('output_matches') or \
            not crc['source_unchanged'] or not crc['before_match'] or crc['output'] != reference['output_crc']:
        problems.append(f'predicted outcome not decoded: {crc}, {[o.get("model") for o in ops]}')
    for k, (o, want) in enumerate(zip(ops, reference['ops'])):
        if o['rect_crc'] != want['rect_crc'] or o['samples']['corners'] != want['corners'] or not o['samples_match']:
            problems.append(f'rotate {k + 1}: {o["rect_crc"]} {o["samples"]}, reference {want}')
    before = run('input-axes')
    if record['flip_axes'] != 'output' or before['flip_axes'] != 'input':
        problems.append('Failed to distinguish the flip coordinate systems')
    if (before['predicted'] or [o['model'] for o in before['ops'][-2:]] != ['antitranspose/exact', 'transpose/exact']
            or any(o['mismatches'] != host.W * host.H for o in before['ops'][-2:])):
        problems.append('Expected every pixel to disagree when flipping the input')
    if host.flip_axes([dict(o) for o in ops[-2:]], [0, 0]) is not None:
        problems.append('Accepted an ambiguous pair')
    if run('inconsistent')['flip_axes'] is not None:
        problems.append('Accepted different conventions for the two quarter turns')
    zeroed = run('zeroed')
    if [o.get('model') for o in zeroed['ops']] != [job.model.replace('/exact', '/zeroed') for job in host.QUARTER]:
        problems.append('Transparent pixel loss went undetected')
    swapped = run('swap-turn')
    if [o.get('model') for o in swapped['ops'][2:4]] != ['ccw/exact', 'cw/exact'] or not swapped['inverse_90_270']:
        problems.append('Reversed turns went undetected')
    failed = run('timeout')
    fops = failed['ops']
    if (failed['status'] != 'run failed' or failed['fault_step'] != 62 or failed['close_result'] != 1
            or fops[2]['result'] != -1 or 'rect_crc' in fops[2] or any(o['run'] for o in fops[3:])):
        problems.append('Expected the timeout to stop the sequence and close without reading the output')
    unmatched = run('one-pixel')
    if any(o['model'] or o['mismatches'] != 1 for o in unmatched['ops']):
        problems.append('Expected one pixel mismatch per job')
    guard = run('guard')
    if guard['crc']['output_matches'] or not guard['predicted']:
        problems.append('Expected damage only in row padding')
    if run('busy')['release']['output'] != -5 or run('close')['close_result'] != -1:
        problems.append('Missing cleanup failure')
    if not host.failures(dict(record, ops=[dict(ops[0], done=None), *ops[1:]])):
        problems.append('Accepted missing completion')
    for i, changes in ((5, {'rcq_status': '0x0'}), (6, {'stray_finishes': 1}), (6, {'irq_count': 6}),
                       (6, {'iommu_attached': 1}), (6, {'source_iova': '0x0'}), (6, {'iommu_scan': 0})):
        altered = list(ops)
        altered[i] = dict(ops[i], done=dict(ops[i]['done'], **changes))
        if not host.failures(dict(record, ops=altered)):
            problems.append(f'Accepted bad completion {changes}')
    (a.output / 'result.json').write_text(json.dumps({'passed': not problems, 'problems': problems, 'record': record,
                                                      'input_axes': before, 'reference': reference, 'zeroed': zeroed, 'swap_turn': swapped,
                                                      'timeout_90': failed, 'one_pixel': unmatched}, indent=2) + '\n')
    if problems:
        sys.exit('FAIL ' + '; '.join(problems))
    print(f"PASS G2D rotation and mixed jobs {[o['rect_crc'] for o in ops]}, output {crc['output']}")


if __name__ == '__main__':
    main()
