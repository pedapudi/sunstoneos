#!/usr/bin/env python3
"""Compare the decoder's JPEG programming and reset with the pinned vendor library instructions, for baseline JPEG.

The vendor's AArch64 libraries (libawmjpeg.so, libVE.so, libvideoengine.so from the pinned CedarC package, under
~/.cache/sunstoneos/sources/video-codecs/runtime) run in Unicorn with service stubs; no codec hardware is emulated.
For the 48-by-32 board fixture and a horizontal 4:2:2 camera profile, the check compares:

- the quantization writes, Huffman SRAM words, frame size, restart and format with the native parser and table builder;
- the complete register image before the trigger, the trigger byte and the completion handling with the native
  executor's write trace (checks/a733-video-jpeg-run.c);
- the reset and default writes of each admitted compound identity with the native platform binding's trace
  (checks/a733-video-platform.c) against libVE's VeReset and the kernel's reset sequence;
- the codec selection and register routing of the admitted identities.

The comparison scripts are in checks/video-reference/. The register trace is the programming reference; the pixel
reference is tools/jpeg-pixel-reference.py.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys

from harness import CLANG, SANITIZE, environment

sys.dont_write_bytecode = True
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['checks/video-reference/jpeg.py', 'checks/video-reference/reset.py', 'checks/video-reference/routing.py',
                'checks/a733-video-jpeg-run.c', 'checks/a733-video-platform.c', 'checks/register_latency.h',
                'drivers/video/a733_video_jpeg.c', 'drivers/video/a733_video_jpeg_run.c',
                'include/a733_video_jpeg.h', 'include/a733_video_jpeg_run.h', 'drivers/video/a733_video_platform.c', 'drivers/video/a733_video_unit.c',
                'drivers/gpu/a733_gpu_resources.c', 'drivers/clock/a733_clock_leases.c',
                'apps/vdec-check/fixture.py', 'apps/vdec-check/fixtures.json']
ROOT = Path(__file__).resolve().parents[1]
LIBRARIES = Path.home() / '.cache/sunstoneos/sources/video-codecs/runtime/usr/lib/aarch64-linux-gnu'
PINS = {'libawmjpeg.so': 'c6c0fff04dcddc633544831430727b445a3f1fe4873c881a16aeaed958513e65',
        'libVE.so': '3af49a5eb24f6832518a858274fb206d60e490985bff02f5d5be36d053f65be4',
        'libvideoengine.so': 'abfea1fa75f6a3ca5413d16eb69fcb87692f3e3b6552d83a222a998e909cef82'}
PLATFORM = ['drivers/video/a733_video_platform.c', 'drivers/video/a733_video_unit.c', 'drivers/video/a733_video_jpeg.c',
            'drivers/video/a733_video_jpeg_run.c', 'drivers/gpu/a733_gpu_resources.c', 'drivers/clock/a733_clock_leases.c']

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=False)
log = []


def run(label, command):
    command = list(map(str, command))
    result = subprocess.run(command, cwd=out, env=environment(), capture_output=True, text=True)
    (out / (label + '.log')).write_text(result.stdout + result.stderr)
    log.append(dict(label=label, command=command, returncode=result.returncode))
    assert result.returncode == 0, (label, result.stdout[-2000:], result.stderr[-2000:])
    return result.stdout


def camera_jpeg():
    """48 by 32, horizontal 4:2:2, separate but equal Cb and Cr tables."""
    def segment(marker, data):
        return bytes([255, marker]) + (len(data)+2).to_bytes(2, 'big') + data

    quant = b''.join(bytes([i]) + bytes([value])*64 for i, value in enumerate((1, 2, 2)))
    frame = bytes([8, 0, 32, 0, 48, 3, 1, 0x21, 0, 2, 0x11, 1, 3, 0x11, 2])
    # Each block uses two one-bit codes for DC category zero and AC end of block.
    # Four blocks per MCU and three MCUs per row give three bytes per row.
    huff = b''.join(bytes([i, 1]) + bytes(16) for i in (0, 16, 1, 17))
    scan = bytes([3, 1, 0, 2, 0x11, 3, 0x11, 0, 63, 0])
    rows = b''.join(bytes(3) + bytes([255, marker]) for marker in (0xd0, 0xd1, 0xd2, 0xd9))
    return (b'\xff\xd8' + segment(0xdb, quant) + segment(0xc0, frame) + segment(0xc4, huff)
            + segment(0xdd, bytes([0, 3])) + segment(0xda, scan) + rows)


for name, digest in PINS.items():
    assert hashlib.sha256((LIBRARIES / name).read_bytes()).hexdigest() == digest, name
spec = importlib.util.spec_from_file_location('jpeg_fixture', ROOT / 'apps/vdec-check/fixture.py')
fixture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixture)
jpeg = out / 'nonconstant.jpg'
jpeg.write_bytes(fixture.nonconstant())
profile = [p for p in fixture.profiles() if p['name'] == 'nonconstant'][0]
assert hashlib.sha256(jpeg.read_bytes()).hexdigest() == profile['fixture_sha256']

flags = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'include', '-I', ROOT / 'checks']
run('native-library', [CLANG, *flags, '-shared', '-fPIC', ROOT / 'drivers/video/a733_video_jpeg.c', '-o', out / 'native-jpeg.so'])
run('executor-build', [CLANG, *flags, *SANITIZE, ROOT / 'checks/a733-video-jpeg-run.c', ROOT / 'drivers/video/a733_video_jpeg.c',
                       ROOT / 'drivers/video/a733_video_jpeg_run.c', '-o', out / 'executor-model'])
run('executor-trace', [out / 'executor-model', jpeg, out / 'executor-trace.bin'])
camera = out / 'camera.jpg'
camera.write_bytes(camera_jpeg())
run('camera-trace', [out / 'executor-model', camera, out / 'camera-trace.bin'])
run('platform-build', [CLANG, *flags, *SANITIZE, *[ROOT / s for s in PLATFORM], ROOT / 'checks/a733-video-platform.c',
                       '-o', out / 'platform-model'])
(out / 'platform-traces').mkdir()
run('platform-trace', [out / 'platform-model', jpeg, out / 'platform-traces'])

python = sys.executable
reference = ROOT / 'checks/video-reference'
results = {
    'programming': run('jpeg-programming', [python, '-B', reference / 'jpeg.py', out / 'native-jpeg.so',
                                            LIBRARIES / 'libawmjpeg.so', jpeg, out / 'programming',
                                            '--executor-trace', out / 'executor-trace.bin']).strip(),
    'camera': run('camera-programming', [python, '-B', reference / 'jpeg.py', out / 'native-jpeg.so',
                                         LIBRARIES / 'libawmjpeg.so', camera, out / 'camera',
                                         '--camera', '--executor-trace', out / 'camera-trace.bin']).strip(),
    'tables': run('jpeg-tables', [python, '-B', reference / 'jpeg.py', out / 'native-jpeg.so', LIBRARIES / 'libawmjpeg.so',
                                  jpeg, out / 'tables']).strip(),
    'reset': run('reset', [python, '-B', reference / 'reset.py', LIBRARIES, out / 'platform-traces', out / 'reset']).strip(),
    'routing': run('routing', [python, '-B', reference / 'routing.py', LIBRARIES, out / 'routing']).strip(),
}
assert all(line.startswith('PASS') for line in results.values()), results
programming = json.loads((out / 'programming/executor-native.json').read_text())
record = dict(fixture=dict(sha256=profile['fixture_sha256'], bytes=profile['fixture_bytes']),
              libraries={n: d for n, d in PINS.items()}, results=results,
              native_writes=len(programming),
              trigger=[w for w in programming if w[0] == 0x118],
              inputs={name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in CHECK_INPUTS},
              compiler=dict(path=str(CLANG), sha256=hashlib.sha256(Path(CLANG).read_bytes()).hexdigest()), commands=log)
(out / 'result.json').write_text(json.dumps(record, indent=1) + '\n')
shutil.copy2(jpeg, out / 'programming' / 'fixture.jpg')
print(f'PASS vendor programming matches for 4:2:0 and horizontal 4:2:2: {len(programming)} native writes with the complete '
      'pre-trigger register image and trigger, tables, reset for three identities and register routing')
