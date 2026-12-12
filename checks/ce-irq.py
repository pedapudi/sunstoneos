#!/usr/bin/env python3
"""Verify A733 CE completion interrupt (INTID 200) driver with real FreeRTOS and CE core."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import host_rtos
from harness import environment

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'checks/ce-irq.py', 'checks/ce-irq.c',
    'drivers/crypto/a733_ce_events.c', 'include/a733_ce_events.h',
    'drivers/crypto/a733_ce.c', 'include/a733_ce.h',
    'drivers/clock/a733_clock_leases.c', 'include/a733_clock_leases.h',
    'runtime/deadline.c', 'include/sunstone_deadline.h',
]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    units = ['checks/ce-irq.c', 'drivers/crypto/a733_ce.c', 'drivers/clock/a733_clock_leases.c', 'runtime/deadline.c']
    exe = host_rtos.build(args.output / 'real', units, 'ce-irq', includes=[ROOT / 'drivers/crypto'])
    r = subprocess.run([str(exe)], text=True, capture_output=True, env=environment(), timeout=30)
    (args.output / 'real.log').write_text(r.stdout + r.stderr)
    assert r.returncode == 0, r.stderr

    # Mutation: removing the post-unmask CE_ISR_NS check must fail the completion-racing-unmask case.
    source = (ROOT / 'drivers/crypto/a733_ce_events.c').read_text()
    needle = 'const int status=a733_ce_wait_status(e->engine);'
    assert source.count(needle) == 1
    mutant_dir = args.output / 'mutant-inc'
    mutant_dir.mkdir(parents=True, exist_ok=True)
    (mutant_dir / 'a733_ce_events.c').write_text(source.replace(needle, 'const int status=0;'))
    mexe = host_rtos.build(args.output / 'mutant', units, 'ce-irq-mutant', includes=[mutant_dir])
    mr = subprocess.run([str(mexe)], text=True, capture_output=True, env=environment(), timeout=30)
    (args.output / 'mutant.log').write_text(mr.stdout + mr.stderr)
    assert mr.returncode != 0, 'unmask-race check did not catch missing CE_ISR_NS re-read'

    record = {
        'passed': True,
        'physical_access': False,
        'unmask_race_mutation_rejected': True,
        'source_sha256': {p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest() for p in CHECK_INPUTS},
    }
    (args.output / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print(r.stdout.strip())


if __name__ == '__main__':
    main()
