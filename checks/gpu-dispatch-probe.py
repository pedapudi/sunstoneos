#!/usr/bin/env python3
"""Check the GPU dispatch sample layout, clock conversion, 8-stage attribution and 1/8/64 batch decoder."""
import importlib.util
from pathlib import Path
import struct


path = Path(__file__).resolve().parents[1] / 'apps/gpu-fast/host.py'
spec = importlib.util.spec_from_file_location('gpu_fast_host', path)
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)

# Dispatch attribution across all four cohorts.
header = host.DISPATCH_HEADER.pack(0x31464750, 5, 0, 32, 24000000, 64, 8, 520)
ordinary = [2300, 2360, 2440, 3550, 3650, 3700] + [0] * 30
measured = [
    2300, 2360, 3660, 3600, 0, 3700,
    2405, 2424, 2430,
    2420, 2470,
    2450, 2490,
    3560, 3580,
    107680, 138400, 74400, 900, 256 << 20,
    2399, 2401, 1000, 1 << 26, 3, 60,
    3628, 3630, 1200, (1 << 23) | (1 << 10), 1, 61, 10, 1_000_000_000, 1, 1,
]
pack = lambda row: host.DISPATCH_ROW.pack(*row)
incomplete = measured.copy()
incomplete[15:17] = (0, 0)
full = header + pack(ordinary) * 32 + pack(measured) * 63 + pack(incomplete) + pack(measured) * 32
decoded = host.decode(full)
assert len(full) == 32800
assert decoded['version'] == 5 and decoded['total_gpu_jobs'] == 200 and decoded['verified_words'] == 520
assert decoded['ordinary_warm']['submit_wall_us']['p50'] > 0
assert decoded['ordinary_warm']['submit_return_to_irq_us']['p50'] > 0
assert decoded['ordinary_warm']['irq_to_wake_us']['p50'] > 0
assert decoded['ordinary_warm']['irq_to_wait_us']['p50'] > 0
assert decoded['timed_warm']['stage_to_kick_us']['p50'] > 0
assert decoded['timed_warm']['kick_to_cccb_upper_us']['p50'] > 0
assert 'post_to_timeline_us' in decoded['timed_warm']
assert decoded['timed_warm']['timeline_to_irq_us']['p50'] > 0
assert decoded['timed_warm']['state'][0]['apm_ms'] == 10

assert decoded['timed_warm']['complete_phase_samples'] == 32
assert decoded['timed_idle']['complete_phase_samples'] == 31
assert decoded['timed_switch']['state'][0]['after'][0]['executed_delta'] == 1
assert decoded['timed_warm']['kick_to_kccb_lower_us']['p50'] < 0
assert decoded['timed_warm']['kick_to_kccb_upper_us']['p50'] > 0
assert not decoded['timed_warm']['state'][0]['usc_running_before']
assert decoded['timed_warm']['state'][0]['after'][0]['usc_running']
assert abs(decoded['timed_warm']['kick_to_pre_us']['p50'] - 6.56) < 0.06
assert decoded['timed_warm']['pre_minus_kccb_read_us']['p50'] > 4
assert decoded['timed_warm']['pre_to_post_us']['p50'] == 30.72
assert 'kick_to_pre_us' not in decoded['ordinary_warm']

# Benchmark record decoding (1, 8, and 64 dispatches per submission).
bench = struct.pack('<40I',
    0x31464750, 5, 0, 10000, 24000000, 10000, 10000, (10000 << 16) | 10000,
    2200, 2400, 2600, 80, 100, 120, 140, 180, 220,
    24_000_000, 1_200_000, 4, 64, 90, 110, 130,
    1900, 2100, 2300,
    10000, 3_600_000, 240_000, 8, 520,
    9984, 600_000, 180_000, 0,
    3, 8, 8, 55)
dec_bench = host.decode(bench)
assert len(bench) == 160
assert dec_bench['version'] == 5 and dec_bench['priority'] == 'normal'
# Word 35 carries enum ss_accel_priority from include/sunstone_accel_priority.h, before firmware translation.
for code, name in ((1, 'low'), (2, 'high')):
    record = bytearray(bench)
    struct.pack_into('<I', record, 35 * 4, code)
    assert host.decode(record)['priority'] == name
assert dec_bench['busy_retries'] == 3 and dec_bench['last_phase'] == 8 and dec_bench['last_slot'] == 55
assert dec_bench['batch8_us_per_job'] == 15.0
assert dec_bench['batch64_us_per_job'] == 2.504
assert dec_bench['total_gpu_jobs'] == 40056

assert host.decode(struct.pack('<40I', 0x31464750, 5, 0, 0, 24000000, *([0] * 35)))['total_gpu_jobs'] == 0
for invalid in (full[:-1], bench[:-4], header + pack(measured) * 128,
                full[:4] + struct.pack('<I', 4) + full[8:], bench[:4] + struct.pack('<I', 3) + bench[8:]):
    try:
        host.decode(invalid)
    except ValueError:
        continue
    raise AssertionError('accepted invalid dispatch or benchmark record')
print('PASS GPU dispatch probe wire layout (v5), 8-stage attribution, and 1/8/64 batch decoder')
