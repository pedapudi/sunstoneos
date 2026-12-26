#!/usr/bin/env python3
"""Check the accel-overlap counter decoder (apps/accel-overlap/host.py) against records written through the C layout of
result.h: a modeled run of each outcome of the relu at 144 values per row with a 320-byte output stride decodes with
every check in range and that outcome decided, counts that fit no outcome leave it open, a control that misses voids
it, and a stale or missing sample fails a check. The sustained sweep checks every worker and engine each second."""
import argparse
import importlib.util
from pathlib import Path
import runpy
import struct
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / 'apps/accel-overlap'


def load_host():
    spec = importlib.util.spec_from_file_location('accel_overlap_host', APP / 'host.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    writer = args.output / 'writer'
    subprocess.run(['clang-21', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-I' + str(APP),
                    str(ROOT / 'checks/accel-overlap-counters.c'), '-o', str(writer)], check=True,
                   env={**harness.environment(), 'TMPDIR': str(args.output)})
    host = load_host()
    results = []

    def record(name, form, control=1.0):
        path = args.output / (name + '.bin')
        subprocess.run([str(writer), str(path), form, str(control)], check=True)
        raw = bytearray(path.read_bytes())
        if len(raw) != host.COUNTERS_BYTES:
            raise SystemExit(f'FAIL record holds {len(raw)} bytes, the decoder expects {host.COUNTERS_BYTES}')
        return raw

    def decoded(name, raw):
        r = host.decode(bytes(raw))
        misses = [c['name'] for c in r['checks'] if not c['ok']]
        results.append({'case': name, 'misses': misses, 'models': r['models']})
        return r, misses

    # Each outcome of the stride graph decodes with every check in range and that outcome decided.
    for arg, form in (('a125', 'alignment-1.25'), ('beats', 'alignment-beats'), ('tile', 'tile')):
        r, misses = decoded(form, record(form, arg))
        if misses or r['models']['npu']['form'] != form:
            raise SystemExit(f'FAIL {form}: misses {misses}, models {r["models"]}')
        print(f'{form}: {len(r["checks"])} checks in range, outcome {form}')
    # Counts that fit no outcome leave the decision open.
    r, misses = decoded('none', record('none', 'none'))
    if misses != ['npu stride outcome decided'] or r['models']['npu']['form'] != 'none':
        raise SystemExit(f'FAIL none: misses {misses}, models {r["models"]}')
    print('none: only the decision check misses')
    # A control 3% off voids the decision even when the stride graph fits an outcome.
    r, misses = decoded('void', record('void', 'a125', 1.03))
    if r['models']['npu']['form'] != 'void' or 'npu-w176 dt_wr per job' not in misses:
        raise SystemExit(f'FAIL void: misses {misses}, models {r["models"]}')
    print('void: the control miss voids the alignment outcome')
    base = host.COUNTERS_BYTES - 8 * 808
    # A pre sample that already shows its own period: phase 1, period 3, port 6 data reads.
    raw = record('stale', 'a125')
    pre = base + 808 * 1 + 168 + 64 * 2 + 16 + 4 * 2
    post = base + 808 * 1 + 168 + 64 * (5 + 2) + 16 + 4 * 2
    raw[pre:pre + 4] = raw[post:post + 4]
    _, misses = decoded('stale', raw)
    if 'gpu-per-lane port 6 pre samples that are not the previous period' not in misses:
        raise SystemExit(f'FAIL stale pre sample decoded in range: {misses}')
    print('stale: refused')
    # A phase with nine samples.
    raw = record('short', 'a125')
    at = base + 808 * 3 + 40
    raw[at:at + 4] = (9).to_bytes(4, 'little')
    _, misses = decoded('short', raw)
    if 'samples per phase' not in misses:
        raise SystemExit(f'FAIL nine samples decoded in range: {misses}')
    print('short: refused')
    # A minute of progress can be valid even when the old performance
    # predictions miss. The earlier sweep retains its three-second check.
    for mode in ('sweep', 'v7', 'v9', 'sustained'):
        path = args.output / (mode + '.bin')
        subprocess.run([str(writer), str(path), mode], check=True)
        raw = path.read_bytes()
        r = host.decode(raw)
        assert host.failures(r) == []
        duration, = [c for c in r['checks'] if 'longest ms' in c['name']]
        assert duration['ok'] and duration['high'] == 3000
        if mode == 'sweep':
            assert 'progress' not in r and duration['value'] == 1002.083
        elif mode == 'v7':
            assert 'control' not in r and r['progress']['ok'] and r['progress']['intervals'] == 60
        elif mode == 'v9':
            assert 'segments' not in r['control'] and r['control']['deadlines_met']
            assert r['control']['core'] == 4
            big = bytearray(raw)
            struct.pack_into('<I', big, host.V7_BYTES + 28, 7)
            assert host.decode(big)['control']['core'] == 7 and not host.failures(host.decode(big))
    progress = r['progress']
    assert progress['ok'] and not r['in_range'] and progress['intervals'] == 60
    assert progress['minimum_per_interval'] == dict(ticks=23999760, gpu_jobs=20000, npu_jobs=30000,
        cpu2_sweeps=100, cpu3_sweeps=101, cpu4_sweeps=102, cpu5_sweeps=103, cpu7_sweeps=104)
    assert r['phases'][3]['gpu']['pipelined_ticks'] == 1440000000 - 120
    control = r['control']
    assert control['ok'] and control['deadlines_met'] and control['samples'] == 60000
    assert (control['wake_over_10us'], control['min_code'], control['max_code']) == (3, 112, 4095)
    assert control['wake']['p9999_us'] == 8.375 and control['response']['p9999_us'] == 25.625
    segments = control['segments']
    assert segments['paired'] == 59995 and segments['unpaired'] == 5
    assert segments['max_us'] == dict(to_vector=0.208, prologue=0.292, service=0.125, save=0.25,
                                      select=0.375, restore=0.25, cleanup=8.542)
    assert [row['release'] for row in segments['tail']] == [3, 5, 6, 2, 8, 7, 1]
    assert 'segments_us' not in segments['tail'][3]
    assert segments['tail'][0]['segments_us'] == segments['max_us']
    results.append({'case': 'sustained', 'progress': progress, 'control': control})

    # Late reads and skipped releases independently miss the deadline.
    start = host.V7_BYTES
    wake, response = start + 32, start + 64
    missed = bytearray(raw)
    struct.pack_into('<I', missed, start + 4, 1)
    struct.pack_into('<I', missed, response + 28, 24000)
    late = host.decode(missed)
    assert not host.failures(late) and not late['control']['deadlines_met']
    missed = bytearray(raw)
    for offset, value in ((start, 1), (wake, 59999), (response, 59999), (start + 20, 221)):
        struct.pack_into('<I', missed, offset, value)
    skipped = host.decode(missed)
    assert not host.failures(skipped) and not skipped['control']['deadlines_met']
    # Seven reads exceed the histogram, so p99.99 lies in the overflow.
    struct.pack_into('<I', missed, start + 4, 7)
    struct.pack_into('<I', missed, start + 24, 0xffffffff)
    struct.pack_into('<3I', missed, response, 59992, 0, 7)
    struct.pack_into('<I', missed, response + 28, 36000)
    trial = host.decode(missed)
    c = trial['control']
    assert not host.failures(trial) and not c['deadlines_met']
    assert (c['skipped'], c['late'], c['samples']) == (1, 7, 59999)
    assert c['response']['p9999_us'] is None and c['response']['max_us'] == 1500
    results.append({'case': 'missed', 'control': c})
    harness.refused(lambda: host.decode(raw[:start]), 'header')

    def reject(offset, value, reason):
        bad = bytearray(raw)
        struct.pack_into('<I', bad, offset, value)
        decoded = host.decode(bad)
        evidence = decoded['control' if offset >= start else 'progress']
        assert host.failures(decoded) == evidence['errors']
        assert not evidence['ok'] and any(reason in error for error in evidence['errors']), evidence

    assert control['core'] == 7
    reject(start + 28, 4, 'core')
    reject(host.V9_BYTES, 60000, 'pairing')
    reject(host.V9_BYTES + 4, 1, 'totals')
    tail = host.V9_BYTES + 64
    reject(tail, 5, 'slot')
    reject(tail + 8, 13, 'intervals')
    reject(tail + 12, 4, 'intervals')
    reject(tail + 4 + 6 * 32, 198, 'percentile')
    reject(start + 28, 5, 'core')
    reject(start + 16, 4096, 'ADC')
    reject(start + 4, 60001, 'release counts')
    reject(wake + 4, 1, 'incomplete wake')
    reject(response, 59999, 'incomplete response')
    reject(response + 12, 23, 'precedes wake')
    reject(start + 24, 0xffffffff, 'response overflow')
    reject(response + 28, 24000, 'response threshold')
    reject(wake + 28, 240, 'wake threshold')
    phase = 120 + 3 * 216
    middle = 1488 + 29 * 32
    for column in range(1, 8):
        offset = middle + column * 4
        reject(offset, struct.unpack_from('<I', raw, offset - 32)[0], 'did not advance')
    reject(middle, 31 * 24000000, 'outside its second')
    reject(middle + 4, 0xffffffff, 'did not advance')  # next GPU count appears to wrap
    reject(1488 + 59 * 32, 1440000000 - 1, 'outside its second')
    reject(phase + 200, 1, 'final counts')
    reject(phase + 8 + 68, 1, 'final counts')
    reject(phase + 96 + 80, 1, 'npu duration')
    reject(phase + 208, 1, 'stream or phase duration')
    try:
        host.decode(raw[:1488])
    except ValueError:
        pass
    else:
        raise SystemExit('FAIL truncated sustained result decoded as an ordinary sweep')
    print('Sustained sweeps passed progress, ADC sample, deadline and overflow checks.')
    # Same release stream and preempted task. CPU7 batches make progress
    # but contribute no memory traffic to the sustained phase.
    path = args.output / 'registers.bin'
    subprocess.run([str(writer), str(path), 'registers'], check=True)
    raw = path.read_bytes()
    trial = host.decode(raw)
    assert not host.failures(trial) and 'decision' not in trial and 'in_range' not in trial
    names = {c['name'] for c in trial['checks']}
    assert 'mismatches' in names and 'chase median rises with bandwidth' not in names
    assert not any(name.startswith('stream gb/s') for name in names)
    assert trial['phases'][3]['name'] == 'cores-2-5' and trial['phases'][3]['stream_sweeps'] == 60 * 406
    assert trial['phases'][4]['stream_mask'] == 16
    assert trial['control']['competitor'] == 'registers' and control['competitor'] == 'stream'
    assert trial['control']['segments'] == segments
    minimum = trial['progress']['minimum_per_interval']
    assert minimum['cpu7_register_batches'] == 104 and 'cpu7_sweeps' not in minimum
    reject(middle + 28, 29 * 104, 'did not advance')
    reject(phase + 200, 60 * 510, 'final counts')
    bad = bytearray(raw)
    struct.pack_into('<I', bad, 4, host.SUSTAINED_VERSION)
    harness.refused(lambda: host.decode(bad), 'streamed with set')
    results.append({'case': 'registers', 'progress': trial['progress'], 'control': trial['control']})
    path = args.output / 'pi.bin'
    subprocess.run([str(writer), str(path), 'pi'], check=True)
    raw = path.read_bytes()
    trial = host.decode(raw)
    assert not host.failures(trial) and trial['control']['deadlines_met']
    assert trial['control']['competitor'] == 'registers' and trial['control']['segments'] == segments
    assert trial['control']['pi'] == dict(matched=60000, min_command=-2048, max_command=2047)
    reject(host.SUSTAINED_BYTES, 0, 'replay count')
    reject(host.SUSTAINED_BYTES, 4097, 'invalid PI sample')
    reject(len(raw) - 4, 2050, 'command at release 60000')
    harness.refused(lambda: host.decode(raw[:host.SUSTAINED_BYTES]), 'header')
    print('Replayed 60,000 PI commands and rejected missing, invalid and mismatched samples.')
    # A timely RAM store can still reach the loopback interrupt at the deadline.
    path = args.output / 'loopback.bin'
    subprocess.run([str(writer), str(path), 'loopback'], check=True)
    decode = runpy.run_path(str(ROOT / 'apps/vision-control/host.py'))['decode_control']
    raw = path.read_bytes()
    control = decode(raw, 1)
    assert control['ok'] and not control['late'] and not control['deadlines_met']
    assert control['loopback'] == dict(edges=60000, late=1, release_to_irq_max_us=1000)
    assert not decode(raw, -1)['ok']
    path = args.output / 'thermal.bin'
    subprocess.run([str(writer), str(path), 'thermal'], check=True)
    raw = path.read_bytes()
    trial = host.decode(raw)
    assert trial['thermal']['ok'] and not host.failures(trial)
    assert trial['thermal']['marks']['cpu_step']['transitions'] == 6
    assert [p['name'] for p in trial['phases']] == ['heat', 'replay']
    results.append({'case': 'thermal', 'thermal': trial['thermal']})
    before, refused, step, recovered = (1200 + 64 * i for i in range(4))
    for offset, value, reason in (
            (before + 48, 42000, 'warm baseline'),
            (refused + 40, 1, 'stale'),
            (refused + 36, 2, 'CPU-only'),
            (step + 56, 119988, 'queue depth'),
            (step + 16, 800, 'voltages'),
            (recovered + 56, 119999, 'NPU drain'),
            (recovered + 12, 6 << 8, 'transitions'),
            (1456, 5000003, 'order'),
            (1456 + 16, 2, 'GPU acceptance'),
            (36, 0, 'CPU endpoints'),
            (48 + 12, 1, 'PLL_NPU'),
            (1456 + 20, 0, 'stream counts'),
            (120 + 216 + 184, 0, 'replay'),
            (120 + 216 + 8 + 76, 1, 'incorrect gpu work')):
        bad = bytearray(raw)
        struct.pack_into('<I', bad, offset, value)
        errors = host.failures(host.decode(bad))
        assert any(reason in error for error in errors), (reason, errors)
    print('thermal: fresh CPU trip, clock step, queue progress, recovery and replay checked')
    harness.save(args.output / 'result.json', {'physical_access': False, 'cases': results})


if __name__ == '__main__':
    main()
