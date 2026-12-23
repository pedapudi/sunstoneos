#!/usr/bin/env python3
"""Check software timers and explicit tick advances on the periodic QEMU OS clock."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import importlib.util
from pathlib import Path
from harness import available_gib

CHECK_INPUTS = ['checks/qemu-os-boot.py', 'checks/qemu-os/clock-api-*',
                'kernel/scheduler/*', 'patches/freertos-*.patch', 'platform/qemu-os/*']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    output = parser.parse_args().output.resolve()
    assert available_gib() is None or available_gib() >= 32, '32 GiB free required before build'
    root = Path(__file__).resolve().parents[1]
    spec = importlib.util.spec_from_file_location('clock_qemu', root/'checks/qemu-os-boot.py')
    qemu = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(qemu)
    qemu.ThreadPoolExecutor = lambda max_workers: ThreadPoolExecutor(max_workers=min(8, max_workers))
    output.mkdir(parents=True, exist_ok=True)

    image = qemu.Image(output, extra_defines=['-DSS_SCHED_CLOCK_TEST_TIMERS=1'])
    app = image.application('clock-api', ['checks/qemu-os/clock-api-main.c'])
    elf = image.build(app, wraps=['vApplicationIRQHandler'])
    volume = qemu.bench_volume([])
    contract = qemu.contract_for(elf, volume)
    log = output/'clock-api.log'
    text, status, seconds = qemu.boot(elf, contract, volume, qemu.scenario(limit_ms=8000), log)
    case = qemu.Case('scheduler-clock-apis', text, status, seconds, log)
    case.clean()
    case.require(case.finished is not None, 'timer/API application did not finish')
    data = bytes.fromhex(case.finished['result'])
    assert data == b'PASS scheduler explicit advance and auto-reload timer', data
    print('PASS periodic CPU0 tick, additive catch-up and software timer restart across 2^32 ticks')


if __name__ == '__main__':
    main()
