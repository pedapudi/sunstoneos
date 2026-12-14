#!/usr/bin/env python3
"""Turn the usb-webcam application's result (a run's output.bin) into PNG images.

The result layout is apps/usb-webcam/main.c's: two little-endian 64-bit words, the frame count and the frame bytes,
then four words per frame slot (sequence, bytes, format, width << 32 | height), then the frames back to back. YUYV
frames convert with the BT.601 limited-range matrix, the one UVC's uncompressed YUY2 format uses by default (UVC 1.5
payload "Uncompressed", color matching descriptor default). MJPEG frames are written as JPEG files, and as PNG when
ffmpeg is installed.

    uvc-frames.py OUTPUT.BIN --out DIR [--brighten]

--brighten also writes a viewing copy of each frame: the luma is stretched so its 99.5th percentile is full scale, with
a gamma of 1/2.2 on top, for a dim room. The plain PNG is the camera's own exposure.
"""
import argparse
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import numpy as np

MJPEG, YUYV = 1, 2  # SS_USB_FRAME_* in include/sunstone_app.h
SLOTS = 4           # FRAMES in apps/usb-webcam/main.c


def frames(raw):
    count, total = struct.unpack_from('<2Q', raw)
    if count > SLOTS:
        raise ValueError('%d frames in a result with %d slots' % (count, SLOTS))
    at = 16 + 32 * SLOTS
    if at + total > len(raw):
        raise ValueError('the result holds %d frame bytes of the %d it declares' % (len(raw) - at, total))
    for i in range(count):
        sequence, size, kind, wh = struct.unpack_from('<4Q', raw, 16 + 32 * i)
        yield {'sequence': sequence, 'format': kind, 'width': wh >> 32, 'height': wh & 0xffffffff,
               'data': raw[at:at + size]}
        at += size


def yuyv_rgb(data, width, height):
    """BT.601 limited range: Y 16..235, Cb and Cr 16..240 about 128."""
    if len(data) != width * height * 2:
        raise ValueError('a %dx%d YUYV frame is %d bytes, not %d' % (width, height, width * height * 2, len(data)))
    p = np.frombuffer(data, np.uint8).reshape(height, width // 2, 4).astype(np.float32)
    y = np.empty((height, width), np.float32)
    y[:, 0::2], y[:, 1::2] = p[..., 0], p[..., 2]
    u = np.repeat(p[..., 1], 2, axis=1) - 128
    v = np.repeat(p[..., 3], 2, axis=1) - 128
    c = 1.164 * (y - 16)
    rgb = np.stack([c + 1.596 * v, c - 0.392 * u - 0.813 * v, c + 2.017 * u], axis=-1)
    return rgb


def brighten(rgb):
    luma = rgb @ np.array([0.299, 0.587, 0.114], np.float32)
    top = max(float(np.percentile(luma, 99.5)), 1.0)
    return 255 * np.clip(rgb / top, 0, 1) ** (1 / 2.2)


def png(path, rgb):
    pixels = np.clip(np.rint(rgb), 0, 255).astype(np.uint8)
    h, w, _ = pixels.shape
    rows = b''.join(b'\0' + pixels[r].tobytes() for r in range(h))
    chunk = lambda kind, body: struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>2I5B', w, h, 8, 2, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(rows, 9)) + chunk(b'IEND', b''))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('result', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--brighten', action='store_true')
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    for i, f in enumerate(frames(args.result.read_bytes())):
        name = args.out / ('frame-%d' % i)
        line = 'frame %d: sequence %d, %dx%d, %d bytes' % (i, f['sequence'], f['width'], f['height'], len(f['data']))
        if f['format'] == YUYV:
            rgb = yuyv_rgb(f['data'], f['width'], f['height'])
            png(name.with_suffix('.png'), rgb)
            y = np.frombuffer(f['data'], np.uint8)[0::2]
            line += ', YUYV, luma mean %.1f max %d' % (y.mean(), y.max())
            if args.brighten:
                png(name.with_name(name.name + '-bright.png'), brighten(rgb))
        elif f['format'] == MJPEG:
            name.with_suffix('.jpg').write_bytes(f['data'])
            line += ', MJPEG'
            if shutil.which('ffmpeg'):
                subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', str(name.with_suffix('.jpg')),
                                str(name.with_suffix('.png'))], check=True)
        else:
            raise ValueError('frame %d has format %d' % (i, f['format']))
        print(line)
    return 0


if __name__ == '__main__':
    sys.exit(main())
