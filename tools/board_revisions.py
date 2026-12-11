"""Git sources for a board entry. A detached tree is shared by entries naming the same commit."""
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


def snapshot(store, tree, revision):
    """Publish once under a per-commit lock. HEAD never follows a branch."""
    if not re.fullmatch('[0-9a-f]{40}', revision):
        raise ValueError('Expected a full Git commit ID.')
    store.mkdir(parents=True, exist_ok=True)
    target = store / revision
    with (store / (revision + '.lock')).open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not target.exists():
            git(tree, 'worktree', 'add', '-q', '--detach', str(target), revision)
        if head(target) != revision or git(target, 'status', '--porcelain', '--ignored', '--untracked-files=all'):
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
