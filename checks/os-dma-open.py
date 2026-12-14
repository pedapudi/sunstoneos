#!/usr/bin/env python3
"""Check the EL3 step that opens the OS's DMA0 (apps/os/dma-open.c) against a register model; no device access."""
import argparse
import json
from pathlib import Path
import subprocess

import host_rtos
from harness import environment

ROOT = Path(__file__).resolve().parents[1]
# The model supplies its own counter (the reset hold advances it), so the FreeRTOS shim is not linked; os.h is
# compiled for its declarations only.
GATE_RUNS = [['--out', '{output}']]
CHECK_INPUTS = ['apps/os/dma-open.c', 'apps/os/dma-open.h', 'apps/os/os.h', 'checks/os-dma-open.c']
CASES = ('secure-reset', 'nonsecure-reset', 'supervised', 'open-quiet', 'open-busy', 'mixed-gates', 'remote', 'pending',
         'i2s-live', 'audio', 'no-audio', 'audio-pll-live', 'deadline', 'security', 'fixture-resident')
# The returning lifetime: the ordinary image opens and closes DMA0; the fixture's EL3 owns it there instead.
RETURN = {False: ('return', 'return-drift', 'return-busy'), True: ('fixture-return',)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    includes = [ROOT / 'platform/a733-smp-cached', ROOT / 'apps/os', ROOT / 'apps/board']
    base = ['SUNSTONE_BOARD_SUPERVISED=1', 'SUNSTONE_A733_OS=1']
    rows = []
    # The ordinary image, and the returning I2S fixture's, whose EL3 owns DMA0 in its returning lifetime.
    for fixture in (False, True):
        binary = host_rtos.build(args.out, ['checks/os-dma-open.c', 'apps/os/dma-open.c'],
                                 'fixture' if fixture else 'ordinary',
                                 defines=base + (['SUNSTONE_A733_OS_AUDIO_RETURN=1'] if fixture else []),
                                 includes=includes, shim=False)
        for case in CASES + RETURN[fixture]:
            subprocess.run([str(binary), case], check=True, env=environment(), capture_output=True)
            rows.append({'fixture': fixture, 'case': case, 'passed': True})
    (args.out / 'results.json').write_text(json.dumps({'physical_access': False, 'rows': rows}, indent=2) + '\n')
    print('PASS %d DMA0 open cases; no device access' % len(rows))


if __name__ == '__main__':
    main()
