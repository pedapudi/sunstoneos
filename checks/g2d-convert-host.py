#!/usr/bin/env python3
"""Build apps/g2d-convert/main.c on the host and decode its result with apps/g2d-convert/host.py.

checks/g2d-convert-host/sdk.c supplies the SDK: host buffers for the three memory extents, a clock at the approved
points, and an ss_g2d_run_until that performs each 4:2:2 conversion on the CPU with the engine's model (each pair read in the
format code's order, the scaler's vertical and then horizontal pass with each position rounded to the nearest phase,
linear vertical filtering except Lanczos on NV16 luma, the derived table with luma kept, an unscaled row's last
pixel with its own pair). It is a second implementation of the model in host.py. The decoder must find every
operation predicted: all four unscaled conversions with their byte order and the model's CRC-32, the frame-R column with
the model's vertical bank and phase rounding, and the frame-Q output equal to the model under the predicted bank,
pass order and phase rounding; the board CPU's conversion must equal the model. The decoder's Lanczos bank must equal
drivers/g2d/a733_g2d_convert.c's and its linear bank g2d_scal.c's. The decoder must reject a reversed byte order, missing chroma interpolation, truncated phase,
reversed filter order, a wide intermediate sum, a single missed pixel and an operation timeout.

Usage: g2d-convert-host.py --output DIR"""
import argparse
import importlib.util
import json
import shutil
import subprocess
import sys
from pathlib import Path

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build_and_run(out, name, defines):
    cc = shutil.which('clang-21') or shutil.which('clang') or shutil.which('gcc')
    binary, result = out / name, out / (name + '.bin')
    command = [cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
               '-fno-sanitize-recover=all', '-Iinclude',
               '-Idrivers/g2d', *defines,
               'apps/g2d-convert/main.c', 'checks/g2d-convert-host/sdk.c', '-o', str(binary)]
    done = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    if done.returncode:
        sys.exit(done.stderr)
    done = subprocess.run([str(binary), str(result)], capture_output=True, text=True)
    if done.returncode:
        sys.exit(f'{name} exited {done.returncode}: {done.stderr}')
    return result.read_bytes()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    host = load('g2d_convert_host', 'apps/g2d-convert/host.py')
    words = load('g2d_convert_words', 'checks/g2d-convert-words.py')
    problems = []
    if host.LAN2 != words.lan2_bank(ROOT / 'drivers/g2d/a733_g2d_convert.c'):
        problems.append('the decoder\'s Lanczos bank differs from drivers/g2d/a733_g2d_convert.c\'s')
    if host.LINEAR != words.linear_bank(ROOT / 'drivers/g2d/a733_g2d_convert.c'):
        problems.append('the decoder\'s linear bank differs from drivers/g2d/a733_g2d_convert.c\'s')
    frame_p, stored = host.frames()
    if not (host.convert_model(stored['p'], 'yuyv', host.FW, host.FH) == host.conversion_frame(frame_p, host.CSC)).all():
        problems.append('the decoder\'s unscaled model differs from its stage-9 conversion of frame P')
    payload = build_and_run(a.output, 'predicted', [])
    record = host.decode(payload)
    ops = record['ops']
    if not record['predicted'] or record['status'] != 'done' or record['stage'] != 17 or record['main_core'] != 6:
        problems.append(f"predicted outcome not decoded: status {record['status']}, "
                        f"{[(o['name'], o.get('predicted')) for o in ops]}")
    orders = ['yuyv', 'uyvy', 'yvyu', 'vyuy']
    if [o.get('board_order') for o in ops[:4]] != orders or any(o.get('chroma_model') != 'lanczos' for o in ops[:4]):
        problems.append(f"orders or chroma not decoded: {[(o.get('board_order'), o.get('chroma_model')) for o in ops[:4]]}")
    a_crc, b_crc, c_crc, d_crc = [o['rect_crc'] for o in ops[:4]]
    if a_crc != b_crc or c_crc != d_crc or a_crc == c_crc:
        problems.append('the two luma positions must agree and the two chroma orders must differ')
    if (len(ops) != 9 or [(o['w'], o['h'], o['ow'], o['oh']) for o in ops[5:]]
            != [(640, 480, 224, 224), (1920, 1080, 224, 224), (160, 120, 224, 224), (640, 480, 224, 224)]
            or len({o['rect_crc'] for o in ops[5:]}) != 4
            or ops[-1]['format'] != '0x24' or ops[-1]['vertical'] != 'lanczos'):
        problems.append('Expected distinct 224 by 224 results for each source layout and size')
    if host.failures(record):
        problems.extend(host.failures(record))
    invalid = dict(record, ops=[dict(ops[0], done=None), *ops[1:]])
    if not host.failures(invalid):
        problems.append('missing completion accepted')
    for change in ({'source_iova': '0x0'}, {'ticks': ops[-2]['done']['ticks']}, {'rcq_status': '0x0'}):
        bad = dict(ops[-1], done=dict(ops[-1]['done'], **change))
        if not host.failures(dict(record, ops=[*ops[:-1], bad])):
            problems.append(f'Accepted invalid NV16 completion {change}')
    if not record['cpu']['equals_model']:
        problems.append(f"the CPU reference differs from the model: {record['cpu']}")
    # The last word belongs only to the NV16 conversion. Its corruption
    # leaves the board's rectangle CRC intact.
    damaged = host.decode(payload[:-1] + bytes([payload[-1] ^ 1]))
    if (not host.failures(damaged) or damaged['ops'][-1]['mismatched_words'] != 1
            or not damaged['ops'][-2]['output_equals_model']):
        problems.append('Expected the final pixel mismatch only in the NV16 output')
    runs = {}

    def mutant(name, define):
        runs[name] = host.decode(build_and_run(a.output, name, [define]))
        return runs[name]

    swap = mutant('order_swap', '-DORDER_SWAP')
    observed = [o['board_order'] for o in swap['ops'][:4]]
    if observed != ['uyvy', 'yuyv', 'yuyv', 'uyvy'] or any(o['predicted'] for o in swap['ops'][:4]) or not host.failures(swap):
        problems.append(f"the swapped byte orders were not identified and rejected: {observed}")
    nearest = mutant('nearest_chroma', '-DNEAREST_CHROMA')
    if [o['board_order'] for o in nearest['ops'][:4]] != orders or nearest['predicted'] or \
            nearest['ops'][0]['chroma_model'] != 'nearest' or nearest['ops'][0]['rect_predicted']:
        problems.append(f"the uninterpolated chroma was not named: {nearest['ops'][0]['chroma_model']}")
    trunc = mutant('trunc_phase', '-DTRUNC_PHASE')
    if trunc['ops'][4]['column_equals_model'] or not host.failures(trunc):
        problems.append('truncated phase accepted')
    for name, define in (('h_then_v', '-DH_THEN_V'), ('wide', '-DWIDE')):
        m = mutant(name, define)
        if (not host.failures(m) or any(o['output_equals_model'] for o in m['ops'][5:])
                or not all(o['predicted'] for o in m['ops'][:5])):
            problems.append(f'the {name} scaler was not distinguished on frame Q')
    shared = mutant('shared_vertical', '-DSHARED_VERTICAL')
    if (not host.failures(shared) or shared['ops'][-1]['output_equals_model']
            or not all(o['predicted'] for o in shared['ops'][:-1])):
        problems.append('NV16 chroma filtered with the luma bank was not distinguished')
    missed = mutant('miss', '-DMISS')
    if missed['ops'][0]['board_order'] is not None or missed['ops'][0]['mismatch']['yuyv'] != 1 or \
            missed['predicted'] or not missed['ops'][1]['predicted']:
        problems.append(f"the missed conversion was not reported: {missed['ops'][0]['mismatch']}")
    failed = mutant('fail_scale', '-DFAIL_OP=4')
    fops = failed['ops']
    if failed['status'] != 'run failed' or failed['fault_step'] != 62 or fops[4]['result'] != -1 or \
            'rect_crc' in fops[4] or any(o['run'] for o in fops[5:]) or failed['predicted'] or failed['close_result'] != 1 or \
            not all(o['predicted'] for o in fops[:4]):
        problems.append(f"the failed scale was not reported: {failed['status']}, {failed['fault_step']}")
    summary = {'passed': not problems, 'problems': problems, 'record': record, **runs}
    (a.output / 'result.json').write_text(json.dumps(summary, indent=2, default=str) + '\n')
    if problems:
        sys.exit('FAIL ' + '; '.join(problems))
    print("PASS packed and NV16 conversions and negative controls:", [o['rect_crc'] for o in ops])

if __name__ == '__main__':
    main()
