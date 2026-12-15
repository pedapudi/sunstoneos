#!/usr/bin/env python3
"""Build and run the host model of the Type-C provider's interrupt wait (checks/typec-wait.c, apps/os/typec-wait.h).

Another task inside the pin manager or the ledgers, and other work on core 0, must only postpone the wait. A distributor
that never completes the line's disable, and a pin fault, must revoke the provider.

The model is built twice. The second build counts a busy pin manager as a pending distributor and must fail, which shows
that the cases can tell the two apart. No hardware is accessed."""
import argparse, json, subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
POSTPONED = ('armed-at-once', 'pins-busy-twice-around-a-preemption', 'pins-busy-10-ms',
             'distributor-pending-twice-around-a-preemption')
REVOKED = ('distributor-stalled', 'pin-fault')


def build_and_run(args, name, defines):
    model = args.output / name
    subprocess.run([args.compiler, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-fsanitize=address,undefined', *defines, '-I' + str(ROOT / 'include'),
                    str(ROOT / 'checks/typec-wait.c'), '-o', str(model)], check=True)
    return {row['case']: row for row in map(json.loads, subprocess.run(
        [str(model)], check=True, capture_output=True, text=True).stdout.splitlines())}


def verify(cases):
    """The first failure, or None."""
    assert set(cases) == set(POSTPONED + REVOKED)
    for name in POSTPONED:
        if cases[name]['revoked'] or not cases[name]['armed']:
            return 'the provider was revoked or never armed: %s' % cases[name]
    for name in REVOKED:
        if not cases[name]['revoked']:
            return 'the provider was not revoked: %s' % cases[name]
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--compiler', default='clang')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    cases = build_and_run(args, 'typec-wait', [])
    for row in cases.values():
        print(row)
    failure = verify(cases)
    assert failure is None, failure
    mutant = verify(build_and_run(args, 'typec-wait-mutant', ['-DTYPEC_WAIT_MUTANT=1']))
    assert mutant, 'counting a busy pin manager as a pending distributor passed'
    (args.output / 'result.json').write_text(json.dumps(dict(
        passed=True, physical_access=False, cases=list(cases.values()), mutant=mutant,
        limit='Modeled time, pin manager and distributor; nothing of the board is measured.'), indent=2) + '\n')
    print('PASS: only a stalled distributor or a pin fault ends the Type-C provider\'s interrupt wait')


if __name__ == '__main__':
    main()
