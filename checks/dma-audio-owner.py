#!/usr/bin/env python3
"""Exercise the real DMA0 and I2S0 straight-line device owner on the host under ASan/UBSan."""
import argparse
import json
import runpy
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = [
    'apps/os/dma.c', 'apps/os/dma-internal.h', 'apps/os/audio.c', 'apps/os/audio-stream.h', 'apps/os/display-audio-if.h',
    'apps/i2s-loopback/main.c', 'apps/i2s-loopback/loopback.h', 'apps/i2s-loopback/host.py',
    'apps/os/capture.c', 'apps/os/capture.h', 'apps/os/quiesce.c', 'apps/os/device-owner.h',
    'drivers/dma/a733_dma.c', 'drivers/audio/a733_i2s.c', 'drivers/clock/a733_clock_leases.c',
    'include/a733_dma.h', 'include/a733_dma_regs.h', 'include/a733_i2s.h', 'include/sunstone_dma.h', 'include/sunstone_cache_line.h',
    'include/sunstone_app.h', 'include/sunstone_audio_stream.h', 'checks/dma-audio-owner.c',
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    binary = out / 'dma-audio-owner'
    sources = [
        ROOT / 'checks/dma-audio-owner.c',
        ROOT / 'drivers/dma/a733_dma.c',
        ROOT / 'drivers/audio/a733_i2s.c',
        ROOT / 'drivers/clock/a733_clock_leases.c',
    ]
    includes = [
        ROOT / 'include',
        ROOT / 'apps/os',
        ROOT / 'checks/usb-diagnostic-protocol/include',
    ]
    cmd = [
        'clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-function', '-Wno-unused-parameter',
        '-fsanitize=address,undefined',
        *['-I' + str(p) for p in includes],
        *[str(s) for s in sources],
        '-o', str(binary),
    ]
    subprocess.run(cmd, check=True)
    reports = out / 'loopback.bin'
    res = subprocess.run([str(binary), str(reports)], capture_output=True, text=True)
    (out / 'run.log').write_text(res.stdout + res.stderr)
    if res.returncode != 0:
        print(res.stdout)
        print(res.stderr)
        raise SystemExit(res.returncode)
    decoder = runpy.run_path(str(ROOT / 'apps/i2s-loopback/host.py'))
    data = reports.read_bytes()
    assert len(data) == 9 * 48
    for i in range(9):
        record = decoder['decode'](data[i * 48:(i + 1) * 48])
        assert record['channels'] == (1 if i in (0, 6) else 2), record
        assert record['stream_periods'] == (4 if i >= 6 else 0), record
        if i < 2 or i >= 6:
            assert record['queue_buffered_words'] == 64 - record['channels'] and not record['drain_buffered_words']
        assert bool(decoder['failures'](record)) == (2 <= i < 6), record
    print(res.stdout.strip())
    (out / 'result.json').write_text(json.dumps({
        'passed': True,
        'physical_access': False,
        'suites': 11,
    }, indent=2) + '\n')


if __name__ == '__main__':
    main()
