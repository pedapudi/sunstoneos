#!/usr/bin/env python3
"""Build apps/g2d-check/main.c on the host and decode its result with apps/g2d-check/host.py.

checks/g2d-check-host/sdk.c supplies the SDK: host buffers for the two surfaces' memory, and an ss_g2d_run that performs
each copy on the CPU, converting ARGB8888 to BGRA8888 by reversing each word's bytes and writing a pixel with source
alpha 0 as 0x00000000 (board run 1794723622887180087-445859c1). The application's plan, surfaces, samples and CRC-32
values must then equal the decoder's reference from the seed: both surfaces' values before, the output after both
copies, the unchanged source, and every sample of both operations, including the samples at an alpha-0 and an
alpha-0xff pixel. Two mutants follow, and the decoder must name each:
- -DNO_CONVERT, an engine that copies without converting: the output does not match and equals the unconverted
  reference.
- -DEXACT_TRANSPARENT, an engine that copies alpha-0 pixels exactly: the output equals the exact-transparent reference,
  and each operation's alpha-0 sample fails, so the samples alone catch it.

The planar mode converts two flat YU12 frames, one unscaled and one at half size.
The decoder must detect swapped chroma planes and a write into the final padding byte.

Usage: g2d-check-host.py --output DIR"""
import argparse
import importlib.util
import json
import shutil
import subprocess
import sys
import zlib
from pathlib import Path

GATE_RUNS = [['--output', '{output}']]
ROOT = Path(__file__).resolve().parents[1]


def decoder():
    spec = importlib.util.spec_from_file_location('g2d_check_host', ROOT / 'apps/g2d-check/host.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build_and_run(out, name, defines):
    cc = shutil.which('clang-21') or shutil.which('clang') or shutil.which('gcc')
    binary, result = out / name, out / (name + '.bin')
    command = [cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
               '-fno-sanitize-recover=all', '-Iinclude', *defines,
               'apps/g2d-check/main.c', 'checks/g2d-check-host/sdk.c', 'drivers/video/a733_video_jpeg.c', '-o', str(binary)]
    done = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    if done.returncode:
        sys.exit(done.stderr)
    done = subprocess.run([str(binary), str(result)], capture_output=True, text=True)
    if done.returncode:
        sys.exit(f'{name} exited {done.returncode}: {done.stderr}')
    return result.read_bytes()


def sequence(host, output, captures):
    images, planes = [], []
    hashes = ('f5d2da6aa81cf43de23ffd0af8b0e2bb68dfe7ec13541fc552928f20242020d5',
              '593fa436d674da8475ba3793a4edd6bdbbf2d2f1532284678a7883470d15a531')
    for path, expected, digest in zip(captures, host.REPLAY_FRAMES, hashes, strict=True):
        raw = path.read_bytes()
        record = host.decode(raw)
        if record['stage'] != 12 or not record['passed'] or record['jpeg_sha256'] != digest:
            sys.exit(f'failed single replay {path}')
        jpeg = raw[-record['jpeg_bytes']:]
        end = 512 + host.YU12_SIZE
        if (len(jpeg), zlib.crc32(jpeg), zlib.crc32(raw[448:end + 64]),
                zlib.crc32(raw[end + 64:-len(jpeg)])) != expected:
            sys.exit(f'wrong reference {path}')
        images.append(jpeg)
        planes.append(raw[512:end])
    path = output / 'sequence.bin'
    for case in ('refuse-reopen', 'sequence'):
        subprocess.run([output / 'converting', path, case, *(str(len(j)) for j in images)],
                       input=b''.join(images + planes), check=True)
        data = path.read_bytes()
        result = host.decode(data)
        if result['stage'] != 13:
            sys.exit(f'wrong replay mode {result}')
        if case == 'refuse-reopen':
            if not host.failures(result) or result['completed'] != 30 or result['record']['decoder'] != [-1, 0, 1]:
                sys.exit(f'wrong reopen failure {result}')
        elif not result['passed']:
            sys.exit(f'bad sequence {result}')
    print('PASS modeled stage 13, 60 frame checks and refused decoder reopen')
    # The first picture after reopen must carry fresh pixels and completion.
    at = host.REPLAY_HEAD.size + 30 * (host.JPEG_FIXED + host.REPLAY_TAIL.size)
    for field in (12, host.JPEG_HEADER.size + 20, host.JPEG_HEADER.size + 28, host.JPEG_FIXED + 8):
        damaged = bytearray(data)
        damaged[at + field] ^= 1
        if not host.failures(host.decode(damaged)):
            sys.exit(f'accepted damaged frame 31 at byte {field}')


def nv12_replay(host, output, capture):
    """Preserve every sample from a verified JPEG replay, changing only the source layout."""
    import numpy as np
    raw = capture.read_bytes()
    record = host.decode(raw)
    if record['stage'] != 12 or not record['passed']:
        sys.exit('expected a successful single-frame JPEG replay')
    planes = np.frombuffer(raw, np.uint8, host.YU12_SIZE, 512)
    y = np.full((1080, host.Y_PITCH), 0xa5, dtype=np.uint8)
    uv = np.full((540, host.UV_PITCH), 0x5a, dtype=np.uint8)
    y[:, :1920] = planes[:host.Y_SIZE].reshape(1080, 1920)
    uv[:, :1920] = planes[host.Y_SIZE:].reshape(2, 540, 960).transpose(1, 2, 0).reshape(540, 1920)
    data = y.tobytes() + uv.tobytes()
    path = output / 'nv12.bin'
    subprocess.run([output / 'converting', path, 'nv12', str(len(data))], input=data, check=True)
    replay = path.read_bytes()
    result = host.decode(replay)
    at = 512 + host.YU12_SIZE + 64
    if (result['stage'] != 14 or host.failures(result) or replay[512:512 + len(data)] != data or
            replay[-host.RGB_SIZE:] != raw[at:at + host.RGB_SIZE]):
        sys.exit(f'NV12 replay differs from the saved frame: {result}')
    (output / 'frame.nv12').write_bytes(data)
    print('PASS modeled NV12 conversion matches the saved 480 by 270 pixels and borders', result['nv12_sha256'])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    source = p.add_mutually_exclusive_group()
    source.add_argument('--nv12-from', type=Path, help='prepare frame.nv12 from a single JPEG replay output.bin')
    source.add_argument('--jpeg', type=Path, action='append', help='one camera JPEG or repeat for two single-replay output.bin files')
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    host = decoder()
    record = host.decode(build_and_run(a.output, 'converting', []))
    crc, ops = record['crc'], record['ops']
    problems = []
    if record['status'] != 'done' or record['stage'] != 3:
        problems.append(f"status {record['status']}, stage {record['stage']}")
    if not record['plan']['matches_seed']:
        problems.append('the application\'s plan differs from the decoder\'s')
    for key in ('output_matches', 'source_unchanged', 'before_match'):
        if not crc[key]:
            problems.append(f'{key} is false: {crc}')
    if crc['output_unconverted']:
        problems.append('the converted output must differ from the unconverted reference')
    for k, o in enumerate(ops):
        if o['result'] != 1 or not o['samples_match']:
            problems.append(f'operation {k + 1}: result {o["result"]}, samples {o["samples"]}')
    for mode in ('yu12', 'swap', 'overrun', 'refuse'):
        path = a.output / (mode + '.bin')
        subprocess.run([str(a.output / 'converting'), str(path), mode], check=True)
        planar = host.decode(path.read_bytes())
        if bool(host.failures(planar)) != (mode != 'yu12'):
            problems.append(f'{mode}: incorrect runner verdict')
        if mode == 'refuse':
            if (planar['passed'] or planar['status'] != 'run failed' or planar['close_result'] != 1 or
                    not planar['ops'][0]['passed'] or planar['ops'][1]['result'] != -1):
                problems.append(f'failed second conversion: {planar}')
            continue
        if planar['stage'] != 11 or planar['passed'] != (mode == 'yu12') or not planar['source_unchanged']:
            problems.append(f'{mode}: unexpected planar result {planar}')
        if mode == 'yu12':
            yu12 = planar
        elif planar['output_matches'] or any(op['passed'] for op in planar['ops']):
            problems.append(f'{mode}: each operation should fail its output comparison')
    if a.nv12_from:
        nv12_replay(host, a.output, a.nv12_from)
    elif a.jpeg and len(a.jpeg) > 1:
        sequence(host, a.output, a.jpeg)
    elif a.jpeg:
        jpeg = a.jpeg[0].read_bytes()
        data = jpeg + host.jpeg_reference(jpeg)
        path = a.output / 'jpeg.bin'
        for case in ('bad-size', 'jpeg'):
            subprocess.run([a.output / 'converting', path, case, str(len(jpeg))], input=data, check=True)
            raw = path.read_bytes()
            replay = host.decode(raw)
            if bool(host.failures(replay)) != (case == 'bad-size'):
                problems.append(f'{case}: wrong JPEG verdict {replay}')
        print(json.dumps(replay))
        for at in (512, 512 + host.YU12_SIZE + 64, 512 + host.YU12_SIZE + 64 + host.RGB_PITCH + 32):
            damaged = bytearray(raw)
            damaged[at] ^= 128
            if not host.failures(host.decode(bytes(damaged))):
                problems.append(f'accepted damaged JPEG replay at {at}')
    mutant = host.decode(build_and_run(a.output, 'unconverting', ['-DNO_CONVERT']))['crc']
    if mutant['output_matches'] or not mutant['output_unconverted']:
        problems.append(f'the unconverting engine was not named: {mutant}')
    exact = host.decode(build_and_run(a.output, 'exact-transparent', ['-DEXACT_TRANSPARENT']))
    if exact['crc']['output_matches'] or not exact['crc']['output_exact_transparent']:
        problems.append(f'the exact-transparent engine was not named: {exact["crc"]}')
    for k, o in enumerate(exact['ops']):
        s = o['samples']
        if o['samples_match'] or s['alpha_0']['board'] == s['alpha_0']['expected'] or \
                s['alpha_ff']['board'] != s['alpha_ff']['expected']:
            problems.append(f'exact-transparent operation {k + 1}: the alpha-0 sample alone must fail: {s}')
    (a.output / 'result.json').write_text(json.dumps({'passed': not problems, 'problems': problems, 'record': record,
                                                      'yu12': yu12, 'mutant_crc': mutant, 'exact_transparent': exact},
                                                     indent=2) + '\n')
    if problems:
        sys.exit('FAIL ' + '; '.join(problems))
    print(f"PASS g2d-check plan and decoder agree: output {crc['output']}, source {crc['source']} unchanged, "
          f"{sum(len(o['samples']) for o in ops)} samples; the unconverting engine is named ({mutant['output']}); "
          f"the exact-transparent engine is named ({exact['crc']['output']}) and fails both alpha-0 samples. "
          "YU12 matches both colours and rejects swapped chroma and a guard overwrite.")


if __name__ == '__main__':
    main()
