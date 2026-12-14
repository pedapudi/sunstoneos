#!/usr/bin/env python3
"""Turn the usb-webcam application's result (a run's output.bin) into images and the camera's mode catalog.

The result layout is apps/usb-webcam/main.c's: four little-endian 64-bit words (the frame count, the frame bytes, the
catalog bytes and whether the requested mode was refused), then four words per frame slot (sequence, bytes, format,
width << 32 | height), then the catalog (struct ss_usb_camera_catalog, include/sunstone_app.h), then the frames back
to back. YUYV frames convert with the BT.601 limited-range matrix, the one UVC's uncompressed YUY2 format uses by
default (UVC 1.5 payload "Uncompressed", color matching descriptor default) and are written as PNG. MJPEG frames are
written as they came, as .jpg, and also as PNG when ffmpeg is installed. The catalog is printed and written to
catalog.txt.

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
MODES, INTERVALS = 64, 57  # SS_USB_CAMERA_MODES, SS_USB_CAMERA_INTERVALS
MODE_WORDS = 9 + INTERVALS
CATALOG_BYTES = 4 * (6 + MODES * MODE_WORDS)
HEADER = 32 + 32 * SLOTS


def catalog(raw):
    """The catalog as a dict, or None when the result holds none."""
    count, total, size, refused = struct.unpack_from('<4Q', raw)
    if not size:
        return None
    if size != CATALOG_BYTES or HEADER + size > len(raw):
        raise ValueError('a %d-byte catalog where %d is expected' % (size, CATALOG_BYTES))
    words = struct.unpack_from('<%dI' % (CATALOG_BYTES // 4), raw, HEADER)
    modes, selected, refused_word, interval, max_video, max_payload = words[:6]
    if modes > MODES:
        raise ValueError('%d catalog modes' % modes)
    out = {'selected': selected, 'refused': refused_word, 'interval': interval, 'max_video_frame': max_video,
           'max_payload': max_payload, 'modes': []}
    for i in range(modes):
        w = words[6 + i * MODE_WORDS:6 + (i + 1) * MODE_WORDS]
        fmt, width, height, max_frame, default, n, lo, hi, step = w[:9]
        out['modes'].append({'format': fmt, 'width': width, 'height': height, 'max_frame': max_frame,
                             'default_interval': default, 'intervals': list(w[9:9 + min(n, INTERVALS)]),
                             'range': None if n else (lo, hi, step)})
    return out


def catalog_lines(c):
    fps = lambda interval: 1e7 / interval if interval else 0
    lines = []
    for i, m in enumerate(c['modes']):
        rates = (', '.join('%g' % round(fps(v), 2) for v in m['intervals']) if m['intervals'] else
                 '%g to %g fps in steps of %d x 100 ns' % (fps(m['range'][1]), fps(m['range'][0]), m['range'][2]))
        lines.append('mode %d: %s %dx%d, max frame %d bytes, default %g fps, rates %s%s' % (
            i + 1, {MJPEG: 'MJPEG', YUYV: 'YUYV'}.get(m['format'], '?%d' % m['format']), m['width'], m['height'],
            m['max_frame'], fps(m['default_interval']), rates, '  <- selected' if c['selected'] == i + 1 else ''))
    lines.append('negotiated: mode %d, %g fps, dwMaxVideoFrameSize %d, dwMaxPayloadTransferSize %d%s' % (
        c['selected'], fps(c['interval']), c['max_video_frame'], c['max_payload'], ', REFUSED' if c['refused'] else ''))
    return lines


def frames(raw):
    count, total, size, refused = struct.unpack_from('<4Q', raw)
    if count > SLOTS:
        raise ValueError('%d frames in a result with %d slots' % (count, SLOTS))
    at = HEADER + size
    if at + total > len(raw):
        raise ValueError('the result holds %d frame bytes of the %d it declares' % (len(raw) - at, total))
    for i in range(count):
        sequence, size, kind, wh = struct.unpack_from('<4Q', raw, 32 + 32 * i)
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
    c = catalog(raw)
    if c:
        lines = catalog_lines(c)
        (args.out / 'catalog.txt').write_text('\n'.join(lines) + '\n')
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
