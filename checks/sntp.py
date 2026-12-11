#!/usr/bin/env python3
"""The network task's time client and the OS's UTC clock, executed on the host.

checks/sntp.c runs network/sntp.c and runtime/wallclock.c with a modeled counter at 24 MHz against a modeled server whose
UTC is the counter plus an offset. Before any server, CLOCK_REALTIME is CLOCK_MONOTONIC (the epoch plus uptime) and the
status is unsynchronized with no error bound. Requests are 48 bytes, version 4, client mode, with a random transmit field;
none is due without a server or an address; DHCP's servers lead the declared one, and the same list again changes nothing.
Replies with the wrong origin, source, length, mode, version, transmit time, leap indicator, stratum or root distance, and
copies, change no status. The first sample steps the clock, within half the path asymmetry; a later one slews at no more
than 500 ppm and ends at the server's time; an offset of 125 ms steps. The error bound covers the clock's error and grows
at 500 ppm, and past 16 s the clock is unsynchronized. Eight unanswered polls move to the next server, a kiss of DENY
too. A server after 2036 is read in its era. Against a server 20 ppm fast the frequency loop comes within 2 ppm. Readers
on four threads never see a torn line while the writer steps it 200,000 times. Three mutations (the offset's sign, the
slew's rate limit and the origin check) must each fail. The build runs under AddressSanitizer with UndefinedBehavior and
under ThreadSanitizer.
"""
import argparse
from pathlib import Path
import shutil
import subprocess

import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['network/sntp.c', 'network/sntp.h', 'runtime/wallclock.c', 'include/wallclock.h', 'include/sunstone_time.h',
                'include/a733_counter_time.h', 'include/sunstone_stack_callbacks.h', 'checks/sntp.c', 'checks/sntp.py']
GATE_RUNS = [['--output', '{output}']]
MUTANTS = {
    'offset sign': ('network/sntp.c', '.offset = ((t2 - t1) + (t3 - t4)) / 2', '.offset = ((t1 - t2) + (t4 - t3)) / 2'),
    'slew rate': ('runtime/wallclock.c', 'const uint64_t rate = WALLCLOCK_MAX_PPB - magnitude(writer.frequency);',
                  'const uint64_t rate = 100 * WALLCLOCK_MAX_PPB;'),
    'origin check': ('network/sntp.c', 'be64(p + 24) != s->nonce', '0'),
}


def build(tree, out, name, sanitizer):
    binary = out / name
    command = [str(harness.CLANG), '-std=c11', '-g', '-O1', '-Wall', '-Wextra', '-Werror', '-DSUNSTONE_WALLCLOCK_MODEL',
               '-I', str(tree / 'include'), *sanitizer, str(tree / 'checks/sntp.c'), str(tree / 'network/sntp.c'),
               str(tree / 'runtime/wallclock.c'), '-lpthread', '-o', str(binary)]
    result = subprocess.run(command, capture_output=True, text=True)
    (out / f'build-{name}.log').write_text(result.stdout + result.stderr)
    result.check_returncode()
    return binary


def run(binary, out, name):
    result = subprocess.run([str(binary)], capture_output=True, text=True, env={**harness.environment(), **harness.SANITIZER_ENV})
    (out / f'{name}.log').write_text(result.stdout + result.stderr)
    return result.returncode == 0 and 'PASS: sntp' in result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for name, sanitizer in (('asan', ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']), ('tsan', ['-fsanitize=thread'])):
        assert run(build(ROOT, args.output, name, sanitizer), args.output, name), f'{name}: see {args.output / name}.log'
    for label, (path, old, new) in MUTANTS.items():
        tree = args.output / ('mutant-' + label.replace(' ', '-'))
        for source in CHECK_INPUTS:
            if source.endswith(('.c', '.h')):
                (tree / source).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / source, tree / source)
        text = (tree / path).read_text()
        assert text.count(old) == 1, f'mutant {label}: the text to change is not unique in {path}'
        (tree / path).write_text(text.replace(old, new))
        assert not run(build(tree, args.output, tree.name + '-binary', []), args.output, tree.name), f'mutant {label} passed'
    print('PASS: sntp')


if __name__ == '__main__':
    main()
