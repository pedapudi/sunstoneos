#!/usr/bin/env python3
"""Host side of venc-h264: decode the result, decode the H.264 stream with ffmpeg and judge each picture by PSNR against the source.

The result is struct venc_h264_result of apps/venc-check/h264.c: the caps (include/sunstone_video_encode.h), struct
venc_check_record (apps/venc-check/record.h), one stamped answer for every picture and the access units.

The pictures. The board generates VENC_H264_PICTURES pictures of the size in the result, picture k being the frame of
apps/venc-check/frame.h with its luma moved by (2k, k) samples and its chroma by (k, k); this script generates them again from
the same integer formulas. The access units, back to back, are an Annex B stream: ffmpeg decodes it to planar 4:2:0 and every
decoded picture is compared with its source by PSNR per plane.

The expected quality. The encoder codes with a fixed quantiser parameter of 26 (a step of 13 for the transform coefficients), so
the error of a coded block is that of a uniform quantiser with that step: a mean square of about 13^2 / 12 = 14, or 36.6 dB, for a
block whose every coefficient is coded; blocks the prediction already matches, and coefficients below the dead zone, only add
signal-free bits and cannot lower it much, and smooth content is predicted closely, so the picture PSNR is expected between 34 dB
and 55 dB. Every picture is required to reach 34 dB in luma and to lie within 6 dB of the stream's median, which a broken
prediction (a wrong reference, a stale reconstruction) would not.

The structure that the answers predict: pictures 0, the requested one and every 30th after a sequence start begin with the
sequence and picture parameter sets (NAL types 7 and 8) and an IDR slice (5), and every other picture is one slice of type 1.
The run: the open and close as the cold-start design predicted them, the encoder identity, domain 3 ON, one INTID 80 interrupt per
picture and none stray, master 3 without an IOMMU fault. The timing is reported: frames per second and the latency from submission
to the answer, the device's time per picture and the owner's CPU time.
"""
import argparse
import hashlib
import json
import math
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host  # noqa: E402

PICTURE = (('submit_ticks', 'Q', 1), ('trigger_ticks', 'Q', 1), ('irq_ticks', 'Q', 1), ('done_ticks', 'Q', 1),
           ('busy_ticks', 'Q', 1), ('bytes', 'I', 1), ('status', 'I', 1), ('sequence', 'I', 1), ('flags', 'I', 1),
           ('file_offset', 'I', 1), ('result', 'i', 1))
PICTURES = 36
FILES = 3145728
RESULT = (('magic', 'I', 1), ('stage', 'I', 1), ('status', 'I', 1), ('open_result', 'I', 1), ('close_result', 'I', 1),
          ('fault_step', 'I', 1), ('fault_value', 'I', 1), ('clock_ready', 'I', 1), ('width', 'I', 1), ('height', 'I', 1),
          ('pictures', 'I', 1), ('key_picture', 'I', 1), ('submitted', 'I', 1), ('reaped', 'I', 1), ('files_used', 'I', 1),
          ('jpeg_bytes', 'I', 1), ('clock', 'Q', 2), ('clock_ticks', 'Q', 1), ('generate_ticks', 'Q', 1),
          ('stream_start_ticks', 'Q', 1), ('stream_end_ticks', 'Q', 1), ('caps', host.CAPS, 1), ('info', host.RECORD, 1),
          ('picture', PICTURE, PICTURES), ('files', 'B', FILES))
SIZE = host.layout(RESULT)[1]
H264_MAGIC = 0x34363248
STATUS = {1: 'encoded-and-closed', 2: 'open-refused', 3: 'close-failed', 4: 'stream-failed', 5: 'no-memory'}
TICKS_PER_US = host.TICKS_PER_US
MIN_LUMA_DB = 34.0
MEDIAN_WINDOW_DB = 6.0
GOP = 30


def decode(payload):
    if len(payload) != SIZE:
        raise ValueError(f'venc-h264 result is {len(payload)} bytes, not {SIZE}.')
    r = host.unpack(payload, 0, RESULT)
    if r['magic'] != H264_MAGIC:
        raise ValueError('venc-h264 result has an unknown header.')
    files = bytes(r['files'])[:r['files_used']]
    r['stream'] = files.hex() if r['files_used'] <= FILES else ''
    if r['stage'] == 4:
        start = r['files_used']
        jpeg = bytes(r['files'][start:start + r['jpeg_bytes']])
        r['jpeg_sha256'] = hashlib.sha256(jpeg).hexdigest()
        if len(jpeg) == r['jpeg_bytes'] and jpeg.startswith(b'\xff\xd8') and jpeg.endswith(b'\xff\xd9'):
            try:
                r['jpeg_luma_db'] = psnr(host.decode_jpeg(jpeg)[0], host.source_planes()[0])
            except (ValueError, subprocess.CalledProcessError):
                pass
    del r['files']
    return r


def source_picture(k, w, h):
    """Picture k of apps/venc-check/h264.c: (Y, Cb, Cr) as uint8 arrays."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.uint32)
    xs, ys = xx + np.uint32(2 * k), yy + np.uint32(k)
    y = (24 + (xs >> 3) + (ys >> 4) + 32 * (((xs >> 5) ^ (ys >> 5)) & 1) + (((xs * xs + ys * ys) >> 12) & 15)).astype(np.uint8)
    cy, cx = np.mgrid[0:h // 2, 0:w // 2].astype(np.uint32)
    cxs, cys = cx + np.uint32(k), cy + np.uint32(k)
    cb = (64 + (cxs >> 1)).astype(np.uint8)
    cr = (96 + (cys >> 1) + 32 * (((cxs >> 4) ^ (cys >> 4)) & 1)).astype(np.uint8)
    return y, cb, cr


def units(stream):
    """The NAL units of an Annex B stream, as (type, start, end), split at the 00 00 00 01 start codes."""
    marks = []
    at = stream.find(b'\x00\x00\x00\x01')
    while at >= 0:
        marks.append(at)
        at = stream.find(b'\x00\x00\x00\x01', at + 4)
    marks.append(len(stream))
    return [(stream[marks[i] + 4] & 31, marks[i], marks[i + 1]) for i in range(len(marks) - 1) if marks[i] + 4 < len(stream)]


def structure(r, stream):
    """Per picture, the NAL types of its access unit; the failures against the predicted structure."""
    pic, f, out = r['picture'], [], []
    for k, p in enumerate(pic):
        if p['result'] != 1 or not p['file_offset']:
            out.append(None)
            continue
        au = stream[p['file_offset'] - 1:p['file_offset'] - 1 + p['bytes']]
        types = [t for t, _, _ in units(au)]
        out.append(types)
        key = bool(p['flags'] & 1)
        if types != ([7, 8, 5] if key else [1]):
            f.append(f'picture {k} has NAL types {types}, predicted {[7, 8, 5] if key else [1]}')
    keys = [k for k, p in enumerate(pic) if p['flags'] & 1]
    predicted, since = [], None
    for k in range(len(pic)):
        if k == 0 or k == r['key_picture'] or (since is not None and k - since >= GOP):
            predicted.append(k)
            since = k
    if keys != predicted:
        f.append(f'IDR pictures {keys}, predicted {predicted}')
    return out, f


def psnr(a, b):
    mse = float(np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2))
    return 99.0 if mse == 0 else round(10 * math.log10(255.0 ** 2 / mse), 2)


def ffmpeg_decode(stream, w, h):
    with tempfile.TemporaryDirectory() as d:
        src, dst = Path(d) / 'in.h264', Path(d) / 'out.yuv'
        src.write_bytes(stream)
        run = subprocess.run(['ffmpeg', '-v', 'error', '-f', 'h264', '-i', str(src), '-f', 'rawvideo', '-pix_fmt', 'yuv420p',
                              '-fps_mode', 'passthrough', str(dst)], capture_output=True, text=True)
        raw = dst.read_bytes() if dst.exists() else b''
    size = w * h * 3 // 2
    frames = [np.frombuffer(raw[i * size:(i + 1) * size], np.uint8) for i in range(len(raw) // size)]
    return frames, run.stderr.strip()


def pictures(r):
    """The decoded stream against the source: per picture the PSNR of each plane, and ffmpeg's complaints."""
    w, h = r['width'], r['height']
    stream = bytes.fromhex(r['stream'])
    # The access units are in picture order and each is a whole answer; the file offsets are where the app put them.
    ordered = b''.join(stream[p['file_offset'] - 1:p['file_offset'] - 1 + p['bytes']] for p in r['picture'] if p['result'] == 1 and p['file_offset'])
    frames, err = ffmpeg_decode(ordered, w, h)
    out = []
    for k, fr in enumerate(frames[:r['pictures']]):
        y, cb, cr = source_picture(k, w, h)
        dy, dcb, dcr = fr[:w * h].reshape(h, w), fr[w * h:w * h * 5 // 4].reshape(h // 2, w // 2), fr[w * h * 5 // 4:].reshape(h // 2, w // 2)
        out.append({'y': psnr(y, dy), 'cb': psnr(cb, dcb), 'cr': psnr(cr, dcr)})
    return out, len(frames), err


def stream_report(r):
    p = [x for x in r['picture'] if x['result'] == 1]
    if len(p) < 2:
        return {}
    span = (p[-1]['done_ticks'] - p[0]['done_ticks']) / (TICKS_PER_US * 1e6)
    latency = sorted((x['done_ticks'] - x['submit_ticks']) / TICKS_PER_US for x in p)
    encode = [(x['irq_ticks'] - x['trigger_ticks']) / TICKS_PER_US for x in p]
    busy = sorted(x['busy_ticks'] / TICKS_PER_US for x in p)
    gaps = [(p[i + 1]['trigger_ticks'] - p[i]['irq_ticks']) / TICKS_PER_US for i in range(len(p) - 1)]
    pct = lambda v, q: round(v[min(len(v) - 1, int(math.ceil(q * len(v))) - 1)], 1)
    key = [x['bytes'] for x in p if x['flags'] & 1]
    pred = [x['bytes'] for x in p if not x['flags'] & 1]
    return {'pictures': len(p), 'frames_per_second': round((len(p) - 1) / span, 1) if span else 0,
            'latency_us': {'median': pct(latency, .5), 'p99': pct(latency, .99), 'max': round(latency[-1], 1)},
            'encode_us': {'mean': round(sum(encode) / len(encode), 1), 'max': round(max(encode), 1)},
            'owner_cpu_us': {'median': pct(busy, .5), 'p99': pct(busy, .99), 'first': round(p[0]['busy_ticks'] / TICKS_PER_US, 1)},
            'device_idle_gap_us_mean': round(sum(gaps) / len(gaps), 1),
            'bytes': {'idr_mean': round(sum(key) / len(key)) if key else 0, 'predicted_mean': round(sum(pred) / len(pred)) if pred else 0,
                      'total': sum(x['bytes'] for x in p)}}


def failures(decoded):
    """The runner's hook (docs/board-runner.md): the departures from the prediction, as a list of strings."""
    r, f = decoded, []
    info, enc = r['info'], r['info']['encode']
    if STATUS.get(r['status']) != 'encoded-and-closed':
        f.append(f"status {STATUS.get(r['status'], r['status'])}, open {r['open_result']}, close {r['close_result']}, "
                 f"fault step {r['fault_step']} value {r['fault_value']:#x}, submitted {r['submitted']}, reaped {r['reaped']}")
    if r['stage'] == 4 and r.get('jpeg_luma_db', 0) < MIN_LUMA_DB:
        f.append(f"JPEG after reopen failed or below {MIN_LUMA_DB} dB, bytes {r['jpeg_bytes']}")
    if info['magic'] != host.INFO_MAGIC:
        return f + ['no board record']
    w = {name: (info['entry'][i], info['started'][i], info['closed'][i]) for i, name in enumerate(host.WORDS)}
    exp = {'pll_ve1': (0x41205600, 0xf9204d00, 0x01204d00), 'module': (0, 0x81000000, 0x01000000), 'bgr': (0, 0x10001, 0)}
    for name, (entry, started, closed) in exp.items():
        if w[name] != (entry, started, closed):
            f.append(f'{name} entry/started/closed {tuple(hex(v) for v in w[name])}, predicted {tuple(hex(v) for v in (entry, started, closed))}')
    if (info['version_high'] << 32 | info['version_low']) != host.VERSION:
        f.append(f"identity {info['version_high']:#x}{info['version_low']:08x}")
    if host.ROW.get(info['row_state']) != 'on':
        f.append(f"domain 3 row {host.ROW.get(info['row_state'], info['row_state'])}")
    if info['fault_step']:
        f.append(f"fault step {info['fault_step']} value {info['fault_value']:#x}")
    if enc['irq_count'] != r['pictures'] or enc['stray'] or enc['scan'] != 1 or any(enc['iommu_fault']):
        f.append(f"completion: irq {enc['irq_count']} of {r['pictures']} stray {enc['stray']} iommu scan {enc['scan']} fault words {enc['iommu_fault']}")
    if enc['gic'][0] & host.INTID_80 or enc['gic'][1] & host.INTID_80 or enc['gic'][2] & host.INTID_80:
        f.append(f"INTID 80 enabled, pending or active after the stream: {enc['gic']}")
    clock = r['clock']
    cpu_l, cpu_b = clock[0] & 0xffff, clock[0] >> 16 & 0xffff
    if not r['clock_ready'] or (cpu_l, cpu_b) != host.TOP_POINTS[:2]:
        f.append(f"CPU points {cpu_l}/{cpu_b} MHz, ready {r['clock_ready']}")
    bad = [k for k, p in enumerate(r['picture']) if p['result'] != 1]
    if bad:
        f.append(f'pictures refused or failed: {bad[:8]}')
    if not r['stream'] or bad:
        return f
    stream = bytes.fromhex(r['stream'])
    decoded['structure'], sf = structure(r, stream)
    f += sf
    psnrs, count, err = pictures(r)
    decoded['psnr'] = psnrs
    decoded['decoded_pictures'] = count
    decoded['ffmpeg_stderr'] = err
    if err:
        f.append(f'ffmpeg: {err[:200]}')
    if count != r['pictures']:
        f.append(f"ffmpeg decoded {count} of {r['pictures']} pictures")
    if psnrs:
        luma = sorted(p['y'] for p in psnrs)
        median = luma[len(luma) // 2]
        low = [k for k, p in enumerate(psnrs) if p['y'] < MIN_LUMA_DB or p['y'] < median - MEDIAN_WINDOW_DB]
        if low:
            f.append(f"luma PSNR below {MIN_LUMA_DB} dB or 6 dB under the median {median}: " + ', '.join(f"{k}: {psnrs[k]['y']}" for k in low[:6]))
    decoded['stream_report'] = stream_report(r)
    return f


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('result', type=Path, help='output.bin of the run')
    ap.add_argument('--stream-out', type=Path, help='write the H.264 stream here')
    args = ap.parse_args()
    r = decode(args.result.read_bytes())
    if args.stream_out:
        raw = bytes.fromhex(r['stream'])
        args.stream_out.write_bytes(b''.join(raw[p['file_offset'] - 1:p['file_offset'] - 1 + p['bytes']] for p in r['picture'] if p['file_offset']))
    problems = failures(r)
    print(json.dumps({'stream': r.get('stream_report'), 'psnr_db': r.get('psnr'), 'structure': r.get('structure'),
                      'ffmpeg': r.get('ffmpeg_stderr'), 'jpeg_sha256': r.get('jpeg_sha256'),
                      'jpeg_luma_db': r.get('jpeg_luma_db'), 'failures': problems}, indent=1))
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
