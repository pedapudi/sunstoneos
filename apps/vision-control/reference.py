#!/usr/bin/env python3
"""Prepare the vision-control model and optional replay inputs in a new directory.

Use --model-only for CAM1. The native compiler rebuilds the published filters.
Replay emulates the rebuilt graph. Only --published replay needs Docker.
The file refs holds both RGB tensors in
frame order followed by both two-byte outputs in the same order.
"""
import argparse
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
NPU = runpy.run_path(str(ROOT / 'tools/npu-conformance.py'))
NAME = 'shufflenet-v2-published'
ENTRY = NPU['load'](NPU['REFERENCES'])['models'][NAME]
MODEL = next(m for m in NPU['load'](NPU['CATALOGUE'])['models'] if m['name'] == NAME)
# Pin the entire capture so the desk JPEG stays paired with its VE0 planes.
RUN = '1797920440697655134-ae2e65e2'
DIGEST = 'dd83cd0f74d1ee15eb5fb74eaf272026c1b65ff03663be59ebe24a73d3ad15fd'


def dog(out):
    import numpy as np

    photo = NPU['CACHE'] / ENTRY['inputs'][0]
    data = NPU['pinned'](photo, MODEL['inputs'][0]['reference']['sha256'], NAME)
    rgb = np.frombuffer(data, np.uint8).reshape(3, 224, 224).transpose(1, 2, 0)
    # Each 8x8 JPEG block gets one constant sample, so only its DC term
    # survives. Align the photo to a 16x16 MCU for both chroma planes.
    ffmpeg = ['ffmpeg', '-v', 'error', '-threads', '1', '-filter_threads', '1']
    subprocess.run(ffmpeg + ['-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', '224x224', '-i', '-',
                   '-vf', 'scale=112:112:flags=area,format=yuvj420p,scale=896:896:flags=neighbor,pad=1920:1080:512:96',
                   '-threads', '1', '-huffman', 'default', '-q:v', '1', str(out / '1.jpg')],
                   input=rgb.tobytes(), check=True)
    return subprocess.run(ffmpeg + ['-i', str(out / '1.jpg'), '-f', 'rawvideo', '-'],
                          stdout=subprocess.PIPE, check=True).stdout


def frames(out):
    import numpy as np

    g2d = runpy.run_path(str(ROOT / 'apps/g2d-check/host.py'))
    capture = NPU['CACHE'] / 'board-queue/entries' / RUN / 'run/output.bin'
    raw = NPU['pinned'](capture, DIGEST, RUN)
    size = g2d['JPEG_HEADER'].unpack_from(raw)[1]
    (out / '0.jpg').write_bytes(raw[-size:])
    for i, frame in enumerate((raw[512:512 + g2d['YU12_SIZE']], dog(out))):
        planes = np.frombuffer(frame, np.uint8).astype(np.int32)
        y = planes[:g2d['Y_SIZE']].reshape(1080, 1920)
        uv = planes[g2d['Y_SIZE']:].reshape(2, 540, 960)
        # Center crop before 4:1 scaling and full-range BT.601 conversion.
        bgra = g2d['scaled_bgra'](y[92:988, 512:1408], *uv[:, 46:494, 256:704])
        # The graph's UINT8 scale is 1/255 with zero point 0. Keep the RGB codes.
        rgb = bgra[:, :, 2::-1].transpose(2, 0, 1).tobytes()
        (out / f'{i}.rgb').write_bytes(rgb)


def simulate(work):
    jobs = [dict(vector=[(work / f'{i}.rgb').read_bytes()]) for i in range(2)]
    results, _ = NPU['simulate'](NPU['Processes'](), work, NAME, dict(ENTRY, catalogue=MODEL), jobs)
    for i, result in enumerate(results):
        if result['read_back'] != tuple(jobs[i]['vector']):
            raise ValueError(f'frame {i} failed simulator readback')
        print(result['outputs'][0].hex())


def generate(out, model_only, published, compiler):
    out.mkdir(mode=0o700, parents=True)
    model = out / 'inputs' / (NAME if published else 'shufflenet-v2') / 'model.nb'
    model.parent.mkdir(parents=True)
    source = NPU['CACHE'] / ENTRY['nbg']
    if published:
        model.write_bytes(NPU['pinned'](source, MODEL['model']['sha256'], NAME))
    else:
        sys.path.insert(0, str(ROOT / 'tools'))
        from npu.graph_pack import native_compiler
        compiler = native_compiler(compiler)
        tool = [sys.executable, '-B', ROOT / 'tools/npu/shufflenet.py', '--compiler', compiler]
        with tempfile.TemporaryDirectory(dir=out) as tmp:
            archive, stages = Path(tmp) / 'filters.npz', Path(tmp) / 'stages'
            subprocess.run([*tool, 'extract', source, archive], check=True)
            subprocess.run([*tool, 'compile', archive, stages], check=True)
            subprocess.run([*tool, 'fuse', stages, model], check=True)
    artifacts = {'shufflenet-v2': dict(model=str(model), inputs=[], references=[])}
    (out / 'artifacts.json').write_text(json.dumps(artifacts))
    if model_only:
        return
    frames(out)
    if published:
        a, b = simulator_outputs(out)
    else:
        a, b = (subprocess.check_output([compiler, 'emulate', model],
                                        input=(out / f'{i}.rgb').read_bytes()).hex() for i in range(2))
    for i, value in enumerate((a, b)):
        result = bytes.fromhex(value)
        if len(result) != 2:
            raise ValueError('expected two output bytes')
        (out / f'{i}.out').write_bytes(result)
        print(f'frame {i} output {result.hex()}')
    if a == b:
        raise ValueError('replay requires distinct outputs')
    files = ['0.rgb', '1.rgb', '0.out', '1.out']
    (out / 'refs').write_bytes(b''.join((out / f).read_bytes() for f in files))
    for f in ['0.jpg', '1.jpg', *files, 'refs']:
        print(NPU['sha256']((out / f).read_bytes()), f)


def simulator_outputs(out):
    image = NPU['load']('tools/npu-compiler.lock.json')['loaded_image_id']
    # The pinned SDK lives under /root. Keep its compiler outputs inside the container.
    run = subprocess.run(['docker', 'run', '--rm', '--network', 'none', '--cap-drop', 'ALL',
                    '--security-opt', 'no-new-privileges', '--memory', '6g', '--pids-limit', '512',
                    '-v', f'{ROOT}:/source:ro', '-v', f'{out}/inputs:/work/inputs:ro',
                    '-v', f'{out}/0.rgb:/work/0.rgb:ro', '-v', f'{out}/1.rgb:/work/1.rgb:ro',
                    '--tmpfs', '/work/sim:exec',
                    image, 'python3', '-B', '/source/apps/vision-control/reference.py', '--simulate', '/work'],
                    check=True, stdout=subprocess.PIPE, text=True)
    return run.stdout.splitlines()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--model-only', action='store_true', help='prepare CAM1 model without replay inputs')
    parser.add_argument('--simulate', action='store_true', help=argparse.SUPPRESS)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--compiler', type=Path, help='pin the native npucc executable')
    mode.add_argument('--published', action='store_true', help='use the published graph and SDK simulator for comparison')
    args = parser.parse_args()
    if args.simulate:
        simulate(args.output.resolve())
    else:
        generate(args.output.resolve(), args.model_only, args.published, args.compiler)
