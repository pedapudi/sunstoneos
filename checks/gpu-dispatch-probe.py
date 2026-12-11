#!/usr/bin/env python3
"""Check the GPU dispatch sample layout, clock conversion and missing observations."""
import importlib.util
from pathlib import Path


path = Path(__file__).resolve().parents[1] / 'apps/gpu-fast/host.py'
spec = importlib.util.spec_from_file_location('gpu_fast_host', path)
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)

header = host.DISPATCH_HEADER.pack(0x31464750, 4, 0, 32, 24000000, 64, 2, 130)
ordinary = [2300, 2360, 3700] + [0] * 25
measured = [
    2300, 2360, 3700, 2424, 2430, 2420, 2470, 107680, 138400, 74400, 900, 256 << 20,
    2399, 2401, 1000, 1 << 26, 3, 60,
    3628, 3630, 1200, (1 << 23) | (1 << 10), 1, 61, 0, 1_000_000_000, 1, 1,
]
incomplete = measured.copy()
incomplete[7:9] = (0, 0)
pack = lambda row: host.DISPATCH_ROW.pack(*row)
full = header + pack(ordinary) * 32 + pack(measured) * 63 + pack(incomplete) + pack(measured) * 32
decoded = host.decode(full)
assert len(full) == 24608
assert decoded['total_gpu_jobs'] == 194 and decoded['verified_words'] == 130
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
for invalid in (full[:-1], header + pack(measured) * 128):
    try:
        host.decode(invalid)
    except ValueError:
        continue
    raise AssertionError('accepted invalid dispatch record')
print('PASS GPU dispatch probe wire layout, calibration, and missing observations')
