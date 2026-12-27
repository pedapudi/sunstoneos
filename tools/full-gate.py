#!/usr/bin/env python3
"""Run the full gate on the main tip and record the result with the commit.

  full-gate.py [--cache DIR] [--main-worktree DIR] [--gate-command CMD]

tools/land.py --full-gate starts this after a code landing; the coordinator can also run it directly. The gate
runs in its own worktree, detached at the tip, so no landing waits for it. One run at a time: a run that finds
another running exits at once without testing its requested tip. Run it again explicitly if that tip still
needs coverage after the active run finishes. The result is the file
CACHE/full-gate.txt and one line in CACHE/full-gate.jsonl. A failure names the failing steps and the commit range
since the last passing run. Exit status 0 when the gate passed, 1 when it failed. See docs/landing.md.
"""
import argparse
import datetime
import fcntl
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_priority
import host_space
import land


def failing_steps(summary):
    text = summary.read_text(errors='replace') if summary.is_file() else ''
    named = re.search(r'^FAIL selected integration checks: (.*)$', text, re.M)
    steps = [s.strip() for s in named.group(1).split(',')] if named else []
    return steps or land.gate_failures(summary)


def run(args):
    main_tree, cache = args.main_worktree, args.cache
    tip = land.out(main_tree, 'rev-parse', land.BRANCH)
    tree = cache / 'full-gate-tree'
    if tree.exists():
        land.require_clean(tree, 'the full-gate worktree')
        land.git(tree, 'checkout', '-q', '--detach', tip)
    else:
        land.git(main_tree, 'worktree', 'add', '-q', '--detach', str(tree), tip)
    label = 'full-%s-%s' % (tip[:8], datetime.datetime.now().strftime('%m%d-%H%M%S'))
    started = time.monotonic()
    subprocess.run(land.gate_argv(args, tree) + [str(tree), label, '--reason', 'full gate on %s %s' % (land.BRANCH, tip[:8]), '--full'],
                   cwd=tree, capture_output=True, text=True)
    summary = cache / 'build' / ('gate-' + label) / 'summary.txt'
    passed = land.gate_passes(summary)
    history = [json.loads(l) for l in (cache / 'full-gate.jsonl').read_text().splitlines() if l.strip()] \
        if (cache / 'full-gate.jsonl').is_file() else []
    last_pass = next((r['commit'] for r in reversed(history) if r['passed']), None)
    record = {'time': datetime.datetime.now(datetime.timezone.utc).isoformat(timespec='seconds'), 'commit': tip,
              'label': label, 'seconds': round(time.monotonic() - started), 'passed': passed,
              'failing': [] if passed else failing_steps(summary), 'since': last_pass}
    with open(cache / 'full-gate.jsonl', 'a') as log:
        log.write(json.dumps(record) + '\n')
    if passed:
        text = 'full gate PASSED on %s in %d s (%s)\n' % (tip[:8], record['seconds'], label)
    else:
        text = ('full gate FAILED on %s (%s; read %s)\nfailing steps: %s\nthe first bad commit is in %s\n'
                % (tip[:8], label, summary, ', '.join(record['failing']) or 'none named; the gate did not finish',
                   '%s..%s' % (last_pass[:8], tip[:8]) if last_pass else 'the whole history'))
    # The full-gate lock serializes writers. Status readers need only an atomic snapshot.
    report = cache / 'full-gate.tmp'
    report.write_text(text)
    report.replace(cache / 'full-gate.txt')
    print(text, end='')
    return 0 if passed else 1


def main(argv=None):
    host_priority.lower()
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--cache', type=Path, default=land.CACHE)
    parser.add_argument('--main-worktree', type=Path, default=land.MAIN_WORKTREE)
    parser.add_argument('--gate-command', default=os.environ.get('LAND_GATE_COMMAND'))
    args = parser.parse_args(argv)
    try:
        host_space.preflight(args.cache / 'build')
        host_space.use_disk_tmp(args.cache / 'build')
        args.gate_command = shlex.split(args.gate_command) if args.gate_command else None
        with open(args.cache / 'full-gate.lock', 'a+') as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError:
                print('another full gate is running; this requested tip was not tested; rerun explicitly if coverage is still needed')
                return 0
            return run(args)
    except (land.Refused, host_space.SpaceShortage) as error:
        print('REFUSED: %s' % error, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
