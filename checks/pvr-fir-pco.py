#!/usr/bin/env python3
"""Check the actual Vulkan filter's recurrence unrolling and dual FMAD groups."""

import argparse
from pathlib import Path
import re

GATE_WAIVED = ('inputs | needs the pinned Mesa Vulkan ICD captures for '
               'apps/vulkan-compute-transfer/filter.comp')


def capture(path):
    log = path.read_text()
    stats, = re.findall(r'^CS shader: (\d+) code size, (\d+) scratch size, '
                        r'(\d+) spill count, (\d+) temp count, \d+ vtxin count, '
                        r'(\d+) loop count, (\d+) inst group count', log, re.M)
    _, final = log.split('shader ir after passes:\n', 1)
    return tuple(map(int, stats)), final.split('\nCS shader:', 1)[0]


def check_groups(ir, taps):
    # Mesa's P0/P1 result routing assigns FT0 to W1 and FT1 to W0.
    dual = [line for line in ir.splitlines() if 'p1: fmad ' in line]
    assert len(dual) == 2 * taps, 'Expected two dual FMADs per RGBA tap'
    for group in dual:
        sources, ops = group.split(' p0: ', 1)
        regs = dict(re.findall(r'(s\d) = (r\d+)', sources))
        w0, w1 = re.search(r'w0 = (r\d+), w1 = (r\d+)', ops).groups()
        assert 'is4 = ft1, is5 = ft0' in sources
        assert re.search(r'^fmad ft0, s0, s1, s2; p1: fmad ft1, s3, s4, s5;', ops)
        assert w0 != w1
        assert w0 not in {regs.get(slot) for slot in ('s0', 's1', 's2')}
        assert w1 not in {regs.get(slot) for slot in ('s3', 's4', 's5')}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('dont_unroll', type=Path)
    args = parser.parse_args()
    baseline, baseline_ir = capture(args.baseline)
    candidate, candidate_ir = capture(args.candidate)
    fallback, fallback_ir = capture(args.dont_unroll)
    assert baseline[4] == 1 and 'loop L' in baseline_ir
    assert candidate[1:3] == (0, 0), 'Unrolled filter spilled its accumulators'
    assert candidate[4] == 0 and 'loop L' not in candidate_ir
    assert fallback[4] == 1 and 'loop L' in fallback_ir
    check_groups(candidate_ir, taps=32)
    print(f'PASS Vulkan filter unroll, double FMAD and explicit loop fallback, {candidate[0]} bytes')


if __name__ == '__main__':
    main()
