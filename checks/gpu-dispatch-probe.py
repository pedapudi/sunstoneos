#!/usr/bin/env python3
"""Check the GPU dispatch sample layout, clock conversion, 8-stage attribution and 1/8/64 batch decoder."""
import importlib.util
from pathlib import Path
import struct


path = Path(__file__).resolve().parents[1] / 'apps/gpu-fast/host.py'
spec = importlib.util.spec_from_file_location('gpu_fast_host', path)
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)

# 1. Backward-compatible v4 dispatch record decoding.
header4 = host.DISPATCH_HEADER.pack(0x31464750, 4, 0, 32, 24000000, 64, 2, 130)
ordinary4 = [2300, 2360, 3700] + [0] * 25
measured4 = [
    2300, 2360, 3700, 2424, 2430, 2420, 2470, 107680, 138400, 74400, 900, 256 << 20,
    2399, 2401, 1000, 1 << 26, 3, 60,
    3628, 3630, 1200, (1 << 23) | (1 << 10), 1, 61, 0, 1_000_000_000, 1, 1,
]
incomplete4 = measured4.copy()
incomplete4[7:9] = (0, 0)
pack4 = lambda row: host.DISPATCH_ROW_V4.pack(*row)
full4 = header4 + pack4(ordinary4) * 32 + pack4(measured4) * 63 + pack4(incomplete4) + pack4(measured4) * 32
decoded4 = host.decode(full4)
assert len(full4) == 24608
assert decoded4['total_gpu_jobs'] == 194 and decoded4['verified_words'] == 130
assert decoded4['timed_warm']['complete_phase_samples'] == 32
assert decoded4['timed_idle']['complete_phase_samples'] == 31
assert decoded4['timed_switch']['state'][0]['after'][0]['executed_delta'] == 1
assert decoded4['timed_warm']['kick_to_kccb_lower_us']['p50'] < 0
assert decoded4['timed_warm']['kick_to_kccb_upper_us']['p50'] > 0
assert not decoded4['timed_warm']['state'][0]['usc_running_before']
assert decoded4['timed_warm']['state'][0]['after'][0]['usc_running']
assert abs(decoded4['timed_warm']['kick_to_pre_us']['p50'] - 6.56) < 0.06
assert decoded4['timed_warm']['pre_minus_kccb_read_us']['p50'] > 4
assert decoded4['timed_warm']['pre_to_post_us']['p50'] == 30.72
assert 'kick_to_pre_us' not in decoded4['ordinary_warm']

# 2. v5 dispatch record decoding with full 8-stage attribution (stage, KCCB, CCCB, PRE, POST, timeline, IRQ, wake).
header5 = host.DISPATCH_HEADER.pack(0x31464750, 5, 0, 32, 24000000, 64, 8, 520)
ordinary5 = [2300, 2360, 2440, 3550, 3650, 3700] + [0] * 30
measured5 = [
    2300, 2360, 3660, 3600, 0, 3700,
    2405, 2424, 2430,
    2420, 2470,
    2450, 2490,
    3560, 3580,
    107680, 138400, 74400, 900, 256 << 20,
    2399, 2401, 1000, (1 << 23) | (1 << 10), 1, 60,
    3628, 3630, 1200, (1 << 23) | (1 << 10), 1, 61, 10, 1_000_000_000, 1, 1,
]
pack5 = lambda row: host.DISPATCH_ROW_V5.pack(*row)
full5 = header5 + pack5(ordinary5) * 32 + pack5(measured5) * 96
decoded5 = host.decode(full5)
assert len(full5) == 32800
assert decoded5['version'] == 5 and decoded5['total_gpu_jobs'] == 200 and decoded5['verified_words'] == 520
assert decoded5['ordinary_warm']['submit_wall_us']['p50'] > 0
assert decoded5['ordinary_warm']['submit_return_to_irq_us']['p50'] > 0
assert decoded5['ordinary_warm']['irq_to_wake_us']['p50'] > 0
assert decoded5['ordinary_warm']['irq_to_wait_us']['p50'] > 0
assert decoded5['timed_warm']['stage_to_kick_us']['p50'] > 0
assert decoded5['timed_warm']['kick_to_cccb_upper_us']['p50'] > 0
assert 'post_to_timeline_us' in decoded5['timed_warm']
assert decoded5['timed_warm']['timeline_to_irq_us']['p50'] > 0
assert decoded5['timed_warm']['state'][0]['apm_ms'] == 10

# 3. v5 benchmark record decoding (1, 8, and 64 dispatches per submission).
bench5 = struct.pack('<40I',
    0x31464750, 5, 0, 10000, 24000000, 10000, 10000, (10000 << 16) | 10000,
    2200, 2400, 2600, 80, 100, 120, 140, 180, 220,
    24_000_000, 1_200_000, 4, 64, 90, 110, 130,
    1900, 2100, 2300,
    10000, 3_600_000, 240_000, 8, 520,
    9984, 600_000, 180_000, 0,
    3, 8, 8, 55)
dec_bench5 = host.decode(bench5)
assert len(bench5) == 160
assert dec_bench5['version'] == 5 and dec_bench5['priority'] == 'normal'
# Word 35 carries enum ss_accel_priority from include/sunstone_accel_priority.h, before firmware translation.
for code, name in ((1, 'low'), (2, 'high')):
    record = bytearray(bench5)
    struct.pack_into('<I', record, 35 * 4, code)
    assert host.decode(record)['priority'] == name
assert dec_bench5['busy_retries'] == 3 and dec_bench5['last_phase'] == 8 and dec_bench5['last_slot'] == 55
assert dec_bench5['batch8_us_per_job'] == 15.0
assert dec_bench5['batch64_us_per_job'] == 2.504
assert dec_bench5['total_gpu_jobs'] == 40056

for invalid in (full4[:-1], header4 + pack4(measured4) * 128, full5[:-1], bench5[:-4]):
    try:
        host.decode(invalid)
    except ValueError:
        continue
    raise AssertionError('accepted invalid dispatch or benchmark record')
print('PASS GPU dispatch probe wire layout (v4+v5), 8-stage attribution, and 1/8/64 batch decoder')
