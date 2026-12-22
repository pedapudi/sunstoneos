"""Write the cube's five input files or decode its pixel comparisons."""
import argparse
import hashlib
import itertools
import math
import os
from pathlib import Path
import struct
import subprocess

HERE = Path(__file__).resolve().parent
CACHE = Path.home() / '.cache/sunstoneos'
FRAMES, SIZE = 60, 64
HEADER = struct.Struct('<4Ii2I256s')
FRAME = struct.Struct('<6I')
PAIR = struct.Struct('<4Q')
SUMMARY = struct.Struct('<6I4Q')
ROTATIONS = 360
SENSOR = struct.Struct('<6I3Q5i4x')
CLOCK_BYTES = 192
TRIAL_BYTES = 8 + PAIR.size + 4 * SENSOR.size + 3 * CLOCK_BYTES
ADMISSION_BYTES = TRIAL_BYTES + 2 * SENSOR.size


def transform(frame):
    # Rotate about Y through one revolution at a fixed X tilt. This is a
    # column-major orthographic clip transform, with depth in [0, 1].
    c, s = math.cos(math.tau * frame / FRAMES), math.sin(math.tau * frame / FRAMES)
    a, b = math.cos(math.pi / 7), math.sin(math.pi / 7)
    # Use PVR's four subpixel bits. Even X and odd Y axis coefficients,
    # with one subpixel X translation, keep cube edges off pixel centres.
    # The edge equation is odd: its half-direction has even X and odd Y,
    # and the displacement from an endpoint to a pixel centre has odd X.
    grid = SIZE * 8

    def snap(value, parity):
        return (2 * round((value * grid - parity) / 2) + parity) / grid

    return struct.pack('<16f', snap(.5*c, 0), snap(.5*b*s, 1), -.2*a*s, 0,
                       0, snap(.5*a, 1), .2*b, 0,
                       snap(.5*s, 0), snap(-.5*b*c, 1), .2*a*c, 0,
                       1 / grid, 0, .5, 1)


def edges(matrix):
    # For this convex cube an edge is visible if either adjacent face points
    # toward decreasing depth. Project only these edges. A pixel centre less
    # than one pixel from the resulting finite segment belongs to the edge.
    m = struct.unpack('<16f', matrix)
    points = list(itertools.product((-1, 1), repeat=3))

    def project(p):
        return [(sum(m[4*i+j] * p[i] for i in range(3)) + m[12+j] + 1) * SIZE / 2 for j in (0, 1)]

    mask = bytearray(SIZE * SIZE // 8)
    for p in points:
        for axis in range(3):
            if p[axis] > 0 or all(p[i] * m[4*i+2] >= 0 for i in range(3) if i != axis):
                continue
            q = list(p)
            q[axis] = 1
            x0, y0 = project(p)
            x1, y1 = project(q)
            dx, dy = x1 - x0, y1 - y0
            length2 = dx*dx + dy*dy
            for y in range(max(0, math.floor(min(y0,y1)-1)), min(SIZE, math.ceil(max(y0,y1)+1))):
                for x in range(max(0, math.floor(min(x0,x1)-1)), min(SIZE, math.ceil(max(x0,x1)+1))):
                    u, v = x + .5 - x0, y + .5 - y0
                    t = min(1, max(0, (u*dx + v*dy) / length2)) if length2 else 0
                    if (u-t*dx)**2 + (v-t*dy)**2 < 1:
                        pixel = y*SIZE + x
                        mask[pixel//8] |= 1 << (pixel % 8)
    return mask


def prepare(out, mesa, icd):
    out.mkdir(parents=True, exist_ok=True)
    host = CACHE / 'gpu-producer-host'
    env = {**os.environ, 'LD_LIBRARY_PATH': str(host / 'usr/lib/x86_64-linux-gnu')}
    paths = []
    for stage in ('vert', 'frag'):
        shader = out / f'cube.{stage}.spv'
        subprocess.run([host/'usr/bin/spirv-as', '--target-env', 'vulkan1.1', HERE/f'cube.{stage}.spvasm',
                        '-o', shader], env=env, check=True)
        subprocess.run([host/'usr/bin/spirv-val', '--target-env', 'vulkan1.1', shader], env=env, check=True)
        paths.append(shader)
    matrices, reference, mask = (out / name for name in ('matrices.bin', 'reference.bgra', 'edge-mask.bin'))
    transforms = [transform(f) for f in range(FRAMES)]
    matrices.write_bytes(b''.join(transforms))
    mask.write_bytes(b''.join(edges(m) for m in transforms))
    exe = out / 'cube-reference'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2', '-I', mesa/'include',
                    HERE/'cube.c', HERE/'reference.c', '-ldl', '-o', exe], check=True)
    subprocess.run([exe, icd, *paths, matrices, reference], env={**os.environ, 'MESA_SHADER_CACHE_DISABLE': 'true'},
                   check=True)
    raw = reference.read_bytes()
    stride = SIZE * SIZE * 4
    if len(raw) != FRAMES * stride or len({raw[k:k+stride] for k in range(0, len(raw), stride)}) != FRAMES:
        raise ValueError('Expected 60 distinct complete reference frames.')
    for path in [*paths, matrices, reference, mask]:
        print(hashlib.sha256(path.read_bytes()).hexdigest(), path)


def cooling(raw):
    pair, rotations = struct.unpack_from('<2I', raw)
    accepted, begin, end, irq = PAIR.unpack_from(raw, 8)
    at = 8 + PAIR.size
    trial = dict(pair=pair, rotations=rotations, errors=[])
    errors = trial['errors']
    if not rotations:
        errors.append('No CPU clock step observed between draw pairs.')
        return trial
    if not pair or rotations != pair // (FRAMES // 2) + 2 or rotations > ROTATIONS:
        raise ValueError('Invalid cooling replay length.')
    admission = len(raw) == ADMISSION_BYTES
    if not admission and not 0 < accepted < irq < begin < end:
        errors.append('The paired inference did not finish before rendering resumed.')
    trial.update(accept_to_irq_us=(irq - accepted) / 24, accept_to_draw_us=(begin - accepted) / 24)
    sid, transitions = None, -1
    clocks = ('before', 'step', 'restored')
    for name in clocks + ('completed',) + (('entering', 'admitted') if admission else ()):
        cause, level, seen, passive, stale, sequence, us, deadline, start, *mc = SENSOR.unpack_from(raw, at)
        at += SENSOR.size
        sample = trial[name] = dict(sequence=sequence, us=us, level=level, passive=passive,
                                    seen=seen, stale=stale, cause=cause, millicelsius=mc)
        step = name in ('step', 'completed', 'entering')
        if (not sequence or not start <= us <= deadline or seen != 31 or stale or
                level != step or cause != step or passive not in ((1, 8, 9) if step else (0,))):
            errors.append(f'{name} lacks the expected fresh CPU policy reading.')
        for i in (0, 3):
            if (mc[i] < 42000 if passive & (1 << i) else mc[i] >= (42000 if name == 'before' else 44000)):
                errors.append(f'{name} has inconsistent CPU temperatures.')
        if name in clocks:
            line = raw[at:at + CLOCK_BYTES].split(b'\0', 1)[0].decode('ascii')
            at += CLOCK_BYTES
            values = dict(field.split('=') for field in line.split()[1:])
            keys = ('cpu_l_mhz', 'cpu_b_mhz', 'cpu_l_mv', 'cpu_b_mv', 'dsu_mhz')
            point = (1196, 1404, 800, 800, 910) if step else (1794, 2002, 1000, 1050, 1274)
            if tuple(values.get(k) for k in keys) != tuple(map(str, point)):
                errors.append(f'{name} has incorrect CPU clock or rail settings.')
            word = int(values.get('sid', '0'), 16)
            # a733_cpu_clock_bin uses bits 23:16 first, then 15:8 if zero.
            code = (word >> 16) & 255 or (word >> 8) & 255
            if values.get('bin') != '4' or code != 4 or (sid is not None and word != sid):
                errors.append(f'{name} lacks a consistent bin-4 CPU speed word.')
            count = int(values.get('transitions', '-1'))
            if count <= transitions:
                errors.append(f'{name} lacks an advancing CPU transition count.')
            sid, transitions = word, count
            sample['clock'] = line.strip()
    before, step, done, restored = (trial[k] for k in ('before', 'step', 'completed', 'restored'))
    if not (before['us'] < step['us'] < done['us'] < restored['us'] and
            before['sequence'] < step['sequence'] <= done['sequence'] < restored['sequence']):
        errors.append('Cooling observations are out of order.')
    if admission:
        entering, admitted = trial['entering'], trial['admitted']
        # apps/os/continue.S sets CNTVOFF_EL2 to zero. The thermal owner
        # reports whole microseconds and the paired timestamps use 24 MHz.
        if not entering['level']:
            errors.append('No Vulkan admission observed under CPU throttling.')
        if not (step['us'] <= accepted // 24 <= begin // 24 <= entering['us'] < irq // 24
                <= done['us'] < admitted['us'] <= end // 24 <= restored['us']
                and 0 < accepted <= begin < irq < end
                and step['sequence'] <= entering['sequence'] <= done['sequence']
                < admitted['sequence'] <= restored['sequence']):
            errors.append('Vulkan admission did not span the paired NPU completion and recovery.')
        if admitted['us'] >= entering['us'] > 0:
            trial['admission_us'] = admitted['us'] - entering['us']
    return trial


def decode(payload):
    end = HEADER.size + FRAMES * FRAME.size
    versions = {end: (1,), end + 8: (2, 3), end + 20 + PAIR.size * (FRAMES // 2): (4,),
                end + 12 + SUMMARY.size: (5,), end + 12 + SUMMARY.size + TRIAL_BYTES: (6,),
                end + 12 + SUMMARY.size + ADMISSION_BYTES: (7,)}
    if len(payload) not in versions:
        raise ValueError('Cube result length differs.')
    magic, version, count, line, status, compile_us, driver_version, device = HEADER.unpack_from(payload)
    if magic != 0x45425543 or version not in versions[len(payload)]:
        raise ValueError('Invalid cube result header.')
    trial = cooling(payload[end + 12 + SUMMARY.size:]) if version >= 6 else None
    target = FRAMES * ((trial and trial['rotations']) or ROTATIONS) if version >= 5 else FRAMES
    if count > target:
        raise ValueError('Invalid cube result header.')
    records = list(FRAME.iter_unpack(payload[HEADER.size:end]))[:min(count, FRAMES)]
    inside = sum(r[1] for r in records)
    edge = sum(r[2] for r in records)
    out = {'device': device.split(b'\0', 1)[0].decode(), 'driver_version': driver_version,
           'vk_result': status, 'failure_line': line, 'pipeline_compile_us': compile_us, 'frames': count,
           'pixels_compared': count * SIZE * SIZE, 'interior_differences': inside, 'edge_differences': edge,
           'byte_identical': count == target and not (status or line or inside or edge),
           'frame_submit_to_fence_us': [r[0] for r in records]}
    if version >= 2:
        queues, pending = struct.unpack_from('<2I', payload, end)
        if queues != 2 or count % 2 or pending > min(target // 2, count // 2 + bool(line)):
            raise ValueError('Invalid paired cube result.')
        out.update(queues=queues, first_fence_pending=pending)
        if version >= 3:
            out['wait_before_signal'] = pending == target // 2 and count == target and not (status or line)
    if trial:
        out['cooling'] = trial
    if version >= 5:
        jobs, = struct.unpack_from('<I', payload, end + 8)
        (core, mismatches, irqs, overlapping, full, first, elapsed,
         max_npu, max_draw, overlap) = SUMMARY.unpack_from(payload, end + 12)
        if (core >= 8 or core == 6 or not count // 2 <= jobs <= min(target // 2, count // 2 + bool(line))
                or mismatches > jobs or (first >= jobs if mismatches else first != 0)
                or not full <= overlapping <= irqs <= jobs or bool(irqs) != bool(max_npu)
                or bool(overlap) != bool(overlapping) or not elapsed or max(max_draw, max_npu, overlap) > elapsed
                or overlap > overlapping * min(max_draw, max_npu) or (count and not max_draw)):
            raise ValueError('Invalid sustained cube inference result.')
        out['max_frame_submit_to_fence_us_by_angle'] = out.pop('frame_submit_to_fence_us')
        out.update(elapsed_us=elapsed / 24, npu_core=core, npu_jobs=jobs, npu_mismatches=mismatches,
                   npu_reference_match=jobs == target // 2 and not mismatches, npu_irq_stamps=irqs,
                   npu_overlapping_pairs=overlapping, npu_full_pairs=full, npu_total_overlap_us=overlap / 24,
                   npu_max_accept_to_irq_us=max_npu / 24, max_draw_pair_us=max_draw / 24)
        if mismatches:
            out['npu_first_mismatch_pair'] = first
    if version == 4:
        jobs, = struct.unpack_from('<I', payload, end + 8)
        mismatches, core = struct.unpack_from('<2I', payload, len(payload) - 8)
        pairs = list(PAIR.iter_unpack(payload[end + 12:-8]))
        if (core >= 8 or core == 6 or jobs > len(pairs) or mismatches >> jobs or
                not count // 2 <= jobs <= count // 2 + bool(line) or any(any(p) for p in pairs[jobs:])):
            raise ValueError('Invalid cube inference result.')
        windows = []
        previous = 0
        for i, (accepted, begin, finish, irq) in enumerate(pairs[:jobs]):
            if not (previous < accepted <= begin and (finish >= begin or (not finish and i == count // 2))
                    and (not irq or accepted < irq)):
                raise ValueError('Invalid cube inference timing.')
            previous = max(finish, irq)
            windows.append(max(0, min(finish, irq) - begin) / 24)
        out.update(npu_core=core, npu_jobs=jobs, npu_mismatch_mask=mismatches,
                   npu_reference_match=jobs == FRAMES // 2 and not mismatches,
                   npu_irq_stamps=sum(bool(p[3]) for p in pairs[:jobs]),
                   npu_overlap_us=windows, npu_overlapping_pairs=sum(w > 0 for w in windows),
                   npu_full_pairs=sum(bool(finish) and irq >= finish for _, _, finish, irq in pairs[:jobs]),
                   npu_accept_to_irq_us=[(irq - accepted) / 24 if irq else None
                                         for accepted, _, _, irq in pairs[:jobs]])
    for f, (_, interior, boundary, pixel, expected, actual) in enumerate(records):
        if interior or boundary:
            key, index = ('difference_by_angle', 'matrix_index') if version >= 5 else ('first_difference', 'frame')
            out[key] = {index: f, 'x': pixel % SIZE, 'y': pixel // SIZE,
                        'expected_bgra': expected.to_bytes(4, 'little').hex(),
                        'actual_bgra': actual.to_bytes(4, 'little').hex()}
            break
    return out


def failures(decoded):
    errors = []
    if 'cooling' in decoded:
        errors.extend(decoded['cooling']['errors'])
    if not decoded['byte_identical']:
        errors.append('Vulkan did not complete all frames with identical pixels.')
    if not decoded.get('wait_before_signal', True):
        errors.append('The first fence was not confirmed pending before every signal.')
    if 'npu_jobs' in decoded:
        if not decoded['npu_reference_match']:
            errors.append('The NPU did not match every reference output.')
        if decoded['npu_irq_stamps'] != decoded['npu_jobs']:
            errors.append('An NPU interrupt timestamp is missing.')
        if not decoded['npu_overlapping_pairs']:
            errors.append('No draw interval overlapped an NPU job.')
    return errors


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--mesa', type=Path, default=CACHE / 'build/gpu-vulkan/mesa-src')
    parser.add_argument('--icd', type=Path, default=Path('/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so'))
    args = parser.parse_args()
    prepare(args.out, args.mesa, args.icd)
