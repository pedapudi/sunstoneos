#!/usr/bin/env python3
"""Build and run the host model of the OS USB0 owner's waits (checks/usb0-wait.c, apps/os/usb0-wait.h).

The owner must sleep until its controller interrupt, a notification or a deadline, and act on the event when it wakes:
an idle connected host costs no wake; a request is answered as soon as the application's reply arrives; a long
response keeps the 200 us per millisecond share that the one-tick yield gave same-core work; a host that stops reading
raises nothing; a distributor that defers the rearm is retried, and one that never completes it stops the owner.

The model is built twice. The second build restores the poll (USB0_WAIT_MUTANT: a one-millisecond sleep after every
burst) and must fail the idle wake count, which shows the count can see a poll. No hardware is accessed."""
import argparse, hashlib, json, subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [
    ['--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--output', '{output}'],
]
USB0_STOP_IRQ = 27


def build_and_run(args, name, defines):
    model = args.output / name
    subprocess.run([args.compiler, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-fsanitize=address,undefined', *defines, '-I' + str(ROOT / 'drivers/usb'),
                    '-I' + str(ROOT / 'include'), '-I' + str(args.tinyusb / 'src'), str(ROOT / 'checks/usb0-wait.c'),
                    '-o', str(model)], check=True)
    return {row['case']: row for row in map(json.loads, subprocess.run(
        [str(model)], check=True, capture_output=True, text=True).stdout.splitlines())}


def verify(cases):
    """The owner's required behaviour; returns the first failure, or None."""
    idle = cases['idle-1s']
    if idle['wakes'] != 0 or idle['rearms'] != 1:
        return 'an idle host woke the owner %d times in 1 s' % idle['wakes']
    reply = cases['request-reply']
    if reply['received'] != 2064 or reply['transferred'] != 1160 or reply['reply_latency_us'] > 200:
        return 'the reply was not sent within 200 us of the application\'s answer: %s' % reply
    if reply['wakes'] > reply['packets'] + 4:
        return 'the request and reply took %d wakes for %d packets' % (reply['wakes'], reply['packets'])
    big = cases['response-64k']
    if big['transferred'] != 65536 or big['max_awake_us'] > 260 or big['busy_permille'] > 260:
        return 'a long response did not keep the same-core share: %s' % big
    abandoned = cases['abandoned-read']
    if abandoned['wakes'] > 1:
        return 'a host that stopped reading woke the owner %d times' % abandoned['wakes']
    deferred = cases['rearm-deferred']
    if deferred['stop_reason'] or deferred['transferred'] != 512 or deferred['rearms'] < 1:
        return 'a deferred rearm was not retried: %s' % deferred
    stalled = cases['rearm-stalled']
    if stalled['stop_reason'] != USB0_STOP_IRQ or stalled['wakes'] > 120:
        return 'a stalled distributor did not stop the owner within its limit: %s' % stalled
    for row in cases.values():
        if row['certificates'] < row['wakes']:
            return 'a wait without its service certificate: %s' % row
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tinyusb', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--compiler', default='clang')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    cases = build_and_run(args, 'usb0-wait', [])
    failure = verify(cases)
    assert failure is None, failure
    mutant = build_and_run(args, 'usb0-wait-mutant', ['-DUSB0_WAIT_MUTANT=1'])
    mutant_failure = verify(mutant)
    assert mutant_failure and 'idle host' in mutant_failure, 'the poll-restoring mutant passed: %s' % mutant
    result = dict(passed=True, physical_access=False,
                  model_sha256=hashlib.sha256((ROOT / 'checks/usb0-wait.c').read_bytes()).hexdigest(),
                  header_sha256=hashlib.sha256((ROOT / 'apps/os/usb0-wait.h').read_bytes()).hexdigest(),
                  cases=list(cases.values()), mutant=mutant_failure,
                  limit='Modeled controller level, distributor and host; the board line and its timing are unmeasured.')
    (args.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    for row in cases.values():
        print('%s: %d wakes (%d timer, %d interrupts), %d packets, longest run %d us, busy %d per mille' % (
            row['case'], row['wakes'], row['timer_wakes'], row['irqs'], row['packets'], row['max_awake_us'],
            row['busy_permille']))
    print('mutant: ' + mutant_failure)
    print('PASS: the USB0 owner sleeps until its interrupt, a notification or a deadline')


if __name__ == '__main__':
    main()
