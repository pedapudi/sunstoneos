#!/usr/bin/env python3
"""Summarize the webcam control diagnostic's output.bin and extract the retained JPEG and decoded pixels."""

import argparse
import json
import struct
from collections import Counter
from pathlib import Path

HEADER = struct.Struct('<2I5i3I')
SAMPLE = struct.Struct('<3IH2B')
FRAME = struct.Struct('<2Q2I')
DECODER = struct.Struct('<4i4I')
RESULT_TIMING = struct.Struct('<10Q')
TIMINGS = {0x32544355: struct.Struct('<6Q'), 0x33544355: RESULT_TIMING}
LUMA_BYTES = 240 * 135
PIXEL_BYTES = 1920 * 1080 * 3 // 2
PERIODS = 2000
TICKS_PER_US = 24
FRAME_PERIOD = 1000000 * TICKS_PER_US // 30
PERIOD = 1000 * TICKS_PER_US
FRAME_LIMIT = 128
JPEG_LIMIT = 1920 * 1080 * 2
STATUSES = ('skipped', 'adc_failed', 'late_sample', 'write_failed', 'readback_failed', 'ok')
CONTROL_OK = 5


def summarize(samples, first=0):
    counts = Counter()
    wake = []
    worst = None
    latch_misses = 0
    for i, (woke, sampled, written, code, level, status) in enumerate(samples, first):
        due = i * PERIOD
        if (status >= len(STATUSES) or code > 4095 or level > 1 or
                (not status and any((woke, sampled, written, code, level))) or
                (status and not (due <= woke < due + PERIOD and woke <= sampled)) or
                (status in (1, 2) and written) or (status == 2 and sampled < due + PERIOD) or
                (status >= 3 and not (sampled < due + PERIOD and sampled <= written)) or
                (status >= 2 and level != ((code >= 2048) ^ (i & 1)))):
            raise ValueError(f'invalid control record for release {i}')
        name = STATUSES[status]
        counts[name] += 1
        if status:
            wake.append(woke - due)
        if status in (4, 5):
            elapsed = written - due
            latch_misses += elapsed >= PERIOD
            if worst is None or elapsed > worst['completion_us'] * TICKS_PER_US:
                worst = {'release': i, 'completion_us': elapsed / TICKS_PER_US,
                         'wake_us': (woke - due) / TICKS_PER_US,
                         'adc_call_us': (sampled - woke) / TICKS_PER_US,
                         'after_sample_us': (written - sampled) / TICKS_PER_US}
    wake.sort()
    return {'periods': len(samples), 'counts': dict(counts),
            'missed_deadlines': (counts['skipped'] + counts['adc_failed'] + counts['late_sample'] +
                                 counts['write_failed'] + latch_misses),
            'wake_p99_us': wake[(99 * len(wake) + 99) // 100 - 1] / TICKS_PER_US if wake else None,
            'wake_max_us': wake[-1] / TICKS_PER_US if wake else None, 'worst_gpio_completion': worst}


def decoder_report(raw, offset, frames, camera, timing):
    allocated, opened, closed, freed, step, value, count, pixels = DECODER.unpack_from(raw, offset)
    offset += DECODER.size
    if (count > len(frames) or (camera == 1 and count != len(frames)) or
            pixels != (PIXEL_BYTES if count and count == len(frames) else 0)):
        raise ValueError('invalid decoded frame count or pixel extent')
    stages = ('gather', 'release', 'submit_to_trigger', 'trigger_to_irq', 'irq_to_publish', 'publish_to_return')
    times = {stage: [] for stage in (*stages, 'decode_call', 'acquire_to_return')}
    results = []
    last_assembly = 0
    if timing is RESULT_TIMING:
        times.update(assembly_to_acquire=[], reduce_luma=[], acquire_to_result=[], assembly_to_result=[])
    for i in range(count):
        acquired, sequence, _, valid = frames[i]
        record = timing.unpack_from(raw, offset + i * timing.size)
        stamps = (acquired, *record[:6])
        ready = stamps[-1]
        if timing is RESULT_TIMING:
            completed, drops, ready, change = record[6:]
        if (not valid or any(a > b for a, b in zip(stamps, stamps[1:])) or stamps[-1] > ready or
                (i + 1 < len(frames) and ready > frames[i + 1][0])):
            raise ValueError(f'invalid decoder timing at frame {i}')
        for stage, a, b in zip(stages, stamps, stamps[1:]):
            times[stage].append(b - a)
        times['decode_call'].append(stamps[-1] - stamps[2])
        times['acquire_to_return'].append(stamps[-1] - acquired)
        if timing is RESULT_TIMING:
            if ((completed and completed < last_assembly) or completed * TICKS_PER_US > acquired or
                    change > 255 * LUMA_BYTES or
                    (not i and change) or (i and drops < results[-1]['no_slot_drops'])):
                raise ValueError(f'invalid luma result at frame {i}')
            times['reduce_luma'].append(ready - stamps[-1])
            times['acquire_to_result'].append(ready - acquired)
            if completed:
                last_assembly = completed
                times['assembly_to_acquire'].append(acquired - completed * TICKS_PER_US)
                times['assembly_to_result'].append(ready - completed * TICKS_PER_US)
            results.append({'sequence': sequence, 'assembled_us': completed or None,
                            'acquired_us': acquired / TICKS_PER_US, 'ready_us': ready / TICKS_PER_US,
                            'no_slot_drops': drops, 'luma_sad': change if i else None})
    summary = {}
    for stage, values in times.items():
        if values:
            values.sort()
            summary[stage] = {'p50': values[(len(values) - 1) // 2] / TICKS_PER_US,
                              'max': values[-1] / TICKS_PER_US}
    report = {'allocated': allocated, 'opened': opened, 'closed': closed, 'freed': freed,
              'fault_step': step, 'fault_value': value, 'decoded': count, 'yu12_bytes': pixels,
              'over_frame_period': sum(v > FRAME_PERIOD for v in times['acquire_to_return']),
              'timing_us': summary}
    if timing is RESULT_TIMING:
        report.update(results=results, luma_bytes=LUMA_BYTES if pixels else 0,
                      missing_assembly_times=count - len(times['assembly_to_result']),
                      stale_results=sum(v > FRAME_PERIOD for v in times['assembly_to_result']),
                      no_slot_drops_between_results=results[-1]['no_slot_drops'] - results[0]['no_slot_drops']
                      if results else 0)
    return report


def unpack_result(raw):
    fixed = HEADER.size + 2 * (8 + PERIODS * SAMPLE.size) + FRAME_LIMIT * FRAME.size
    if len(raw) < fixed:
        raise ValueError('control result is truncated')
    magic, requested, adc, gpio, adc_close, gpio_close, camera, count, extra, jpeg_bytes = HEADER.unpack_from(raw)
    timing = TIMINGS.get(magic)
    decoding = timing is not None
    if ((magic != 0x31544355 and not decoding) or requested not in (0, 1) or (decoding and not requested)
            or count > FRAME_LIMIT or jpeg_bytes > JPEG_LIMIT):
        raise ValueError('invalid control result header')
    phases = []
    at = HEADER.size
    for phase in range(2):
        began, = struct.unpack_from('<Q', raw, at)
        at += 8
        samples = list(SAMPLE.iter_unpack(raw[at:at + PERIODS * SAMPLE.size]))
        at += PERIODS * SAMPLE.size
        if began:
            if began % TICKS_PER_US or (phase and not phases):
                raise ValueError('invalid control phase start')
            phases.append((began, samples))
        elif any(map(any, samples)):
            raise ValueError('unstarted phase contains samples')
    if (bool(phases) != (gpio == 1) or (len(phases) == 2 and
            (not requested or phases[1][0] < phases[0][0] + PERIODS * PERIOD)) or
            (camera == 1 and len(phases) != 2) or (count and len(phases) != 2)):
        raise ValueError('control phase ordering differs')

    frames = [FRAME.unpack_from(raw, at + i * FRAME.size) for i in range(count)]
    for i, (stamp, sequence, size, valid) in enumerate(frames):
        began = phases[1][0]
        if (not began <= stamp < began + PERIODS * PERIOD or
                (i and (stamp < frames[i - 1][0] or sequence <= frames[i - 1][1])) or
                valid not in (0, 1) or (valid and not 4 <= size <= JPEG_LIMIT)):
            raise ValueError(f'invalid camera record at frame {i}')
    valid_frames = [f for f in frames if f[3]]
    pixels = 0
    luma = memoryview(raw)[:0]
    saved = valid_frames[0] if valid_frames else None
    if decoding:
        offset = fixed
        fixed += DECODER.size + FRAME_LIMIT * timing.size
        if len(raw) < fixed:
            raise ValueError('truncated decoder report')
        report = decoder_report(raw, offset, frames, camera, timing)
        if report.get('luma_bytes'):
            luma = memoryview(raw)[fixed:fixed + LUMA_BYTES]
            fixed += LUMA_BYTES
        pixels = report['yu12_bytes']
        saved = frames[-1] if frames and frames[-1][3] else None
    if len(raw) != fixed + jpeg_bytes + pixels:
        raise ValueError('incorrect payload length')
    jpeg = raw[fixed:fixed + jpeg_bytes]
    if ((not saved and jpeg) or (saved and
            (len(jpeg) != saved[2] or not jpeg.startswith(b'\xff\xd8')))):
        raise ValueError('saved JPEG differs from its frame record')

    stats = [summarize(samples) for _, samples in phases]
    overlap = None
    if len(valid_frames) > 1 and valid_frames[0][0] < valid_frames[-1][0]:
        began, samples = phases[1]
        first_acquired = valid_frames[0][0] - began
        last_acquired = valid_frames[-1][0] - began
        a = (first_acquired + PERIOD - 1) // PERIOD
        b = last_acquired // PERIOD
        overlap = summarize(samples[a:b + 1], a)
        overlap['successful_gpio_completions'] = sum(
            status == CONTROL_OK and first_acquired <= written <= last_acquired
            for _, _, written, _, _, status in samples)
    gaps = sum(b[1] - a[1] - 1 for a, b in zip(frames, frames[1:]))
    result = {
        'device_status': {'adc_open': adc, 'gpio_open': gpio, 'adc_close': adc_close, 'gpio_close': gpio_close},
        'control_only': stats[0] if stats else None,
        'with_camera': stats[1] if len(stats) == 2 else None,
        'camera': {'requested': bool(requested), 'status': camera, 'frames': count, 'valid': len(valid_frames),
                   'extra_frames': extra, 'published_sequence_gaps': gaps,
                   'compressed_bytes': sum(f[2] for f in frames),
                   'acquire_span_us': (frames[-1][0] - frames[0][0]) / TICKS_PER_US if frames else 0,
                   'control_between_valid_acquisitions': overlap},
    }
    if decoding:
        result['decoder'] = report
    return result, jpeg, memoryview(raw)[fixed + jpeg_bytes:], luma


def decode_record(raw):
    return unpack_result(raw)[:2]


def decode(raw):
    return decode_record(raw)[0]


def failures(decoded):
    failed = [f'{name} returned {status}' for name, status in decoded['device_status'].items() if status != 1]
    baseline = decoded['control_only']
    if not baseline or not baseline['counts'].get('ok'):
        failed.append('no verified GPIO output in the control-only window')
    for window in ('control_only', 'with_camera'):
        phase = decoded[window]
        if phase:
            for status in ('adc_failed', 'write_failed', 'readback_failed'):
                count = phase['counts'].get(status, 0)
                if count:
                    failed.append(f'{window} {status} on {count} periods')
    camera = decoded['camera']
    if camera['requested']:
        if camera['status'] != 1:
            reasons = {-4: 'camera timeout', -5: 'frame release failed', -6: 'decoder allocation failed',
                       -7: 'decoder open failed', -8: 'JPEG decode failed', -9: 'invalid decoder completion',
                       -10: 'invalid camera frame'}
            failed.append(reasons.get(camera['status'], f'camera status {camera["status"]}'))
        overlap = camera['control_between_valid_acquisitions']
        if not overlap or not overlap['successful_gpio_completions']:
            failed.append('no verified GPIO write completed between valid camera acquisitions')
        if camera['extra_frames'] or camera['frames'] != camera['valid']:
            failed.append('camera record includes invalid or unrecorded frames')
    if 'decoder' in decoded:
        report = decoded['decoder']
        for key, expected in (('allocated', 0), ('opened', 1), ('closed', 1), ('freed', 0)):
            if report[key] != expected:
                failed.append(f'decoder {key} returned {report[key]}')
        if not report['decoded'] or report['decoded'] != camera['frames']:
            failed.append('missing decoded frames')
    return failed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('result', type=Path)
    parser.add_argument('--jpeg', type=Path, help='save the retained compressed frame')
    parser.add_argument('--yu12', type=Path, help='save its decoded 1920x1080 Y, Cb and Cr planes')
    parser.add_argument('--luma', type=Path, help='save the reduced 240x135 unsigned 8-bit luma plane')
    args = parser.parse_args()
    summary, jpeg, pixels, luma = unpack_result(args.result.read_bytes())
    summary['device_failures'] = failures(summary)
    print(json.dumps(summary, indent=2))
    if args.jpeg and jpeg:
        args.jpeg.write_bytes(jpeg)
    if args.yu12 and pixels:
        args.yu12.write_bytes(pixels)
    if args.luma and luma:
        args.luma.write_bytes(luma)


if __name__ == '__main__':
    main()
