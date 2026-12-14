#!/usr/bin/env python3
"""Host side of compose-measure: decode the result of apps/compose-measure/main.c into distributions.

    host.py decode FILE            print the result as JSON
    host.py config MODE SECONDS SEGMENT_MS FILE
                                   write the 32-byte configuration, the run's /input/config (struct config in main.c):
                                   MODE 1 NPU, 2 HFP, 3 both, plus 4 to write the result to the volume; 8 alone returns
                                   that file

Job latency percentiles come from the histogram: 256 bins an octave from 256 us, so a percentile is known to the bin's
width, 0.27 % of its value; the reported value is the bin's middle, with min and max exact."""
import json
import struct
import sys

TAG = 0x315341454d504d43
HEADER = struct.Struct('<Q4I3Q4IQ4I8I8IQ4I4I5i3III')
ROW = struct.Struct('<4H4B6h2I')
ROWS, OCTAVES, SUB, LOW_US, ROW_SECONDS = 128, 12, 256, 256, 10
SIZE = HEADER.size + ROWS * ROW.size + OCTAVES * SUB * 4 + 8
# 16 (stop requested) is no longer produced, since the OS's stop parks the application; it stays for older results.
STATUS = {0: 'ok', 2: 'controller failed', 3: 'connect refused', 4: 'encryption', 5: 'bond', 6: 'connected',
          7: 'audio event', 8: 'disconnected with status', 9: 'unexpected event', 10: 'event release',
          11: 'disconnect refused', 12: 'final check', 13: 'voice event', 14: 'audio config', 15: 'voice send',
          16: 'stop requested', 17: 'no activation within setup', 20: 'NPU job', 21: 'NPU close',
          30: 'card not writable', 31: 'card files', 32: 'card open', 33: 'card write'}
MODES = {1: 'npu', 2: 'hfp', 4: 'card-write'}


def percentile(histogram, total, fraction):
    """The middle of the bin that holds the fraction's job, counting the jobs under the histogram first."""
    rank = fraction * total
    seen = histogram['under']
    if rank <= seen:
        return None
    for index, count in enumerate(histogram['bins']):
        seen += count
        if count and seen >= rank:
            octave, sub = divmod(index, SUB)
            width = LOW_US << octave
            return (width + (sub + 0.5) * width / SUB) / 1000
    return None


def decode(payload):
    if len(payload) != SIZE:
        raise ValueError('compose-measure result is %d bytes, not %d' % (len(payload), SIZE))
    v = HEADER.unpack_from(payload)
    (tag, version, mode, status, detail, begin, end, elapsed, jobs, mismatches, job_min, job_max, job_sum, under, over,
     output_bytes, outages, encrypted, bonded, connected, disconnected, rate, voice_on, voice_off, audio_configs, frames, lost,
     markers, dropped, segments, short_segments, tone_failed, lossy_segments, audio_us, frame_gap_max, events_max,
     activation_audio_max, tone_min, loop_gap_max, thermal_samples, level_max, throttled_samples) = v[:42]
    temp_max = v[42:47]
    level_seconds = v[47:50]
    rows, outage_status = v[50], v[51]
    if tag != TAG or version != 2:
        raise ValueError('compose-measure tag %#x version %d' % (tag, version))
    bins = struct.unpack_from('<%dI' % (OCTAVES * SUB), payload, HEADER.size + ROWS * ROW.size)
    histogram = {'under': under, 'bins': bins}
    # Status 2: the controller's failed step (enum fault in apps/os/bluetooth.c) and its detail.
    if status == 2:
        detail = {'fault': detail >> 24, 'fault_detail': detail & 0xffffff}
    result = {'status': status, 'status_name': STATUS.get(status, 'unknown'), 'detail': detail,
              'mode': [name for bit, name in MODES.items() if mode & bit],
              'window_s': (end - begin) / 1e6, 'elapsed_s': elapsed / 1e6, 'loop_gap_max_ms': loop_gap_max / 1e3,
              'epoch': struct.unpack_from('<Q', payload, SIZE - 8)[0]}
    if mode & 1:
        result['npu'] = {
            'jobs': jobs, 'mismatches': mismatches, 'output_bytes': output_bytes,
            'jobs_per_second': jobs / ((end - begin) / 1e6) if end > begin else None,
            'min_ms': job_min / 1e3, 'mean_ms': job_sum / jobs / 1e3 if jobs else None, 'max_ms': job_max / 1e3,
            'p50_ms': percentile(histogram, jobs, 0.5), 'p90_ms': percentile(histogram, jobs, 0.9),
            'p99_ms': percentile(histogram, jobs, 0.99), 'p999_ms': percentile(histogram, jobs, 0.999),
            'under_256us': under, 'over_1s': over}
    if mode & 2:
        frame_us = 7500 if rate == 16000 else None
        result['hfp'] = {
            'encrypted': encrypted, 'bonded': bonded, 'connected': connected, 'disconnected': disconnected,
            'outages': outages, 'last_outage_status': outage_status,
            'rate': rate, 'voice_on': voice_on, 'voice_off': voice_off, 'audio_configs': audio_configs,
            'segments': segments, 'short_segments': short_segments, 'tone_failed': tone_failed,
            'tone_min_per_mille': tone_min, 'lossy_segments': lossy_segments,
            'frames': frames, 'lost_frames': lost, 'loss_markers': markers, 'dropped': dropped,
            'audio_s': audio_us / 1e6, 'expected_frames': audio_us // frame_us if frame_us else None,
            'frame_gap_max_ms': frame_gap_max / 1e3, 'events_max': events_max,
            'activation_to_audio_max_ms': activation_audio_max / 1e3}
    result['thermal'] = {'samples': thermal_samples, 'level_max': level_max, 'level_seconds': list(level_seconds),
                         'throttled_samples': throttled_samples, 'max_celsius': {
                             name: t / 1000 for name, t in zip(('cpub', 'ddr', 'npu', 'cpul', 'gpu'), temp_max)}}
    table = []
    for i in range(min(rows, ROWS)):
        r = ROW.unpack_from(payload, HEADER.size + i * ROW.size)
        table.append({'t_s': i * ROW_SECONDS, 'jobs': r[0], 'frames': r[1], 'lost': r[2], 'markers': r[3],
                      'level_max': r[4], 'throttled': r[5], 'activations': r[6], 'segments': r[7],
                      'max_celsius': [t / 10 for t in r[8:13]], 'job_max_ms': r[14] / 1e3,
                      'frame_gap_max_ms': r[15] / 1e3})
    result['rows'] = table
    result['passed'] = status == 0
    return result


def failures(result):
    return [] if result.get('passed') else ['status %s (%s), detail %s' % (
        result.get('status'), result.get('status_name'), result.get('detail'))]


CONFIG_MAGIC = 0x31504d43


def config(mode, seconds, segment_ms):
    return struct.pack('<4I4I', CONFIG_MAGIC, mode, seconds, segment_ms, 0, 0, 0, 0)


def main():
    if len(sys.argv) == 6 and sys.argv[1] == 'config':
        with open(sys.argv[5], 'wb') as handle:
            handle.write(config(*(int(v, 0) for v in sys.argv[2:5])))
        return
    if len(sys.argv) != 3 or sys.argv[1] != 'decode':
        raise SystemExit(__doc__)
    with open(sys.argv[2], 'rb') as handle:
        print(json.dumps(decode(handle.read()), indent=1))


if __name__ == '__main__':
    main()
