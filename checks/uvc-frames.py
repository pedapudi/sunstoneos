#!/usr/bin/env python3
"""tools/uvc-frames.py reads the usb-webcam result layout and converts YUYV with the BT.601 limited-range matrix.

The check builds a result as apps/usb-webcam/main.c lays it out (count, frame bytes, catalog bytes and refusal, four
four-word frame slots, a catalog of two modes, the frames back to back) with two 4x2 YUYV frames: limited-range white, black and the 75% colour bars' red and blue
(ITU-R BT.601 Y, Cb, Cr codes), then mid grey. It converts the result and reads each PNG back: every pixel must be
within one step of the colour the codes stand for. A result that declares more frame bytes than it holds, or a YUYV
frame of the wrong size, must be refused. The catalog must be printed with each mode's rates and the negotiation.
"""
import argparse
from pathlib import Path
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]

W, H, SLOTS = 4, 2, 4
# (Y, Cb, Cr) -> RGB for BT.601 limited range; the 75% bars are 191 in the lit channels.
CODES = {(235, 128, 128): (255, 255, 255), (16, 128, 128): (0, 0, 0),
         (65, 100, 212): (191, 0, 0), (35, 212, 114): (0, 0, 191), (126, 128, 128): (128, 128, 128)}


def frame(pairs):
    """A W x H YUYV frame; each (Y, Cb, Cr) fills one two-pixel pair, in row order."""
    return b''.join(bytes((y, u, y, v)) for y, u, v in pairs)


MODES, INTERVALS = 64, 57
CATALOG_BYTES = 4 * (6 + MODES * (9 + INTERVALS))


def catalog():
    """Two modes: MJPEG 1920x1080 at 30 and 15 fps (selected), YUYV 640x480 continuous 5 to 30 fps."""
    def mode(fmt, w, h, max_frame, default, intervals, rng=(0, 0, 0)):
        return struct.pack('<9I', fmt, w, h, max_frame, default, len(intervals), *rng) + \
            struct.pack('<%dI' % INTERVALS, *(intervals + [0] * (INTERVALS - len(intervals))))
    body = struct.pack('<6I', 2, 1, 0, 333333, 4147200, 3072)
    body += mode(1, 1920, 1080, 4147200, 333333, [333333, 666666])
    body += mode(2, 640, 480, 614400, 333333, [], (333333, 2000000, 333333))
    return body + bytes(CATALOG_BYTES - len(body))


def result(frames, declared=None):
    body = b''.join(frames)
    slots = b''.join(struct.pack('<4Q', i + 1, len(f), 2, W << 32 | H) for i, f in enumerate(frames))
    slots += bytes(32 * (SLOTS - len(frames)))
    return struct.pack('<4Q', len(frames), len(body) if declared is None else declared, CATALOG_BYTES, 0) + slots + \
        catalog() + body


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
    assert 'mode 1: MJPEG 1920x1080, max frame 4147200 bytes, default 30 fps, rates 30, 15  <- selected' in run.stdout, run.stdout
    assert 'mode 2: YUYV 640x480, max frame 614400 bytes, default 30 fps, rates 5 to 30 fps in steps of 333333' in run.stdout, run.stdout
    assert 'negotiated: mode 1, 30 fps, dwMaxVideoFrameSize 4147200, dwMaxPayloadTransferSize 3072' in run.stdout, run.stdout
    assert (good / 'catalog.txt').read_text().count('mode ') == 3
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
    return 0


if __name__ == '__main__':
    sys.exit(main())
