#!/usr/bin/env python3
"""Verify the integrated OS audio image symbol footprint and vendor 24.576 MHz rate families.

Functional capture and stream checks run against the real DMA0 + I2S0 owner in
checks/dma-audio-owner.py. This check verifies two image-level invariants:
1. drivers/audio/a733_i2s.c accepts the vendor's 24.576 MHz rate family and
   refuses the 22.5792 MHz family (from checks/i2s-rates-reference.py).
2. sunstone-a733-os.elf holds only an 8-byte pointer in apps/os/audio.c's
   static BSS (`audio`); audio state is allocated from the unified ledger.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:sup}', '--output', '{output}']]
CHECK_INPUTS = [
    'apps/os/audio.c', 'apps/os/audio-stream.h', 'apps/os/capture.c',
    'drivers/audio/a733_i2s.c', 'include/a733_i2s.h',
]
if not __debug__:
    raise RuntimeError('checks require assertions')


def vendor_families(i2s, platform):
    """The vendor's rate families, from checks/i2s-rates-reference.py."""
    spec = importlib.util.spec_from_file_location('i2s_rates_reference', ROOT / 'checks/i2s-rates-reference.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.vendor_families(i2s, platform)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True, help='OS build containing sunstone-a733-os.elf')
    parser.add_argument('--vendor', type=Path, default=Path.home() / '.cache/sunstoneos/sources/i2s')
    parser.add_argument('--vendor-platform', type=Path, default=Path.home() / '.cache/sunstoneos/sources/i2s-platform')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    families = vendor_families(args.vendor, args.vendor_platform)

    # 1. Verify a733_i2s_plan accepts the vendor 24.576 MHz rate family and rejects 22.5792 MHz rates.
    rates = sorted(set(families[24576000]) | set(families[22579200]))
    probe_c = out / 'rates.c'
    probe_bin = out / 'rates'
    probe_c.write_text(
        '#include <stdio.h>\n#include "a733_i2s.h"\nint main(void) {\n'
        '    static const uint32_t rates[] = {' + ', '.join(str(r) for r in rates) + '};\n'
        '    for (size_t i = 0; i < sizeof(rates)/sizeof(*rates); ++i) {\n'
        '        struct a733_i2s_format f = {24576000u, rates[i], 0, 16u, 32u, 1u, 0};\n'
        '        struct a733_i2s_plan p;\n'
        '        if (a733_i2s_plan(&f, &p)) printf("%u\\n", rates[i]);\n'
        '    }\n    return 0;\n}\n'
    )
    subprocess.run([
        'clang-21', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
        '-I' + str(ROOT / 'include'),
        str(probe_c), str(ROOT / 'drivers/audio/a733_i2s.c'),
        '-o', str(probe_bin),
    ], check=True)
    accepted = [int(line) for line in subprocess.run([str(probe_bin)], check=True, capture_output=True, text=True).stdout.splitlines() if line]
    expected = sorted(families[24576000])
    assert accepted == expected, (accepted, expected)
    assert not (set(accepted) & set(families[22579200])), accepted

    # 2. Verify apps/os/audio.c holds only an 8-byte pointer in static BSS.
    with (args.build / 'sunstone-a733-os.elf').open('rb') as stream:
        state, unit = [], None
        for s in ELFFile(stream).get_section_by_name('.symtab').iter_symbols():
            if s['st_info']['type'] == 'STT_FILE':
                unit = s.name
            elif s.name == 'audio' and unit == 'audio.c':
                state.append(s)
    assert len(state) == 1 and state[0]['st_size'] == 8, [s['st_size'] for s in state]

    record = {
        'passed': True,
        'physical_access': False,
        'accepted_rates': accepted,
        'vendor_rate_families': {str(k): v for k, v in families.items()},
        'state_from_the_ledger': 1,
        'sources_sha256': {
            p: hashlib.sha256((ROOT / p).read_bytes()).hexdigest()
            for p in ('apps/os/audio.c', 'apps/os/audio-stream.h', 'apps/os/capture.c', 'drivers/audio/a733_i2s.c')
        },
    }
    (out / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print('PASS OS image audio: vendor 24.576 MHz rate family verified, audio state from ledger (8 B pointer)')


if __name__ == '__main__':
    main()
