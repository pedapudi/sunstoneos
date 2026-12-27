#!/usr/bin/env python3
"""Queue landings for the coordinator; one detached runner lands them one at a time, in order.

  land-queue.py add WORKTREE SHA --reason TEXT [--restores PATH ...]
  land-queue.py status

Each entry is checked and landed with tools/land.py --approved-by coordinator; a refusal is recorded and the
runner goes on. Environment (the check sets these): SUNSTONE_CACHE, LAND_QUEUE_MAIN, LAND_QUEUE_LAND_ARGS.
See docs/landing.md.
"""
import argparse
import fcntl
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import land as landing_tool

CACHE = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
DIR = CACHE / 'land-queue'
MAIN = Path(os.environ.get('LAND_QUEUE_MAIN', landing_tool.MAIN_WORKTREE))
LAND = Path(__file__).resolve().with_name('land.py')


def git(cwd, *args):
    return subprocess.run(['git', '-C', str(cwd), *args], capture_output=True, text=True)


def on_main(sha):
    return git(MAIN, 'merge-base', '--is-ancestor', sha, landing_tool.BRANCH).returncode == 0


class State:
    """queue.json under a short lock: a list of entries with id, worktree, sha, reason, restores, state, note."""
    def __enter__(self):
        DIR.mkdir(parents=True, exist_ok=True)
        self.lock = open(DIR / 'state.lock', 'a+')
        fcntl.flock(self.lock, fcntl.LOCK_EX)
        path = DIR / 'queue.json'
        self.entries = json.loads(path.read_text()) if path.exists() else []
        return self.entries

    def __exit__(self, *exc):
        if exc[0] is None:
            (DIR / 'queue.json.new').write_text(json.dumps(self.entries))
            os.replace(DIR / 'queue.json.new', DIR / 'queue.json')
        self.lock.close()


def reviewed(worktree, sha):
    """None if the worktree's HEAD is the reviewed SHA plus only land.py's own clean merges of main, else the reason not."""
    want = git(worktree, 'rev-parse', sha).stdout.strip()
    head = git(worktree, 'rev-parse', 'HEAD').stdout.strip()
    while head != want:
        parents = git(worktree, 'log', '-1', '--format=%P', head).stdout.split()
        if (len(parents) != 2 or not git(worktree, 'log', '-1', '--format=%s', head).stdout.startswith(landing_tool.merge_message(''))
                or not on_main(parents[1])
                or git(worktree, 'merge-tree', '--write-tree', *parents).stdout.strip() !=
                git(worktree, 'rev-parse', head + '^{tree}').stdout.strip()):
            return '%s is not the reviewed %s or a clean merge of main over it' % (head[:12], sha[:12])
        head = parents[0]


def land(entry):
    if git(MAIN, 'status', '--porcelain', '--untracked-files=no').stdout.strip():
        return 'refused', 'main has uncommitted tracked changes'
    if on_main(entry['sha']):
        return 'landed', 'already on main'
    problem = reviewed(entry['worktree'], entry['sha'])
    if problem:
        return 'refused', problem
    restores = [a for p in entry['restores'] for a in ('--restores', p)]
    command = [sys.executable, '-B', str(LAND), entry['worktree'], '--approved-by', 'coordinator', '--reason',
               entry['reason'], *restores, *shlex.split(os.environ.get('LAND_QUEUE_LAND_ARGS', ''))]
    with open(DIR / 'runner.log', 'a', buffering=1) as log:
        log.write('== %s\n' % entry['worktree'])
        with subprocess.Popen(command, cwd=MAIN, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as done:
            lines = []
            for line in done.stdout:
                log.write(line)
                lines.append(line.rstrip())
    if done.returncode or not any(line.startswith('landed ') for line in lines):
        return 'refused', '\n'.join(lines[-8:])
    return 'landed', lines[-1]


def try_lock(handle):
    try:
        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except OSError:
        return False


def run():
    """Drain the queue holding runner.lock. The lock is dropped before the last look, so an add that found it held is seen."""
    while True:
        handle = open(DIR / 'runner.lock', 'a+')
        if not try_lock(handle):
            return
        handle.truncate(0)
        handle.write(str(os.getpid()))   # names the active runner
        handle.flush()
        while True:
            with State() as entries:
                entry = next((e for e in entries if e['state'] == 'queued'), None)
                if entry:
                    entry['state'] = 'landing'
            if not entry:
                break
            state, note = land(entry)
            with State() as entries:
                next(e for e in entries if e['id'] == entry['id']).update(state=state, note=note)
        handle.close()
        with State() as entries:
            if not any(e['state'] == 'queued' for e in entries):
                return


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('status')
    sub.add_parser('run')   # the detached runner; add starts it
    add = sub.add_parser('add')
    add.add_argument('worktree', type=Path)
    add.add_argument('sha')
    add.add_argument('--reason', required=True)
    add.add_argument('--restores', nargs='+', default=[], metavar='PATH')
    args = parser.parse_args()
    if args.command == 'run':
        return run()
    if args.command == 'status':
        # State publishes by atomic replacement. Readers need neither a lock nor a rewrite.
        queue = DIR / 'queue.json'
        for e in json.loads(queue.read_text()) if queue.exists() else []:
            print('%d %s %s %s %s' % (e['id'], e['state'], e['worktree'], e['sha'][:12], e['note'].replace('\n', ' | ')))
        full = CACHE / 'full-gate.txt'
        if full.is_file():
            print('Last', full.read_text().strip())
        return print('log', DIR / 'runner.log')
    with State() as entries:
        entries.append({'id': max([e['id'] for e in entries], default=0) + 1, 'worktree': str(args.worktree.resolve()),
                        'sha': args.sha, 'reason': args.reason, 'restores': args.restores, 'state': 'queued', 'note': ''})
        print('queued as %d' % entries[-1]['id'])
    with open(DIR / 'runner.lock', 'a+') as handle:
        idle = try_lock(handle)
    if idle:
        with open(DIR / 'runner.log', 'a') as log:
            subprocess.Popen([sys.executable, '-B', __file__, 'run'], stdout=log, stderr=log, stdin=subprocess.DEVNULL,
                             start_new_session=True)


if __name__ == '__main__':
    main()
