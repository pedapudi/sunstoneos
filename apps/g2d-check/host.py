#!/usr/bin/env python3
"""Host side of g2d-check: the decoder of its result and the reference of its two copies.

tools/board.py loads this module with --decoder or --decode-application. decode() reads the result that ss_finish
returns (struct g2d_check_result in apps/g2d-check/main.c, which embeds struct ss_g2d_info, struct ss_g2d_closed and
two struct ss_g2d_done from include/sunstone_g2d.h), names every recorded word, and compares the board's CRC-32 values
of both surfaces with expected(), which rebuilds them from the recorded seed as main.c does: the source and the output
background, then operation 1 (ARGB8888 to BGRA8888) and operation 2 (ARGB8888 unconverted) in order. The check takes
no input beyond the seed compiled into main.c for the default copy test.

For the planar check, set TMPDIR to a private scratch directory and run
`printf YU12 > "$TMPDIR/yu12"`.
Use the returning g2d-check image with --input yu12="$TMPDIR/yu12" and
--decoder apps/g2d-check/host.py. Only the file's presence matters.
The coordinator checks the image and inputs with board.py check before
queueing a RAM run. Require stage 11, passed true and a clean board return.
The first job writes 128 by 128 ARGB8888 pixels. The second job scales
a different colour to 64 by 64. Each job must produce one interrupt
and leave the destination border and padding untouched. The final source
checksum must match the initial value.
The reference is docs/g2d-os.md#camera-frame-conversion. The fixture checks
two flat colours and the written bounds, leaving filter phase untested.

Converting ARGB8888 to BGRA8888 reverses the bytes of each 32-bit word: both names list channels from the most
significant byte. A copied pixel whose source alpha byte is 0 is written as 0x00000000. Board run
1794723622887180087-445859c1 (port 3-1) measured that: its output CRC-32 was 0x50879a4a, which only the model with
that rule gives, and all pixels with any other alpha were copied exactly. The native copy, like the vendor's
g2d_bsp_bitblt, enables pipe 0's fill colour (blender 0x00 bit 0, set by every bld_in_set call, g2d_bld.c 97) over a
fill colour of 0 (blender 0x10, zeroed memory in both), with straight alpha throughout (layer premultiply 0, blender
premultiply 0, output premul_en 0). The vendor's copy therefore programs the same alpha path.

The decoder also reports whether the board's output CRC-32 equals one of three alternatives:
- both copies unconverted, which identifies a conversion that did not happen;
- every copied pixel's alpha byte 0xff, which identifies a copy that forces alpha;
- transparent pixels copied exactly, which identifies a copy that does not apply the rule.

Each operation also samples the output at the first source pixel whose alpha is 0 and the first whose alpha is 0xff,
so the samples alone show whether the rule held.
"""
import struct
import zlib

PLATFORM = ('pll_ref', 'peri0', 'peri0_gates', 'peri0_status', 'g2d_clk', 'g2d_bgr', 'de_sys_bgr', 'ahb_gates',
            'mbus_gates', 'rccu_pck', 'pck1_policy', 'pck1_status', 'pck1_delay', 'iommu0', 'iommu1', 'rtc_osc',
            'de_clk', 'de_bgr', 'di_clk', 'di_bgr', 'gicd_enable', 'gicd_pending', 'gicd_active')
LOCAL = ('sclk_gate', 'hclk_gate', 'ahb_reset', 'sclk_div', 'version', 'mclk_gate', 'rcq_irq', 'rcq_status',
         'rcq_ctrl', 'mixer_ctrl', 'mixer_irq')
TRANSITION = ('policy_before', 'status_before', 'policy_written', 'first_word', 'pending_word', 'reached_word',
              'all_and', 'all_or', 'reads', 'spin_reads', 'commands', 'command_at', 'first_at', 'pending_at', 'reached_at')
HEAD = struct.Struct('<8I')
INFO = struct.Struct(f'<4I{len(PLATFORM)}I{len(PLATFORM)}I{len(LOCAL)}I4x3Q2Q2I2Q11I4x4Q')
CLOSED = struct.Struct('<6IQ')
PLAN = struct.Struct('<8I')
OP = struct.Struct('<18I')
DONE = struct.Struct('<9I8I2I10I5I6I7Q8I')
OPS = 2
SIZE = HEAD.size + INFO.size + CLOSED.size + PLAN.size + OPS * (OP.size + DONE.size)
CHECK_MAGIC, INFO_MAGIC, DONE_MAGIC = 0x4b433247, 0x54443247, 0x44443247
EARLIER_INFO_MAGIC = 0x49443247  # "G2DI": the record of images before the transition record
STATUS = {1: 'done', 2: 'refused', 3: 'close failed', 4: 'run failed', 5: 'no surface'}
FAULT = ('bank_status0', 'bank_status1', 'l1_status0', 'l1_status1', 'l2_status0', 'l2_status1',
         'micro_status', 'micro_low', 'micro_high', 'micro_data')
BANK = ('enable', 'int_status', 'l1_status', 'l2_status')
TICKS_PER_US = 24  # the system counter runs from the 24 MHz oscillator
INTID_BIT = 1 << (83 % 32)


def words(names, values):
    return {name: f'0x{value:08x}' for name, value in zip(names, values)}


def xorshift(x):
    x ^= (x << 13) & 0xffffffff
    x ^= x >> 17
    x ^= (x << 5) & 0xffffffff
    return x


def plan(seed):
    """The geometry and both operations main.c draws from the seed, and the sequence state after them."""
    x, v = seed, []
    for _ in range(2 + 6 * OPS):
        x = xorshift(x)
        v.append(x)
    width, height = 320 + v[0] % 321, 180 + v[1] % 181
    ops = []
    for k in range(OPS):
        w, h = 1 + v[2 + 6 * k] % width, 1 + v[3 + 6 * k] % height
        ops.append({'w': w, 'h': h, 'sx': v[4 + 6 * k] % (width - w + 1), 'sy': v[5 + 6 * k] % (height - h + 1),
                    'dx': v[6 + 6 * k] % (width - w + 1), 'dy': v[7 + 6 * k] % (height - h + 1),
                    'format': 0, 'output_format': 3 if k == 0 else 0})
    return {'width': width, 'height': height, 'stride': width * 4 + 64, 'ops': ops}, x


def surfaces(seed):
    """The source and the output background: the seed's sequence after the plan, one word per 4 bytes, padding
    included, source first."""
    p, x = plan(seed)
    n = p['stride'] * p['height']
    out = []
    for _ in range(2):
        buf = bytearray(n)
        for i in range(0, n, 4):
            x = xorshift(x)
            struct.pack_into('<I', buf, i, x)
        out.append(buf)
    return p, bytes(out[0]), out[1]


def convert(word, source_format, output_format, converted=True, opaque=False, exact=False):
    """One pixel from the source format to the output format. Only ARGB8888 (0) to ARGB8888 or BGRA8888 (3) is
    modeled. A source pixel with alpha 0 becomes 0x00000000 unless exact is set (run 445859c1); with converted False
    the word is copied as it is, and with opaque the output's alpha byte is 0xff."""
    assert source_format == 0 and output_format in (0, 3)
    if not word >> 24 and not exact and not opaque:
        return 0
    if output_format == 0 or not converted:
        return word | (0xff000000 if opaque else 0)
    return int.from_bytes(word.to_bytes(4, 'little'), 'big') | (0xff if opaque else 0)


def expected(seed, converted=True, count=OPS, opaque=False, exact=False):
    """The plan, the source bytes, and the output bytes after the first count operations."""
    p, source, out = surfaces(seed)
    s = p['stride']
    for op in p['ops'][:count]:
        for y in range(op['h']):
            row = struct.unpack_from(f'<{op["w"]}I', source, (op['sy'] + y) * s + op['sx'] * 4)
            struct.pack_into(f'<{op["w"]}I', out, (op['dy'] + y) * s + op['dx'] * 4,
                             *(convert(w, op['format'], op['output_format'], converted, opaque, exact) for w in row))
    return p, source, bytes(out)


def alpha_index(source, stride, op, alpha):
    """The row-order index within op's source rectangle of the first pixel whose alpha byte is alpha, as main.c's
    find_alpha; None when there is none."""
    for i in range(op['w'] * op['h']):
        if struct.unpack_from('<I', source, (op['sy'] + i // op['w']) * stride + (op['sx'] + i % op['w']) * 4)[0] >> 24 == alpha:
            return i
    return None


JPEG_MAGIC = 0x314a3247
JPEG_HEADER = struct.Struct('<4I6i4I2Q6I32x3Q')
JPEG_FIXED = JPEG_HEADER.size + DONE.size
Y_SIZE = 1920 * 1080
YU12_SIZE = Y_SIZE * 3 // 2
Y_PITCH, UV_PITCH = 1984, 2048
NV12_SIZE = 1080 * Y_PITCH + 540 * UV_PITCH
RGB_PITCH = 480 * 4 + 64
RGB_SIZE = RGB_PITCH * 272


def jpeg_reference(jpeg):
    """Decode the original 4:2:2 samples without range conversion or a chroma resampler."""
    import subprocess
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-threads', '1', '-f', 'mjpeg', '-i', 'pipe:0',
                          '-frames:v', '1', '-f', 'rawvideo', 'pipe:1'],
                         input=jpeg, stdout=subprocess.PIPE, timeout=10, check=True).stdout
    if len(raw) != 2 * Y_SIZE:
        raise ValueError('expected a 1920 by 1080 horizontal 4:2:2 JPEG')
    return raw


def scaled_bgra(y, u, v):
    """g2d_scal.c lan2coefftab32_full. Y step 4 uses bank 14 at phase 0.
    Chroma step 2 starts at -1/4, hence sample -1 at phase 24. Vertical
    chroma uses linear interpolation (16 and 48 at phase 24), horizontal
    chroma uses bank 9. Round each pass, vertical first. These phases
    have nonnegative taps summing to 64, so neither pass can overflow.
    """
    import numpy as np

    def filt(a, step, origin, taps):
        at = np.arange(len(a) // step) * step + origin
        return (sum(k * a[np.clip(at + i, 0, len(a) - 1)] for i, k in enumerate(taps)) + 32) >> 6

    def chroma(a):
        rows = filt(a, 2, -1, (16, 48))
        return filt(rows.T, 2, -2, (1, 22, 34, 7)).T - 128

    kernel = (17, 30, 17)
    y = filt(filt(y, 4, -1, kernel).T, 4, -1, kernel).T
    cb, cr = chroma(u), chroma(v)
    # Quantize the full-range BT.601 matrix at 10 fractional bits.
    b = y + ((round(1.772 * 1024) * cb + 512) >> 10)
    g = y + ((round(-.344136 * 1024) * cb + round(-.714136 * 1024) * cr + 512) >> 10)
    r = y + ((round(1.402 * 1024) * cr + 512) >> 10)
    return np.stack((b, g, r, np.full_like(y, 255)), axis=2).clip(0, 255).astype(np.uint8)


# Size, JPEG CRC, guarded YU12 CRC and bordered RGB CRC of the two
# single-frame captures. checks/g2d-check-host.py verifies the archives.
REPLAY_FRAMES = (
    (150702, 0x9e121a5e, 0x19eb3132, 0xfcf96194),  # 1797920440697655134-ae2e65e2
    (133587, 0x61aaca9c, 0x2d0e0907, 0x17a6d187),  # 1797920665544171161-e695ac3f
)
REPLAY_HEAD = struct.Struct('<IIQQQQIi4I')
REPLAY_TAIL = struct.Struct('<QII')
SESSION = 30


def replay_sequence(payload):
    """Two decoder sessions on the same G2D mappings. Only completed frames carry CRCs."""
    count = 2 * SESSION
    stride = JPEG_FIXED + REPLAY_TAIL.size
    if len(payload) != REPLAY_HEAD.size + count * stride:
        raise ValueError('invalid replay sequence extent')
    (_, completed, start, end, sent, returned, truncated_bytes, status, step, value, yu12, rgb) = REPLAY_HEAD.unpack_from(payload)
    result = dict(stage=13, passed=False, completed=completed)
    previous = start
    durations = []
    for i in range(count):
        at = REPLAY_HEAD.size + i * stride
        raw = memoryview(payload)[at:at + JPEG_FIXED]
        row = frame_completion(raw, i)
        header = JPEG_HEADER.unpack_from(raw)
        _, size, jpeg_crc, planar_crc = header[:4]
        converted, rgb_crc, reserved = REPLAY_TAIL.unpack_from(payload, at + JPEG_FIXED)
        checksums = size, jpeg_crc, planar_crc, rgb_crc
        began = header[14]
        done = DONE.unpack_from(raw, JPEG_HEADER.size)[43]
        if i == 1:
            # VD_STEP_DECODE_INPUT, detail 1 is the parser refusal in apps/os/video_decode.c.
            result['truncated'] = dict(bytes=truncated_bytes, status=status, fault=[step, value],
                                       unchanged=(yu12, rgb) == REPLAY_FRAMES[0][2:], us=(returned - sent) / 24)
            if not (truncated_bytes == REPLAY_FRAMES[1][0] - 1 and (status, step, value) == (-1, 11, 1)
                    and result['truncated']['unchanged'] and previous <= sent < returned <= began
                    and returned - sent <= 250000 * 24):
                result.update(failed_frame=2, record=row)
                return result
        if not (row['completion'] and not reserved and previous <= began < done <= converted <= end
                and checksums == REPLAY_FRAMES[i % 2]):
            result.update(failed_frame=i + 1, record=row, checksums=checksums)
            return result
        mapped = row['done']['source_iova'], row['done']['output_iova']
        if not i:
            result['iova'] = mapped
        src, dst = (int(addr, 16) for addr in mapped)
        if (not src or not dst or mapped != result['iova'] or
                (src < dst + RGB_SIZE and dst < src + YU12_SIZE)):
            result.update(failed_frame=i + 1, invalid_iova=mapped)
            return result
        previous = converted
        durations.append(converted - began)
    elapsed = end - start
    result.update(passed=completed == count and start > 0, elapsed_us=elapsed / 24,
                  fps_including_checks=count * 24000000 / elapsed,
                  mean_pipeline_us=sum(durations) / (24 * count), max_pipeline_us=max(durations) / 24,
                  over_30fps_period=sum(t > 24000000 // 30 for t in durations))
    return result


def frame_completion(payload, index=None):
    if len(payload) < JPEG_FIXED:
        raise ValueError('short replay diagnostic')
    (_, size, _, _, opened, decoded, closed, go, run, gc, fault, value, step, word,
     start, returned, magic, n, w, h, pixels, status, trigger, irq, published) = JPEG_HEADER.unpack_from(payload)
    done = done_record(payload, JPEG_HEADER.size)
    single = index is None
    i = 0 if single else index
    boundaries = (single or i % SESSION == 0, single or (i + 1) % SESSION == 0,
                  i == 0, single or i + 1 == 2 * SESSION)
    submit, launch, finish_irq, end = DONE.unpack_from(payload, JPEG_HEADER.size)[40:44]
    completion = (
        (go, gc) == boundaries[2:] and run == 1 and not step and 0 < submit <= launch < finish_irq <= end
        and done is not None and done['irq_count'] == i + 1 and done['iommu_scan'] == 1 and done['iommu_attached'] == (i == 0)
        and int(done['rcq_status'], 16) & 1 == 1 and int(done['status_after'], 16) & 1 == 0
        and not done['stray_interrupts'] and not done['stray_finishes'])
    result = dict(passed=False, g2d=[go, run, gc], g2d_fault=[step, word], done=done)
    if single and payload[:4] == b'G2N1':
        result.update(stage=14, completion=completion, strides=[Y_PITCH, UV_PITCH])
        return result
    result.update(stage=12 if single else 13, jpeg_bytes=size, decoder=[opened, decoded, closed],
                  decoder_fault=[fault, value], picture=[w, h, pixels], status=status)
    result['completion'] = (
        completion and (opened, closed) == boundaries[:2] and decoded == 1 and not fault
        and (magic, n, w, h, pixels) == (0x454e4456, 80, 1920, 1080, YU12_SIZE)
        and status & 0x18000f == 1 and 0 < start <= trigger < irq <= published <= returned <= submit)
    result['us'] = dict(decode=(returned - start) / 24, trigger_to_irq=(irq - trigger) / 24,
                        irq_to_publication=(published - irq) / 24, handoff_with_crc=(submit - returned) / 24,
                        convert=(end - submit) / 24, total=(end - start) / 24)
    if not single:
        result['us']['handoff'] = result['us'].pop('handoff_with_crc')
    return result


def frame_run(payload):
    import hashlib
    import numpy as np
    result = frame_completion(payload)
    if len(payload) == JPEG_FIXED:
        return result
    _, size, jpeg_crc, planes_crc = JPEG_HEADER.unpack_from(payload)[:4]
    nv12 = result['stage'] == 14
    plane_bytes = NV12_SIZE if nv12 else YU12_SIZE
    end = 512 + plane_bytes
    if len(payload) != end + 64 + RGB_SIZE + (0 if nv12 else size) or not 0 < size <= 2 * Y_SIZE:
        raise ValueError('wrong replay extent')
    planes = memoryview(payload)[512:end]
    result['unchanged'] = zlib.crc32(planes) == planes_crc
    rgb = np.frombuffer(payload, np.uint8, RGB_SIZE, end + 64).reshape(272, RGB_PITCH)
    guards = payload[448:512] + payload[end:end + 64]
    result['guards'] = (guards == b'\xa5' * 128 and bool((rgb[[0, -1]] == 0x5a).all())
                        and bool((rgb[:, :32] == 0x5a).all()) and bool((rgb[:, -32:] == 0x5a).all()))
    actual = rgb[1:-1, 32:-32].reshape(270, 480, 4)
    raw = np.frombuffer(planes, np.uint8)
    if nv12:
        if size != NV12_SIZE:
            raise ValueError('wrong NV12 input size')
        result['nv12_sha256'] = hashlib.sha256(planes).hexdigest()
        y = raw[:1080 * Y_PITCH].reshape(1080, Y_PITCH)[:, :1920].astype(np.int32)
        pairs = raw[1080 * Y_PITCH:].reshape(540, UV_PITCH)[:, :1920]
        uv = pairs.reshape(540, 960, 2).transpose(2, 0, 1).astype(np.int32)
    else:
        y = raw[:Y_SIZE].reshape(1080, 1920).astype(np.int32)
        uv = raw[Y_SIZE:].reshape(2, 540, 960).astype(np.int32)
    expected = scaled_bgra(y, *uv)
    mismatch = np.any(actual != expected, axis=2)
    result['wrong_pixels'] = int(mismatch.sum())
    result['bgra_crc'] = [f'{zlib.crc32(a.tobytes()):08x}' for a in (actual, expected)]
    if mismatch.any():
        i, j = map(int, np.argwhere(mismatch)[0])
        result['first_difference'] = dict(x=j, y=i, board=actual[i, j].tolist(), expected=expected[i, j].tolist())
    result['passed'] = result['completion'] and result['guards'] and result['unchanged'] and not result['wrong_pixels']
    if nv12:
        return result
    jpeg = payload[-size:]
    result['jpeg_sha256'] = hashlib.sha256(jpeg).hexdigest()
    result['unchanged'] &= zlib.crc32(jpeg) == jpeg_crc
    reference = np.frombuffer(jpeg_reference(jpeg), np.uint8).astype(np.int32)
    pairs = reference[Y_SIZE:].reshape(2, 540, 2, 960)
    # The vendor specifies 4:2:0 output but no vertical kernel. Check the
    # adjacent-row envelope and report error against the rounded mean.
    residual = np.maximum(0, np.maximum(uv - pairs.max(2), pairs.min(2) - uv))
    errors = [abs(y - reference[:Y_SIZE].reshape(y.shape)), *abs(uv - (pairs.sum(2) + 1) // 2)]
    result['max_error'] = [int(a.max()) for a in errors]
    result['mean_error'] = [float(a.mean()) for a in errors]
    result['max_outside_pair'] = [int(a.max()) for a in residual]
    result['passed'] &= result['unchanged'] and max(result['max_error'][0], *result['max_outside_pair']) <= 2
    return result


def decode(payload):
    """Decode a blit or conversion result. Reject an invalid layout."""
    if payload[:4] == b'G2J3':
        return replay_sequence(payload)
    if payload[:4] in (struct.pack('<I', JPEG_MAGIC), b'G2N1'):
        return frame_run(payload)
    if len(payload) != SIZE:
        raise ValueError(f'g2d-check result is {len(payload)} bytes, not {SIZE}.')
    magic, stage, status, open_result, close_result, fault_step, fault_value, reserved = HEAD.unpack_from(payload)
    if magic != CHECK_MAGIC or reserved:
        raise ValueError('g2d-check result has a wrong magic or a nonzero reserved word.')
    v = INFO.unpack_from(payload, HEAD.size)
    p = len(PLATFORM)
    info_magic, info_bytes, domain_entry, module_hz = v[:4]
    entry, after = v[4:4 + p], v[4 + p:4 + 2 * p]
    local = v[4 + 2 * p:4 + 2 * p + len(LOCAL)]
    rest = v[4 + 2 * p + len(LOCAL):]
    requested, domain_on, opened, row_request_us, row_on_us, bit8, settled_supply, verify_at_us, verified_seen_us = rest[:9]
    transition = dict(zip(TRANSITION, rest[9:9 + len(TRANSITION)]))
    c = CLOSED.unpack_from(payload, HEAD.size + INFO.size)
    signed = lambda x: x - (1 << 32) if x & 0x80000000 else x
    record = {
        'stage': stage, 'status': STATUS.get(status, status),
        'open_result': signed(open_result), 'close_result': signed(close_result),
        'fault_step': fault_step, 'fault_value': f'0x{fault_value:08x}',
    }
    if stage == 11:
        record['passed'] = False
    if info_magic == EARLIER_INFO_MAGIC:
        raise ValueError('ss_g2d_info is the earlier layout (magic G2DI, domain-1 status samples); '
                         'decode it with the host.py of the image that produced it.')
    if info_magic != INFO_MAGIC:
        # A refusal before the owner took the request leaves no open record.
        record['info'] = None
        return record
    if info_bytes != INFO.size:
        raise ValueError(f'ss_g2d_info is {info_bytes} bytes, not {INFO.size}.')
    peri = entry[PLATFORM.index('peri0')]
    version = local[LOCAL.index('version')]
    record['info'] = {
        'domain_entry': domain_entry, 'module_hz': module_hz,
        'entry': words(PLATFORM, entry), 'after': words(PLATFORM, after), 'local': words(LOCAL, local),
        'peri0_2x_mhz': 24 * (((peri >> 8) & 255) + 1) // ((peri >> 20 & 7) + 1) if peri >> 31 else 0,
        'intid83_entry': {'enabled': bool(entry[PLATFORM.index('gicd_enable')] & INTID_BIT),
                          'pending': bool(entry[PLATFORM.index('gicd_pending')] & INTID_BIT),
                          'active': bool(entry[PLATFORM.index('gicd_active')] & INTID_BIT)},
        'version': {'ip_version': f'0x{version >> 16:04x}', 'low_fields': f'0x{version & 0xffff:04x}'},
        'open_us': (opened - requested) / TICKS_PER_US if opened else None,
        'domain_on_us': (domain_on - requested) / TICKS_PER_US if domain_on else None,
        'owner_clock_us': {'row_request': row_request_us, 'pck_command': transition['command_at'], 'row_on': row_on_us,
                           'adopted': transition['commands'] == 0 if row_on_us else None},
        'pck_bit8': {'entry_policy': bit8 & 1, 'entry_status': bit8 >> 1 & 1,
                     'after_policy': bit8 >> 8 & 1, 'after_status': bit8 >> 9 & 1},
        'transition': {k: f'0x{v:08x}' if k.endswith(('_before', '_written', '_word', '_and', '_or')) else v
                       for k, v in transition.items()},
        'supply': {'verify_at_us': verify_at_us, 'verified_seen_us': verified_seen_us,
                   'settled_supply': settled_supply,
                   'seen_after_request_us': verified_seen_us - row_request_us if verified_seen_us and row_request_us else None},
    }
    record['closed'] = {'g2d_clk': f'0x{c[0]:08x}', 'g2d_bgr': f'0x{c[1]:08x}', 'de_sys_bgr': f'0x{c[2]:08x}',
                        'pck1_status': f'0x{c[3]:08x}', 'de_di_open': c[4],
                        'closed_us': (c[6] - requested) / TICKS_PER_US if c[6] else None}
    at = HEAD.size + INFO.size + CLOSED.size
    if stage == 11:
        yu12_runs(payload, at, record)
    else:
        record.update(runs(payload, at))
    return record


def failures(record):
    if record['stage'] in (12, 13, 14) and not record['passed']:
        return ['Frame replay failed completion, pixel or integrity checks']
    if record['stage'] == 11 and not record['passed']:
        return ['YU12 pixels, guards or completion differ from the reference']
    return []


def yu12_runs(payload, at, record):
    """Each filter phase sums to unity, so a flat field keeps its colour."""
    seed, width, height, stride, output_crc, source_crc, before, source_before = PLAN.unpack_from(payload, at)
    at += PLAN.size
    source = bytearray([0xa5]) * (960 * 192)
    output = bytearray([0x5a]) * len(source)
    valid = (seed, width, height, stride) == (0, 224, 192, 960) and before == zlib.crc32(output)
    ops = []
    for k, (y, u, v, dx, side) in enumerate(((88, 96, 160, 8, 128), (168, 160, 96, 152, 64))):
        frame = bytes([y]) * 16384 + bytes([u]) * 4096 + bytes([v]) * 4096
        source[k * len(frame):(k + 1) * len(frame)] = frame
        # Full-range BT.601. The real and quantized matrices round to the same bytes for these colours.
        cb, cr = u - 128, v - 128
        pixel = bytes([round(y + 1.772 * cb), round(y - .344136 * cb - .714136 * cr),
                       round(y + 1.402 * cr), 255])
        for row in range(8, 8 + side):
            start = row * 960 + dx * 4
            output[start:start + side * 4] = pixel * side
        op = OP.unpack_from(payload, at)
        done = done_record(payload, at + OP.size)
        at += OP.size + DONE.size
        word = int.from_bytes(pixel, 'little')
        samples = (word, word, 0x5a5a5a5a, 0x5a5a5a5a, word, zlib.crc32(output))
        ok = (op[:12] == (1, 0, 0, dx, 8, side, side, 0x2a, 0, 0, 0, 0) and op[12:] == samples
              and done is not None and done['irq_count'] == k + 1 and done['iommu_scan'] == 1
              and not done['stray_interrupts'] and not done['stray_finishes'])
        names = ('first', 'last', 'before', 'padding', 'centre', 'surface_crc')
        result = op[0] - (1 << 32) if op[0] >> 31 else op[0]
        ops.append({'passed': ok, 'result': result, 'done': done, 'samples': words(names, op[12:]),
                    'expected': words(names, samples)})
        valid = valid and ok
    record['ops'] = ops
    record['crc'] = words(('output', 'source', 'output_before', 'source_before'),
                          (output_crc, source_crc, before, source_before))
    record['source_unchanged'] = source_before == source_crc == zlib.crc32(source)
    record['output_matches'] = output_crc == zlib.crc32(output)
    record['passed'] = (valid and record['source_unchanged'] and record['output_matches'] and
                        record['status'] == 'done' and record['open_result'] == record['close_result'] == 1
                        and record['fault_step'] == 0)


def runs(payload, at):
    """The plan record, both surfaces' CRC-32 values against expected(), and each operation's record."""
    seed, width, height, stride, output_crc, source_crc, output_before, source_before = PLAN.unpack_from(payload, at)
    p, source, reference = expected(seed)
    _, _, unconverted = expected(seed, converted=False)
    _, _, opaque = expected(seed, opaque=True)
    _, _, exact = expected(seed, exact=True)
    _, _, background = surfaces(seed)
    out = {'plan': {'seed': f'0x{seed:08x}', 'width': width, 'height': height, 'stride': stride,
                    'matches_seed': (width, height, stride) == (p['width'], p['height'], p['stride'])},
           'crc': {'output': f'0x{output_crc:08x}', 'expected_output': f'0x{zlib.crc32(reference):08x}',
                   'unconverted_output': f'0x{zlib.crc32(unconverted):08x}',
                   'opaque_output': f'0x{zlib.crc32(opaque):08x}',
                   'exact_transparent_output': f'0x{zlib.crc32(exact):08x}',
                   'source': f'0x{source_crc:08x}', 'expected_source': f'0x{zlib.crc32(source):08x}',
                   'output_before': f'0x{output_before:08x}', 'expected_output_before': f'0x{zlib.crc32(bytes(background)):08x}',
                   'source_before': f'0x{source_before:08x}'}}
    ops, at = [], at + PLAN.size
    for k in range(OPS):
        ops.append(operation(payload, at, seed, p, k))
        at += OP.size + DONE.size
    out['ops'] = ops
    done = all(o['result'] == 1 for o in ops)
    out['crc']['output_matches'] = done and output_crc == zlib.crc32(reference)
    out['crc']['output_unconverted'] = done and output_crc == zlib.crc32(unconverted)
    out['crc']['output_opaque'] = done and output_crc == zlib.crc32(opaque)
    out['crc']['output_exact_transparent'] = done and output_crc == zlib.crc32(exact)
    out['crc']['source_unchanged'] = done and source_crc == zlib.crc32(source) == source_before
    out['crc']['before_match'] = output_before == zlib.crc32(bytes(background)) and source_before == zlib.crc32(source)
    out['plan']['matches_seed'] = out['plan']['matches_seed'] and all(o['plan_matches_seed'] for o in ops)
    return out


def operation(payload, at, seed, p, k):
    """Operation k's record: its plan against the seed's, its samples against the output after operations 1 to k + 1
    (main.c reads them right after the operation), and its completion record."""
    r = OP.unpack_from(payload, at)
    result, sx, sy, dx, dy, w, h, fmt, output_format, transparent, opaque, reserved = r[:12]
    sample = r[12:18]
    signed = result - (1 << 32) if result & 0x80000000 else result
    want = p['ops'][k]
    board = {'w': w, 'h': h, 'sx': sx, 'sy': sy, 'dx': dx, 'dy': dy, 'format': fmt, 'output_format': output_format}
    out = {'result': signed, 'plan': board, 'plan_matches_seed': board == want}
    reference = expected(seed, count=k + 1)[2]
    s = p['stride']
    first = want['dy'] * s + want['dx'] * 4
    last = (want['dy'] + want['h'] - 1) * s + (want['dx'] + want['w'] - 1) * 4
    before = first - 4 if want['dx'] else want['dy'] * s + s - 4
    pad = want['dy'] * s + p['width'] * 4
    source = surfaces(seed)[1]
    picks = [alpha_index(source, s, want, a) for a in (0, 0xff)]
    at_pick = [want['dy'] * s + want['dx'] * 4 + (i // want['w']) * s + (i % want['w']) * 4 for i in picks]
    expect = [struct.unpack_from('<I', reference, a)[0] for a in (first, last, before, pad)]
    expect += [struct.unpack_from('<I', reference, a)[0] if i is not None else 0 for i, a in zip(picks, at_pick)]
    out['samples'] = {name: {'board': f'0x{got:08x}', 'expected': f'0x{exp:08x}'}
                      for name, got, exp in zip(('first', 'last', 'before', 'padding', 'alpha_0', 'alpha_ff'),
                                                sample, expect)}
    want_picks = [0xffffffff if i is None else i for i in picks]
    out['alpha_pixels'] = {'alpha_0': transparent, 'alpha_ff': opaque, 'expected': want_picks}
    out['samples_match'] = signed == 1 and list(sample) == expect and [transparent, opaque] == want_picks \
        and not reserved
    out['done'] = done_record(payload, at + OP.size)
    return out


def done_record(payload, at):
    """One struct ss_g2d_done, or None when the operation left none."""
    d = DONE.unpack_from(payload, at)
    if d[0] != DONE_MAGIC:
        return None
    if d[1] != DONE.size:
        raise ValueError(f'ss_g2d_done is {d[1]} bytes, not {DONE.size}.')
    rcq_status, reset_word, status_after, irq_count, scan, output_iova, attached = d[2:9]
    bank, bypass, fault = d[9:17], d[17:19], d[19:29]
    fault_step, fault_word, fault_read, refused, stray = d[29:34]
    update_after, mixer_after, prefetch0, prefetch1, source_iova, status_launch = d[34:40]
    submit, launch, irq, done, attach_us, surface, directory = d[40:47]
    rot_ctl, rot_ctl_after, rot_int, rot_int_after, rot_timeout, stray_finishes, stray_word, reserved = d[47:55]
    if reserved:
        raise ValueError('ss_g2d_done has a nonzero reserved word.')
    return {
        'rcq_status': f'0x{rcq_status:08x}', 'frame_cnt': rcq_status >> 8 & 255, 'reset_word': f'0x{reset_word:08x}',
        'status_after': f'0x{status_after:08x}', 'status_launch': f'0x{status_launch:08x}', 'update_after': f'0x{update_after:08x}',
        'mixer_after': f'0x{mixer_after:08x}', 'irq_count': irq_count, 'iommu_scan': scan,
        'output_iova': f'0x{output_iova:08x}', 'source_iova': f'0x{source_iova:08x}', 'iommu_attached': attached,
        'iommu_prefetch': {'bank0': f'0x{prefetch0:08x}', 'bank1': f'0x{prefetch1:08x}'},
        'iommu_entry': {f'bank{b}': words(BANK, bank[4 * b:4 * b + 4]) for b in (0, 1)},
        'iommu_bypass_entry': {'usb': bypass[0], 'g2d': bypass[1]},
        'iommu_fault': words(FAULT, fault), 'attach_us': attach_us,
        'iommu_owner': {'fault_step': fault_step, 'fault_word': f'0x{fault_word:08x}',
                        'fault_read': f'0x{fault_read:08x}', 'refused_word': refused},
        'stray_interrupts': stray, 'stray_finishes': stray_finishes, 'stray_word': f'0x{stray_word:08x}',
        'rotate': {'ctl': f'0x{rot_ctl:08x}', 'ctl_after': f'0x{rot_ctl_after:08x}', 'int': f'0x{rot_int:08x}',
                   'int_after': f'0x{rot_int_after:08x}', 'timeout': f'0x{rot_timeout:08x}'},
        'surface_physical': f'0x{surface:x}', 'directory_physical': f'0x{directory:x}',
        'submit_to_launch_us': (launch - submit) / TICKS_PER_US if launch else None,
        'launch_to_irq_us': (irq - launch) / TICKS_PER_US if irq and launch else None,
        'irq_to_done_us': (done - irq) / TICKS_PER_US if done and irq else None,
        'submit_to_done_us': (done - submit) / TICKS_PER_US if done else None,
    }
