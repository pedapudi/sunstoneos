#!/usr/bin/env python3
"""Check that boot-once admission requires a measured watchdog recovery for every stage of the card boot chain.

tools/boot_chain.py is the shared WDT0 model: it classifies each arming as from mode 0 or as a re-arm without a disarm,
and grants a stage recovery only when the board has shown that arming expire in the same state. checks/card-fel-recovery.py
and checks/stage2-entry.py run the gate and stage-2 code and compare their armings with the table; this check covers
the model, the table's board records and the runner's refusal. docs/designs/card-boot-chain.md explains the chain.
"""
import argparse
import importlib.util
import json
from pathlib import Path
from types import SimpleNamespace

import harness  # Refuse disabled assertions, including on the documentation-only path.

ROOT = Path(__file__).resolve().parents[1]
KEY = 0x16aa0000


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    chain = module('check_boot_chain', 'tools/boot_chain.py')
    mode = chain.WDT_MODE
    cases = []

    # The WDT0 model: only keyed mode writes count, and an arming is from mode 0 only when WDT0 read disarmed before it.
    for name, writes, before, expected in (
            ('runner-arms-from-0', [(mode, KEY | 0x41)], 0, [(chain.FROM_ZERO, 0x41)]),
            ('rearm-over-retained-0x41', [(mode, KEY | 0xb1)], 0x41, [(chain.REARM, 0xb1)]),
            ('disarm-then-arm', [(mode, KEY), (mode, KEY | 0xb1)], 0x41, [(chain.FROM_ZERO, 0xb1)]),
            ('unkeyed-disarm-is-ignored', [(mode, 0), (mode, KEY | 0x41)], 0xb1, [(chain.REARM, 0x41)]),
            ('other-registers-ignored', [(0x02050018, KEY | 2), (0x02050010, KEY | 1)], 0, []),
            ('disarm-only', [(mode, KEY)], 0x41, [])):
        assert chain.armings(writes, before) == expected, (name, chain.armings(writes, before))
        cases.append('model-' + name)

    # Every board record the table cites exists in the evidence files.
    ids = set()
    for path in (ROOT / 'docs/evidence').glob('*.jsonl'):
        for line in path.read_text().splitlines():
            if line.strip():
                ids.add(json.loads(line).get('id'))
    for key, records in chain.MEASURED.items():
        assert key[2] in (chain.FEL, chain.AFTER_SRST, chain.AFTER_POWER_UP) and records and all(r.split(':')[0] in ids for r in records), key
    assert chain.REARM_MEASURED and all(r.split(':')[0] in ids for r in chain.REARM_MEASURED)
    cases.append('measured-armings-cite-board-records')

    # The runner starts ordinary boots by software reset. A power-up expiry alone cannot cover them.
    problems = chain.unproven()
    assert problems == [], problems
    assert {(s['arming'], s['mode'], s['expires']) for s in chain.STAGES} == {(chain.FROM_ZERO, 0xb1, chain.AFTER_SRST)}
    assert all(chain.recovery(s) == chain.MEASURED[(chain.FROM_ZERO, 0xb1, chain.AFTER_SRST)] for s in chain.STAGES)
    without = {k: v for k, v in chain.MEASURED.items() if k[2] != chain.AFTER_SRST}
    assert [p.split(' ')[0] for p in chain.unproven(measured=without)] == [s['name'] for s in chain.STAGES]
    assert chain.ACCEPTED == {}, 'An accepted risk is a coordinator decision with its reference, never a default'
    # The 2026-11-14 chain, with stage 2's 0x41 arming for the OS, stays refused.
    armed_os = chain.STAGES[:2] + (dict(chain.STAGES[2], mode=0x41),)
    assert [p.split(' ')[0] for p in chain.unproven(armed_os)] == ['os'], chain.unproven(armed_os)
    cases.append('srst-record-grants-the-one-arming-chain')

    # A run that stops in a stage (--boot-once-measure) is allowed when every earlier stage has a recovery, the stage
    # itself has one or is the only one without, and its arming has expired in a FEL session. The stopping stage 2 ends
    # the boot in the stage-2 row, which the software reset record covers.
    assert chain.measurable('stage2') is None and chain.measurable('boot0') is None
    assert 'no stage' in chain.measurable('gate')
    assert 'WDT0 expiry' in chain.measurable('os')
    assert 'every earlier stage has a recovery' in chain.measurable('stage2', measured=without)
    assert chain.measurable('os', stages=armed_os) is None
    rearmed_os = chain.STAGES[:2] + (dict(chain.STAGES[2], arming=chain.REARM),)
    assert 'without a disarm' in chain.measurable('os', stages=rearmed_os)
    fel_os = {k: v for k, v in chain.MEASURED.items() if k != (chain.FROM_ZERO, 0x41, chain.FEL)}
    assert 'has not shown expire in a FEL session' in chain.measurable('os', stages=armed_os, measured=fel_os)
    cases.append('stopping-run-needs-every-earlier-recovery')

    # An acceptance of that risk grants only armings that the board has shown to expire in a FEL session.
    accepted = {chain.AFTER_SRST: {'by': 'model fixture', 'date': '2026-11-13', 'reference': 'none'}}
    assert chain.unproven(accepted=accepted, measured=without) == []
    assert 'WDT0 expiry' in chain.measurable('os', accepted=accepted)
    rearmed = [dict(s, arming=chain.REARM) for s in chain.STAGES]
    assert len(chain.unproven(rearmed, accepted=accepted)) == len(rearmed)
    cases.append('accepted-boot0-risk-still-refuses-a-rearm')
    # A FEL measurement of the re-arm would grant it once the boot0 risk is resolved too.
    measured = dict(chain.MEASURED)
    measured.update({(chain.REARM, s['mode'], chain.FEL): ('fixture',) for s in chain.STAGES})
    assert chain.unproven(rearmed, measured=measured) and not chain.unproven(rearmed, measured=measured, accepted=accepted)
    cases.append('rearm-needs-a-measurement-and-the-boot0-risk-resolved')
    # The pre-fix chain (re-arms in the gate and stage 2) is what ran on 2026-11-13; with the current table it is refused
    # for both reasons.
    assert all('re-armed without a disarm' in p for p in chain.unproven(rearmed))
    # The re-arm conditions the board has not measured stay named in every refusal of a re-arm.
    assert chain.REARM_OPEN and all(c in p for p in chain.unproven(rearmed) for c in chain.REARM_OPEN)
    assert not any(c in p for p in problems for c in chain.REARM_OPEN)
    cases.append('pre-fix-chain-refused')

    # The runner refuses a boot-once run before it reads the slot manifest while a stage has no measured recovery.
    images = module('check_chain_board_images', 'tools/board_images.py')
    try:
        images.boot_once_slot(SimpleNamespace(boot_once_measure='os', approved_by='coordinator'))
    except ValueError as error:
        assert 'every earlier stage' in str(error) and 'boot0, stage2' in str(error), error
    else:
        raise AssertionError('A WDT0 start borrowed recovery from a different reset')
    cases.append('wdt0-start-needs-its-own-recovery')
    real = images.load
    images.load = lambda name, path: SimpleNamespace(unproven=lambda: chain.unproven(armed_os)) \
        if path.name == 'boot_chain.py' else real(name, path)
    try:
        images.boot_once_slot(SimpleNamespace(image=args.output / 'absent.elf', boot_once_slot=args.output / 'absent.json'))
    except ValueError as error:
        assert 'no measured watchdog recovery' in str(error) and str(error).split('. ', 1)[1].startswith('os ('), error
    else:
        raise AssertionError('A boot-once run was admitted while a chain stage has no measured recovery')
    finally:
        images.load = real
    # With today's chain the refusal is gone and the manifest is read next.
    try:
        images.boot_once_slot(SimpleNamespace(image=args.output / 'absent.elf', boot_once_slot=args.output / 'absent.json'))
    except (FileNotFoundError, ValueError) as error:
        assert 'no measured watchdog recovery' not in str(error), error
    cases.append('runner-refuses-boot-once')

    (args.output / 'result.json').write_text(json.dumps({'passed': True, 'physical_access': False, 'cases': cases,
                                                         'unproven': problems}, indent=2) + '\n')
    print('PASS card boot chain: %d cases; without a measured recovery: %s' % (
        len(cases), ', '.join(p.split(' ')[0] for p in problems) or 'none'))


if __name__ == '__main__':
    main()
