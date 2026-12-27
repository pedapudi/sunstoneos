#!/usr/bin/env python3
"""Run explicitly selected integration builds and checks, once each.

Host configuration stays in CACHE/bin/cfg.sh. This tool never launches a board.
A gate builds a commit, not a working tree: it reads the source checkout's HEAD
once and refuses a checkout with uncommitted or untracked changes. Every gate holds one of the host's gate slots
(CACHE/gate.lock.0 to N-1, tools/gate_slots.py; a landing may take slot 0, which workers never use, and goes ahead of waiting
workers; CACHE/gate-full.lock for --full), so only N gates run side by side, each with its share of the cores. Each slot owns
one checkout, CACHE/gate-trees/slotN (--full: CACHE/gate-trees/full), a detached worktree of the source's repository, and one
set of build directories, CACHE/build/gate-*-slotN. The gate checks the commit out there and builds into those directories, so
it rebuilds only what changed since the last gate in its slot, whatever worktree started either gate, and the source checkout
may change once the gate has read its HEAD. The gate refuses a slot checkout that is not clean and fails if a step changes it.
The steps that depend on wall time hold CACHE/gate-timing.lock.
Use checks/check-index.py --changed PATH... to help choose focused checks; its
textual coverage is advisory. Component checks outside this gate run directly.
The full gate conditions hook fixtures on --affected or --changed scope. Its
default without either option considers all tracked files.

A gate keeps going: it runs every selected step, records every failure
in summary.txt and exits nonzero if any step failed. A step whose build failed
is recorded as SKIP and counts as a failure. --fail-fast stops at the first
failure and runs the steps one at a time in their fixed order. Builds finish
before checks start. The gate runs independent checks in parallel (--jobs
workers) while MemAvailable stays above --min-available-gb. Serial checks
follow the parallel group. Wall-time checks take the timing lock. Every check
runs with the environment recorded in environment.txt.
Broad selections keep step logs and receipts. Use --keep-step-output for
diagnostics, including a snapshot of mutable builds on failure. Documentation-link and
status-record checks report WARN lines and do not fail the gate unless
--strict-docs is given.
"""
import argparse
import atexit
import fcntl
import functools
import hashlib
import importlib.util
import json
from pathlib import Path
from host_evidence import copy_evidence, gate_records, unique_directory
import host_priority
import build_graph
import gate_images
import gate_slots
import host_space
import land
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait

VARIANTS = gate_images.VARIANTS
# OS-core checks and the central target each needs. The core central build is
# configured without external applications.
DEPENDENCIES = {'kernel': 'kernel-check', 'soak8': 'smp8-soak-model'}
CORE_SCRIPTS = ('shared-helpers', 'evidence-records', 'check-index', 'pmic-tree', 'power-domains-tree')
CORE_CHECKS = (*DEPENDENCIES, *CORE_SCRIPTS)
INCONCLUSIVE_EXIT = 75        # checks/guest_run.py: the host stopped the run twice; the check says nothing about the code
def external_applications(paths):
    """Load each selected application's own build targets and check commands."""
    applications = {}
    for path in dict.fromkeys(Path(p).resolve() for p in paths if p):
        port = path / 'sunstoneos'
        record = json.loads((port / 'gate.json').read_text())
        name = record['name']
        if not re.fullmatch(r'[a-z][a-z0-9_-]*', name) or name in applications:
            raise ValueError('application names must be unique lowercase identifiers')
        checks = record.get('checks', {})
        if not isinstance(checks, dict):
            raise ValueError('application checks must be an object')
        for check, spec in checks.items():
            if (not re.fullmatch(r'[a-z][a-z0-9_-]*', check) or check in CORE_CHECKS or
                not isinstance(spec, list) or len(spec) != 2 or
                not isinstance(spec[0], str) or not re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9_.+-]*', spec[0]) or
                not isinstance(spec[1], list) or not spec[1] or not all(isinstance(x, str) for x in spec[1])):
                raise ValueError('invalid application check: ' + str(check))
            if any(check in app['checks'] for app in applications.values()):
                raise ValueError('duplicate application check: ' + check)
        applications[name] = dict(record, root=path)
    return applications


def output_option(entry):
    """The option that names a check's new output directory, or None."""
    declared = entry.get('output_option')
    if declared:
        return declared
    return '--output' if '--output' in entry.get('required_arguments', ()) or entry.get('output') is True else None


def available_gib():
    """MemAvailable in GiB, or None when the system does not report it."""
    try:
        for line in Path('/proc/meminfo').read_text().splitlines():
            if line.startswith('MemAvailable:'):
                return int(line.split()[1]) / 1048576
    except (OSError, ValueError, IndexError):
        pass
    return None


# Needs that only a board or the host's USB ports can meet. A check that has only these needs is reported, never refused.
BOARD_NEEDS = {'USB access', '--fel'}


def load_gate_inputs(index):
    """What the checks declare for the gate (GATE_RUNS, GATE_BOARD, GATE_WAIVED; checks/check-index.py) and the images it builds."""
    gate = {name: entry.get('gate', {}) for name, entry in index.items()}
    for name, declaration in gate.items():
        if 'runs' in declaration and not declaration['runs']:
            raise ValueError('%s declares no gate runs' % name)
    return {'images': gate_images.IMAGES, 'bundles': gate_images.BUNDLES, 'fixtures': gate_images.FIXTURES,
            'checks': {n: {'runs': [{'args': a} for a in g['runs']]} for n, g in gate.items() if 'runs' in g},
            'board': [n for n, g in gate.items() if 'board' in g],
            'waived': {n: g['waived'] for n, g in gate.items() if 'waived' in g}}


def gate_entries(checks, index):
    """Selected checks with declared runs or inputs beyond their default host mode."""
    return [check for check in checks if check['status'] == 'pending' or
            'runs' in index.get(check['check'], {}).get('gate', {})]


def classify_affected(entries, index, inputs):
    """Sort affected checks with declared runs or additional inputs into the reported groups.

    entries: [{'check': file name, 'needs': [...]}]. Returns a dict:
      supplied    in the registry, so the gate builds the image and runs them;
      board       need a board or USB access: reported, they do not refuse;
      waived      listed in the registry's waivers with a reason (inputs the gate does not supply yet);
      unsupplied  everything else: the gate refuses, naming each."""
    result = {'supplied': [], 'board': [], 'waived': [], 'unsupplied': []}
    for entry in entries:
        name, needs = entry['check'], entry.get('needs', [])
        record = index.get(name)
        if record is None or record.get('library') or needs == ['helper module']:
            continue                                       # a deleted check, or a helper module that no one runs
        if name in inputs['checks']:
            result['supplied'].append(name)
        elif record.get('usb') or name in inputs['board'] or (needs and set(needs) <= BOARD_NEEDS):
            result['board'].append(name)
        elif name in inputs['waived']:
            result['waived'].append(name)
        else:
            result['unsupplied'].append((name, needs))
    return result


def placeholders(command):
    """The (kind, name) pairs a registered command asks for: {elf:IMAGE}, {build:IMAGE}, {bundle:NAME} and {fixture:NAME}."""
    return sorted({(m.group(1), m.group(2)) for part in command
                   for m in re.finditer(r'\{(elf|build|bundle|fixture):([A-Za-z0-9_-]+)\}', part)})


def tree_state(source):
    """The checkout's revision, status text, and the SHA-256 of the tracked
    diff and of the untracked files.

    Each untracked, non-ignored path contributes its name and the SHA-256 of
    its contents (a symbolic link's target; a nested repository's name only).
    None stands for a value Git or the file system could not produce,
    including an untracked file that cannot be read."""
    def git(*command, text=False):
        return subprocess.run(['git', *command], cwd=source, capture_output=True, text=text)
    head = git('rev-parse', 'HEAD', text=True)
    status = git('status', '--porcelain', text=True)
    diff = git('diff', '--binary', 'HEAD')
    listed = git('ls-files', '--others', '--exclude-standard', '-z')
    untracked = None
    if listed.returncode == 0:
        names = sorted(name for name in listed.stdout.split(b'\0') if name)
        digest = hashlib.sha256()
        try:
            for name in names:
                path = source / os.fsdecode(name)
                if path.is_symlink():
                    content = os.fsencode(os.readlink(path))
                elif path.is_dir():
                    content = b''
                else:
                    content = path.read_bytes()
                digest.update(name + b'\0' + hashlib.sha256(content).digest())
        except OSError:
            pass
        else:
            untracked = (digest.hexdigest(), len(names))
    return (head.stdout.strip() if head.returncode == 0 else None,
            status.stdout if status.returncode == 0 else None,
            hashlib.sha256(diff.stdout).hexdigest() if diff.returncode == 0 else None, untracked)


def slot_checkout(tree, source, revision):
    """Check revision out, detached, in the slot's checkout TREE, a worktree of the source's repository added the first time.

    The slot's build directories hold builds of whatever TREE last held, so a gate rebuilds only what changed since then. A tree
    with local changes (a step of an earlier gate wrote into it) is refused, never cleaned: what is there may be the only record
    of what that step did. Returns None, or why the gate cannot use TREE."""
    def git(cwd, *command):
        return subprocess.run(['git', *command], cwd=cwd, capture_output=True, text=True)
    if not tree.exists():
        tree.parent.mkdir(parents=True, exist_ok=True)
        # -f: a tree moved to the trash is still registered with Git; the slot owns its path, so it is added again.
        added = git(source, 'worktree', 'add', '-q', '-f', '--detach', str(tree), revision)
        return 'cannot add the slot checkout %s: %s' % (tree, added.stderr.strip()) if added.returncode else None
    top = git(tree, 'rev-parse', '--show-toplevel', '--path-format=absolute', '--git-common-dir')
    repository = git(source, 'rev-parse', '--path-format=absolute', '--git-common-dir')
    if top.returncode or Path(top.stdout.split('\n')[0]).resolve() != tree:
        return 'the slot checkout %s is not a Git worktree; move it to the trash so that the gate adds it again' % tree
    if top.stdout.split('\n')[1] != repository.stdout.strip():
        return 'the slot checkout %s is a worktree of %s, not of the repository of %s' % (tree, top.stdout.split('\n')[1], source)
    status = git(tree, 'status', '--porcelain')
    if status.returncode or status.stdout:
        return ('the slot checkout %s has local changes, written by a step of an earlier gate; see what wrote them, then restore '
                'the tracked files (git -C %s checkout -- .) and move the untracked ones to the trash:\n%s'
                % (tree, tree, (status.stdout or status.stderr).rstrip()))
    moved = git(tree, 'checkout', '-q', '--detach', revision)
    return 'cannot check %s out in %s: %s' % (revision, tree, moved.stderr.strip()) if moved.returncode else None


def gate_environment(source, cache, build_root):
    """The environment of every build, configure step and check: a temporary directory on the main disk (never /tmp), the host
    compilers on PATH and no bytecode files in the source."""
    host_space.use_disk_tmp(build_root)
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    # Resolve sanitizer traces locally. Negative tests can block waiting for a remote symbol server.
    env['DEBUGINFOD_URLS'] = ''
    env['SUNSTONEOS_DIR'] = str(source)
    # Undefined behaviour ends a host test: without this, clang's sanitizer prints a report and the test still passes.
    env['UBSAN_OPTIONS'] = 'halt_on_error=1:print_stacktrace=1'
    env['PATH'] = str(cache / 'host/usr/lib/llvm-21/bin') + os.pathsep + env.get('PATH', '')
    return env


TIMING_HISTORY = 20


def earlier_timings(build_root, output):
    """{step: host seconds} from the timing.txt of the latest earlier gates under build_root (the latest TIMING_HISTORY by
    modification time), the most recent record of each step winning. Unreadable records are skipped."""
    records = [(stamp, path) for stamp, path in gate_records(build_root, 'timing.txt') if path.parent != output]
    known = {}
    for _, path in sorted(records)[-TIMING_HISTORY:]:          # oldest first, so a later record replaces an earlier one
        try:
            for line in path.read_text().splitlines():
                seconds, _, name = line.strip().partition(' ')
                known[name.strip()] = float(seconds)
        except (OSError, ValueError):
            continue
    return known


def take_gate_lock(cache, name):
    """Block until this process holds CACHE/NAME; the returned file keeps the lock while it is referenced."""
    cache.mkdir(parents=True, exist_ok=True)
    handle = open(cache / name, 'a+')
    try:
        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        handle.seek(0)
        print('waiting for %s, held by %s' % (cache / name, handle.read().strip() or 'another gate'), flush=True)
        fcntl.flock(handle, fcntl.LOCK_EX)
    handle.seek(0)
    handle.truncate()
    handle.write('pid %d since %s\n' % (os.getpid(), time.strftime('%Y-%m-%dT%H:%M:%S')))
    handle.flush()
    return handle


# The audit has its own process group so a timeout can stop all its workers.
# Forward cancellation of the outer gate to this group too.
active_audit = None


def stop_audit():
    # A worker may outlive a crashed group leader.
    if active_audit is not None and active_audit.returncode != 0:
        try:
            os.killpg(active_audit.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass


def run_audit(command, timeout, **options):
    global active_audit
    with subprocess.Popen(command, process_group=0, **options) as child:
        active_audit = child
        try:
            return child.wait(timeout)
        finally:
            stop_audit()
            active_audit = None


@functools.cache
def cmake_tracks_changes(source, previous, revision):
    """A normal CMake build follows existing source files, compiler depfiles and CMAKE_CONFIGURE_DEPENDS.
    Keep source additions and deletions on the explicit configure path. A check script used by configure
    is itself a configure dependency. Image generators do not read the prose paths known to land."""
    if not re.fullmatch('[0-9a-f]{40}', previous):
        return False
    diff = subprocess.run(['git', 'diff', '--no-renames', '--name-status', '-z', previous, revision, '--'],
                          cwd=source, capture_output=True)
    if diff.returncode:
        return False
    entries = diff.stdout.split(b'\0')[:-1]
    prose = [land.glob_regex(pattern) for pattern in land.PROSE]
    return len(entries) % 2 == 0 and all(
        (status == b'M' and path.endswith((b'.c', b'.cc', b'.cpp', b'.S', b'.h', b'.hpp'))) or
        (status in (b'A', b'M', b'D') and (re.fullmatch(rb'checks/.+\.py', path) or
                                          any(pattern.fullmatch(os.fsdecode(path)) for pattern in prose)))
        for status, path in zip(entries[::2], entries[1::2]))


def image_byproducts(directory, targets):
    """Include outputs of PRE_LINK and POST_BUILD. Make can consider the ELF current without them."""
    for target in targets:
        if target.startswith(build_graph.OS_TARGET_PREFIX):
            out = directory / 'os-image'
            if target != build_graph.OS_TARGET_PREFIX:
                out /= target
            for name in ('build-id.txt', 'source-revision.o', 'image.map', 'link-check.json'):
                yield out / name
        elif target.startswith('a733-stage2'):
            yield directory / (target + '.bin')
        elif target == 'a733-card-fel-recovery':
            yield directory / 'a733-card-fel-warm.elf'
            yield directory / 'card-fel-recovery/gate.elf'
            yield directory / 'card-fel-recovery/gate.bin'


def intact_build(directory):
    """A surviving object without its compiler depfile can silently miss the next header edit."""
    if not all((directory / name).is_file() for name in ('CMakeCache.txt', 'Makefile', 'CMakeFiles/Makefile.cmake')):
        return False
    for _, _, files in os.walk(directory / 'CMakeFiles'):
        names = set(files)
        if any(f + '.d' not in names for f in files if f.endswith(('.c.obj', '.cc.obj', '.cpp.obj'))):
            return False
    return True


def bundle_complete(directory, revision, arguments):
    """A link can succeed before binary conversion or recording. Verify both artifacts and their variant."""
    try:
        record = json.loads((directory / 'input-identities.json').read_text())
        variant = 'os-cpu-return-dcdc3-800-v1' if '--cpu-return-dcdc3-800' in arguments else 'legacy'
        return (record['repository_revision_at_build'] == revision
                and record['bundle'] == int(arguments[arguments.index('--bundle') + 1])
                and record['execution_variant'] == variant and record['physical_access'] is False
                and bool(record['provider_compiler_inputs'])
                and record['provider_compiler_inputs'] == record['platform_build']['provider_closure']
                and all(item['sha256'] == hashlib.sha256((directory / item['snapshot']).read_bytes()).hexdigest()
                        for item in record['provider_compiler_inputs'].values())
                and all(record[field] == hashlib.sha256((directory / path).read_bytes()).hexdigest()
                        for field, path in (('elf_sha256', 'build/probe.elf'), ('binary_sha256', 'probe.bin'))))
    except (OSError, ValueError, TypeError, KeyError, IndexError, AttributeError):
        return False


def host_writes():
    """Linux process I/O accounting includes children the gate has waited for."""
    try:
        fields = dict(line.split(': ') for line in Path('/proc/self/io').read_text().splitlines())
        return int(fields['write_bytes']), int(fields['cancelled_write_bytes'])
    except (OSError, KeyError, ValueError):
        return None


def main(argv=None):
    host_priority.lower()             # nice 10 and the idle I/O class for the gate and everything it starts (tools/host_priority.py)
    initial_writes = host_writes()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('label', help='evidence label; existing directories receive a unique child')
    parser.add_argument('--reason', default='', help='optional changed behavior and risk this selection checks')
    parser.add_argument('--target', action='append', default=[], help='OS-core central CMake target; repeat to add targets')
    parser.add_argument('--variant', choices=VARIANTS, action='append', default=[])
    parser.add_argument('--check', action='append', default=[], help='core check or check declared by an external application')
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument('--affected', metavar='RANGE', help='select indexed checks for BASE..HEAD and one supervised OS baseline')
    selection.add_argument('--changed', nargs='+', metavar='PATH', help='select indexed checks for repository paths and one OS baseline')
    parser.add_argument('--only', nargs='*', metavar='CHECK',
                        help='with --changed: run these indexed checks (file names in checks/) in place of the checks the paths select, '
                        'with the OS baseline and the images they use; none runs the baseline alone (tools/land.py passes the checks '
                        'whose inputs differ from every recorded tree it compared)')
    parser.add_argument('--record-base', metavar='COMMIT',
                        help='with --changed: on a pass, write gate-record.json with COMMIT as its base. A record stands for a pass, '
                        'on its tree, of the OS baseline build and of every check the gate can run. The caller vouches for the checks '
                        'this gate does not run: each has the same inputs here as in the tree of a passing record whose base is a '
                        'commit main was landed at (tools/land.py passes the main commit it merged)')
    parser.add_argument('--full', action='store_true', help='explicit broad integration milestone: all core and application central targets, every OS variant and all listed checks')
    parser.add_argument('--cache', type=Path, default=Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos')))
    parser.add_argument('--build-root', type=Path, help='build and gate evidence directory; defaults to CACHE/build')
    parser.add_argument('--keep-step-output', action='store_true',
                        help='keep passing check records and full failure artifacts, as for a focused gate')
    parser.add_argument('--application', type=Path, action='append', default=[],
                        help='external checkout with sunstoneos/gate.json; repeat to add applications')
    parser.add_argument('--trials', type=int, default=1, help='predeclared soak8 trials, not failure retries (default: 1)')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--fail-fast', action='store_true',
                      help='stop at the first failure and run steps one at a time')
    mode.add_argument('--keep-going', action='store_true',
                      help='run every selected step and report every failure (the default)')
    parser.add_argument('--jobs', type=int, help='parallel checks and the -j of builds when keeping going '
                        '(default: the usable cores divided across the gate slots, tools/gate-slots.json; 8 for --full)')
    parser.add_argument('--priority', choices=sorted(gate_slots.CLASS), default=os.environ.get('SUNSTONE_GATE_PRIORITY', gate_slots.WORKER),
                        help='landing gates may take slot 0 and go ahead of waiting workers (tools/land.py sets it; default: worker)')
    parser.add_argument('--min-available-gb', type=float, default=32,
                        help='start no new check while MemAvailable is below this many GiB (default: 32)')
    parser.add_argument('--memory-wait', type=int, default=3600,
                        help='seconds a check waits for MemAvailable (or a wall-time step for the load) to recover before it '
                        'fails unstarted (default: 3600)')
    parser.add_argument('--max-load', type=float, default=os.cpu_count(),
                        help='start no wall-time step while the 1-minute load average is at or above this (default: the core count)')
    parser.add_argument('--check-timeout', type=int, default=3600, help='seconds allowed to each check (default: 3600)')
    parser.add_argument('--strict-docs', action='store_true',
                        help='fail, instead of warn, when a documentation-link or status-record check fails')
    args = parser.parse_args(argv)
    if not args.full and not (args.target or args.variant or args.check or args.affected or args.changed):
        parser.error('select --target, --variant or --check; --full is only for justified broad validation')
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', args.label):
        parser.error('label must be a single filename beginning with a letter or digit')
    if (args.jobs is not None and args.jobs < 1) or args.min_available_gb < 0 or args.check_timeout < 1:
        parser.error('--jobs and --check-timeout must be positive and --min-available-gb cannot be negative')
    if args.trials < 1 or (args.trials != 1 and not args.full and 'soak8' not in args.check):
        parser.error('--trials must be positive and applies only to soak8')
    if any(not re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9_.+-]*', t) or t in
           {'help', 'clean', 'install', 'edit_cache', 'rebuild_cache', 'depend'} for t in args.target):
        parser.error('--target must name a build target')
    source, cache = args.source.resolve(), args.cache.resolve()
    if not (source / 'CMakeLists.txt').is_file():
        parser.error('source must be a SunstoneOS checkout')
    if args.record_base:
        if not args.changed:
            parser.error('--record-base applies only to --changed; an --affected gate records the start of its range')
        resolved = subprocess.run(['git', 'rev-parse', '--verify', '-q', args.record_base + '^{commit}'], cwd=source,
                                  capture_output=True, text=True)
        if resolved.returncode or subprocess.run(['git', 'merge-base', '--is-ancestor', resolved.stdout.strip(), 'HEAD'],
                                                 cwd=source).returncode:
            parser.error('--record-base must name a commit that HEAD contains')
        args.record_base = resolved.stdout.strip()
    if args.only is not None and not args.changed:
        parser.error('--only applies only to --changed')
    # The gate builds the commit that the source has checked out. Local changes are refused rather than carried into the slot's
    # checkout: tools/land.py takes only a pass on a clean tree, and carrying them would leave untracked files in the slot's
    # checkout that the next gate would have to delete.
    status = subprocess.run(['git', 'status', '--porcelain'], cwd=source, capture_output=True, text=True)
    if status.returncode != 0:
        parser.error('source must be a Git checkout: ' + status.stderr.strip())
    if status.stdout:
        parser.error('the source has uncommitted or untracked changes; commit them, because a gate builds a commit:\n'
                     + status.stdout.rstrip())
    revision = subprocess.run(['git', 'rev-parse', '--verify', 'HEAD^{commit}'], cwd=source, capture_output=True, text=True)
    if revision.returncode != 0:
        parser.error('the source has no commit checked out: ' + revision.stderr.strip())
    requested, revision = source, revision.stdout.strip()
    # A gate runs in one of the host's slots, whoever starts it: a direct call waits its turn behind the gates that wait before it
    # (a landing goes ahead of workers). The full suite takes its own lock so that it blocks no landing. The slot is held until
    # the process exits.
    slot_config = gate_slots.load_config()
    gate_slots.reserve_cpus(slot_config)       # the gate and everything it starts stay off the CPU of the USB interrupt
    if not args.full and args.priority == gate_slots.WORKER and args.jobs is not None:
        # A worker gate gets its slot's share of the host's cores. The slots run side by side, so a --jobs above the share does not
        # speed this gate up beyond the cores it may use: it oversubscribes the host for the landing gate and every other worker, whose
        # QEMU runs and model timeouts then fail on load alone (load average 64 to 70 on 24 cores, 2026-11-14). Landing gates and --full
        # keep their own rules.
        share = gate_slots.jobs_per_slot(slot_config, gate_slots.slot_count(slot_config))
        if args.jobs > share:
            parser.error('--jobs %d is above the share of a worker gate, %d (the usable cores divided across the %d gate slots, '
                         'tools/gate-slots.json): the slots run side by side, and more jobs than the share oversubscribe the host for '
                         'every other gate. Leave --jobs out or pass at most %d.'
                         % (args.jobs, share, gate_slots.slot_count(slot_config), share))
    if args.full:
        gate_lock = take_gate_lock(cache, 'gate-full.lock')        # the full suite blocks no landing and uses no slot
        slots, build_jobs = 1, 12
        args.jobs = args.jobs or 8
    else:
        queue = gate_slots.SlotQueue(cache, slot_config)
        gate_lock = queue.acquire(args.priority, args.label, lambda message: print(message, flush=True))
        slots = queue.slots
        build_jobs = gate_slots.jobs_per_slot(slot_config, slots)
        args.jobs = args.jobs or build_jobs
    # The slot's own checkout and build directories (CACHE/gate-trees/TREE, CACHE/build/gate-*-TREE): the slot lock, or the full
    # suite's lock, is the only lock they need.
    tree = 'full' if args.full else 'slot%d' % gate_lock.index
    slot_handle = gate_lock if args.full else gate_lock.handle
    source = cache / 'gate-trees' / tree
    refused = slot_checkout(source, requested, revision)
    if refused:
        print('REFUSED: ' + refused, file=sys.stderr)
        return 2
    targets = list(dict.fromkeys(args.target))
    variants = list(VARIANTS) if args.full else list(dict.fromkeys(args.variant))
    indexed, pending, affected_plan, hook_scope = [], [], None, None
    inputs, classified = None, {'supplied': [], 'board': [], 'waived': [], 'unsupplied': []}
    # --check can also name an indexed check with its own declared gate runs.
    explicit = [] if args.full else [Path(name).stem for name in dict.fromkeys(args.check)
                                      if name not in CORE_CHECKS and (source / 'checks' / (Path(name).stem + '.py')).is_file()]
    prose, serial = {}, set()
    if args.full or args.affected or args.changed or explicit:
        try:
            spec = importlib.util.spec_from_file_location('affected', source / 'checks/affected.py')
            selector = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(selector)
            prose, serial = selector.indexer.PROSE_CHECKS, selector.indexer.SERIAL_CHECKS
            if args.full:
                index = selector.indexer.generate()
                indexed = [{'check': name, 'output': bool(output_option(entry)), 'output_option': output_option(entry)}
                           for name, entry in sorted(index.items()) if entry['pure_host']]
                pending = [{'check': name, 'needs': selector.needs(entry)}
                           for name, entry in sorted(index.items()) if not entry['pure_host'] and not entry['library']]
                scope_range, scope_paths = args.affected, args.changed
                basis = 'explicit range or paths'
                if not (scope_range or scope_paths):
                    tracked = subprocess.check_output(['git', 'ls-tree', '-r', '--name-only', '-z', 'HEAD'], cwd=source)
                    scope_paths = [os.fsdecode(path) for path in tracked.split(b'\0') if path]
                    basis = 'all tracked files'
                scope = selector.plan(scope_range, scope_paths, index=index)
                selected = any(check['check'] == 'pre-push-hook.py' for check in scope['checks'])
                indexed = [check for check in indexed if check['check'] != 'pre-push-hook.py' or selected]
                hook_scope = {'basis': basis, 'selected': selected, 'plan': scope}
                # Only affected checks select declared modes in a full gate.
                # Unaffected pure-host checks retain their default invocation.
                affected_entries = gate_entries(scope['checks'], index)
            else:
                named = {name + '.py' for name in explicit}
                only = None if args.only is None else named.union(args.only)
                index = selector.indexer.generate(only=only)
                affected_plan = selector.plan(args.affected, args.changed, index=index, only=only)
                if args.only is not None:
                    # Comparing historical inputs can also select checks removed from this tree.
                    removed = sorted(set(args.only) - index.keys())
                    if removed:
                        print('--only: not in this tree, nothing to run: ' + ', '.join(removed), flush=True)
                    affected_plan['only'] = sorted(index.keys() & set(args.only))
                elif named:
                    present = {check['check'] for check in affected_plan['checks']}
                    affected_plan['checks'] += selector.plan(index=index, only=named - present)['checks']
                indexed = [check for check in affected_plan['checks'] if check['status'] == 'runnable']
                pending = [check for check in affected_plan['checks'] if check['status'] == 'pending']
                affected_entries = gate_entries(affected_plan['checks'], index)
                variants = list(dict.fromkeys([*variants, affected_plan['baseline']]))
            inputs = load_gate_inputs(index)
            classified = classify_affected(affected_entries, index, inputs)
            # A declaration specifies the complete gate invocation, including
            # image modes of otherwise pure-host checks. Do not run its default
            # a second time; declarations can list both modes when needed.
            indexed = [check for check in indexed if check['check'] not in classified['supplied']]
        except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
            parser.error('cannot select indexed checks: ' + str(error))
        for name in classified['supplied']:
            for run_ in inputs['checks'][name]['runs']:
                for kind, image in placeholders(run_['args']):
                    if kind == 'fixture':
                        if image not in inputs['fixtures']:
                            parser.error('%s names the unknown fixture %s' % (name, image))
                    elif kind == 'bundle':
                        if image not in inputs['bundles']:
                            parser.error('%s names the unknown bundle %s' % (name, image))
                    elif image in VARIANTS and image not in variants:
                        variants.append(image)
                    elif image not in VARIANTS and image not in inputs['images']:
                        parser.error('%s names the unknown image %s' % (name, image))
    paths = list(args.application)
    paths += [p for p in os.environ.get('SUNSTONE_EXTERNAL_APPLICATIONS', '').split(';') if p]
    try:
        configured = external_applications(paths)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error('invalid external application: ' + str(error))
    application_checks = {check: name for name, app in configured.items() for check in app['checks']}
    known_checks = (*CORE_CHECKS, *application_checks, *explicit)
    checks = list(known_checks) if args.full else [c for c in dict.fromkeys(args.check) if c not in explicit]
    # Core commands already run these scripts with their established arguments.
    indexed = [check for check in indexed if Path(check['check']).stem not in set(checks) & set(CORE_SCRIPTS)]
    if any(check not in known_checks for check in checks):
        parser.error('unknown check; external checks require --application or SUNSTONE_EXTERNAL_APPLICATIONS')
    for check in checks:
        if check in DEPENDENCIES and DEPENDENCIES[check] not in targets:
            targets.append(DEPENDENCIES[check])
    # Each selected application and the central targets of its selected checks.
    applications = {}
    for check in checks:
        if check in application_checks:
            name = application_checks[check]
            target = configured[name]['checks'][check][0]
            applications.setdefault(name, [])
            if target not in applications[name]:
                applications[name].append(target)
    state = tree_state(source)
    # --build-root places the gate's own output. The build directories belong to the slot and stay in CACHE/build, so a gate under
    # a new --build-root still rebuilds only what changed.
    builds = cache / 'build'
    build_root = args.build_root.resolve() if args.build_root else builds
    try:
        host_space.preflight(build_root)
    except host_space.SpaceShortage as error:
        print('REFUSED: ' + str(error), file=sys.stderr)
        return 2
    output = build_root / ('gate-' + args.label)
    output = unique_directory(output)
    env = gate_environment(source, cache, build_root)
    cfg, build_dir = cache / 'bin/cfg.sh', builds / ('gate-central-' + tree)
    application_builds = {name: builds / ('gate-' + name + '-' + tree) for name in configured}
    python = cache / 'venv/bin/python'
    qemu = cache / 'host/usr/bin/qemu-system-aarch64'
    evidence = output / 'evidence'
    evidence_lock = threading.Lock()
    # A broad gate can run hundreds of checks. Reuse depends on gate-record.json and
    # summary.txt, never on a private copy of every successful check's output.
    detailed = args.keep_step_output or not (args.full or args.affected or args.changed)
    # Checks write their evidence directories in RAM. See keep_evidence for what reaches disk. The checks'
    # build trees, disk images and copies are scratch that no later gate reuses, and writing them to disk and deleting them
    # at the gate's end was most of a gate's disk writes (9.3 GB of 18.6 GB in a gate of the 283 selection). The existing
    # MemAvailable floor (--min-available-gb, wait_for_host) holds back new checks while RAM is short.
    # A gate holds a lock on its RAM directory for its life; a gate that was killed (atexit does not run on a signal) leaves
    # its directory unlocked, holding RAM until a reboot, and the next gate reclaims it. The directory is locked before it
    # takes its listed name, so no gate sees a living gate's directory unlocked.
    for old in Path('/dev/shm').glob('sunstoneos-gate-*'):
        try:
            handle = os.open(old, os.O_RDONLY | os.O_DIRECTORY)
        except OSError:
            continue
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
            shutil.rmtree(old, ignore_errors=True)
        except OSError:
            pass                                                    # a living gate's
        finally:
            os.close(handle)
    unnamed = Path(tempfile.mkdtemp(prefix='.sunstoneos-gate-', dir='/dev/shm'))
    scratch_lock = os.open(unnamed, os.O_RDONLY | os.O_DIRECTORY)
    fcntl.flock(scratch_lock, fcntl.LOCK_EX)
    scratch = unnamed.with_name('sunstoneos-gate-%s-%s' % (args.label, unnamed.name[-8:]))
    os.rename(unnamed, scratch)
    atexit.register(shutil.rmtree, scratch, True)
    spec = importlib.util.spec_from_file_location('clean_generated', Path(__file__).with_name('clean-generated.py'))
    cleaner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(cleaner)

    def scratch_evidence(name, command):
        """The command with its evidence paths moved into the step's own RAM directory, and that directory (None when the step
        writes no evidence)."""
        root, prefix = scratch / name, str(evidence) + os.sep
        if not any(prefix in value for value in command):
            return command, None
        return [value.replace(prefix, str(root) + os.sep) for value in command], root

    def keep_evidence(root, verdict):
        if not detailed and verdict == 'PASS':
            return
        # Keep failing and inconclusive outputs intact, even on routine landings.
        if verdict in ('PASS', 'WARN'):
            for top in sorted(root.iterdir()):
                for directory in ([d for d in sorted(top.iterdir()) if d.is_dir() and not d.is_symlink()]
                                  if top.name in ('images', 'indexed') and top.is_dir() else [top]):
                    if directory.is_dir() and not directory.is_symlink():
                        cleaner.slim_directory(directory)
        # Parallel copies can both try to create the same parent directory.
        with evidence_lock:
            copy_evidence(root, evidence, pass_fds=(scratch_lock,))

    def record_peak():
        """Record what this gate's directories occupy: its output and the build directories of its slot.
        preflight sizes the next gate's free space from the last ten (tools/host_space.py)."""
        try:
            if not (output / host_space.PEAK_FILE).exists():
                host_space.write_peak(output, [output, *builds.glob('gate-*-' + tree)])
        except OSError:
            pass
    atexit.register(record_peak)         # a gate that stops early still records its peak

    fail_fast = args.fail_fast
    jobs = 1 if fail_fast else args.jobs
    # Side-by-side image builds (tools/gate_slots.py image_builds): how many at once, the -j of each and the measured peak of one.
    image_builds, image_jobs, image_peak_gb = (1, build_jobs, 0) if fail_fast else gate_slots.image_builds(slot_config, build_jobs)
    # Every check, build and configure step runs with this environment; it is
    # recorded in environment.txt. Only the configure steps use cfg.sh.
    results, timings, commands, tasks = {}, [], {}, []
    guard = threading.Lock()

    class Stop(Exception):
        """Fail-fast mode ends the gate at the first failed step."""

    def note(message):
        with guard:
            print(message, flush=True)
            with (output / 'summary.txt').open('a') as stream:
                stream.write(message + '\n')
            # Land redirects stdout to the permanent log. Keep its operator informed while other checks finish.
            if args.priority == gate_slots.LANDING and message.startswith(('FAIL ', 'INCONCLUSIVE ')):
                step = message.split()[1].rstrip(':')
                log = output / (step + '.log')
                try:
                    print(message, log if log.is_file() else output / 'summary.txt', file=sys.stderr, flush=True)
                except OSError:
                    pass  # A closed terminal cannot change the stored verdict.

    def prose_only(script, log):
        """Whether a failed check failed only on documentation prose."""
        if args.strict_docs or script not in prose:
            return False
        allowed = prose[script]
        if allowed is True:
            return True
        failed = set(re.findall(r'^(?:FAIL|ERROR): (\w+)', log, re.M))
        return bool(failed) and failed <= set(allowed)

    def run(name, command, script=None, timeout=None, verify=None):
        """Run one step; the result is recorded as PASS, WARN or FAIL."""
        command = [str(value) for value in command]
        with guard:
            commands[name] = command
            with (output / 'commands.txt').open('a') as stream:
                stream.write(name + ': ' + shlex.join(command) + '\n')
        gate_slots.wait_for_board(cache, note)       # a board run in its FEL work is host-timed: do not start a step beside it
        command, ram = scratch_evidence(name, command)
        # The step's temporary files (a compiler's assembly, a check's tempfile fixtures) are its own scratch too: a temporary
        # directory in RAM beside its evidence, removed when the step ends. On the disk they were a quarter of a gate's writes.
        temporary = scratch / ('tmp-' + name)
        temporary.mkdir()
        step_env = dict(env, TMPDIR=str(temporary), TMP=str(temporary), TEMP=str(temporary))
        started, detail, returncode = time.monotonic(), '', None
        with (output / (name + '.log')).open('w') as log:
            try:
                # Keep both locks while a live child still uses this checkout, even if the gate dies.
                options = dict(cwd=source, env=step_env, stdin=subprocess.DEVNULL, stdout=log,
                               stderr=subprocess.STDOUT, pass_fds=(scratch_lock, slot_handle.fileno()))
                if script == 'irq-general-regs.py':
                    returncode = run_audit(command, timeout, **options)
                else:
                    returncode = subprocess.run(command, timeout=timeout, **options).returncode
                ok = returncode == 0
                if ok and verify and not verify():
                    ok, detail = False, ' (incomplete output or mismatched identities)'
            except subprocess.TimeoutExpired:
                log.write('\nGate deadline of %d seconds expired.\n' % timeout)
                ok, detail = False, ' (deadline of %d seconds expired)' % timeout
            except OSError as error:
                log.write(str(error) + '\n')
                ok = False
        shutil.rmtree(temporary, ignore_errors=True)
        elapsed = time.monotonic() - started
        verdict = 'PASS' if ok else 'FAIL'
        if returncode == INCONCLUSIVE_EXIT:
            # The check ran the guest again and the host still stopped it (checks/guest_run.py, Inconclusive): neither a pass nor a
            # failure of the code under test. The gate does not pass; run the step again.
            verdict, detail = 'INCONCLUSIVE', ' (the host stopped the run; run it again, see ' + name + '.log)'
        if not ok and prose_only(script, (output / (name + '.log')).read_text(errors='replace')):
            verdict = 'WARN'
            detail = ' (documentation or status-record prose; see ' + name + '.log)'
        if ram is not None and ram.is_dir():
            try:
                keep_evidence(ram, verdict)
            except OSError as error:
                detail += ' (its evidence could not be kept: %s)' % error
                verdict = 'FAIL' if verdict in ('PASS', 'WARN') else verdict
                # Do not let the scratch reaper discard the only copy after a failed transfer.
                recovery = scratch.with_name('sunstoneos-recovery-' + scratch.name + '-' + name)
                ram.rename(recovery)
                detail += ' (RAM evidence: %s)' % recovery
            else:
                shutil.rmtree(ram, ignore_errors=True)
        results[name] = verdict
        with guard:
            timings.append((name, elapsed))
        note(verdict + ' ' + name + detail)
        if verdict == 'FAIL' and fail_fast:
            note('Stopped at first failure; diagnose it before running only the affected steps with a new label.')
            raise Stop
        return verdict == 'PASS' or verdict == 'WARN'

    def timing(name, script):
        """A step whose result depends on wall time: it runs alone in its gate and holds the host's timing lock."""
        return gate_slots.is_timing_step(name, script, serial)

    def skip(name, reason):
        results[name] = 'SKIP'
        note('SKIP ' + name + ': ' + reason)

    note('reason: ' + args.reason)
    if not detailed:
        note('retention: logs and failure outputs (add --keep-step-output for passing records and failed slot builds)')
    note('source: ' + str(requested))
    note('checkout: ' + str(source))
    note('selection: ' + shlex.join(sys.argv[1:] if argv is None else argv))
    if affected_plan is not None:
        (output / 'affected.json').write_text(json.dumps(affected_plan, indent=2) + '\n')
    if hook_scope is not None:
        (output / 'hook-scope.json').write_text(json.dumps(hook_scope, indent=2) + '\n')
        note('hook fixture: ' + ('selected' if hook_scope['selected'] else 'skipped') + '; ' + hook_scope['basis'])
    note(f'indexed checks: {len(indexed)} runnable, {len(pending)} pending')
    for check in pending:
        note('PENDING checks/' + check['check'] + ': ' + ', '.join(check['needs']))
    if inputs is not None:
        note('affected checks that need more than the host: %d supplied by the gate, %d need a board or USB (reported, not refused), '
             '%d waived by their own GATE_WAIVED, %d unsupplied' % (len(classified['supplied']), len(classified['board']),
                                                                        len(classified['waived']), len(classified['unsupplied'])))
        for name in classified['board']:
            note('BOARD checks/' + name + ': needs a board or USB access; not run by the gate')
        if classified['waived']:
            (output / 'waived.txt').write_text(''.join('%s: %s\n' % (n, inputs['waived'][n]) for n in classified['waived']))
            note('WAIVED %d affected checks (reasons in waived.txt)' % len(classified['waived']))
        if classified['unsupplied']:
            for name, needs in classified['unsupplied']:
                note('FAIL unsupplied affected check checks/%s: the gate cannot supply %s; declare GATE_RUNS, GATE_BOARD or GATE_WAIVED in it'
                     % (name, ', '.join(needs) or 'its inputs'))
            note('INCOMPLETE affected coverage: %d affected checks have inputs the gate does not supply' % len(classified['unsupplied']))
            return 2
    note('revision: ' + revision)
    # The slot checkout was clean before the checkout (slot_checkout); this reading is the one the end of the gate compares with.
    if None in state or state[0] != revision or state[1]:
        note('FAIL the slot checkout %s is not clean at %s after the checkout' % (source, revision))
        return 1
    note('status: clean')
    application_states = {}
    for name, app in configured.items():
        app_state = tree_state(app['root'])
        application_states[name] = app_state
        if None in app_state:
            note('FAIL external ' + name + ' state is unreadable')
            return 1
        note(name + '-source: ' + str(app['root']))
        note(name + '-revision: ' + app_state[0])
        note(name + '-diff-sha256: ' + app_state[2])
        note(name + '-untracked-sha256: %s (%d files)' % app_state[3])
        if app_state[1]:
            (output / (name + '-status.txt')).write_text(app_state[1])

    def unchanged(when):
        """The slot checkout and the external applications must still be as recorded: a step that writes into the checkout it
        builds, or moves its HEAD, fails the gate."""
        if tree_state(source) != state:
            note('FAIL the slot checkout %s changed or could not be read %s; see what wrote into it before the next gate in this '
                 'slot, which refuses it until it is clean' % (source, when))
            return False
        for name, app in configured.items():
            if tree_state(app['root']) != application_states[name]:
                note('FAIL external ' + name + ' changed or could not be read ' + when)
                return False
        return True
    # Bundle evidence names the entire candidate tree.
    tree_key = hashlib.sha256(repr(state).encode()).hexdigest()[:16]
    recipes, bundles, fixtures = {}, {}, {}
    for check in classified['supplied']:
        for run_ in inputs['checks'][check]['runs']:
            for kind, image in placeholders(run_['args']):
                if kind == 'fixture':
                    fixtures[image] = inputs['fixtures'][image]
                elif kind == 'bundle':
                    bundles[image] = inputs['bundles'][image]
                elif image in inputs['images']:
                    recipes[image] = inputs['images'][image]

    def image_step(image):
        return ('os-' if image in VARIANTS else 'img-') + image

    def image_directory(image):
        return builds / ('gate-' + image_step(image) + '-' + tree)

    def image_file(image):
        directory = image_directory(image)
        return directory / ('sunstone-a733-os.elf' if image in VARIANTS else inputs['images'][image]['elf'])

    def bundle_file(name):
        return scratch / ('gate-bundle-' + name + '-' + tree) / ('out-' + tree_key) / 'build/probe.elf'

    def fixture_directory(name):
        return cache / inputs['fixtures'][name]['directory']

    def resolve(argument):
        def one(match):
            kind, name = match.group(1), match.group(2)
            return str({'elf': image_file, 'build': image_directory, 'bundle': bundle_file,
                        'fixture': fixture_directory}[kind](name))
        return re.sub(r'\{(elf|build|bundle|fixture):([A-Za-z0-9_-]+)\}', one, argument).replace('{cache}', str(cache)).replace('{source}', str(source))

    def discover(name, directory):
        """The build targets that CMake lists, or None after a failure."""
        if not run(name + '-targets', ['cmake', '--build', directory, '--target', 'help']):
            return None
        excluded = {'all', 'clean', 'depend', 'edit_cache', 'rebuild_cache', 'install', 'list_install_components'}
        discovered = re.findall(r'^\.\.\. ([A-Za-z0-9_][A-Za-z0-9_.+-]*)\s*$',
                                (output / (name + '-targets.log')).read_text(), re.M)
        if not discovered:
            results[name + '-targets'] = 'FAIL'
            note('FAIL ' + name + '-targets: unsupported target listing; select targets explicitly')
            if fail_fast:
                raise Stop
            return None
        return [t for t in discovered if t not in excluded and not t.endswith(('.o', '.i', '.s', '.obj'))]

    def run_steps():
        started = time.monotonic()
        core_targets, targets_to_build = [], list(targets)
        # Image generators use the same dependency environment as the checks.
        # CMake's PATH search can otherwise select a Python without elftools.
        python_option = '-DPython3_EXECUTABLE=' + str(python)
        core_options = [python_option, '-DSUNSTONE_EXTERNAL_APPLICATIONS=']
        if targets_to_build or args.full or bundles:
            # Override any external selections supplied by the host configuration. The bundle builders read the compile
            # flags of this build (tools/returning_build.py).
            if run('central-configure', [cfg, source, build_dir, '-DSUNSTONE_APPLICATION=', *core_options,
                                         *(['-DCMAKE_EXPORT_COMPILE_COMMANDS=ON'] if bundles else [])]):
                if args.full:
                    discovered = discover('central', build_dir)
                    if discovered is None:
                        skip('central-build', 'central target discovery failed')
                        targets_to_build = None
                    else:
                        core_targets = discovered
                        targets_to_build = list(dict.fromkeys(targets_to_build + core_targets))
                if targets_to_build:
                    # One invocation lets CMake reuse shared dependencies across selected targets.
                    run('central-build', ['cmake', '--build', build_dir, '--target', *targets_to_build, '-j', str(build_jobs)])
            else:
                skip('central-build', 'central-configure did not pass')

        # Read the baseline map in its build slot, before unrelated checks can queue ahead of it.
        early, supplied = [], []
        for check in classified['supplied']:
            for number, run_ in enumerate(inputs['checks'][check]['runs']):
                stem = Path(check).stem + ('' if len(inputs['checks'][check]['runs']) == 1 else '-%d' % number)
                directory = evidence / 'images' / stem
                command = [python, 'checks/' + check, *[resolve(a).replace('{output}', str(directory)) for a in run_['args']]]
                needs = [('fixture-' + image) if kind == 'fixture' else ('bundle-%s-build' % image) if kind == 'bundle' else
                         image_step(image) + '-build'
                         for kind, image in placeholders(run_['args'])]
                task = {'name': 'image-' + stem, 'command': command, 'script': check,
                        'needs': list(dict.fromkeys(needs)), 'serial': timing('image-' + stem, check)}
                if check == 'owner-static-memory.py' and task['needs'] == ['os-sup-build'] and not task['serial']:
                    early.append(task)
                else:
                    supplied.append(task)

        def start(task):
            missing = [need for need in task['needs'] if results.get(need) != 'PASS']
            if missing:
                skip(task['name'], ', '.join(missing) + ' did not pass')
            elif timing(task['name'], task['script']):
                with gate_slots.timing_lock(cache, args.label, note, priority=args.priority):
                    if wait_for_host(task['name'], timing=True):
                        run(task['name'], task['command'], task['script'], args.check_timeout)
                    else:
                        results[task['name']] = 'FAIL'
                        note('FAIL %s: not started; the host stayed busy (the WAIT above) for %d seconds' % (task['name'], args.memory_wait))
            else:
                run(task['name'], task['command'], task['script'], args.check_timeout)

        def host_busy(timing):
            free = available_gib()
            if free is not None and free < args.min_available_gb:
                return 'MemAvailable %.1f GiB is below %g GiB' % (free, args.min_available_gb)
            # A wall-time step measures the host when runnable threads outnumber the cores: QEMU's vCPU threads then wait for a core,
            # and an emulated or host bound stretches with them. Landing 244 (2026-12-13) failed latency-npu's warm bound at load
            # averages of 44 and 60 on 24 cores with a guest byte-identical to main's, which passed at about 33-35. The core count
            # is the point where the run queue stops exceeding the cores on average; the passes at 33-35 show it is not a sharp
            # edge, so the guard is conservative rather than measured exactly.
            load = os.getloadavg()[0]
            if timing and load >= args.max_load:
                return '1-minute load average %.1f is not below %g' % (load, args.max_load)
            return None

        def wait_for_host(name, timing=False):
            deadline, announced = time.monotonic() + args.memory_wait, False
            while True:
                busy = host_busy(timing)
                if busy is None:
                    return True
                if not announced:
                    note('WAIT %s: %s' % (name, busy))
                    announced = True
                if time.monotonic() >= deadline:
                    return False
                time.sleep(min(5, max(0.05, deadline - time.monotonic())))

        def build_image(image):
            step = image_step(image)
            directory = image_directory(image)
            recipe = ({'target': 'sunstone-a733-os', 'configure': ['-DSUNSTONE_APPLICATION=', *VARIANTS[image]]}
                      if image in VARIANTS else recipes[image])
            targets = build_graph.targets_of(recipe)
            marker = directory / '.gate-tree-key'

            byproducts = list(image_byproducts(directory, targets))
            database = directory / 'compile_commands.json'
            products = [image_file(image), database, *byproducts]
            if len(targets) > 1:
                products.extend(directory / (target + '.elf') for target in targets)

            def complete():
                return all(p.is_file() and p.stat().st_size for p in products)

            flags = [value.replace('{source}', str(source)).replace('{cache}', str(cache)) for value in recipe['configure']]
            configure_command = ([cfg, source, directory, *core_options, '-DSUNSTONE_A733_OS=ON',
                                  '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON', *flags] if 'project' not in recipe else
                                 build_graph.configure_command(source, recipe, directory, cache))
            # Record the last successful configuration and revision per recipe. Different images in one slot
            # can be many commits apart. A configure command can also change without a new checkout.
            key = hashlib.sha256(json.dumps([configure_command, targets], default=str).encode())
            if 'project' not in recipe:
                key.update(cfg.read_bytes())
            signature = key.hexdigest()
            saved = marker.read_text() if marker.is_file() else ''
            previous, _, prior_signature = saved.partition(' ')
            # A missing target will be remade by CMake. Missing link byproducts need a new link.
            intact = intact_build(directory) and all(p.is_file() and p.stat().st_size for p in byproducts)
            compatible = prior_signature == signature and intact
            # Configure regenerates a missing compilation database. It also authenticates mutable
            # artifacts and the files they reference, which can change independently of the checkout.
            reusable = (compatible and database.is_file() and database.stat().st_size and
                        not any('{cache}/build/' in option for option in recipe['configure']))
            if reusable and previous == revision and complete():
                results[step + '-configure'] = results[step + '-build'] = 'PASS'
                note('CACHED ' + step + ': built for this revision (' + revision + ')')
                return
            # Even a failed configure can replace files from the previous tree.
            marker.unlink(missing_ok=True)
            if reusable and cmake_tracks_changes(source, previous, revision):
                results[step + '-configure'] = 'PASS'
                note('CACHED ' + step + '-configure: checking targets with CMake')
            else:
                # Reset incomplete builds and forgotten -D options. Run the wrapper once on an intact
                # slot with an old tree key, preserving its objects for the normal incremental build.
                if directory.is_dir() and not (compatible or intact and re.fullmatch('[0-9a-f]{16}', saved)):
                    configure_command.append('--fresh')
                if not run(step + '-configure', configure_command):
                    skip(step + '-build', step + '-configure did not pass')
                    return
            if run(step + '-build', ['cmake', '--build', directory, '--target', *targets, '-j', str(image_jobs)],
                   verify=complete):
                marker.write_text(revision + ' ' + signature)

        # The images build side by side, image_builds at a time with -j image_jobs each (tools/gate-slots.json, image_builds); a
        # fail-fast gate builds them one at a time in their fixed order. Each build starts only while MemAvailable stays above the
        # memory guard plus the measured peak of one image build.
        image_tasks = [*variants, *recipes]

        def start_image(image):
            deadline = time.monotonic() + args.memory_wait
            while True:
                free = available_gib()
                if free is None or free >= args.min_available_gb + image_peak_gb:
                    build_image(image)
                    break
                if time.monotonic() >= deadline:
                    step = image_step(image)
                    results[step + '-configure'] = 'FAIL'
                    note('FAIL %s-configure: not started; MemAvailable stayed below %g GiB for %d seconds'
                         % (step, args.min_available_gb + image_peak_gb, args.memory_wait))
                    skip(step + '-build', step + '-configure did not start')
                    if fail_fast:
                        raise Stop
                    break
                time.sleep(1)
            if image == 'sup':
                for task in early:
                    start(task)

        if image_builds == 1:
            for task in image_tasks:
                start_image(task)
        else:
            with ThreadPoolExecutor(image_builds) as pool:
                for future in [pool.submit(start_image, task) for task in image_tasks]:
                    future.result()
        for name, bundle_args in bundles.items():
            output_dir = bundle_file(name).parents[1]
            step = 'bundle-' + name + '-build'
            if results.get('central-configure') != 'PASS':
                skip(step, 'central-configure did not pass')
            elif run(step, [python, 'apps/board-bundles-power/build-opp.py', *bundle_args,
                            '--platform-build', build_dir, '--evidence', output_dir],
                     verify=lambda: bundle_complete(output_dir, revision, bundle_args)):
                # Only this gate consumes the ELF. Preserve the manifest for a pass and
                # the complete directory for a failed producer or consumer (keep_failing_builds).
                shutil.copyfile(output_dir / 'input-identities.json', output / (step + '.json'))
        for name, recipe in fixtures.items():
            # Idempotent: a fixture that is current is left alone, one that a cache cleanup deleted is rebuilt.
            run('fixture-' + name, [python, *[value.replace('{directory}', str(fixture_directory(name))) for value in recipe['build']]])
        for name in (configured if args.full else applications):
            directory, selected = application_builds[name], applications.get(name, [])
            selected = list(dict.fromkeys(['sunstone-a733-os', *selected]))
            if not run(name + '-configure', [cfg, source, directory, python_option,
                       '-DSUNSTONE_EXTERNAL_APPLICATIONS=' + str(configured[name]['root']),
                       '-DSUNSTONE_A733_OS=ON', '-DSUNSTONE_APPLICATION=' + name]):
                skip(name + '-build', name + '-configure did not pass')
                continue
            if args.full:
                discovered = discover(name, directory)
                if discovered is None:
                    skip(name + '-build', name + ' target discovery failed')
                    continue
                # The application build repeats the core targets; build only its own.
                selected = list(dict.fromkeys(selected + [t for t in discovered if t not in core_targets]))
            if selected:
                run(name + '-build', ['cmake', '--build', directory, '--target', *selected, '-j', str(build_jobs)])
        commands = {
            'kernel': ['tools/check-kernel.py', build_dir / 'kernel-check.elf', '--qemu', qemu, '--evidence', evidence / 'kernel'],
            'soak8': ['tools/check-smp.py', build_dir / 'smp8-soak-model.elf', '--case', 'soak8', '--trials', str(args.trials), '--qemu', qemu, '--evidence', evidence / 'soak8'],
            'shared-helpers': ['checks/shared-helpers.py', '--output', evidence / 'shared-helpers'],
            'evidence-records': ['checks/evidence-records.py', '--output', evidence / 'evidence-records'],
            'check-index': ['checks/check-index.py', '--verify'],
            'pmic-tree': ['checks/pmic-tree.py'],
            'power-domains-tree': ['checks/power-domains-tree.py'],
        }
        for check, name in application_checks.items():
            places = {'build': application_builds[name], 'cache': cache, 'qemu': qemu, 'evidence': evidence,
                      'application': configured[name]['root']}
            commands[check] = [value.format(**places) for value in configured[name]['checks'][check][1]]
        # Each task names the build steps it needs. Only timing-sensitive models need a quiet host.
        for check in checks:
            command = commands[check]
            needs = ['central-build'] if check in DEPENDENCIES else (
                [application_checks[check] + '-build'] if check in application_checks else [])
            script = Path(command[0]).name if Path(command[0]).parent == Path('checks') else None
            tasks.append({'name': 'check-' + check, 'command': [python, *command], 'script': script, 'needs': needs,
                          'serial': check in DEPENDENCIES or check in application_checks or timing('check-' + check, script)})
        for check in indexed:
            command = [python, 'checks/' + check['check']]
            option = output_option(check)
            if option:
                command += ([option] if option.startswith('-') else []) + [evidence / 'indexed' / Path(check['check']).stem]
            tasks.append({'name': 'indexed-' + Path(check['check']).stem, 'command': command, 'script': check['check'],
                          'needs': [], 'serial': timing('indexed-' + Path(check['check']).stem, check['check'])})

        tasks.extend(supplied)

        def run_group(batch, workers):
            # A task takes its entire share or waits. Backfill idle slots from the finite batch in priority order.
            running = {}
            with ThreadPoolExecutor(workers) as pool:
                while batch or running:
                    free = workers - sum(task['cost'] for task in running.values())
                    task = next((t for t in batch if t['cost'] <= free), None)
                    if task is not None:
                        batch.remove(task)
                        if wait_for_host(task['name']):
                            running[pool.submit(start, task)] = task
                        else:
                            results[task['name']] = 'FAIL'
                            note('FAIL %s: not started; MemAvailable stayed below %g GiB for %d seconds'
                                 % (task['name'], args.min_available_gb, args.memory_wait))
                        continue
                    for done in wait(running, return_when=FIRST_COMPLETED).done:
                        task = running.pop(done)
                        try:
                            done.result()
                        except Exception as error:
                            results[task['name']] = 'FAIL'
                            note('FAIL ' + task['name'] + ': ' + type(error).__name__ + ': ' + str(error))

        # Charge nested pools to the gate, including a one-worker or fail-fast run.
        parallel = [task for task in tasks if not task['serial']]
        boot_jobs = min(image_jobs, max(1, jobs // 2)) if any(
            task['script'] == 'qemu-os-boot.py' for task in parallel) else 0
        for task in tasks:
            workers = 1 if task['serial'] else jobs
            script = task['script']
            if script == 'qemu-os-boot.py':
                cost = 1 if task['serial'] else boot_jobs
            elif script in ('qemu-clock-api.py', 'mesa-locks.py'):
                cost = min(workers, image_jobs)
            elif script == 'irq-general-regs.py':
                cost = min(workers, image_builds)
            elif script == 'scheduler-control-linked.py' and '--perturb' in task['command']:
                cost = min(max(1, workers - boot_jobs), 8)  # measured QEMU concurrency in gate-slots.json
            else:
                task['cost'] = 1
                continue
            task['cost'] = cost
            task['command'].extend(['--jobs', str(cost)])
        if fail_fast:
            for task in tasks:
                start(task)
        else:
            known = earlier_timings(build_root, output)
            parallel.sort(key=lambda t: (t['script'] == 'qemu-os-boot.py',
                                         t['script'] == 'scheduler-control-linked.py' and '--perturb' in t['command'],
                                         t['cost'], known.get(t['name'], float('inf'))), reverse=True)
            run_group(parallel, jobs)
            run_group([t for t in tasks if t['serial']], 1)
        tasks.extend(early)  # Host-pass reuse must see every mode, including image checks.
        return time.monotonic() - started

    (output / 'environment.txt').write_text(
        ''.join(key + '=' + env[key] + '\n' for key in ('PATH', 'SUNSTONEOS_DIR', 'PYTHONDONTWRITEBYTECODE', 'TMPDIR', 'DEBUGINFOD_URLS') if key in env) +
        'cwd=' + str(source) + '\nstdin=/dev/null\nconfigure steps run ' + str(cfg) + '; checks do not source it\n')
    note('mode: ' + ('fail-fast' if fail_fast else 'keep-going, %d parallel checks, memory guard %g GiB'
                     % (jobs, args.min_available_gb)) + ('' if args.full else ', slot %d of %d, %s, -j %d' % (
                         gate_lock.index, slots, args.priority, build_jobs)) + (', strict documentation checks' if args.strict_docs else ''))
    def keep_failing_builds():
        """Freeze the failed steps' inputs before the next gate overwrites this slot.

        A single missing include can fail dozens of builds. Stream their distinct roots directly
        into one archive. Keep each small, RAM-only power bundle accessible to its diagnostic tools.
        """
        kept_root, record, slot_roots = output / 'evidence' / 'kept-builds', {}, set()
        for step in sorted(name for name, verdict in results.items() if verdict in ('FAIL', 'INCONCLUSIVE') and name in commands):
            copies = {}
            for token in commands[step]:
                for part in token.split('='):
                    path = Path(part)
                    root = scratch if scratch in path.parents else builds
                    if root not in path.parents:
                        continue
                    parts = path.relative_to(root).parts
                    top = root / parts[0]
                    # The gate's own output, or a label directory that holds it (a later gate of a label runs inside
                    # the first one's directory), is never copied: the copy would land inside what it copies.
                    if not parts[0].startswith('gate-') or top == output or top in output.parents or not top.is_dir():
                        continue
                    keep = top / parts[1] if len(parts) > 1 and parts[1].startswith('out-') and (top / parts[1]).is_dir() else top
                    target = kept_root / keep.relative_to(root)
                    if root == builds and not detailed:
                        continue   # Command, log, revision and image hashes remain. RAM-only power bundles still need a copy.
                    if root == builds and not keep.is_symlink():
                        slot_roots.add(keep.relative_to(root))
                    elif not target.exists():
                        target.parent.mkdir(parents=True, exist_ok=True)
                        copy_evidence(keep.resolve(), target, pass_fds=(scratch_lock, slot_handle.fileno()))
                    copies[str(keep)] = str(target)
            if copies:
                rerun = list(commands[step])
                for original, copy in sorted(copies.items(), key=lambda item: -len(item[0])):
                    rerun = [value.replace(original, copy) for value in rerun]
                record[step] = {'command': commands[step], 'kept': copies, 'rerun': rerun}
        if record:
            kept_root.mkdir(parents=True, exist_ok=True)
            if slot_roots:
                # Keep sparse images sparse and preserve symlinks. Never hard-link a mutable slot
                # into evidence. A partial archive must not look like a completed snapshot.
                zstd = shutil.which('zstd')
                archive = kept_root / ('builds.tar.zst' if zstd else 'builds.tar.gz')
                partial = archive.with_suffix(archive.suffix + '.partial')
                compression = ['-I', 'zstd -1 -T1'] if zstd else ['-z']
                archive_env = os.environ.copy()
                archive_env.pop('TAR_OPTIONS', None)  # --exclude can silently remove required inputs
                try:
                    saved = subprocess.run(['tar', '--sparse', *compression, '-cf', partial, '--', *sorted(slot_roots)],
                                           cwd=builds, env=archive_env, pass_fds=(slot_handle.fileno(),),
                                           capture_output=True, text=True, errors='replace')
                    if saved.returncode:
                        raise OSError(saved.stderr.strip() or f'tar exited with status {saved.returncode}')
                    partial.replace(archive)
                except OSError as error:
                    note(f'kept-builds: archive failed ({error}), saving unpacked directories')
                    for directory in sorted(slot_roots):
                        (kept_root / directory).parent.mkdir(parents=True, exist_ok=True)
                        copy_evidence(builds / directory, kept_root / directory, pass_fds=(slot_handle.fileno(),))
                else:
                    archived = {str(builds / directory) for directory in slot_roots}
                    for step in record.values():
                        if archived.intersection(step['kept']):
                            step['archive'] = archive.name
            (kept_root / 'kept.json').write_text(json.dumps(record, indent=1, sort_keys=True) + '\n')
            size = sum(f.stat().st_size for f in kept_root.rglob('*') if f.is_file() and not f.is_symlink())
            note('kept the build directories of %d failing steps: %.1f MiB in %s' % (len(record), size / 2**20, kept_root))

    def conclude(code):
        """Record the gate's peak disk use and the hashes of the images it built, and keep the build directories of the failing
        steps."""
        record_peak()
        try:
            keep_failing_builds()
        except OSError as error:
            recovery = scratch.with_name('sunstoneos-recovery-' + scratch.name)
            scratch.rename(recovery)
            note('kept-builds: copy failed: %s (RAM evidence: %s). Preserve the live builds in %s named by '
                 'commands.txt before slot %s is reused.' % (error, recovery, builds, tree))
        built = {}
        for image in [*variants, *recipes]:
            step = image_step(image) + '-build'
            path = image_file(image)
            if results.get(step) == 'PASS' and path.is_file():
                digest = hashlib.sha256()
                with path.open('rb') as stream:
                    for block in iter(lambda: stream.read(1 << 20), b''):
                        digest.update(block)
                built[image] = {'elf': str(path), 'bytes': path.stat().st_size, 'sha256': digest.hexdigest()}
        if built:
            (output / 'images.json').write_text(json.dumps(built, indent=1, sort_keys=True) + '\n')
        writes = host_writes()
        if initial_writes and writes:
            note('host I/O write_bytes=%d cancelled_write_bytes=%d' %
                 (writes[0] - initial_writes[0], writes[1] - initial_writes[1]))
        return code

    try:
        elapsed = run_steps()
    except Stop:
        return conclude(1)
    failed = sorted(name for name, verdict in results.items() if verdict == 'FAIL')
    skipped = sorted(name for name, verdict in results.items() if verdict == 'SKIP')
    inconclusive = sorted(name for name, verdict in results.items() if verdict == 'INCONCLUSIVE')
    warned = sorted(name for name, verdict in results.items() if verdict == 'WARN')
    note('steps: %d passed, %d warned, %d failed, %d inconclusive, %d skipped; %.0f s' % (
        sum(v == 'PASS' for v in results.values()), len(warned), len(failed), len(inconclusive), len(skipped), elapsed))
    (output / 'timing.txt').write_text(''.join('%8.1f %s\n' % (seconds, name) for name, seconds in
                                              sorted(timings, key=lambda item: -item[1])))
    if not unchanged('during the selected steps'):
        return conclude(1)
    if (failed or skipped or inconclusive) and args.record_base and args.priority == gate_slots.LANDING:
        # A script may run in several modes. One missing pass or one build,
        # bundle or fixture dependency disqualifies the entire script.
        passed = {t['script'] for t in tasks if t['script']}
        passed.difference_update(t['script'] for t in tasks if t['needs'] or results.get(t['name']) != 'PASS')
        (output / 'host-passes.json').write_text(json.dumps({
            'revision': revision, 'base': args.record_base, 'checks': sorted(passed)}) + '\n')
    if failed or skipped:
        note('FAIL selected integration checks: ' + ', '.join(failed + skipped))
        if inconclusive:
            note('INCONCLUSIVE selected integration checks: ' + ', '.join(inconclusive))
        return conclude(1)
    if inconclusive:
        # No step failed, but these said nothing about the code: the gate is not a pass until they run again.
        note('INCONCLUSIVE selected integration checks: ' + ', '.join(inconclusive) + '; run them again')
        return conclude(1)
    conclude(0)
    revisions = (affected_plan or {}).get('revisions')
    # An --affected range speaks for this tree only when its end is the checked-out commit.
    record_base = args.record_base or (revisions[0] if revisions and revisions[1] == revision else None)
    if affected_plan and record_base:
        # tools/land.py reuses this pass for a landing: the tree it ran on, the commit on main that the pass's evidence starts
        # from, and the checks it selected with their inputs. A landing gate (--changed with --record-base) writes one too, so the
        # next landing compares its tree with the tree that landed last. Only the tree, base and path are needed in
        # CACHE/gate-records to find the result under any --build-root.
        tree_hash = subprocess.check_output(['git', 'rev-parse', revision + '^{tree}'], cwd=source, text=True).strip()
        selected = [c['check'] for c in affected_plan['checks']]
        record = {'tree': tree_hash, 'base': record_base, 'scope': 'affected' if revisions else 'selected', 'checks': {
            name: index[name].get('inputs', []) for name in selected if name in index}}
        (output / 'gate-record.json').write_text(json.dumps(record, indent=1) + '\n')
        records = cache / 'gate-records'
        records.mkdir(parents=True, exist_ok=True)
        name = '%s-%s.json' % (output.name, hashlib.sha256(str(output).encode()).hexdigest()[:12])
        entry = {'tree': tree_hash, 'base': record_base, 'output': str(output)}
        (records / (name + '.tmp')).write_text(json.dumps(entry) + '\n')
        os.replace(records / (name + '.tmp'), records / name)
    note('PASS selected integration checks; unselected behavior is not revalidated')
    return 0

if __name__ == '__main__':
    def cancel(number, frame):
        stop_audit()
        signal.signal(number, signal.SIG_DFL)
        os.kill(os.getpid(), number)

    for number in (signal.SIGINT, signal.SIGTERM):
        signal.signal(number, cancel)
    sys.exit(main())
