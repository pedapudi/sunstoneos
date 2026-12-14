#!/usr/bin/env python3
"""Turn the usb-webcam application's result (a run's output.bin) into images and the camera's list of modes.

The result layout is apps/usb-webcam/main.c's: six little-endian 64-bit words (the frame count, the frame bytes, the
camera's mode count, the negotiated dwMaxVideoFrameSize, the chosen mode's format << 32 | fps and its width << 32 |
height), then four words per frame slot (sequence, bytes, format, width << 32 | height), then 64 mode slots of four
32-bit words (format, width, height, fps_max; struct ss_usb_camera_mode), then the frames back to back. YUYV frames
convert with the BT.601 limited-range matrix, the one UVC's uncompressed YUY2 format uses by default (UVC 1.5 payload
"Uncompressed", color matching descriptor default) and are written as PNG. MJPEG frames are written as they came, as
.jpg, and also as PNG when ffmpeg is installed. The modes are printed and written to modes.txt.

    uvc-frames.py OUTPUT.BIN --out DIR [--brighten]

--brighten also writes a viewing copy of each YUYV frame: the luma is stretched so its 99.5th percentile is full scale,
with a gamma of 1/2.2 on top, for a dim room. The plain PNG is the camera's own exposure.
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
MODES = 64          # MODES in apps/usb-webcam/main.c
HEADER = 48 + 32 * SLOTS
LIST = 16 * MODES
NAMES = {MJPEG: 'MJPEG', YUYV: 'YUYV'}


def modes(raw):
    """The header's mode lines: each listed mode, the chosen mode and the negotiated frame bound."""
    count, total, listed, max_bytes, format_fps, size = struct.unpack_from('<6Q', raw)
    lines = []
    if listed >= 1 << 63:
        return ['no modes listed: ss_usb_camera_modes answered %d' % (listed - (1 << 64))]
    for i in range(min(listed, MODES)):
        fmt, w, h, fps = struct.unpack_from('<4I', raw, HEADER + 16 * i)
        lines.append('mode %d: %s %dx%d up to %d fps' % (i + 1, NAMES.get(fmt, '?%d' % fmt), w, h, fps))
    if listed > MODES:
        lines.append('(%d more modes not recorded)' % (listed - MODES))
    if size:
        lines.append('chosen: %s %dx%d at %d fps, dwMaxVideoFrameSize %d' % (
            NAMES.get(format_fps >> 32, '?'), size >> 32, size & 0xffffffff, format_fps & 0xffffffff, max_bytes))
    return lines


def frames(raw):
    count, total = struct.unpack_from('<2Q', raw)
    if count > SLOTS:
        raise ValueError('%d frames in a result with %d slots' % (count, SLOTS))
    at = HEADER + LIST
    if at + total > len(raw):
        raise ValueError('the result holds %d frame bytes of the %d it declares' % (len(raw) - at, total))
    for i in range(count):
        sequence, size, kind, wh = struct.unpack_from('<4Q', raw, 48 + 32 * i)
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
    raw = args.result.read_bytes()
    lines = modes(raw)
    if lines:
        (args.out / 'modes.txt').write_text('\n'.join(lines) + '\n')
        print('\n'.join(lines))
    for i, f in enumerate(frames(raw)):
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
