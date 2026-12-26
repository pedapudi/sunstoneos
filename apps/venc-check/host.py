#!/usr/bin/env python3
"""Host side of venc-check: decode the result, decode the JPEG with ffmpeg and judge the picture by PSNR against the source.

The result is struct video_encode_check_result of apps/venc-check/main.c: the answer (struct ss_video_encode_done,
include/sunstone_video_encode.h), struct venc_check_record (apps/venc-check/record.h) and the JPEG file.

The picture. The board generates the 640 by 480 NV12 frame of apps/venc-check/frame.h; this script generates it again from
the same integer formulas and checks the board's byte sum and xor. The JPEG must be a complete baseline file of that size
with 4:2:0 sampling. ffmpeg decodes it to full-range planar YUV (yuvj420p), and the PSNR of each plane against the source
planes is compared with the PSNR that the file's own quantiser predicts. The prediction is a float model of the
standard JPEG pipeline on the source: 8-by-8 DCT of each block (level shifted by 128), division by the file's quantiser
table and rounding, multiplication back, inverse DCT, rounding and clamping. It uses nothing from the device. The
quantiser itself is checked against the standard Annex K tables scaled for quality 75 (scale 50 percent, rounded, as
libjpeg does). The device's fixed-point DCT and ffmpeg's integer IDCT differ from the float model by rounding, so the
two PSNR figures agree to within PSNR_TOLERANCE_DB; a larger gap is a defect of the device's arithmetic or tables.

The run: the open and close as the cold-start design predicted them (PLL_VE1 0x41205600 at entry, 0xf9204d00 started,
0x01204d00 closed; module 0x81000000 started, 0x01000000 closed; reset and bus gate 0x10001 started, 0 closed; 0x5e4 opened
with the key value), the encoder identity, domain 3 answering ON, one INTID 80 interrupt taken while armed and none
stray, master 3 without an IOMMU fault, every guard byte intact, and the executor's 159 writes. The timing is reported:
trigger to interrupt, the owner's CPU time for the picture (busy_ticks) and the application's call time.
"""
import argparse
import hashlib
import json
import math
import runpy
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

W, H = 640, 480
FRAME_BYTES = W * H * 3 // 2
JPEG_MAX = 32768
LOG = 192
TICKS_PER_US = 24
PSNR_TOLERANCE_DB = 0.75
EXPECTED_WRITES = 2 + 2 + 24 + 128 + 1 + 1 + 1  # resets, enables, programming, quantiser, status clear, trigger, acknowledgment
COLD = (('entry_gates', 'I', 3), ('gates', 'I', 3), ('mclk_written', 'I', 1), ('mclk_readback', 'I', 1),
        ('entry_at', 'Q', 1), ('entered_at', 'Q', 1), ('on_at', 'Q', 1), ('hold_a_at', 'Q', 1),
        ('locked_at', 'Q', 1), ('hold_b_at', 'Q', 1), ('close_at', 'Q', 1), ('closed_at', 'Q', 1),
        ('lock_reads', 'I', 1), ('vcu', 'I', 2))
TRANSITION = (('policy_before', 'I', 1), ('status_before', 'I', 1), ('policy_written', 'I', 1),
              ('first_word', 'I', 1), ('pending_word', 'I', 1), ('reached_word', 'I', 1), ('all_and', 'I', 1),
              ('all_or', 'I', 1), ('reads', 'I', 1), ('spin_reads', 'I', 1), ('commands', 'I', 1),
              ('command_at', 'Q', 1), ('first_at', 'Q', 1), ('pending_at', 'Q', 1), ('reached_at', 'Q', 1))
WORDS = ('pll_ref', 'rtc_osc', 'ahb', 'nsi', 'mbus', 'pll_ve1', 'pll_ve1_p0', 'pll_ve1_p1', 'pll_gates', 'pll_status',
         'module', 'bgr', 'ahb_gates', 'mbus_gates', 'mclk_gates', 'rccu_pck', 'pck_policy', 'pck_status', 'gicd_enable',
         'gicd_pending', 'gicd_active')
ENCODE = (('state', 'I', 1), ('index', 'I', 1), ('status', 'I', 1), ('bits', 'I', 1), ('jpeg_bytes', 'I', 1),
          ('writes', 'I', 1), ('width', 'I', 1), ('height', 'I', 1), ('input_bytes', 'I', 1), ('output_bytes', 'I', 1),
          ('iova', 'I', 2), ('mapped', 'I', 2), ('irq_count', 'I', 1), ('stray', 'I', 1), ('seen', 'I', 1),
          ('guard', 'I', 1), ('scan', 'I', 1), ('reserved', 'I', 1), ('iommu_fault', 'I', 10), ('gic', 'I', 3),
          ('reserved2', 'I', 1), ('begin_ticks', 'Q', 1), ('armed_ticks', 'Q', 1), ('trigger_ticks', 'Q', 1),
          ('irq_ticks', 'Q', 1), ('finish_ticks', 'Q', 1), ('done_ticks', 'Q', 1), ('maintenance_ticks', 'Q', 1),
          ('program_ticks', 'Q', 1), ('output_sha256', 'B', 32),
          ('log', 'I', 2 * LOG))
RECORD = (('magic', 'I', 1), ('bytes', 'I', 1), ('entry', 'I', len(WORDS)), ('started', 'I', len(WORDS)),
          ('closed', 'I', len(WORDS)), ('cold', COLD, 1), ('feature', 'I', 1), ('identity_high', 'I', 1),
          ('identity_low', 'I', 1), ('version_high', 'I', 1), ('version_low', 'I', 1), ('cold_phase', 'I', 1),
          ('failed', 'I', 1), ('row_state', 'I', 1), ('authority', 'I', 1), ('measured', 'I', 1),
          ('fault_closed', 'I', 1), ('fault_step', 'I', 1), ('fault_value', 'I', 1), ('refused_address', 'I', 1),
          ('refused_word', 'I', 1), ('row_request_us', 'Q', 1), ('row_seen_us', 'Q', 1), ('owner_started_us', 'Q', 1),
          ('owner_verified_us', 'Q', 1), ('requested_ticks', 'Q', 1), ('started_ticks', 'Q', 1), ('closed_ticks', 'Q', 1),
          ('transition', TRANSITION, 1), ('encode', ENCODE, 1))
CAPS = (('formats', 'I', 1), ('width_min', 'I', 1), ('width_max', 'I', 1), ('height_min', 'I', 1),
        ('height_max', 'I', 1), ('quality_min', 'I', 1), ('quality_max', 'I', 1), ('max_output_bytes', 'I', 1),
        ('max_stride', 'I', 1), ('max_pixels', 'I', 1), ('codecs', 'I', 1), ('h264_width_min', 'I', 1),
        ('h264_height_min', 'I', 1), ('h264_max_macroblocks', 'I', 1))
DONE = (('magic', 'I', 1), ('bytes', 'I', 1), ('width', 'I', 1), ('height', 'I', 1), ('output_bytes', 'I', 1),
        ('status', 'I', 1), ('sha256', 'B', 32), ('trigger_ticks', 'Q', 1), ('irq_ticks', 'Q', 1),
        ('done_ticks', 'Q', 1), ('busy_ticks', 'Q', 1), ('submit_ticks', 'Q', 1), ('sequence', 'I', 1),
        ('reserved', 'I', 1))
PICTURE = (('submit_ticks', 'Q', 1), ('trigger_ticks', 'Q', 1), ('irq_ticks', 'Q', 1), ('done_ticks', 'Q', 1),
           ('busy_ticks', 'Q', 1), ('bytes', 'I', 1), ('status', 'I', 1), ('sequence', 'I', 1), ('textured', 'I', 1), ('same', 'I', 1),
           ('result', 'i', 1), ('sha', 'B', 8))
STREAM = 64
STREAM720 = 32
GRID = 8
FILES = 1048576
ENTRY = (('width', 'I', 1), ('height', 'I', 1), ('stride', 'I', 1), ('format', 'I', 1), ('quality', 'I', 1), ('textured', 'I', 1),
         ('result', 'i', 1), ('bytes', 'I', 1), ('file_offset', 'I', 1), ('status', 'I', 1), ('sequence', 'I', 1), ('reserved', 'I', 1),
         ('submit_ticks', 'Q', 1), ('trigger_ticks', 'Q', 1), ('irq_ticks', 'Q', 1), ('done_ticks', 'Q', 1), ('busy_ticks', 'Q', 1),
         ('sha', 'B', 8))
GRID_TOLERANCE_DB = 2.0
VISUALLY_LOSSLESS_DB = 45.0  # above it a plane's gap to an exactly rounded one is no judgement of the device (a plane the standard
# pipeline reproduces exactly has an infinite prediction)
SMOOTH_MAX = 32768
TEXTURED_MAX = 262144
RESULT = (('magic', 'I', 1), ('stage', 'I', 1), ('status', 'I', 1), ('open_result', 'I', 1), ('close_result', 'I', 1),
          ('fault_step', 'I', 1), ('fault_value', 'I', 1), ('encode_result', 'I', 1), ('clock_ready', 'I', 1),
          ('frame_sum', 'I', 1), ('frame_xor', 'I', 1), ('jpeg_bytes', 'I', 1), ('clock', 'Q', 2), ('clock_ticks', 'Q', 1),
          ('generate_ticks', 'Q', 1), ('call_ticks', 'Q', 1), ('caps', CAPS, 1), ('done', DONE, 1),
          ('info', RECORD, 1), ('stream_submitted', 'I', 1), ('stream_reaped', 'I', 1), ('textured_bytes', 'I', 1),
          ('textured_sum', 'I', 1), ('stream_start_ticks', 'Q', 1), ('stream_end_ticks', 'Q', 1),
          ('pictures', PICTURE, STREAM), ('grid_count', 'I', 1), ('stream720_reaped', 'I', 1), ('stream720_start_ticks', 'Q', 1),
          ('stream720_end_ticks', 'Q', 1), ('grid', ENTRY, GRID), ('pictures720', PICTURE, STREAM720),
          ('jpeg', 'B', SMOOTH_MAX), ('textured', 'B', TEXTURED_MAX), ('files', 'B', FILES))
CHECK_MAGIC = 0x4b434556
INFO_MAGIC = 0x49434556
DONE_MAGIC = 0x454e4556
STATUS = {1: 'encoded-and-closed', 2: 'open-refused', 3: 'close-failed', 4: 'encode-failed', 5: 'no-memory',
          6: 'stream-failed', 7: 'preview-failed'}
ROW = {0: 'idle', 1: 'pending', 2: 'on', 3: 'off', 4: 'refused', 5: 'failed'}
VERSION = 0x0003331000021320
INTID_80 = 1 << 16
TOP_POINTS = (1794, 2002, 1274, 1000, 1050)
# Standard JPEG Annex K tables, natural (row-major) order.
STD_LUMA = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
            18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101,
            72, 92, 95, 98, 112, 100, 103, 99]
STD_CHROMA = [17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99] + [99] * 32
ZIGZAG = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
          35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63]


def layout(members):
    offsets, at, align = {}, 0, 1
    for name, kind, count in members:
        if isinstance(kind, tuple):
            inner, size, a = layout(kind)
        else:
            inner, size, a = None, struct.calcsize('<' + kind), struct.calcsize('<' + kind)
        at = -(-at // a) * a
        offsets[name] = (at, inner)
        at += size * count
        align = max(align, a)
    return offsets, -(-at // align) * align, align


def unpack(payload, base, members):
    offsets = layout(members)[0]
    out = {}
    for name, kind, count in members:
        at = offsets[name][0]
        if isinstance(kind, tuple):
            if count > 1:
                size = layout(kind)[1]
                out[name] = [unpack(payload, base + at + i * size, kind) for i in range(count)]
            else:
                out[name] = unpack(payload, base + at, kind)
        else:
            v = struct.unpack_from(f'<{count}{kind}', payload, base + at)
            out[name] = list(v) if count > 1 else v[0]
    return out


SIZE = layout(RESULT)[1]
OW, OH, BORDER = W // 4, H // 4, 8
PREVIEW = OH * (OW + 2 * BORDER) * 4


def source_planes():
    """The frame of apps/venc-check/frame.h: (Y, Cb, Cr) as uint8 arrays, and the NV12 bytes."""
    yy, xx = np.mgrid[0:H, 0:W].astype(np.uint32)
    y = (24 + (xx >> 3) + (yy >> 4) + 32 * (((xx >> 5) ^ (yy >> 5)) & 1) + (((xx * xx + yy * yy) >> 12) & 15)).astype(np.uint8)
    cy, cx = np.mgrid[0:H // 2, 0:W // 2].astype(np.uint32)
    cb = (64 + (cx >> 1)).astype(np.uint8)
    cr = (96 + (cy >> 1) + 32 * (((cx >> 4) ^ (cy >> 4)) & 1)).astype(np.uint8)
    uv = np.empty((H // 2, W), np.uint8)
    uv[:, 0::2], uv[:, 1::2] = cb, cr
    return y, cb, cr, y.tobytes() + uv.tobytes()


def textured_planes():
    """The textured frame of apps/venc-check/frame.h: the smooth picture plus hashed noise, in uint32 arithmetic."""
    y, cb, cr, _ = source_planes()

    def h(x, yy):
        x = x.astype(np.uint32)
        yy = yy.astype(np.uint32)
        v = (x * np.uint32(2654435761)) ^ (yy * np.uint32(2246822519))
        v ^= v >> np.uint32(13)
        v = v * np.uint32(3266489917)
        v ^= v >> np.uint32(16)
        return v
    gy, gx = np.mgrid[0:H, 0:W]
    ty = (y.astype(np.int64) + (h(gx, gy) & 31).astype(np.int64) - 16).astype(np.uint8)
    cy, cx = np.mgrid[0:H // 2, 0:W // 2]
    hc = h(cx + 1000, cy + 1000)
    tcb = (cb.astype(np.int64) + (hc & 15).astype(np.int64) - 8).astype(np.uint8)
    tcr = (cr.astype(np.int64) + ((hc >> 8) & 15).astype(np.int64) - 8).astype(np.uint8)
    return ty, tcb, tcr


def dc_threshold(source, decoded, table):
    """The device's rounding of the DC level: with c the DC coefficient (the sum of the level-shifted samples over 8), k the
    standard's floor(c / q) and r = c - q k, the largest r that the device left at level k and the smallest that it raised
    to k + 1. The standard raises from q / 2. Equal and adjacent bounds give a clean threshold (a rule); overlapping ones
    mean the rounding depends on more than r."""
    q = float(table[0, 0])
    c = (blocks(source.astype(np.int64)).sum(axis=(2, 3)) - 128 * 64) / 8.0
    d = dct_matrix()
    level = np.round((d @ blocks(decoded.astype(np.float64) - 128.0) @ d.T)[:, :, 0, 0] / q)
    k0 = np.floor(c / q)
    r = c - q * k0
    up, down = level >= k0 + 1, level <= k0
    return {'q': q, 'standard_threshold': q / 2, 'down_max': float(r[down].max()), 'up_min': float(r[up].min()),
            'overlap': int(((r < r[down].max()) & up).sum())}


def level_report(source, decoded, table):
    """How the device's quantiser differs from the standard one, from one plane: the level index of each coefficient from the
    source by the standard rule (round to nearest) against the level index recovered from the decoded plane, by class."""
    d = dct_matrix()
    ideal = np.round((d @ blocks(source.astype(np.float64) - 128.0) @ d.T) / table)
    got = np.round((d @ blocks(decoded.astype(np.float64) - 128.0) @ d.T) / table)
    diff = got - ideal
    zig = np.zeros(64, int)
    for i, z in enumerate(ZIGZAG):
        zig[z] = i
    order = zig.reshape(8, 8)
    mism = (diff != 0)
    return {'dc_mismatch': round(float(mism[:, :, 0, 0].mean()), 4), 'dc_mean_level_error': round(float(diff[:, :, 0, 0].mean()), 4),
            'ac_low_mismatch': round(float(mism[:, :, (order > 0) & (order < 10)].mean()), 4),
            'ac_mid_mismatch': round(float(mism[:, :, (order >= 10) & (order < 30)].mean()), 4),
            'ac_high_mismatch': round(float(mism[:, :, order >= 30].mean()), 4),
            'ac_mean_level_error': round(float(diff[:, :, order > 0].mean()), 5),
            'levels_off_by_more_than_one': int((np.abs(diff) > 1).sum())}


def dct_matrix():
    m = np.zeros((8, 8))
    for k in range(8):
        for n in range(8):
            m[k, n] = math.sqrt(1 / 8 if k == 0 else 2 / 8) * math.cos((2 * n + 1) * k * math.pi / 16)
    return m


def blocks(plane):
    h, w = plane.shape
    return plane.reshape(h // 8, 8, w // 8, 8).transpose(0, 2, 1, 3)


# The device's rounding of the DC level, as measured on the board (docs/designs/video-encode.md, "What the device's quantiser does"):
# with c the DC coefficient (the sum of the level-shifted samples over 8), q its divisor and r = c - q * floor(c / q), the part raises the
# level from floor(c / q) when r reaches the threshold below, where the standard raises it at q / 2. Each entry is the middle of the interval
# that the board left between the largest r it left down and the smallest it raised, over pictures whose blocks leave no ambiguity:
#   luma q=8 and chroma q=9: the textured 640 by 480 picture of run 1796820439367476694-a5bd70ae (4,800 and 1,200 blocks, no block on
#   the wrong side), intervals (3.5, 3.625] and (6.5, 6.625];
#   luma q=16 and q=32: the 320 by 240 and 176 by 144 grid pictures of run 1796824409619545820-6fd9fb67, (7.5, 7.625] and (15.5, 15.75].
# Where no measurement exists (other divisors, chroma at any other q) the model is the standard rounding, which is a statement of what has not
# been measured, not of what the part does.
DC_THRESHOLD = {('luma', 8): 3.5625, ('chroma', 9): 6.5625, ('luma', 16): 7.5625, ('luma', 32): 15.625}


def device_levels(coef, table, kind):
    """Quantised levels as the device makes them: round to nearest, except the DC level where DC_THRESHOLD has a measurement."""
    level = np.round(coef / table)
    t = DC_THRESHOLD.get((kind, int(table[0, 0])))
    if t is not None:
        c = coef[:, :, 0, 0]
        q = float(table[0, 0])
        k0 = np.floor(c / q)
        level[:, :, 0, 0] = k0 + ((c - q * k0) >= t)
    return level


def predicted_pixels(plane, table, kind=None):
    """The plane the pipeline decodes, as an image: the standard one, or with the device's measured DC rounding when kind
    ('luma' or 'chroma') is given."""
    d = dct_matrix()
    coef = d @ blocks(plane.astype(np.float64) - 128.0) @ d.T
    q = (np.round(coef / table) if kind is None else device_levels(coef, table, kind)) * table
    out = np.clip(np.round(d.T @ q @ d + 128.0), 0, 255)
    bh, bw = out.shape[:2]
    return out.transpose(0, 2, 1, 3).reshape(bh * 8, bw * 8).astype(np.uint8)


def predicted_psnr(plane, table, kind=None):
    """The PSNR of plane after quantising and dequantising with table (8-by-8, natural order), by the standard rounding or, with kind,
    the device's measured DC rounding."""
    out = predicted_pixels(plane, table, kind)
    mse = np.mean((out.astype(np.float64) - plane.astype(np.float64)) ** 2)
    return 99.0 if mse == 0 else 10 * math.log10(255 * 255 / mse)


def psnr(a, b):
    mse = np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2)
    return 99.0 if mse == 0 else 10 * math.log10(255 * 255 / mse)


def quant_tables(jpeg):
    """The DQT tables of a JPEG file, natural order, by table id; and the SOF0 sampling."""
    tables, sof, at = {}, None, 2
    while at < len(jpeg) - 1:
        if jpeg[at] != 0xff:
            raise ValueError(f'no marker at {at}')
        marker, length = jpeg[at + 1], struct.unpack_from('>H', jpeg, at + 2)[0]
        body = jpeg[at + 4:at + 2 + length]
        if marker == 0xdb:
            while body:
                precision, ident = body[0] >> 4, body[0] & 15
                assert precision == 0, 'a 16-bit quantiser table'
                natural = [0] * 64
                for i in range(64):
                    natural[ZIGZAG[i]] = body[1 + i]
                tables[ident] = natural
                body = body[65:]
        elif marker == 0xc0:
            sof = {'precision': body[0], 'height': struct.unpack_from('>H', body, 1)[0],
                   'width': struct.unpack_from('>H', body, 3)[0],
                   'components': [(body[6 + 3 * i], body[7 + 3 * i] >> 4, body[7 + 3 * i] & 15, body[8 + 3 * i])
                                  for i in range(body[5])]}
        elif marker == 0xda:
            break
        at += 2 + length
    return tables, sof


def scaled(std, quality):
    scale = 5000 // quality if quality < 50 else 200 - 2 * quality
    return [min(255, max(1, (v * scale + 50) // 100)) for v in std]


def decode_jpeg(jpeg):
    """The planes ffmpeg decodes from the file, as full-range planar YUV 4:2:0."""
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'frame.jpg'
        src.write_bytes(jpeg)
        out = subprocess.run(['ffmpeg', '-v', 'error', '-i', str(src), '-pix_fmt', 'yuvj420p', '-f', 'rawvideo', '-'],
                             capture_output=True, check=True).stdout
    if len(out) != FRAME_BYTES:
        raise ValueError(f'ffmpeg decoded {len(out)} bytes, not {FRAME_BYTES}')
    a = np.frombuffer(out, np.uint8)
    return (a[:W * H].reshape(H, W), a[W * H:W * H + W * H // 4].reshape(H // 2, W // 2),
            a[W * H + W * H // 4:].reshape(H // 2, W // 2))


def decode(payload):
    if len(payload) != SIZE:
        raise ValueError(f'venc-check result is {len(payload)} bytes, not {SIZE}.')
    r = unpack(payload, 0, RESULT)
    if r['magic'] != CHECK_MAGIC or r['stage'] not in (2, 3):
        raise ValueError('venc-check result has an unknown header.')
    files = bytes(r.pop('files'))
    if r['stage'] == 3 and r['jpeg_bytes']:
        files, preview = files[:-PREVIEW], files[-PREVIEW:]
        scale = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'g2d-check/host.py'))['scaled_bgra']
        expected = scale(*(p.astype(np.int32) for p in source_planes()[:3]))
        rows = np.frombuffer(preview, np.uint8).reshape(OH, OW + 2 * BORDER, 4)
        r['preview_errors'] = int(np.any(rows[:, BORDER:-BORDER] != expected, axis=2).sum())
        r['padding_errors'] = int((rows[:, :BORDER] != 0x5a).sum() + (rows[:, -BORDER:] != 0x5a).sum())
    # The runner records the decoded fields as JSON, which cannot hold bytes: the file travels as hexadecimal text.
    r['jpeg'] = bytes(r['jpeg'][:r['jpeg_bytes']]).hex() if r['jpeg_bytes'] <= SMOOTH_MAX else ''
    r['textured'] = (bytes(r['textured'][:r['textured_bytes']]).hex() if r['textured_bytes'] <= TEXTURED_MAX else '')
    for p in r['pictures'] + r['pictures720']:
        p['sha'] = bytes(p['sha']).hex()
    for e in r['grid']:
        e['sha'] = bytes(e['sha']).hex()
        e['file'] = files[e['file_offset'] - 1:e['file_offset'] - 1 + e['bytes']].hex() if e['file_offset'] and e['result'] == 1 else ''
    return r


def picture(r):
    """The picture judgement: PSNR per plane against the source and against the quantiser's prediction."""
    y, cb, cr, nv12 = source_planes()
    out = {'frame_regenerated': r['frame_sum'] == sum(nv12) & 0xffffffff and
           r['frame_xor'] == int(np.bitwise_xor.reduce(np.frombuffer(nv12, '<u4')))}
    jpeg = bytes.fromhex(r['jpeg'])
    tables, sof = quant_tables(jpeg)
    out['file'] = {'bytes': len(jpeg), 'soi': jpeg[:2] == b'\xff\xd8', 'eoi': jpeg[-2:] == b'\xff\xd9',
                   'sha256': hashlib.sha256(jpeg).hexdigest(), 'sof': sof,
                   'sha_matches_answer': hashlib.sha256(jpeg).digest() == bytes(r['done']['sha256'])}
    tq = [c[3] for c in sof['components']]
    out['quantiser'] = {'luma_is_annex_k_q75': tables.get(tq[0]) == scaled(STD_LUMA, 75),
                        'chroma_is_annex_k_q75': tables.get(tq[1]) == scaled(STD_CHROMA[:64], 75) and tq[1] == tq[2]}
    decoded = decode_jpeg(jpeg)
    luma, chroma = np.array(tables[tq[0]], float).reshape(8, 8), np.array(tables[tq[1]], float).reshape(8, 8)
    names = ('y', 'cb', 'cr')
    out['psnr_db'], out['predicted_db'] = {}, {}
    for name, got, want, table in zip(names, decoded, (y, cb, cr), (luma, chroma, chroma)):
        out['psnr_db'][name] = round(psnr(got, want), 3)
        out['predicted_db'][name] = round(predicted_psnr(want, table, 'luma' if name == 'y' else 'chroma'), 3)
    out['max_gap_db'] = round(max(abs(out['psnr_db'][n] - out['predicted_db'][n]) for n in names), 3)
    # The other reading of the same input bytes: planar 4:2:0, Cb at Y plus 307,200 and Cr at Y plus 384,000 (the addresses
    # the trace programs). When the part read the picture that way, these figures match the prediction and the NV12 ones do not.
    uv = np.frombuffer(nv12, np.uint8)[W * H:]
    planar = (uv[:W * H // 4].reshape(H // 2, W // 2), uv[W * H // 4:].reshape(H // 2, W // 2))
    out['planar_reading_psnr_db'] = {n: round(psnr(g, w), 3) for n, g, w in zip(('cb', 'cr'), decoded[1:], planar)}
    return out


def judge(r, pic):
    f = []
    info, enc = r['info'], r['info']['encode']
    if STATUS.get(r['status']) != 'encoded-and-closed':
        f.append(f"status {STATUS.get(r['status'], r['status'])}, open {r['open_result']}, encode {r['encode_result']}, "
                 f"close {r['close_result']}, fault step {r['fault_step']} value {r['fault_value']:#x}")
    if r.get('preview_errors') or r.get('padding_errors'):
        f.append(f"preview differs in {r['preview_errors']} pixels and {r['padding_errors']} padding bytes")
    if not r['jpeg']:
        return f + ['no JPEG in the result']
    if info['magic'] != INFO_MAGIC:
        f.append('no board record')
        return f
    if (r['open_result'], r['encode_result'], r['close_result']) != (1, 1, 1):
        f.append(f"results open {r['open_result']} encode {r['encode_result']} close {r['close_result']}")
    w = {name: (info['entry'][i], info['started'][i], info['closed'][i]) for i, name in enumerate(WORDS)}
    exp = {'pll_ve1': (0x41205600, 0xf9204d00, 0x01204d00), 'module': (0, 0x81000000, 0x01000000),
           'bgr': (0, 0x10001, 0)}
    for name, (entry, started, closed) in exp.items():
        if w[name] != (entry, started, closed):
            f.append(f'{name} entry/started/closed {tuple(hex(v) for v in w[name])}, predicted {tuple(hex(v) for v in (entry, started, closed))}')
    # DMA owns bit 0 (apps/os/dma-open.c). The encoder must preserve its
    # entry value through the key write, readback, operation and close.
    entry, started, closed = w['mclk_gates']
    cold = info['cold']
    opened = entry | 0x40302
    observed = (cold['mclk_written'], cold['mclk_readback'], cold['gates'][2], started, closed)
    if entry & ~1 != 4 or cold['entry_gates'][2] != entry or observed != (opened,) * len(observed):
        f.append(f"0x5e4 entry {entry:#x}/{cold['entry_gates'][2]:#x}, expected FEL with optional DMA, "
                 f"then {opened:#x} throughout, saw {tuple(map(hex, observed))}")
    if (info['version_high'] << 32 | info['version_low']) != VERSION:
        f.append(f"identity {info['version_high']:#x}{info['version_low']:08x}")
    if ROW.get(info['row_state']) != 'on':
        f.append(f"domain 3 row {ROW.get(info['row_state'], info['row_state'])}")
    if info['fault_step']:
        f.append(f"fault step {info['fault_step']} value {info['fault_value']:#x}")
    if not 3 <= info['cold']['lock_reads'] <= 100:
        f.append(f"PLL lock reads {info['cold']['lock_reads']}")
    if enc['irq_count'] != 1 or enc['stray'] or not enc['seen'] or enc['guard'] or enc['scan'] != 1 or any(enc['iommu_fault']):
        f.append(f"completion: irq {enc['irq_count']} stray {enc['stray']} seen {enc['seen']} guard {enc['guard']} "
                 f"iommu scan {enc['scan']} fault words {enc['iommu_fault']}")
    if enc['gic'][0] & INTID_80 or enc['gic'][1] & INTID_80 or enc['gic'][2] & INTID_80:
        f.append(f"INTID 80 enabled, pending or active after the encode: {enc['gic']}")
    if enc['writes'] != EXPECTED_WRITES:
        f.append(f"{enc['writes']} encoder writes, predicted {EXPECTED_WRITES}")
    if enc['writes'] and enc['log'][2 * (EXPECTED_WRITES - 2):2 * (EXPECTED_WRITES - 2) + 2] != [0xb18, 0x10008]:
        f.append('the trigger is not write 158')
    if enc['status'] & 15 != 1 or enc['jpeg_bytes'] != r['done']['output_bytes']:
        f.append(f"status {enc['status']:#x}, bytes {enc['jpeg_bytes']} vs answer {r['done']['output_bytes']}")
    if r['done']['magic'] != DONE_MAGIC:
        f.append('no answer')
    if not pic['frame_regenerated']:
        f.append('the generated frame differs from the host formulas')
    file = pic['file']
    if not (file['soi'] and file['eoi'] and file['sha_matches_answer']):
        f.append(f'the file is not a complete JPEG with the answer\'s hash: {file}')
    sof = file['sof']
    if not sof or (sof['width'], sof['height']) != (W, H) or [c[1:3] for c in sof['components']] != [(2, 2), (1, 1), (1, 1)]:
        f.append(f'the file is not 640 by 480 with 4:2:0 sampling: {sof}')
    if not all(pic['quantiser'].values()):
        f.append(f"the quantiser tables are not the standard ones scaled for quality 75: {pic['quantiser']}")
    if pic['max_gap_db'] > PSNR_TOLERANCE_DB:
        f.append(f"PSNR {pic['psnr_db']} differs from the quantiser's prediction {pic['predicted_db']} by {pic['max_gap_db']} dB; "
                 f"against the planar reading of the chroma bytes: {pic['planar_reading_psnr_db']}")
    clock = r['clock']
    cpu_l, cpu_b = clock[0] & 0xffff, clock[0] >> 16 & 0xffff
    if not r['clock_ready'] or (cpu_l, cpu_b) != TOP_POINTS[:2]:
        f.append(f"CPU points {cpu_l}/{cpu_b} MHz, ready {r['clock_ready']}")
    return f


def textured_picture(r):
    """The textured picture's PSNR against its source and against the standard quantiser's prediction, and the level report."""
    jpeg = bytes.fromhex(r['textured'])
    tables, sof = quant_tables(jpeg)
    tq = [c[3] for c in sof['components']]
    planes = textured_planes()
    decoded = decode_jpeg(jpeg)
    out = {'bytes': len(jpeg), 'psnr_db': {}, 'predicted_db': {}, 'levels': {}}
    for name, got, want, t in zip(('y', 'cb', 'cr'), decoded, planes, tq):
        table = np.array(tables[t], float).reshape(8, 8)
        out['psnr_db'][name] = round(psnr(got, want), 3)
        out['predicted_db'][name] = round(predicted_psnr(want, table, 'luma' if name == 'y' else 'chroma'), 3)
        out['levels'][name] = level_report(want, got, table)
        out.setdefault('dc_rounding', {})[name] = dc_threshold(want, got, table)
        # The control: the same recovery applied to the standard pipeline's own output, which has the pixel rounding
        # that the recovery cannot undo but no device rule. A device rule shows as the excess over it.
        out.setdefault('control', {})[name] = level_report(want, predicted_pixels(want, table), table)
    return out


def grid_source(w, h, stride, fmt):
    """apps/venc-check/main.c fill_picture: the planes of a picture, luma (rows h, columns to the stride, the last column repeated) and
    the two chroma planes (cw = (w + 1) / 2 columns repeated to stride / 2)."""
    y, x = np.mgrid[0:h, 0:stride].astype(np.int64)
    xs = np.minimum(x, w - 1)
    luma = ((24 + (xs >> 3) + (y >> 4) + 32 * (((xs >> 5) ^ (y >> 5)) & 1) + (((xs * xs + y * y) >> 12) & 15)) & 255).astype(np.uint8)
    ch, pitch, cw = (h + 1) // 2, stride // 2, (w + 1) // 2
    cy, cx = np.mgrid[0:ch, 0:pitch].astype(np.int64)
    sx = np.minimum(cx, cw - 1)
    cb = ((64 + (sx >> 1)) & 255).astype(np.uint8)
    cr = ((96 + (cy >> 1) + 32 * (((sx >> 4) ^ (cy >> 4)) & 1)) & 255).astype(np.uint8)
    return luma, cb, cr


def grid_entry(e):
    """One grid picture's judgement: the file's frame header and tables, and PSNR per plane over the blocks that lie wholly inside
    the picture (the part reads what follows the last rows into a partial block, so those blocks are not predictable), against the
    prediction for the same blocks."""
    w, h, stride, q = e['width'], e['height'], e['stride'], e['quality']
    jpeg = bytes.fromhex(e['file'])
    tables, sof = quant_tables(jpeg)
    out = {'picture': f"{w}x{h} stride {stride} format {e['format']} q{q}", 'bytes': len(jpeg),
           'soi_eoi': jpeg[:2] == b'\xff\xd8' and jpeg[-2:] == b'\xff\xd9',
           'size_ok': bool(sof) and (sof['width'], sof['height']) == (w, h) and [c[1:3] for c in sof['components']] == [(2, 2), (1, 1), (1, 1)]}
    tq = [c[3] for c in sof['components']]
    out['tables_ok'] = tables.get(tq[0]) == scaled(STD_LUMA, q) and tables.get(tq[1]) == scaled(STD_CHROMA[:64], q)
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'f.jpg'
        src.write_bytes(jpeg)
        raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', str(src), '-pix_fmt', 'yuvj420p', '-f', 'rawvideo', '-'],
                             capture_output=True, check=True).stdout
    cw, ch = (w + 1) // 2, (h + 1) // 2
    a = np.frombuffer(raw, np.uint8)
    assert len(a) == w * h + 2 * cw * ch, (len(a), w, h)
    decoded = (a[:w * h].reshape(h, w), a[w * h:w * h + cw * ch].reshape(ch, cw), a[w * h + cw * ch:].reshape(ch, cw))
    source = grid_source(w, h, stride, e['format'])
    luma_t, chroma_t = (np.array(tables[t], float).reshape(8, 8) for t in (tq[0], tq[1]))
    out['psnr_db'], out['predicted_db'], out['gap_db'] = {}, {}, {}
    for name, got, want, t, vis_w in (('y', decoded[0], source[0], luma_t, w), ('cb', decoded[1], source[1], chroma_t, cw),
                                       ('cr', decoded[2], source[2], chroma_t, cw)):
        rows = got.shape[0] // 8 * 8
        cols = want.shape[1] // 8 * 8
        pred = predicted_pixels(want[:rows, :cols], t, 'luma' if name == 'y' else 'chroma')[:, :vis_w]
        mine = got[:rows, :vis_w]
        out['psnr_db'][name] = round(psnr(mine, want[:rows, :vis_w]), 3)
        out['predicted_db'][name] = round(psnr(pred, want[:rows, :vis_w]), 3)
        out['gap_db'][name] = round(out['psnr_db'][name] - out['predicted_db'][name], 3)
    return out


def grid_failures(r):
    f, entries = [], []
    if r['grid_count'] != GRID:
        f.append(f"grid {r['grid_count']} of {GRID} pictures")
    for e in r['grid'][:r['grid_count']]:
        if e['result'] != 1 or not e['file']:
            f.append(f"grid picture {e['width']}x{e['height']} format {e['format']} q{e['quality']}: result {e['result']}")
            continue
        g = grid_entry(e)
        entries.append(g)
        if not (g['soi_eoi'] and g['size_ok'] and g['tables_ok']):
            f.append(f"grid {g['picture']}: file {g['soi_eoi']} size {g['size_ok']} tables {g['tables_ok']}")
        low = [n for n in g['psnr_db'] if g['psnr_db'][n] < min(g['predicted_db'][n] - GRID_TOLERANCE_DB, VISUALLY_LOSSLESS_DB)]
        if low:
            f.append(f"grid {g['picture']}: PSNR {g['psnr_db']} of {low} is more than {GRID_TOLERANCE_DB} dB under the prediction "
                     f"{g['predicted_db']} and under {VISUALLY_LOSSLESS_DB} dB")
    return f, entries


def stream_report(r, key='pictures'):
    p = r[key]
    done = [x['done_ticks'] for x in p]
    span = (done[-1] - done[0]) / (TICKS_PER_US * 1e6)
    latency = sorted((x['done_ticks'] - x['submit_ticks']) / TICKS_PER_US for x in p)
    encode = [(x['irq_ticks'] - x['trigger_ticks']) / TICKS_PER_US for x in p]
    busy = sorted(x['busy_ticks'] / TICKS_PER_US for x in p)
    gaps = [(p[i + 1]['trigger_ticks'] - p[i]['irq_ticks']) / TICKS_PER_US for i in range(len(p) - 1)]
    pct = lambda v, q: round(v[min(len(v) - 1, int(math.ceil(q * len(v))) - 1)], 1)
    return {'pictures': len(p), 'frames_per_second': round((len(p) - 1) / span, 1) if span else 0,
            'latency_us': {'median': pct(latency, .5), 'p99': pct(latency, .99), 'max': round(latency[-1], 1)},
            'encode_us_mean': round(sum(encode) / len(encode), 1),
            'owner_cpu_us': {'median': pct(busy, .5), 'p99': pct(busy, .99), 'first': round(p[0]['busy_ticks'] / TICKS_PER_US, 1)},
            'device_idle_gap_us_mean': round(sum(gaps) / len(gaps), 1), 'device_idle_gap_us_max': round(max(gaps), 1)}


def stream_failures(r):
    f, p = [], r['pictures']
    if r['stream_submitted'] != STREAM or r['stream_reaped'] != STREAM:
        f.append(f"stream submitted {r['stream_submitted']} reaped {r['stream_reaped']} of {STREAM}")
        return f
    bad = [i for i, x in enumerate(p) if x['result'] != 1]
    if bad:
        f.append(f'pictures refused or failed: {bad[:8]}')
    different = [i for i, x in enumerate(p) if x['result'] == 1 and not x['same']]
    if different:
        f.append(f'pictures that differ from the first of their kind (the full sequence\'s, for the smooth ones): {different[:8]}')
    return f


def failures(decoded):
    """The runner's hook (docs/board-runner.md): the departures from the prediction, as a list of strings."""
    if not decoded['jpeg']:
        return judge(decoded, None)
    pic = picture(decoded)
    decoded['stream'] = stream_report(decoded)
    decoded['stream720'] = stream_report(decoded, 'pictures720') if decoded['stream720_reaped'] == STREAM720 else None
    grid_f, decoded['grid_report'] = grid_failures(decoded)
    decoded['textured_picture'] = textured_picture(decoded) if decoded['textured'] else None
    decoded['picture'] = {k: pic[k] for k in ('psnr_db', 'predicted_db', 'max_gap_db', 'planar_reading_psnr_db', 'quantiser')}
    decoded['report'] = report(decoded, pic)
    return judge(decoded, pic) + stream_failures(decoded) + grid_f


def report(r, pic):
    enc, done = r['info']['encode'], r['done']
    us = lambda t: t / TICKS_PER_US
    return {'jpeg_bytes': done['output_bytes'], 'psnr_db': pic['psnr_db'], 'predicted_db': pic['predicted_db'],
            'max_gap_db': pic['max_gap_db'], 'planar_reading_psnr_db': pic['planar_reading_psnr_db'],
            'trigger_to_irq_us': round(us(enc['irq_ticks'] - enc['trigger_ticks']), 2),
            'irq_to_acknowledged_us': round(us(enc['finish_ticks'] - enc['irq_ticks']), 2),
            'request_to_trigger_us': round(us(enc['trigger_ticks'] - enc['begin_ticks']), 1),
            'trigger_to_written_us': round(us(done['done_ticks'] - done['trigger_ticks']), 1),
            'owner_cpu_us': round(us(done['busy_ticks']), 1), 'call_us': round(us(r['call_ticks']), 1),
            'generate_us': round(us(r['generate_ticks']), 1),
            'pll_lock_reads': r['info']['cold']['lock_reads'],
            'cpu_points_mhz': [r['clock'][0] & 0xffff, r['clock'][0] >> 16 & 0xffff]}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('result', type=Path, help='output.bin of the run')
    ap.add_argument('--jpeg-out', type=Path, help='write the encoded file here')
    args = ap.parse_args()
    r = decode(args.result.read_bytes())
    if args.jpeg_out:
        args.jpeg_out.write_bytes(bytes.fromhex(r['jpeg']))
    pic = picture(r) if r['jpeg'] else None
    grid_f, grid = grid_failures(r) if r['jpeg'] else ([], [])
    problems = judge(r, pic) + stream_failures(r) + grid_f
    print(json.dumps({'report': report(r, pic) if r['jpeg'] else None,
                      'stream': stream_report(r) if r['stream_reaped'] == STREAM else None,
                      'stream720': stream_report(r, 'pictures720') if r['stream720_reaped'] == STREAM720 else None,
                      'grid': grid, 'textured': textured_picture(r) if r['textured'] else None, 'failures': problems}, indent=1))
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
