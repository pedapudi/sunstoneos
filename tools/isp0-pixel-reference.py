#!/usr/bin/env python3
"""Generate an independent CPU NV16 reference and compare a recorded ISP frame.

FFmpeg supplies Bayer interpolation and BT.601 conversion. ISP600's mandatory
interpolation, rounding and range have not been established by the available
vendor source. A generated reference is a comparison input, not a claim of
hardware equivalence. The caller selects range and any accepted error budget
before capture; the checker never derives a tolerance from the observed output.
"""
import argparse
import hashlib
import json
from array import array
import sys
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def reference(raw, output, value_range, ffmpeg=Path('/usr/bin/ffmpeg'), *, width=640, height=480, bits=12):
    if not (192 <= width <= 4224 and 128 <= height <= 4224) or width % 16 or height % 2:
        raise ValueError('Invalid ISP0 frame dimensions')
    if bits not in (10, 12):
        raise ValueError('ISP0 expects 10 or 12 bits per Bayer sample')
    plane = width * height
    if len(raw) != 2 * plane:
        raise ValueError(f'BGGR{bits} input must contain {2 * plane} bytes')
    values = array('H', raw)
    if sys.byteorder != 'little':
        values.byteswap()
    if max(values) >= 1 << bits:
        raise ValueError(f'BGGR{bits} samples exceed the declared bit depth')
    manifest = json.loads((ROOT / 'drivers/camera/isp0-reference-sources.json').read_text())
    if digest(ffmpeg) != manifest['tool']['sha256']:
        raise ValueError('FFmpeg binary differs from the pinned CPU reference')
    output.mkdir(parents=True, exist_ok=False)
    source = output / 'input.bggr16'
    # FFmpeg interprets sixteen-bit Bayer at full scale.
    for i, value in enumerate(values):
        values[i] = value << (16 - bits)
    if sys.byteorder != 'little':
        values.byteswap()
    source.write_bytes(values.tobytes())
    planar = output / 'reference.yuv422p'
    command = [str(ffmpeg), '-hide_banner', '-nostdin', '-loglevel', 'error', '-n',
               '-f', 'rawvideo', '-pixel_format', 'bayer_bggr16le', '-video_size', f'{width}x{height}',
               '-framerate', '1', '-i', str(source), '-frames:v', '1', '-threads', '1',
               '-vf', f'format=rgb24,scale=in_range=full:out_range={value_range}:out_color_matrix=bt601:flags=bitexact+bilinear+accurate_rnd:sws_dither=none',
               '-pix_fmt', 'yuv422p', '-f', 'rawvideo', str(planar)]
    result = subprocess.run(command, capture_output=True, text=True)
    (output / 'ffmpeg.log').write_text(result.stdout + result.stderr)
    result.check_returncode()
    data = planar.read_bytes()
    if len(data) != 2 * plane:
        raise ValueError('CPU reference produced an unexpected extent')
    nv16 = bytearray(data[:plane]) + bytearray(plane)
    nv16[plane::2] = data[plane:plane + plane // 2]
    nv16[plane + 1::2] = data[plane + plane // 2:]
    target = output / 'reference.nv16'
    target.write_bytes(nv16)
    libraries = subprocess.check_output(['ldd', str(ffmpeg)], text=True)
    library_hashes = {word: digest(word) for word in libraries.split()
                      if word.startswith('/') and Path(word).is_file()}
    report = dict(input_sha256=hashlib.sha256(raw).hexdigest(), input_bits=bits, reference_sha256=digest(target),
                  ffmpeg_sha256=digest(ffmpeg), libraries=library_hashes, command=command,
                  geometry=dict(width=width, height=height, format='NV16', plane_bytes=plane),
                  matrix='BT.601', intermediate='RGB24', value_range=value_range, physical_access=False,
                  isp600_equivalence=False, numerical_qualified=False)
    (output / 'reference.json').write_text(json.dumps(report, indent=2) + '\n')
    return bytes(nv16), report


def compare(expected, actual, max_error):
    plane = len(expected) // 2
    if not plane or len(actual) != len(expected) or len(expected) % 4:
        raise ValueError('NV16 comparison requires two equal nonempty frames')
    if not 0 <= max_error <= 255:
        raise ValueError('Maximum per-component error must be between 0 and 255')
    planes = {}
    for name, start, stop, stride in (('Y', 0, plane, 1), ('U', plane, 2 * plane, 2),
                                       ('V', plane + 1, 2 * plane, 2)):
        errors = bytes(abs(expected[i] - actual[i]) for i in range(start, stop, stride))
        planes[name] = dict(max_error=max(errors), mean_error=sum(errors) / len(errors),
                            mismatched=sum(e > max_error for e in errors), samples=len(errors))
    return dict(passed=all(p['mismatched'] == 0 for p in planes.values()), planes=planes,
                max_error_budget=max_error, actual_sha256=hashlib.sha256(actual).hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--input', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--range', dest='value_range', choices=('full', 'limited'), required=True)
    parser.add_argument('--width', type=int, default=640)
    parser.add_argument('--height', type=int, default=480)
    parser.add_argument('--bits', type=int, choices=(10, 12), default=12,
                        help='BGGR sample depth in little-endian 16-bit words (default 12)')
    parser.add_argument('--actual', type=Path)
    parser.add_argument('--max-error', type=int, default=0)
    args = parser.parse_args()
    expected, report = reference(args.input.read_bytes(), args.output, args.value_range,
                                 width=args.width, height=args.height, bits=args.bits)
    if args.actual:
        report['comparison'] = compare(expected, args.actual.read_bytes(), args.max_error)
        (args.output / 'comparison.json').write_text(json.dumps(report, indent=2) + '\n')
        if not report['comparison']['passed']:
            raise SystemExit('FAIL ISP0 output differs from the declared CPU reference')
    print('PASS independent CPU reference generated' + (' and compared' if args.actual else ''))


if __name__ == '__main__':
    main()
