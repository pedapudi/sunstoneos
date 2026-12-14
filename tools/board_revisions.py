"""Git sources for a board entry: a few fixed detached checkouts under the queue's store, one per concurrent user (the daemon,
each port's runner, the admission of a submission), each checked out in place at the commit it needs. A checkout in place
writes only the files that differ between the two commits, where a new worktree per commit wrote the whole tree each time."""
import fcntl
from pathlib import Path
import re
import subprocess


def git(tree, *args):
    done = subprocess.run(['git', '-C', str(tree), *args], capture_output=True, text=True)
    if done.returncode:
        raise ValueError('git %s in %s: %s' % (args[0], tree, done.stderr.strip()))
    return done.stdout.rstrip('\n')


def head(tree, ref='HEAD'):
    return git(tree, 'rev-parse', '--verify', ref + '^{commit}')


def clean(target):
    return not git(target, 'status', '--porcelain', '--ignored', '--untracked-files=all')


def snapshot(store, tree, revision, name):
    """The checkout NAME of STORE, detached at REVISION, under a per-checkout lock. HEAD never follows a branch.

    The caller owns NAME while it uses the checkout (the daemon its own, the daemon's claim a port's while that port runs
    nothing, an admission the submission checkout under its lock), so nothing else moves it. A checkout with any change,
    before or after the move, is refused: nothing here deletes files."""
    if not re.fullmatch('[0-9a-f]{40}', revision):
        raise ValueError('Expected a full Git commit ID.')
    store.mkdir(parents=True, exist_ok=True)
    target = store / name
    with (store / (name + '.lock')).open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not target.exists():
            git(tree, 'worktree', 'add', '-q', '--detach', str(target), revision)
        elif head(target) != revision:
            if not clean(target):
                raise ValueError('The source checkout has changes; it is left as found: ' + str(target))
            git(target, 'checkout', '-q', '--detach', revision)
        if head(target) != revision or not clean(target):
            raise ValueError('The frozen source tree changed: ' + str(target))
    return target


def policy_paths(policy):
    patterns = (policy/'tools/board-policy-paths.txt').read_text().splitlines()
    return [':(top,glob)' + line for line in patterns if line and not line.startswith('#')]


def policy_changes(policy, session, revision='HEAD'):
    """Policy paths whose committed content in SESSION differs from the daemon revision, including deletions."""
    # Worktrees share the object database. A separate clone must contain the policy commit.
    changed = git(session, 'diff', '--name-only', '-z', '--no-renames', head(policy), revision, '--', *policy_paths(policy))
    return sorted(set(filter(None, changed.split('\0'))))


def policy_changes_between(policy, tree, base, revision):
    """Policy paths (by the daemon's pathspecs) that differ between two commits of TREE."""
    changed = git(tree, 'diff', '--name-only', '-z', '--no-renames', base, revision, '--', *policy_paths(policy))
    return sorted(set(filter(None, changed.split('\0'))))


def blob(tree, path, revision='HEAD'):
    """The Git object ID of PATH at REVISION, or "deleted"."""
    entry = git(tree, 'ls-tree', '-z', revision, '--', path).rstrip('\0')
    return entry.split(None, 3)[2] if entry else 'deleted'


def require_policy(policy, session, *, working_files=False, approved=None):
    """Use only the daemon revision's pathspecs. A committed difference passes only when the coordinator
    approved that exact content (APPROVED maps a path to approved object IDs; board.py approve-policy)."""
    approved = approved or {}
    changed = [path for path in policy_changes(policy, session)
               if blob(session, path) not in approved.get(path, ())]
    if working_files:
        paths = policy_paths(policy)
        changed += git(session, 'diff', '--name-only', '-z', '--no-renames', 'HEAD', '--', *paths).split('\0')
        changed += git(session, 'ls-files', '--others', '--exclude-standard', '-z', '--', *paths).split('\0')
    changed = sorted(set(filter(None, changed)))
    if changed:
        raise ValueError('Board safety policy differs from daemon %s: %s' % (head(policy)[:12], ', '.join(changed)))
