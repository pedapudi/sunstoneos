#!/usr/bin/env python3
"""Check the SunstoneOS TCP on the host: scripted segment exchanges for each RFC behaviour, then the two-endpoint
simulation under the chip's measured burst pattern, with loss, reordering and a dropping bottleneck queue."""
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
           'network/tcp/tcp_cc.c']
CHECK_INPUTS = ['network/tcp', 'checks/net-tcp.c', 'checks/net-tcp-sim.c']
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
]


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
        if name == 'upload':
            short = float(re.search(r'([\d.]+)% found fewer frames', out).group(1))
            assert short < 5, f'the lossless upload left the chip short of frames in {short}% of releases'
    print('PASS: net-tcp')


if __name__ == '__main__':
    main()
