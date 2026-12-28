#!/usr/bin/env python3
"""Delete generated SunstoneOS files that nothing references, within fixed roots.

Generated-file modes delete only under the build cache, trash and session scratch
directories. Worktree mode uses Git to remove clean, merged, unused checkouts
under ~/git/sunstoneos-worktrees/NAME and ~/.codex/worktrees/NAME/sunstoneos.
Git keeps every branch. Only evidence mode removes evidence directories.
It keeps every directory that a committed file or a kept evidence directory
names. The tool protects sources, host toolchains, checkpoints, inputs,
queue databases and tokens. Runners verify files by hash, so it also keeps
build directories that evidence records or board queue entries name.
Only retired-images may reclaim a build in a configured slot. The slot must be idle.

  clean-generated.py trash                     # discard trash except linked worktrees
  clean-generated.py build NAME [NAME...]      # named build directories
  clean-generated.py stale-builds DAYS         # unreferenced builds untouched for DAYS
  clean-generated.py retired-images           # builds of recipes removed from the gate
  clean-generated.py path PATH [PATH...]       # files or directories under an allowed root
  clean-generated.py slim-gates                # passing steps and shared QEMU builds of successful gates
  clean-generated.py evidence DAYS             # uncited evidence directories untouched for DAYS (cited_evidence)
  clean-generated.py worktrees                 # list all eligible checkouts
  clean-generated.py worktrees NAME codex/NAME # select flat and nested checkouts by name or full path
Worktree cleanup protects checkouts changed within the last 6 hours. After a
worker hands off, --recent can retire explicitly named, otherwise eligible trees.
For build, stale-builds, retired-images, path, trash and evidence, the estimated footprint counts
allocated file blocks once across targets. Hard links outside the targets can
keep those blocks allocated after deletion.
By default the tool reports what it would delete. Add --apply to delete."""
import argparse
from contextlib import ExitStack
import fcntl
import functools
import json
import os
import re
import sqlite3
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CACHE = Path.home() / ".cache/sunstoneos"
CODEX_WORKTREES = Path.home() / ".codex/worktrees"
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import land
from check_output import remove, slim_directory
from host_evidence import gate_runs
BUILD, TRASH, EVIDENCE = CACHE / "build", CACHE / "trash", CACHE / "evidence"
# Agent session scratch directories: claude-UID under the system temporary directory.
ALLOWED = [BUILD, TRASH, Path(tempfile.gettempdir()) / ("claude-%d" % os.getuid())]
PROTECTED = [EVIDENCE, CACHE / "sources", CACHE / "host", CACHE / "checkpoints", CACHE / "inputs",
             CACHE / "venv", CACHE / "bin"]
# Build directories that host tools and runners load by default path.
PINNED_BUILDS = {"sunxi-a733", "a733-ddr", "qemu-virt"}
RECENT_HOURS = 6
RECENT_OK = False
# Preserve arbitrary cache names, including underscores and plus signs. Backticks delimit paths in runbooks.
REFERENCE = re.compile(r"""\.cache/sunstoneos/build/([^/"'\s`]+)""")


def worktree_git(repository, *arguments):
    return subprocess.run(['git', '-C', str(repository), *map(str, arguments)],
                          env={**os.environ, 'GIT_OPTIONAL_LOCKS': '0'},
                          capture_output=True, text=True, check=True).stdout


def worktree_path(path, root):
    """Map a file to its checkout. Other repositories can share a Codex directory."""
    for parent, leaf in ((root, ''), (CODEX_WORKTREES, 'sunstoneos')):
        if path != parent and path.is_relative_to(parent):
            tree = parent / path.relative_to(parent).parts[0] / leaf
            if path.is_relative_to(tree):
                return tree


def worktree_users(root):
    """Visible same-user cwd, arguments and open files beneath the worktree root."""
    users = {}
    def remember(value, pid):
        tree = worktree_path(Path(value.removesuffix(' (deleted)')), root)
        if tree:
            users.setdefault(tree, set()).add(pid)
    for proc in Path('/proc').iterdir():
        if not proc.name.isdigit():
            continue
        try:
            if proc.stat().st_uid != os.getuid():
                continue
            remember(os.readlink(proc / 'cwd'), int(proc.name))
            # An explicit cleanup argument can name a target without using it.
            # The caller's actual cwd still needs protection.
            if int(proc.name) in (os.getpid(), os.getppid()):
                continue
            for argument in (proc / 'cmdline').read_bytes().split(b'\0'):
                remember(argument.decode(errors='replace'), int(proc.name))
            for fd in (proc / 'fd').iterdir():
                try:
                    remember(os.readlink(fd), int(proc.name))
                except OSError:
                    pass
        except OSError:
            continue
    return users


def worktree_references(repository, root):
    """Protect source paths cited by project evidence or unfinished queue jobs."""
    references = {}
    def visit(value, source):
        if isinstance(value, dict):
            for item in value.values():
                visit(item, source)
        elif isinstance(value, list):
            for item in value:
                visit(item, source)
        elif isinstance(value, str) and value.startswith('/'):
            tree = worktree_path(Path(value), root)
            if tree:
                references.setdefault(tree, set()).add(source)
    evidence = Path(repository) / 'docs/evidence'
    for path in sorted(evidence.rglob('*')) if evidence.exists() else []:
        if path.suffix not in ('.json', '.jsonl') or not path.is_file():
            continue
        if path.suffix == '.jsonl':
            values = [json.loads(line) for line in path.read_text().splitlines() if line.strip()]
        else:
            values = [json.loads(path.read_text())]
        for value in values:
            visit(value, str(path))
    queue = CACHE / 'board-queue/state.json'
    if queue.exists():
        for job in json.loads(queue.read_text()).get('jobs', []):
            if job.get('state') != 'done':
                visit(job, 'unfinished queue entry ' + str(job.get('id')))
    queue = CACHE / 'land-queue/queue.json'
    if queue.exists():
        for entry in json.loads(queue.read_text()):
            if entry['state'] in ('queued', 'landing'):
                visit(entry['worktree'], 'pending landing ' + str(entry['id']))
    return references


def worktree_dirty(path):
    flags = worktree_git(path, 'ls-files', '-v', '--stage', '-z')
    if any(entry[2:9] == '160000 ' for entry in flags.split('\0')):
        return 'contains a nested repository'
    if any(entry[0].islower() or entry[0] == 'S' for entry in flags.split('\0') if entry):
        return 'index flags can hide local changes'
    if worktree_git(path, 'status', '--porcelain=v1', '--untracked-files=all', '-z'):
        return 'modified or untracked files'
    ignored = worktree_git(path, 'ls-files', '--others', '--ignored', '--exclude-standard', '-z')
    if any('__pycache__' not in Path(name).parts or Path(name).suffix not in ('.pyc', '.pyo')
           for name in ignored.split('\0') if name):
        return 'ignored files other than Python bytecode'
    return None


def worktree_recent(path):
    if RECENT_OK:
        return False
    # Switching to a fresh branch at the same commit can leave every checkout file untouched.
    head = Path(worktree_git(path, 'rev-parse', '--absolute-git-dir').strip()) / 'HEAD'
    cutoff = time.time() - RECENT_HOURS * 3600
    return head.stat().st_mtime >= cutoff or not older_than(path, cutoff)


def worktree_plan(repository=ROOT, root=None, base=land.BRANCH, names=()):
    root = Path(root or land.MAIN_WORKTREE.parent).absolute()
    raw = worktree_git(repository, 'worktree', 'list', '--porcelain')
    records = [dict((line.split(' ', 1) + [''])[:2] for line in block.splitlines())
               for block in raw.strip().split('\n\n')]
    target = worktree_git(repository, 'rev-parse', '--verify', base + '^{commit}').strip()
    users, references = worktree_users(root), worktree_references(repository, root)
    result = []
    for record in records:
        if 'bare' in record:
            continue
        path = Path(record['worktree'])
        reasons = []
        name = None
        if worktree_path(path, root) != path:
            reasons.append('outside the fixed worktree roots')
        else:
            name = path.name if path.parent == root else 'codex/' + path.parent.name
        if names and name not in names and str(path) not in names:
            continue
        if path.resolve() != path or (path / '.git').is_symlink():
            reasons.append('worktree uses a symbolic link')
        if path == Path(repository).resolve() or record.get('branch') in ('refs/heads/' + land.BRANCH,):
            reasons.append('principal or current worktree')
        if 'locked' in record or 'prunable' in record:
            reasons.append('locked or stale registration')
        row = {'name': name, 'path': str(path), 'head': record.get('HEAD'), 'branch': record.get('branch'),
               'reasons': reasons, 'bytes': 0}
        if reasons or not path.is_dir():
            if not path.is_dir():
                reasons.append('missing directory')
            result.append(row)
            continue
        dirty = worktree_dirty(path)
        if dirty:
            reasons.append(dirty)
        if subprocess.run(['git', '-C', str(repository), 'merge-base', '--is-ancestor', record['HEAD'], target],
                          capture_output=True).returncode:
            reasons.append('commit is not merged into ' + base)
        if path in users:
            reasons.append('used by visible processes ' + ','.join(map(str, sorted(users[path]))))
        if path in references:
            reasons.append('referenced by ' + '; '.join(sorted(references[path])))
        if worktree_recent(path):
            reasons.append('changed within the last six hours')
        if not reasons:
            row['bytes'] = sum(p.lstat().st_blocks * 512 for p in path.rglob('*') if p.is_file() and not p.is_symlink())
        result.append(row)
    return {'base': target, 'worktree_root': str(root), 'codex_worktree_root': str(CODEX_WORKTREES), 'worktrees': result}


def clean_worktrees(repository=ROOT, root=None, names=(), apply=False, report=None):
    chosen = set(names)
    plan = worktree_plan(repository, root, names=chosen)
    root = Path(plan['worktree_root'])
    if report and any(Path(report).resolve().is_relative_to(parent) for parent in (root, CODEX_WORKTREES)):
        raise SystemExit('The cleanup report must be outside the worktree roots')
    rows = plan['worktrees']
    matched = {item for row in rows for item in (row['path'], row['name'])}
    if chosen - matched:
        raise SystemExit('Unknown worktree: ' + ', '.join(sorted(chosen - matched)))
    removed = []
    for row in rows:
        if row['reasons'] or not apply:
            continue
        # Recheck just before Git removes it. Git's own dirty/locked checks also
        # remain active: never pass --force, and never delete the branch.
        path = Path(row['path'])
        users = worktree_users(root)
        references = worktree_references(repository, root)
        if worktree_path(path, root) != path or path.resolve() != path or (path / '.git').is_symlink():
            row['reasons'] = ['worktree path changed during cleanup']
            continue
        dirty = worktree_dirty(path)
        if dirty or path in users:
            row['reasons'] = [dirty or 'process started during inspection']
            continue
        head = worktree_git(path, 'rev-parse', 'HEAD', '--symbolic-full-name', 'HEAD').splitlines()
        if head != [row['head'], row['branch'] or 'HEAD']:
            row['reasons'] = ['commit or branch changed during cleanup']
            continue
        if path in references:
            row['reasons'] = ['reference added during inspection']
            continue
        if worktree_recent(path):
            row['reasons'] = ['worktree changed during inspection']
            continue
        worktree_git(repository, 'worktree', 'remove', '--', row['path'])
        removed.append(row['path'])
    plan['removed'] = removed
    plan['unlink_from_chat'] = [path for path in removed if Path(path).is_relative_to(CODEX_WORKTREES)]
    eligible = [r for r in rows if not r['reasons']]
    if report:
        Path(report).parent.mkdir(parents=True, exist_ok=True)
        Path(report).write_text(json.dumps(plan, indent=2) + '\n')
    print('%s %d merged, clean, inactive worktrees (%0.2f GiB); %d protected.' % (
        'Removed' if apply else 'Would remove', len(removed) if apply else len(eligible),
        sum(r['bytes'] for r in eligible) / 2**30, len(rows) - len(eligible)))
    for row in sorted(eligible, key=lambda r: r['bytes'], reverse=True):
        print('  %s  %s (%0.1f MiB)' % (row['name'], row['path'], row['bytes'] / 2**20))
    for path in plan['unlink_from_chat']:
        print('Unlink from chat if attached  ' + path)
    return plan


DECLARED = (re.compile(r"""(?<![\w.-])build/([A-Za-z0-9][\w.-]*)"""), re.compile(r"""['"]build['"]\s*/\s*['"]([A-Za-z0-9][\w.-]*)['"]"""))


def declared_inputs(root=ROOT):
    """Build directories that checks, tools and documents name as inputs or defaults, as `.../build/NAME` or `'build' / 'NAME'` in their sources.

    Derived from the repository this tool belongs to, so a new default input is protected without a list to keep."""
    names = set()
    for path in [*(root / "checks").glob("*.py"), *(root / "tools").glob("*.py"), *(root / "tools").glob("*.json")]:
        text = path.read_text(errors="ignore")
        for pattern in DECLARED:
            names.update(pattern.findall(text))
    # Board records and runbooks sometimes name a raw log or a recovery file in a build.
    for path in (root / "docs").rglob("*"):
        if path.suffix in {".md", ".jsonl"} and not path.is_symlink() and path.is_file():
            names.update(DECLARED[0].findall(path.read_text(errors="ignore")))
    return names


def referenced_builds():
    names = set(PINNED_BUILDS) | declared_inputs()
    # A command in a handoff or a quoted path in a report can be the only reference.
    for directory, _, files in os.walk(EVIDENCE):
        for filename in files:
            if not filename.endswith(('.json', '.jsonl', '.md')):
                continue
            path = Path(directory) / filename
            if path.is_file():
                with path.open(errors="ignore") as record:
                    for line in record:
                        names.update(REFERENCE.findall(line))
    for db in CACHE.glob("*.sqlite3"):
        connection = sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)
        try:
            for row in connection.execute("SELECT submission, review FROM tests"):
                names.update(REFERENCE.findall(" ".join(filter(None, row))))
        finally:
            connection.close()
    return names


TOKEN = re.compile(r"[A-Za-z0-9._-]{6,}")
TEXT_SUFFIXES = {".json", ".jsonl", ".txt", ".md", ".log", ".py", ".sh"}


def cited_evidence(repository=ROOT, evidence=EVIDENCE):
    """Names of the evidence directories that must be kept: those a committed file names, and, transitively, those that a kept
    directory's text records name (a restore set lists the captures it was built from, and no committed file names those).

    A committed check may build a name from parts (f'board-session-20261025-{n}'), so the names inside the kept records are
    what keep such a capture; deleting by committed names alone removed five cited sessions on 2026-12-08."""
    names = {p.name for p in evidence.iterdir() if p.is_dir()}
    tracked = subprocess.run(["git", "-C", str(repository), "ls-files", "-z", "--", "docs", "checks", "tools", "apps", "cmake"],
                             capture_output=True, text=True, check=True).stdout.split("\0")
    tokens = set()
    for name in tracked:
        path = Path(repository) / name
        if name and path.is_file():
            tokens.update(TOKEN.findall(path.read_text(errors="ignore")))
    kept = names & tokens
    pending = list(kept)
    while pending:
        for path in (evidence / pending.pop()).rglob("*"):
            if path.suffix in TEXT_SUFFIXES and path.is_file() and not path.is_symlink():
                for name in names & set(TOKEN.findall(path.read_text(errors="ignore"))) - kept:
                    kept.add(name)
                    pending.append(name)
    return kept


def git_pointers(item):
    """Fixture .git directories are local. Links and files need a per-target containment check."""
    return tuple(p for p in item.rglob(".git") if p.is_symlink() or not p.is_dir())


def check(path, references, pointers=git_pointers):
    real = path.resolve()
    if not any(real == root or real.is_relative_to(root) for root in ALLOWED) or real in ALLOWED:
        raise SystemExit(f"Refused: {path} is not inside an allowed root")
    # A discarded link in trash may point to a live build. Never turn a
    # cleanup request for the link (or a path through it) into one for its target.
    if real != path.absolute():
        raise SystemExit(f"Refused: {path} uses a symlink or parent traversal")
    if any(real == root or real.is_relative_to(root) for root in PROTECTED):
        raise SystemExit(f"Refused: {path} is protected")
    if real.suffix in (".sqlite3", ".token"):
        raise SystemExit(f"Refused: {path} is a queue database or token")
    # Even a child of a linked checkout can hold source. Inspect the whole cache item.
    # Fixture repositories may have relative gitdirs contained in the disposable tree.
    root = next((r for r in (TRASH, BUILD) if real.is_relative_to(r)), None)
    if root is not None:
        item = root / real.relative_to(root).parts[0]
        for marker in pointers(item):
            if marker.is_symlink():
                raise SystemExit(f"Refused: {marker} is a symbolic link")
            try:
                if marker.is_relative_to(real) and marker.is_file():
                    data = marker.read_text(errors="replace").strip()
                    target = data.removeprefix("gitdir: ")
                    if target and data != target and (marker.parent / target).resolve().is_relative_to(real):
                        continue
            except OSError:
                pass
            raise SystemExit(f"Refused: {marker} may point to an external Git worktree")
    if real.is_relative_to(BUILD):
        name = real.relative_to(BUILD).parts[0]
        if name in references():
            raise SystemExit(f"Refused: build directory {name} is referenced by evidence or a queue entry")
    if not RECENT_OK and real.exists() and not older_than(real, time.time() - RECENT_HOURS * 3600):
        raise SystemExit(f"Refused: {path} changed within the last {RECENT_HOURS} hours and may be in use; pass --recent to override")
    return real


def stat_or_none(path):
    """lstat, or None for a file a running build removed after the directory was listed."""
    try:
        return path.lstat()
    except FileNotFoundError:
        return None


def size(path, seen=None):
    """Count allocated bytes of regular files, charging hard links to the first target."""
    if seen is None:
        seen = set()
    root = stat_or_none(path)
    if root is None:
        return 0
    entries = map(stat_or_none, path.rglob("*")) if stat.S_ISDIR(root.st_mode) else (root,)
    total = 0
    for st in entries:
        if st is None or not stat.S_ISREG(st.st_mode):
            continue
        # With --apply, deleting an earlier target can leave just one link.
        if seen or st.st_nlink > 1:
            key = (st.st_dev, st.st_ino)
            if key in seen:
                continue
            if st.st_nlink > 1:
                seen.add(key)
        total += st.st_blocks * 512
    return total


def older_than(path, cutoff):
    """Stop on the first recent or disappearing entry. A concurrent writer makes the tree ineligible."""
    st = stat_or_none(path)
    if st is None or st.st_mtime >= cutoff:
        return False
    if stat.S_ISDIR(st.st_mode):
        for child in path.rglob("*"):
            st = stat_or_none(child)
            if st is None or st.st_mtime >= cutoff:
                return False
    return True


STEP_LINE = re.compile(r"^(PASS|WARN|FAIL|SKIP|INCOMPLETE|INCONCLUSIVE) ([A-Za-z0-9_][A-Za-z0-9_.+-]*)", re.M)


def step_directory(gate, step):
    """The evidence directory that a step of tools/integration-gate.py writes: image-NAME evidence/images/NAME,
    indexed-NAME evidence/indexed/NAME and check-NAME evidence/NAME; None for a step that writes none there (a build, a session)."""
    for prefix, parent in (("image-", "evidence/images"), ("indexed-", "evidence/indexed"), ("check-", "evidence")):
        if step.startswith(prefix) and len(step) > len(prefix):
            name = step[len(prefix):]
            # A check name must never claim a shared container or another step's evidence.
            if name in (".", "..") or (prefix == "check-" and name in ("images", "indexed", "sessions", "kept-builds")):
                return None
            if step != "indexed-os-image-sources":
                return gate / parent / name
    return None


def step_verdicts(text):
    """A repeated step cannot erase an earlier failure or an inconclusive result."""
    verdicts = {}
    for verdict, step in STEP_LINE.findall(text):
        if verdicts.get(step) in (None, "PASS", "WARN"):
            verdicts[step] = verdict
    return verdicts


def slim_gate(gate, references, apply, pointers):
    """A step owns its own build products. Only a completed gate can release shared QEMU configuration."""
    summary = gate / "summary.txt"
    if not summary.is_file() or summary.is_symlink():
        return 0
    text = summary.read_text(errors="replace")
    shared = gate / "evidence/indexed/os-image-sources/build"
    targets = [d for step, verdict in step_verdicts(text).items() if verdict in ("PASS", "WARN")
               for d in [step_directory(gate, step)] if d is not None and d.is_dir()]
    # Older gates append retention statistics after the final verdict. Keep configure.log and other siblings.
    cache, files = shared / "CMakeCache.txt", shared / "CMakeFiles"
    last = next((line for line in reversed(text.splitlines()) if line and not line.startswith("retention: ")), "")
    if (cache.is_file() and not cache.is_symlink() and files.is_dir() and not files.is_symlink()
            and last == "PASS selected integration checks; unselected behavior is not revalidated"
            and not re.search(r"^(FAIL|SKIP|INCOMPLETE|INCONCLUSIVE)\b", text, re.M)
            and not os.path.lexists(gate / "evidence/kept-builds")
            and (RECENT_OK or older_than(summary, time.time() - RECENT_HOURS * 3600))):
        targets.append(shared)
    total = 0
    for path in targets:
        try:
            check(path, references, pointers)
        except SystemExit:
            continue
        if path == shared:
            total += size(path)
            if apply:
                remove(path)
        else:
            total += slim_directory(path, apply)
    return total


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("mode", choices=("trash", "build", "stale-builds", "retired-images", "path", "slim-gates", "evidence", "worktrees"))
    parser.add_argument("items", nargs="*")
    parser.add_argument("--apply", action="store_true")
    parser.add_argument("--recent", action="store_true", help="allow paths changed within the last 6 hours")
    parser.add_argument("--report", type=Path, help="write the worktree cleanup inventory as JSON")
    args = parser.parse_args()
    global RECENT_OK
    RECENT_OK = args.recent
    if args.mode == 'worktrees':
        if args.recent and not args.items:
            parser.error('--recent requires explicit worktree names')
        clean_worktrees(names=args.items, apply=args.apply, report=args.report)
        return
    if args.mode == "retired-images" and args.items:
        parser.error("retired-images takes no paths")
    if args.report:
        parser.error('--report is only supported for worktrees')
    # Only resolved build paths need the evidence and queue scan. Share it
    # within this invocation, including mixed scratch and build requests.
    references = functools.cache(referenced_builds)
    if args.mode == "slim-gates":
        gates = [run for directory in sorted(BUILD.glob("gate-*"))
                 for run in gate_runs(directory, "summary.txt")]
        # Repeated runs of a label are adjacent. Share the marker inventory, never a deletion decision.
        pointers = functools.lru_cache(maxsize=1)(git_pointers)
        total = sum(slim_gate(g, references, args.apply, pointers) for g in gates)
        print(f"{'Freed' if args.apply else 'Estimated file footprint'} {total / 2**30:.1f} GiB across {len(gates)} gate directories"
              f"{'' if args.apply else ' (dry run; add --apply)'}")
        return
    if args.mode == "evidence":
        seen = set()
        days = float(args.items[0]) if args.items else 7
        kept = cited_evidence()
        targets = [p for p in sorted(EVIDENCE.iterdir()) if p.is_dir() and not p.is_symlink() and p.name not in kept
                   and older_than(p, time.time() - days * 86400)]
        total = sum(size(p, seen) for p in targets)
        for target in targets:
            print(f"{'delete' if args.apply else 'would delete'} {target}")
            if args.apply:
                remove(target)
        print(f"{'Deleted' if args.apply else 'Would delete'} {len(targets)} uncited evidence directories, estimated footprint {total / 2**30:.1f} GiB"
              f"{'' if args.apply else ' (dry run; add --apply)'}; {len(kept)} cited directories kept")
        return
    with ExitStack() as locks:
        clean_paths(args, references, locks)


def retired_images(references, available):
    """Only the gate writes a successful image key in its own CMake build directory."""
    import gate_images
    # A stale checkout must not declare a newer recipe obsolete.
    recipes = 'tools/gate_images.py'
    main = land.git(ROOT, 'show', f'{land.BRANCH}:{recipes}', check=False)
    if main.returncode or main.stdout != (ROOT / recipes).read_text():
        raise SystemExit(f'Use a checkout with {recipes} matching local {land.BRANCH}')
    for path in sorted(BUILD.glob('gate-img-*')):
        match = re.fullmatch(r'gate-img-([a-zA-Z0-9_.+-]+)-(slot(0|[1-9][0-9]*)|full)', path.name)
        if not match or match[1] in gate_images.IMAGES or path.is_symlink() or not path.is_dir():
            continue
        # Scan references before taking the first slot lock. Old checkouts can still build retired images.
        if path.name in references() or not available(int(match[3]) if match[3] else None):
            continue
        key, config = path / '.gate-tree-key', path / 'CMakeCache.txt'
        if any(p.is_symlink() or not p.is_file() for p in (key, config)):
            continue
        if not re.fullmatch(r'[0-9a-f]{16}|[0-9a-f]{40} [0-9a-f]{64}', key.read_text(errors='replace')):
            continue
        entries = config.read_text(errors='replace').splitlines()
        home = CACHE / 'gate-trees' / match[2]
        sources = [Path(line.split('=', 1)[1]) for line in entries if line.startswith('CMAKE_HOME_DIRECTORY:INTERNAL=')]
        if (f'CMAKE_CACHEFILE_DIR:INTERNAL={path}' not in entries or len(sources) != 1
                or '..' in sources[0].parts or not sources[0].is_relative_to(home)):
            continue
        # A repeated gate label can put a run, including an interrupted one, inside a build.
        if any((path / name).exists() for name in ('summary.txt', 'gate-record.json', 'commands.txt')) or any(
                path.glob('????????T??????.??????Z-*')):
            continue
        yield path


def clean_paths(args, references, locks):
    import gate_slots
    slots = gate_slots.SlotQueue(CACHE)

    @functools.cache
    def available(index):
        # Hold the lock through deletion, including when a previous checkout still uses the slot.
        path = slots.slot_path(index) if index is not None else CACHE / 'gate-full.lock'
        try:
            flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
            fd = os.open(path, flags | (os.O_CREAT if args.apply else 0), 0o600)
            locks.callback(os.close, fd)
            if not stat.S_ISREG(os.fstat(fd).st_mode):
                return False
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except FileNotFoundError:
            return not args.apply
        except OSError:
            return False
        return True

    if args.mode == "retired-images":
        paths = retired_images(references, available)
    elif args.mode == "trash":
        paths = TRASH.iterdir() if TRASH.exists() else ()
    elif args.mode == "build":
        paths = (BUILD / name for name in args.items)
    elif args.mode == "path":
        paths = map(Path, args.items)
    else:
        cutoff = time.time() - float(args.items[0] if args.items else 7) * 86400
        paths = BUILD.iterdir()

    targets = []
    for target in paths:
        path = target.absolute()
        if not path.exists() and not path.is_symlink():
            continue
        if args.mode != "retired-images" and path != BUILD and path.is_relative_to(BUILD):
            item = BUILD / path.relative_to(BUILD).parts[0]
            slot = re.fullmatch(r"gate-.+-(?:slot([0-9]+)|full)", item.name)
            if slot and (slot[1] is None or int(slot[1]) < slots.slots or not available(int(slot[1]))):
                if args.mode != "stale-builds":
                    print(f"Refused: {item} belongs to a configured or busy gate slot")
                continue
        if args.mode == "stale-builds":
            # Keep records even when a gate label happens to end in a retired slot number.
            if (target.name in references() or next(gate_runs(target, "gate-record.json"), None)
                    or next(gate_runs(target, "summary.txt"), None) or not older_than(target, cutoff)):
                continue
        try:
            targets.append(check(target, references))
        except SystemExit as refusal:
            print(refusal)
    seen = set()
    total = count = 0
    for target in targets:
        if not target.exists() and not target.is_symlink():
            continue
        bytes_ = size(target, seen)
        print(f"{'delete' if args.apply else 'would delete'} {target} ({bytes_ / 2**20:.0f} MiB)")
        if args.apply:
            try:
                remove(target)
            except OSError as error:
                print(f"failed to delete {target}: {error}; carrying on")
                continue
        count += 1
        total += bytes_
    print(f"{'Deleted' if args.apply else 'Would delete'} {count} items, estimated footprint {total / 2**30:.1f} GiB"
          f"{'' if args.apply else ' (dry run; add --apply)'}")


if __name__ == "__main__":
    main()
