#!/usr/bin/env python3
"""Check the SunstoneOS TCP on the host: scripted segment exchanges for each RFC behaviour, then the two-endpoint
simulation under the chip's measured burst pattern, with loss, reordering and a dropping bottleneck queue, then the
bottleneck simulation of the congestion controls (docs/designs/tcp-bbr.md).

The bottleneck simulation's claims, at 300 Mbit/s with a 7 ms round trip: with 0.2% random loss BBR carries at least
three quarters of what the link can and at least three times what CUBIC does; a BBR flow that shares a 32-packet queue
with a CUBIC flow leaves it at least 35% of the goodput and keeps no standing queue; and after the rate falls to a
third, BBR carries 90% of the new rate with the queue drained."""
import argparse
from pathlib import Path
import re
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
SOURCES = ['network/tcp/tcp.c', 'network/tcp/tcp_in.c', 'network/tcp/tcp_out.c', 'network/tcp/tcp_loss.c',
           'network/tcp/tcp_cc.c', 'network/tcp/tcp_rate.c', 'network/tcp/tcp_bbr.c']
CHECK_INPUTS = ['network/tcp', 'checks/net-tcp.c', 'checks/net-tcp-sim.c', 'checks/net-tcp-bottleneck-sim.c']
# Simulation scenarios: (name, arguments). Each run checks every byte delivered; the lossless upload must also keep the
# chip fed, which is the TCP's whole job when the chip is the bottleneck.
SCENARIOS = [
    ('upload', []),
    ('upload-loss', ['--loss', '0.01']),
    ('upload-reorder', ['--reorder', '0.02']),
    ('upload-cubic-loss', ['--loss', '0.01', '--cc', 'cubic']),
    ('download', ['--download']),
    ('download-ack-per-segment', ['--download', '--ack-per-segment']),
    ('download-loss', ['--download', '--loss', '0.01']),
    ('download-reorder', ['--download', '--reorder', '0.02']),
    ('upload-bbr', ['--cc', 'bbr']),
    ('upload-bbr-loss', ['--loss', '0.002', '--cc', 'bbr']),
    ('upload-bbr-reorder', ['--reorder', '0.02', '--cc', 'bbr']),
    ('download-bbr', ['--download', '--cc', 'bbr']),
    ('download-bbr-loss', ['--download', '--loss', '0.002', '--cc', 'bbr']),
]
CAPACITY = 300 * 1448 / 1500    # Mbit/s of data that 1,448-byte segments carry through a 300 Mbit/s bottleneck.


def phases(out):
    """The bottleneck simulation's phases: total goodput, queue-time percentiles in ms, and each flow's goodput."""
    result = []
    for line in out.splitlines():
        m = re.match(r'phase .*goodput ([\d.]+) Mbit/s; queue time p10 ([\d.]+), p50 ([\d.]+), p99 ([\d.]+) ms', line)
        if m:
            result.append({'goodput': float(m[1]), 'p10': float(m[2]), 'p50': float(m[3]), 'p99': float(m[4]),
                           'flows': []})
        m = re.match(r'  flow \d+ (\w+) +([\d.]+) Mbit/s', line)
        if m:
            result[-1]['flows'].append((m[1], float(m[2])))
    return result


def run(command, log):
    result = subprocess.run(command, capture_output=True, text=True, env={**harness.environment(), **harness.SANITIZER_ENV})
    log.write_text(result.stdout + result.stderr)
    print(result.stdout + result.stderr, end='')
    result.check_returncode()
    return result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--seconds', default='10', help='simulated seconds per scenario')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    sources = [str(ROOT / s) for s in SOURCES]
    flags = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-g']
    tests = args.output / 'net-tcp'
    sim = args.output / 'net-tcp-sim'
    run([str(harness.CLANG), *flags, '-O1', *harness.SANITIZE, str(ROOT / 'checks/net-tcp.c'), *sources, '-o', str(tests)],
        args.output / 'build-tests.log')
    run([str(harness.CLANG), *flags, '-O2', str(ROOT / 'checks/net-tcp-sim.c'), *sources, '-o', str(sim)],
        args.output / 'build-sim.log')
    bottleneck = args.output / 'net-tcp-bottleneck-sim'
    run([str(harness.CLANG), *flags, '-O2', str(ROOT / 'checks/net-tcp-bottleneck-sim.c'), *sources, '-o',
         str(bottleneck)], args.output / 'build-bottleneck.log')
    run([str(harness.CLANG), *flags, '-O1', *harness.SANITIZE, str(ROOT / 'checks/net-tcp-bottleneck-sim.c'), *sources,
         '-o', str(bottleneck) + '-asan'], args.output / 'build-bottleneck-asan.log')
    out = run([str(tests)], args.output / 'tests.log')
    assert 'PASS: all' in out and 'FAIL' not in out
    # One short simulation under the sanitizers covers the code paths the scenarios take.
    run([str(harness.CLANG), *flags, '-O1', *harness.SANITIZE, str(ROOT / 'checks/net-tcp-sim.c'), *sources, '-o',
         str(sim) + '-asan'], args.output / 'build-sim-asan.log')
    for name, extra in (('asan-upload-loss-reorder', ['--loss', '0.01', '--reorder', '0.02']),
                        ('asan-download-loss', ['--download', '--loss', '0.01'])):
        out = run([str(sim) + '-asan', '--seconds', '2', *extra], args.output / f'sim-{name}.log')
        assert 'verified' in out, name
    for name, extra in SCENARIOS:
        out = run([str(sim), '--seconds', args.seconds, *extra], args.output / f'sim-{name}.log')
        assert 'verified' in out, name
        if name in ('upload', 'upload-bbr'):
            short = float(re.search(r'([\d.]+)% found fewer frames', out).group(1))
            assert short < 5, f'the lossless upload left the chip short of frames in {short}% of releases'

    def bottleneck_run(name, extra, binary=bottleneck):
        out = run([str(binary), *extra], args.output / f'bottleneck-{name}.log')
        assert 'verified' in out and 'FAIL' not in out, name
        return phases(out)

    # Under the sanitizers: two flows, random loss, a shallow queue and a rate change, which together take BBR
    # through every state.
    bottleneck_run('asan', ['--flows', 'bbr,cubic', '--loss', '0.002', '--queue', '32', '--seconds', '8',
                            '--rate-change', '4', '100'], str(bottleneck) + '-asan')
    # Random loss of 0.2%, a tenth of BBR's threshold: BBR carries most of the link, CUBIC what Mathis's formula allows.
    lossy = {cc: bottleneck_run(f'loss-{cc}', ['--flows', cc, '--loss', '0.002'])[0]['goodput'] for cc in ('bbr', 'cubic')}
    assert lossy['bbr'] >= 0.75 * CAPACITY and lossy['bbr'] >= 3 * lossy['cubic'], lossy
    # A queue of 32 packets, 1.28 ms at the bottleneck rate, shared with a CUBIC flow. Starving it would show as a
    # small share; a standing queue as a 10th percentile of queue time near the full queue's.
    shared = bottleneck_run('shared', ['--flows', 'bbr,cubic', '--queue', '32', '--seconds', '40', '--phases', '5'])[0]
    share = dict(shared['flows'])['cubic'] / shared['goodput']
    assert share >= 0.35 and shared['p10'] <= 0.25 * 1.28 and shared['goodput'] >= 0.9 * CAPACITY, shared
    # The rate falls to a third at 10 s. Two probing cycles later the bandwidth filter has forgotten the old rate.
    drop = bottleneck_run('rate-drop', ['--flows', 'bbr', '--rate-change', '10', '100', '--phases', '2,10,14'])
    assert drop[0]['goodput'] >= 0.9 * CAPACITY, drop
    assert drop[2]['goodput'] >= 0.9 * CAPACITY / 3 and drop[2]['p50'] <= 0.1 * 256 * 0.12, drop
    print('PASS: net-tcp')


if __name__ == '__main__':
    main()
