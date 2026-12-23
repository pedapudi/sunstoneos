#!/usr/bin/env python3
"""Exercise the webcam camera window, control report and BT.601 limited-range YUYV conversion.

The check builds a result as apps/usb-webcam/main.c lays it out (six header words, four four-word frame slots, a list
of two modes, the frames back to back) with two 4x2 YUYV frames: limited-range white, black and the 75% colour bars' red and blue
(ITU-R BT.601 Y, Cb, Cr codes), then mid grey. It converts the result and reads each PNG back: every pixel must be
within one step of the colour the codes stand for. A result that declares more frame bytes than it holds, or a YUYV
frame of the wrong size, must be refused. The modes and the chosen one must be printed.
"""
import argparse
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import zlib

from harness import CLANG, SANITIZE, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]

W, H, SLOTS = 4, 2, 4
# (Y, Cb, Cr) -> RGB for BT.601 limited range; the 75% bars are 191 in the lit channels.
CODES = {(235, 128, 128): (255, 255, 255), (16, 128, 128): (0, 0, 0),
         (65, 100, 212): (191, 0, 0), (35, 212, 114): (0, 0, 191), (126, 128, 128): (128, 128, 128)}


def frame(pairs):
    """A W x H YUYV frame; each (Y, Cb, Cr) fills one two-pixel pair, in row order."""
    return b''.join(bytes((y, u, y, v)) for y, u, v in pairs)


MODES = 64


def result(frames, declared=None):
    """Two listed modes, MJPEG 1920x1080 at 30 fps (chosen) and YUYV 640x480 at 30 fps, then the frames."""
    body = b''.join(frames)
    head = struct.pack('<6Q', len(frames), len(body) if declared is None else declared, 2, 4147200, 1 << 32 | 30,
                       1920 << 32 | 1080)
    slots = b''.join(struct.pack('<4Q', i + 1, len(f), 2, W << 32 | H) for i, f in enumerate(frames))
    slots += bytes(32 * (SLOTS - len(frames)))
    listed = struct.pack('<8I', 1, 1920, 1080, 30, 2, 640, 480, 30) + bytes(16 * (MODES - 2))
    return head + slots + listed + body


def read_png(path):
    data = path.read_bytes()
    at, idat, size = 8, b'', None
    while at < len(data):
        n, kind = struct.unpack_from('>I4s', data, at)
        body = data[at + 8:at + 8 + n]
        if kind == b'IHDR':
            size = struct.unpack_from('>2I', body)
        elif kind == b'IDAT':
            idat += body
        at += 12 + n
    w, h = size
    raw = zlib.decompress(idat)
    rows = [raw[r * (3 * w + 1):(r + 1) * (3 * w + 1)] for r in range(h)]
    assert all(row[0] == 0 for row in rows), 'filter type 0 on every row'
    return [[tuple(row[1 + 3 * x:4 + 3 * x]) for x in range(w)] for row in rows]


def convert(blob, out):
    src = out / (out.name + '.bin')
    src.write_bytes(blob)
    return subprocess.run([sys.executable, '-B', str(ROOT / 'tools/uvc-frames.py'), str(src), '--out', str(out)],
                          capture_output=True, text=True)


def check_control_overlap():
    host = runpy.run_path(str(ROOT / 'apps/usb-webcam/control.py'))
    header, sample, frame = (host[name] for name in ('HEADER', 'SAMPLE', 'FRAME'))
    period = host['PERIOD']
    phase_size = 8 + sample.size * host['PERIODS']
    frame_at = header.size + 2 * phase_size
    jpeg = b'\xff\xd8\xff\xd9'
    data = bytearray(frame_at + host['FRAME_LIMIT'] * frame.size)
    data.extend(jpeg)
    header.pack_into(data, 0, 0x31544355, 1, 1, 1, 1, 1, 1, 2, 0, len(jpeg))
    baseline = 2 * period
    loaded = baseline + (host['PERIODS'] + 1) * period
    struct.pack_into('<Q', data, header.size, baseline)
    struct.pack_into('<Q', data, header.size + phase_size, loaded)
    frame.pack_into(data, frame_at, loaded + period - 100, 1, len(jpeg), 1)
    frame.pack_into(data, frame_at + frame.size, loaded + period + 100, 3, len(jpeg), 1)

    baseline_sample = header.size + 8
    loaded_sample = baseline_sample + phase_size
    decoded = host['decode'](data)
    assert decoded['camera']['published_sequence_gaps'] == 1
    assert host['failures'](decoded) == [
        'no verified GPIO output in the control-only window',
        'no verified GPIO write completed between valid camera acquisitions',
    ]
    sample.pack_into(data, baseline_sample, 1, 2, 3, 0, 0, 5)

    # Release 1 is inside the bracket, but its write finishes after it.
    sample.pack_into(data, loaded_sample + sample.size, period + 1, period + 2, period + 101, 0, 1, 5)
    decoded = host['decode'](data)
    overlap = decoded['camera']['control_between_valid_acquisitions']
    assert overlap['periods'] == 1 and overlap['successful_gpio_completions'] == 0
    assert host['failures'](decoded) == ['no verified GPIO write completed between valid camera acquisitions']

    # Release 0 is before the first acquisition, but its late write finishes inside.
    sample.pack_into(data, loaded_sample, 1, 2, period, 0, 0, 5)
    decoded = host['decode'](data)
    assert decoded['camera']['control_between_valid_acquisitions']['successful_gpio_completions'] == 1
    assert decoded['with_camera']['missed_deadlines'] == host['PERIODS'] - 1
    assert not host['failures'](decoded)
    print('PASS webcam control: both windows require verified output and camera overlap uses write completion')


def check_camera_window(out):
    host = runpy.run_path(str(ROOT / 'apps/usb-webcam/control.py'))
    binary = out / 'camera'
    subprocess.run([CLANG, '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', *SANITIZE,
                    '-I', ROOT / 'include', '-I', ROOT / 'apps/usb-webcam',
                    ROOT / 'checks/uvc-frames.c', ROOT / 'apps/usb-webcam/camera.c',
                    ROOT / 'drivers/video/a733_video_jpeg.c', '-o', binary], check=True)

    # A baseline 4:2:0 image. Each of the six blocks in a 16x16 MCU has
    # one bit for DC category zero and one bit for end of block.
    def segment(marker, payload):
        return struct.pack('>BBH', 255, marker, len(payload) + 2) + payload

    jpeg = (b'\xff\xd8' + segment(0xdb, bytes(1) + bytes([1]) * 64)
            + segment(0xc0, struct.pack('>BHHB', 8, 1080, 1920, 3) + bytes([1, 34, 0, 2, 17, 0, 3, 17, 0]))
            + segment(0xc4, bytes([0, 1]) + bytes(16) + bytes([16, 1]) + bytes(16))
            + segment(0xda, bytes([3, 1, 0, 2, 0, 3, 0, 0, 63, 0]))
            + bytes(120 * 68 * 12 // 8) + b'\xff\xd9')

    def run(case):
        return subprocess.run([binary, case], input=jpeg, stdout=subprocess.PIPE, env=environment(),
                              timeout=10, check=True).stdout

    raw = run('good')
    stats, saved, pixels, luma = host['unpack_result'](raw)
    assert not host['failures'](stats), stats
    # The second Y plane ramps in both directions within each block.
    # Its mean is the block base plus 10.5, rounded up. Chroma is constant.
    expected = bytes((row + col) % 234 + 11 for row in range(135) for col in range(240))
    assert saved == jpeg and luma == expected and len(pixels) == host['PIXEL_BYTES']
    assert pixels[:8] == bytes(range(8)) and pixels[1920 * 1080:] == bytes([2]) * (1920 * 540)
    report = stats['decoder']
    first, second = report['results']
    assert first['luma_sad'] is None and second['luma_sad'] == sum(abs(v - 128) for v in expected)
    assert not report['stale_results'] and not report['no_slot_drops_between_results']
    backlog = host['decode'](run('backlog'))['decoder']
    assert backlog['no_slot_drops_between_results'] == 1 and backlog['stale_results'] == 1
    assert not backlog['over_frame_period'] and backlog['timing_us']['assembly_to_acquire']['max'] == 40001
    untimed = host['decode'](run('untimed'))['decoder']
    assert untimed['missing_assembly_times'] == 1 and not untimed['stale_results']
    for case in ('future', 'regression', 'drop-reset'):
        try:
            host['decode'](run(case))
        except ValueError as exc:
            assert 'invalid luma result' in str(exc)
        else:
            raise AssertionError(f'bad assembly metadata accepted for {case}')
    timing = stats['decoder']['timing_us']
    assert timing['gather']['max'] == 1 and timing['release']['max'] == 3
    assert timing['trigger_to_irq']['p50'] == 2 and timing['irq_to_publish']['p50'] == 2
    try:
        host['unpack_result'](raw[:-1])
    except ValueError:
        pass
    else:
        raise AssertionError('short YU12 output accepted')
    for case, status, count in [('allocate', -6, 0), ('open', -7, 0), ('release', -5, 1),
                                ('bad-slice', -10, 1), ('short-slice', -10, 1), ('bad-shape', -10, 1), ('oversize', -10, 1),
                                ('decode', -8, 1), ('wrong-size', -9, 1), ('stale', -9, 1),
                                ('late', 1, 1), ('disconnect', -2, 2), ('close', 1, 2)]:
        stats, saved, pixels, luma = host['unpack_result'](run(case))
        report = stats['decoder']
        assert host['failures'](stats) and stats['camera']['status'] == status, case
        assert report['decoded'] == count, case
        if case in ('late', 'disconnect', 'close'):
            assert saved == jpeg and luma == (bytes([128]) * len(expected) if count == 1 else expected)
            assert len(pixels) == host['PIXEL_BYTES']
        else:
            assert not pixels and not luma, case
        if case == 'decode':
            assert saved == jpeg and (report['fault_step'], report['fault_value']) == (17, 42)
    stats, saved, pixels, luma = host['unpack_result'](run('camera'))
    assert not host['failures'](stats) and 'decoder' not in stats and saved == jpeg and not pixels and not luma
    print('PASS webcam camera window, split JPEG gather, release before decode, luma, backlog, fault and cleanup')


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--output', type=Path, required=True)
    out = p.parse_args().output
    out.mkdir(parents=True)
    codes = list(CODES)
    first = [codes[i % 4] for i in range(W * H // 2)]
    second = [codes[4]] * (W * H // 2)
    good = out / 'good'
    good.mkdir()
    run = convert(result([frame(first), frame(second)]), good)
    assert run.returncode == 0, run.stderr
    assert 'mode 1: MJPEG 1920x1080 up to 30 fps\nmode 2: YUYV 640x480 up to 30 fps\n' in run.stdout, run.stdout
    assert 'chosen: MJPEG 1920x1080 at 30 fps, dwMaxVideoFrameSize 4147200' in run.stdout, run.stdout
    assert (good / 'modes.txt').read_text().count('mode ') == 2
    for name, pairs in (('frame-0.png', first), ('frame-1.png', second)):
        pixels = [px for row in read_png(good / name) for px in row]
        expected = [CODES[c] for c in pairs for _ in range(2)]
        for got, want in zip(pixels, expected):
            assert all(abs(g - w) <= 1 for g, w in zip(got, want)), (name, got, want)
    for label, blob in (('short', result([frame(first)], declared=W * H * 2 + 2)),
                        ('size', result([frame(first)[:-4]]))):
        bad = out / label
        bad.mkdir()
        run = convert(blob, bad)
        assert run.returncode != 0 and 'Error' in run.stderr, (label, run.returncode, run.stderr)
    print('PASS uvc-frames: two YUYV frames convert to their BT.601 colours within one step; a short result and a '
          'wrong-size frame are refused')
    check_control_overlap()
    check_camera_window(out)
    return 0


if __name__ == '__main__':
    sys.exit(main())
