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


def require_policy(policy, session, *, working_files=False):
    """Use only the daemon revision's pathspecs. Diff both trees, including deletions."""
    patterns = (policy/'tools/board-policy-paths.txt').read_text().splitlines()
    paths = [':(top,glob)' + line for line in patterns if line and not line.startswith('#')]
    revision = head(policy)
    # Worktrees share the object database. A separate clone must contain the policy commit.
    changed = git(session, 'diff', '--name-only', '-z', '--no-renames', revision, 'HEAD', '--', *paths)
    if working_files:
        changed += git(session, 'diff', '--name-only', '-z', '--no-renames', 'HEAD', '--', *paths)
        changed += git(session, 'ls-files', '--others', '--exclude-standard', '-z', '--', *paths)
    if changed:
        raise ValueError('Board safety policy differs from daemon %s: %s' %
                         (revision[:12], ', '.join(sorted(set(changed.rstrip('\0').split('\0'))))))
