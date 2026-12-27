#!/usr/bin/env python3
"""Land a worker branch on main: merge, check by risk, fast-forward and push.

  land.py WORKTREE --reason TEXT [--approved-by coordinator] [--full-gate]

A documentation-only branch runs evidence, link and applicable data checks. Any other branch
runs the gate in its affected mode, in a shared integration worktree. With --full-gate, a code landing
starts the full suite on the main tip in the background (tools/full-gate.py). One lander runs at a time.
The lock is held from the merge through the push. If main moves during a gate, the tool merges again and
gates again. The tool never resolves a conflict, never deletes files, never rewrites history, never forces a
push and never pipes git merge output. See docs/landing.md.
"""
import argparse
import datetime
import fcntl
import json
import os
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_evidence import gate_records
import host_priority
import host_space

ROOT = Path(__file__).resolve().parents[1]
CACHE = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
# The integration branch and the worktree that has it checked out; every landing tool imports these two names.
BRANCH = 'main'
MAIN_WORKTREE = Path.home() / 'git/sunstoneos-worktrees' / BRANCH
PROTECTED_LIST = 'tools/land-protected.txt'
ATTEMPTS = 3
PROSE = ['docs/**.md', 'README.md', 'AGENTS.md', '.agents/skills/*/SKILL.md',
         'apps/*/README.md', 'tools/README.md']
# Only these consumers can validate their documentation inputs without an integration build.
DOCUMENT_INPUTS = {
    'docs/vendor-firmware/sources.json': 'vendor-firmware-sources.py',
    'docs/vendor-firmware/README.md': 'vendor-firmware-sources.py',
    'docs/hardware/a733-facts.json': 'hw-facts.py',
    'docs/evidence/schema.json': 'evidence-records.py',
    'docs/evidence/*.jsonl': 'card-boot-chain.py',
    'docs/gpu-conformance.md': 'gpu-conformance.py',
    'docs/usb-serial-traffic-sources.json': 'usb-serial-capture.py',
    'docs/usb-serial-sources.json': 'usb-serial.py',
    'docs/usb-uvc-sources.json': 'device-classes-usb.py',
}


class Refused(Exception):
    """A landing precondition failed; the message states which one."""


def git(cwd, *args, check=True):
    done = subprocess.run(['git', '-C', str(cwd), *args], capture_output=True, text=True)
    if check and done.returncode:
        raise Refused('git %s failed: %s' % (' '.join(args), (done.stderr or done.stdout).strip()))
    return done


def out(cwd, *args):
    return git(cwd, *args).stdout.strip()


def is_ancestor(cwd, older, newer):
    return git(cwd, 'merge-base', '--is-ancestor', older, newer, check=False).returncode == 0


def glob_regex(pattern):
    """Translate a path glob: * stays within a component, ** crosses components."""
    text, i = '', 0
    while i < len(pattern):
        if pattern.startswith('**', i):
            text += '.*'
            i += 2
        elif pattern[i] == '*':
            text += '[^/]*'
            i += 1
        elif pattern[i] == '?':
            text += '[^/]'
            i += 1
        else:
            text += re.escape(pattern[i])
            i += 1
    return re.compile(text + r'\Z')


def protected_patterns(text):
    return [line.strip() for line in text.splitlines() if line.strip() and not line.lstrip().startswith('#')]


def protected_hits(paths, patterns):
    expressions = [glob_regex(p) for p in patterns]
    return sorted(p for p in paths if any(e.match(p) for e in expressions))


def require_clean(worktree, what):
    status = out(worktree, 'status', '--porcelain', '--untracked-files=all')
    if status:
        raise Refused('%s is not clean:\n%s' % (what, status))


class Lock:
    def __init__(self, path, wait):
        self.path, self.wait, self.handle = path, wait, None

    def __enter__(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.handle = open(self.path, 'a+')
        deadline = time.monotonic() + self.wait
        while True:
            try:
                fcntl.flock(self.handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    self.handle.seek(0)
                    raise Refused('another lander holds %s (%s)' % (self.path, self.handle.read().strip() or 'unknown'))
                time.sleep(0.2)
        self.handle.seek(0)
        self.handle.truncate()
        self.handle.write('pid %d since %s\n' % (os.getpid(), datetime.datetime.now(datetime.timezone.utc).isoformat()))
        self.handle.flush()
        return self

    def __exit__(self, *exc):
        self.handle.close()


def gate_passes(summary):
    passed, failures = gate_verdicts(summary)
    return passed and not failures


def start_step(name, command, cwd):
    """Start a check in the background; finish_step reports its failure."""
    return name, subprocess.Popen(command, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def finish_step(step):
    name, process = step
    text = process.communicate()[0]
    if process.returncode:
        raise Refused('%s failed (exit %d):\n%s' % (name, process.returncode, text[-2000:].strip()))


def run_step(name, command, cwd):
    finish_step(start_step(name, command, cwd))


def merge_message(branch):
    return "Merge branch '%s' into %s" % (BRANCH, branch)


def merge_main(worktree, branch):
    done = git(worktree, 'merge', '--no-edit', '-m', merge_message(branch), BRANCH, check=False)
    unmerged = out(worktree, 'diff', '--name-only', '--diff-filter=U')
    if unmerged:
        raise Refused('the merge of main has unmerged paths; resolve them in %s and run the tool again:\n%s'
                      % (worktree, unmerged))
    if done.returncode:
        raise Refused('the merge of main failed: %s' % (done.stderr or done.stdout).strip())


def restored_versions(worktree, base, tip, names):
    """{path: main commit} for every path whose landed blob equals one the path had at an earlier commit on main's
    first-parent history but does not have at main's tip: the landing would restore an older version of the file.

    One bounded `git log --raw` over the paths in the diff lists the blobs each first-parent commit gave them."""
    wanted = {}
    for name in names:
        landed = git(worktree, 'rev-parse', '--verify', '-q', '%s:%s' % (tip, name), check=False).stdout.strip()
        current = git(worktree, 'rev-parse', '--verify', '-q', '%s:%s' % (base, name), check=False).stdout.strip()
        if landed and landed != current:
            wanted[name] = landed
    found = {}
    if not wanted:
        return found
    log = git(worktree, '-c', 'core.quotepath=off', 'log', '--first-parent', '-m', '--no-renames', '--raw', '--no-abbrev',
              '--format=commit %H', base, '--', *wanted).stdout
    commit = None
    for line in log.splitlines():
        if line.startswith('commit '):
            commit = line[7:]
        elif line.startswith(':'):
            fields, _, name = line.partition('\t')
            if wanted.get(name) == fields.split()[3] and name not in found:
                found[name] = commit            # the newest commit that gave the path this version
    return found


def changed_paths(worktree, before, after):
    # A rename into the documentation tree still deletes an input at its old path.
    names = git(worktree, 'diff', '--name-only', '-z', '--no-renames', before, after).stdout
    return names.rstrip('\0').split('\0') if names else []


def document_checks(names):
    """An empty set means prose alone. Any unclassified path requires the affected gate."""
    remaining = set(names)
    checks = set()
    for pattern, check in DOCUMENT_INPUTS.items():
        if matches := protected_hits(remaining, [pattern]):
            remaining.difference_update(matches)
            checks.add(check)
    if remaining.difference(protected_hits(remaining, PROSE)):
        return None
    return checks


def label_for(args, branch):
    """A gate label that names no existing gate directory, so that a stale summary cannot pass a new gate."""
    base = 'land-%s-%s' % (re.sub(r'[^A-Za-z0-9._-]', '-', branch.replace('work/', '')),
                           datetime.datetime.now().strftime('%m%d-%H%M%S'))
    label, number = base, 1
    while (args.cache / 'build' / ('gate-' + label)).exists():
        number += 1
        label = '%s-%d' % (base, number)
    return label


def gate_argv(args, tree):
    """The command that starts the gate on TREE: the gate command given with --gate-command, or tools/integration-gate.py of TREE itself.

    The gate takes a host gate slot itself (CACHE/gate.lock.N, tools/gate_slots.py), so it needs no wrapper."""
    return args.gate_command or [sys.executable, str(Path(tree) / 'tools/integration-gate.py')]


def integration_tree(args, ref):
    """The shared worktree where every code landing runs its checks, detached at ref, so a worker cannot move the tree under the
    landing. The gate builds ref in the checkout of its own gate slot (tools/integration-gate.py), which keeps the build directories
    from one gate to the next."""
    tree = args.cache / 'land-integration'
    if tree.exists():
        require_clean(tree, 'the integration worktree')
        git(tree, 'checkout', '-q', '--detach', ref)
    else:
        git(args.main_worktree, 'worktree', 'add', '-q', '--detach', str(tree), ref)
    return tree


def gate_verdicts(summary):
    """Verdicts start a line. The reason and the command can contain the same words."""
    try:
        lines = summary.read_text(errors='replace').splitlines()
    except OSError:
        return False, []
    failures = [line for line in lines if re.match(r'(FAIL|SKIP|INCOMPLETE|INCONCLUSIVE)\b', line)]
    return any(line.startswith('PASS selected') for line in lines), failures


def gate_failures(summary):
    return gate_verdicts(summary)[1]


def landing_history(cache):
    """Landed base commits and the gate labels that actually landed them."""
    try:
        lines = (cache / 'landings.jsonl').read_text().splitlines()
    except OSError:
        return set(), {}
    tips, labels = set(), {}
    for line in lines:
        try:
            entry = json.loads(line)
            tips.add(entry['tip'])
            if entry.get('gate'):
                labels['gate-' + entry['gate']] = entry['tip']
        except (ValueError, KeyError, TypeError):
            continue
    return tips, labels


def prior_records(args, worktree, tip):
    """Find passing gate outputs with a recorded, still reachable landing as their base.

    The index locates outputs on alternate build roots. A reusable output has a full record and a
    final passing summary. The newest 50 output directories bound the scan.
    """
    indexed = (args.cache / 'gate-records').glob('*.json')
    found = [(mtime, path, False) for mtime, path in gate_records(args.cache / 'build', 'gate-record.json')]
    for path in indexed:
        try:
            found.append((path.stat().st_mtime, path, True))
        except OSError:
            continue
    landed, labels = landing_history(args.cache)
    rows, seen, verified, ancestry, compared, records = [], set(), set(), {}, set(), {}

    def full_record(path):
        if path not in records:
            try:
                data = json.loads(path.read_text())
                identity = data['tree'], data['base']
                # A hand-picked --changed or --only subset cannot speak for the whole tree.
                # A landing computes what was already covered and logs the exact tip and label.
                complete = data.get('scope') == 'affected'
                if not complete and path.parent.name in labels and path.parent.parent == args.cache / 'build':
                    tip_tree = git(worktree, 'rev-parse', '--verify', labels[path.parent.name] + '^{tree}', check=False)
                    complete = not tip_tree.returncode and tip_tree.stdout.strip() == data['tree']
                records[path] = identity if complete and isinstance(data['checks'], dict) else None
            except (OSError, ValueError, KeyError, TypeError):
                records[path] = None
        return records[path]

    for _, path, locator in sorted(found, reverse=True):
        try:
            if locator:
                data = json.loads(path.read_text())
                output = Path(data['output']).resolve()
                indexed_identity = data['tree'], data['base']
            else:
                output = path.parent.resolve()
        except (OSError, ValueError, KeyError, TypeError):
            continue
        if output in verified:
            continue
        if output not in seen:
            if len(seen) == 50:
                break
            seen.add(output)
        identity = full_record(output / 'gate-record.json')
        if identity is None or (locator and identity != indexed_identity):
            continue
        verified.add(output)
        tree, gate_base = identity
        if (not isinstance(tree, str) or not re.fullmatch('[0-9a-f]{40}', tree) or not isinstance(gate_base, str)
                or gate_base not in landed or tree in compared):
            continue
        if gate_base not in ancestry:
            ancestry[gate_base] = is_ancestor(worktree, gate_base, BRANCH)
        if not ancestry[gate_base] or not gate_passes(output / 'summary.txt'):
            continue
        compared.add(tree)
        try:
            paths = changed_paths(worktree, tree, tip + '^{tree}')
        except Refused:
            continue                    # a pruned tree or an unreadable comparison cannot supply evidence
        if not paths:
            return [(output.name, tree, paths)]
        rows.append((output.name, tree, paths))
    rows.sort(key=lambda row: len(row[2]))
    kept = []
    for row in rows:
        if not any(set(other[2]) <= set(row[2]) for other in kept):
            kept.append(row)
    return kept


def affected_checks(args, tree, records):
    """Compare each record with the same tip index. Preserve a separate result for each tree."""
    comparisons = [(since, paths) for _, since, paths in records]
    done = subprocess.run(args.affected_command + ['--comparisons'], cwd=tree, input=json.dumps(comparisons),
                          capture_output=True, text=True)
    if done.returncode:
        raise Refused('the affected-check selection failed:\n%s' % (done.stderr or done.stdout).strip()[-1500:])
    results = json.loads(done.stdout)
    if (not isinstance(results, list) or len(results) != len(records) or
            not all(isinstance(row, list) and all(isinstance(n, str) for n in row) for row in results)):
        raise Refused('the affected-check selection returned invalid comparisons')
    return [set(names) for names in results]


def previous_attempt(cache, tree, branch, base, tip):
    """Group successive attempts on the same branch and main, even when a repair precludes reuse."""
    try:
        last = json.loads((cache / 'land-retry.json').read_text())
        if (last['branch'] == branch and last['base'] == base and re.fullmatch('[0-9a-f]{40}', last['tip'])
                and all(re.fullmatch(r'land-[\w.-]+', label) for label in [*last.get('history', []), last['label']])
                and is_ancestor(tree, last['tip'], tip)):
            return last
    except (OSError, ValueError, KeyError, TypeError):
        pass
    return None


def retry_passes(cache, tree, last, tip, protected, commands):
    """A changed product or gate command invalidates the shortcut for the entire attempt."""
    if not last or last.get('commands') != commands:
        return None
    try:
        output = cache / 'build' / ('gate-' + last['label'])
        record = json.loads((output / 'host-passes.json').read_text())
        old, passed = last['tip'], record['checks']
        if (record['revision'] != old or record['base'] != last['base']
                or not isinstance(passed, list) or not all(isinstance(n, str) for n in passed)
                or not gate_failures(output / 'summary.txt')):
            return None
        paths = changed_paths(tree, old, tip)
        # Test sources, headers and data can live beside the check or in the virtual OS.
        # Gate helpers can change commands or selection independently of the check's own inputs.
        unsafe = {'checks/harness.py', 'tools/build_graph.py', 'tools/gate_images.py', 'tools/gate_slots.py',
                  'tools/host_evidence.py', 'tools/host_priority.py', 'tools/host_space.py', 'tools/clean-generated.py'}
        if not paths or unsafe.intersection(paths) or protected_hits(paths, protected):
            return None
        other = [p for p in paths if not p.startswith(('checks/', 'platform/qemu-os/'))
                 and not re.fullmatch(r'tools/[^/]+\.py', p)]
        if document_checks(other) is None:
            return None
        return (output.name, old, paths), set(passed)
    except (OSError, ValueError, KeyError, TypeError, Refused):
        return None


def validation_totals(cache, labels):
    """Count executed steps. A cached build has a verdict but no timing entry."""
    totals = dict(gates=labels, seconds=0, steps=0, repeated_steps=0, repeated_passes=0,
                  reused_host_checks=0, cached_images=0, cached_configures=0, write_bytes=0, cancelled_write_bytes=0)
    seen, passed = set(), set()
    for label in labels:
        directory = cache / 'build' / ('gate-' + label)
        try:
            summary = (directory / 'summary.txt').read_text(errors='replace')
            steps = {line.split()[1] for line in (directory / 'timing.txt').read_text().splitlines()}
            seconds = re.search(r'^steps: .*; (\d+) s$', summary, re.M)
            reuse = directory / 'reused-host.json'
            reused = len(json.loads(reuse.read_text())['checks']) if reuse.exists() else 0
            if not seconds or (not steps and '\nCACHED ' not in summary):
                raise ValueError
        except (OSError, IndexError, ValueError, KeyError, TypeError):
            totals.setdefault('missing', []).append(label)
            continue
        totals['seconds'] += int(seconds[1])
        totals['steps'] += len(steps)
        totals['repeated_steps'] += len(seen & steps)
        totals['repeated_passes'] += len(passed & steps)
        totals['reused_host_checks'] += reused
        for name in re.findall(r'^CACHED ((?:img|os)-[^: ]+):', summary, re.M):
            totals['cached_configures' if name.endswith('-configure') else 'cached_images'] += 1
        seen.update(steps)
        passed.update(re.findall(r'^PASS (\S+)$', summary, re.M))
        io = re.search(r'^host I/O write_bytes=(\d+) cancelled_write_bytes=(\d+)$', summary, re.M)
        for key, value in zip(('write_bytes', 'cancelled_write_bytes'), io.groups() if io else (None, None)):
            totals[key] = totals[key] + int(value) if value and totals[key] is not None else None
    if 'missing' in totals:
        print('missing gate measurements for ' + ', '.join(totals['missing']))
    print(('validation over %d attempt%s, ' % (len(labels), '' if len(labels) == 1 else 's')) +
          ('{seconds} s, {steps} executed steps ({repeated_steps} repeated, {repeated_passes} previously passed), '
           '{reused_host_checks} host checks reused, {cached_images} cached images, {cached_configures} cached configurations, '
           '{write_bytes} write bytes, {cancelled_write_bytes} cancelled write bytes').format(**totals))
    return totals


def completed_gate(output, tree, tip, base, scope):
    """An interrupted landing can finish only with the exact gate the current selection requires."""
    summary = output / 'summary.txt'
    try:
        record = json.loads((output / 'gate-record.json').read_text())
        lines = summary.read_text().splitlines()
        argv = shlex.split(next(line.removeprefix('selection: ') for line in lines if line.startswith('selection: ')))
        return (gate_passes(summary) and lines[-1].startswith('PASS selected integration checks')
                and ('PASS os-sup-build' in lines or any(line.startswith('CACHED os-sup:') for line in lines))
                and 'revision: ' + tip in lines
                and record['tree'] == out(tree, 'rev-parse', tip + '^{tree}') and record['base'] == base
                and record['scope'] == 'selected' and '--only' in scope
                and isinstance(record['checks'], dict) and sorted(record['checks']) == scope[scope.index('--only') + 1:]
                and argv[:3] == [str(tree), output.name[5:], '--reason'] and argv[4:] == ['--keep-going', *scope])
    except (OSError, ValueError, TypeError, KeyError, StopIteration):
        return False


def verify(args, worktree, branch, base, tip, names, label, protected):
    """Run the checks that the diff earns and return the label and any gate measurements."""
    documents = document_checks(names)
    tree = worktree if documents is not None else integration_tree(args, tip)
    if documents is not None or any(p.startswith('docs/') for p in names):
        run_step('tools/evidence.py validate', args.evidence_command + ['validate'], tree)
    # Links span files, so a heading renamed in one changed file can break a link in an unchanged one. The check reads
    # every document in seconds, so every landing runs it on the merged tree (a DE352 rename broke three links, 2026-12-11).
    run_step('checks/docs-links.py', args.links_command, tree)
    if documents is not None:
        for name in sorted(documents):
            check = 'checks/' + name
            with tempfile.TemporaryDirectory() as scratch:
                options = ['--output', str(Path(scratch) / 'result')]
                if name == 'vendor-firmware-sources.py':
                    options = ['--offline']
                if name == 'gpu-conformance.py':
                    options.append('--coverage-only')
                run_step(check, [sys.executable, '-B', check, *options], tree)
        return 'docs-only', None
    registry = args.registry_command + ['--output', str(args.cache / 'gate-registry'), '--result-name', label + '.json']
    # The landing reuses passing gates (docs/landing.md, "The gate runs once"). Each usable record stands for a pass of every check
    # on its tree, so a check passes on the tip if its inputs are the same as in any one record's tree: only the checks whose
    # inputs differ from every record's tree run, and the OS baseline builds unless a record's tree differs from the tip only in
    # documentation. With no usable record, every check the branch affects runs.
    records = prior_records(args, worktree, tip)
    scope = ['--affected', '%s..%s' % (base, tip)]
    receipt = None
    last = previous_attempt(args.cache, tree, branch, base, tip)
    history = [*last.get('history', []), last['label']] if last else []
    commands = [gate_argv(args, tree), args.affected_command, args.registry_command]
    if records:
        name, _, paths = records[0]
        # A record of the tip's own tree drops every other one; it leaves nothing to select.
        baseline = not any(document_checks(paths) == set() for _, _, paths in records)
        retry = retry_passes(args.cache, tree, last, tip, protected, commands) if baseline else None
        comparisons = records + ([retry[0]] if retry else [])
        selections = affected_checks(args, tree, comparisons) if paths else []
        checks = set.intersection(*selections[:len(records)]) if paths else set()
        if retry:
            prior, passed = retry
            reused = (checks & passed) - selections[-1]
            checks -= reused
            receipt = {'gate': prior[0], 'revision': prior[1], 'checks': sorted(reused)}
            print('reusing %d unchanged host checks from %s' % (len(reused), receipt['gate']))
        if not checks and not baseline:
            run_step('checks/gate-inputs.py', registry, tree)
            print('reusing gate %s: no check has inputs that differ from every one of %d recorded trees' % (name, len(records)))
            return 'reused-' + name, validation_totals(args.cache, history) if history else None
        # The pass becomes a record that later landings compare with: its evidence starts at the main commit merged here.
        scope = ['--changed', *paths, '--record-base', base, '--only', *sorted(checks)]
        print('%d checks remain after comparison with %d recorded trees (closest: gate %s); they run with the OS baseline'
              % (len(checks), len(records), name))
    if args.resume_gate:
        previous = args.resume_gate
        if (receipt or not re.fullmatch(r'land-[\w.-]+', previous)
                or not completed_gate(args.cache / 'build' / ('gate-' + previous), tree, tip, base, scope)):
            raise Refused('cannot resume: no complete passing gate matches this revision and selection')
        run_step('checks/gate-inputs.py', registry, tree)
        print('resuming interrupted landing from ' + previous)
        return previous, validation_totals(args.cache, [*history, previous])
    # The gate starts beside the registry check, which refuses in seconds what the gate would refuse at its
    # end. If the registry check refuses, the gate is stopped by its own process group.
    command = commands[0] + [str(tree), label, '--reason', args.reason, '--keep-going', *scope]
    log = args.cache / 'build' / ('land-%s-gate.log' % label)
    with log.open('w') as output:
        # A landing goes ahead of waiting worker gates and may take the slot that only landings use (tools/gate_slots.py).
        gate = subprocess.Popen(command, cwd=tree, stdout=output, stderr=subprocess.STDOUT, start_new_session=True,
                                env={**os.environ, 'SUNSTONE_GATE_PRIORITY': 'landing'})
    try:
        run_step('checks/gate-inputs.py', registry, tree)
        gate.wait()
        summary = args.cache / 'build' / ('gate-' + label) / 'summary.txt'
        if receipt and summary.is_file():
            (summary.parent / 'reused-host.json').write_text(json.dumps(receipt) + '\n')
        totals = validation_totals(args.cache, [*history, label])
        if not gate_passes(summary) or gate.returncode:
            if gate.returncode == 1:
                (args.cache / 'land-retry.json').write_text(json.dumps({
                    'branch': branch, 'base': base, 'tip': tip, 'label': label,
                    'commands': commands, 'history': history}) + '\n')
            tail = '\n'.join(log.read_text(errors='replace').splitlines()[-30:])
            raise Refused('the gate did not pass (exit %s); read %s%s\n%s\nlast 30 lines of %s:\n%s' % (
                gate.returncode, summary, '' if summary.is_file() else ' (the gate wrote no summary)',
                '\n'.join(gate_failures(summary))[-1500:], log, tail))
    finally:
        if gate.poll() is None:
            os.killpg(gate.pid, signal.SIGTERM)
            gate.wait()
    return label, totals


def land(args):
    worktree = args.worktree.resolve()
    cache = args.cache
    main_tree = args.main_worktree
    if args.approved_by not in (None, 'coordinator'):
        raise Refused('--approved-by accepts only: coordinator')
    if not (worktree / '.git').exists():
        raise Refused('%s is not a git worktree' % worktree)
    branch = out(worktree, 'rev-parse', '--abbrev-ref', 'HEAD')
    if branch in ('HEAD', BRANCH):
        raise Refused('the worktree is on %s, not a work branch' % branch)
    require_clean(worktree, 'the worktree')
    with Lock(cache / 'land.lock', args.wait):
        for attempt in range(ATTEMPTS):
            git(main_tree, 'fetch', args.remote, BRANCH)
            if not is_ancestor(main_tree, 'FETCH_HEAD', BRANCH):
                raise Refused('local %s does not contain %s/%s' % (BRANCH, args.remote, BRANCH))
            if out(main_tree, 'rev-parse', '--abbrev-ref', 'HEAD') != BRANCH:
                raise Refused('%s is not on %s' % (main_tree, BRANCH))
            require_clean(main_tree, 'the main worktree')
            base = out(worktree, 'rev-parse', BRANCH)
            if not is_ancestor(worktree, base, 'HEAD'):
                merge_main(worktree, branch)
                require_clean(worktree, 'the worktree after the merge')
            tip = out(worktree, 'rev-parse', 'HEAD')
            if not is_ancestor(worktree, base, tip):
                raise Refused('the merge result does not descend from main %s' % base[:8])
            if tip == base:
                raise Refused('the branch has nothing to land beyond main')
            names = changed_paths(worktree, base, tip)
            listing = git(worktree, 'show', BRANCH + ':' + PROTECTED_LIST, check=False)
            patterns = protected_patterns(listing.stdout if listing.returncode == 0
                                          else (worktree / PROTECTED_LIST).read_text())
            hits = protected_hits(names, patterns)
            if hits and args.approved_by != 'coordinator':
                raise Refused('the diff touches protected paths; the coordinator must land it with '
                              '--approved-by coordinator:\n' + '\n'.join(hits))
            stale = {n: c for n, c in restored_versions(worktree, base, tip, names).items() if n not in args.restores}
            if stale:
                raise Refused('the landing would restore older versions of files; land a deliberate revert with --restores PATH:\n'
                              + '\n'.join('%s restores the version of %s' % (n, c[:12]) for n, c in sorted(stale.items())))
            label, validation = verify(args, worktree, branch, base, tip, names, label_for(args, branch), patterns)
            require_clean(worktree, 'the worktree after the checks')
            if out(worktree, 'rev-parse', 'HEAD') != tip:
                raise Refused('the branch moved during the checks')
            if out(worktree, 'rev-parse', BRANCH) != base:
                print('%s moved during the checks (attempt %d); merging again' % (BRANCH, attempt + 1))
                continue
            if not is_ancestor(main_tree, BRANCH, tip):
                raise Refused('landing %s would not fast-forward main' % tip[:8])
            git(main_tree, 'merge', '--ff-only', tip)
            pushed = git(main_tree, 'push', args.remote, BRANCH, check=False)
            if pushed.returncode:
                raise Refused('main advanced to %s locally but the push failed; push it by hand:\n%s'
                              % (tip[:8], (pushed.stderr or pushed.stdout).strip()))
            record = {'time': datetime.datetime.now(datetime.timezone.utc).isoformat(timespec='seconds'),
                      'branch': branch, 'tip': tip, 'gate': label, 'reason': args.reason,
                      'approved_by': args.approved_by}
            if validation is not None:
                record['validation'] = validation
            with open(cache / 'landings.jsonl', 'a') as log:
                log.write(json.dumps(record) + '\n')
            print('landed %s (%s) on main; gate %s' % (tip, branch, label))
            if args.full_gate and label != 'docs-only' and args.full_gate_command:
                # The full suite runs on the new tip in its own process and blocks nothing.
                subprocess.Popen(args.full_gate_command + ['--cache', str(cache), '--main-worktree', str(main_tree)],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
            return tip
        raise Refused('main kept moving; %d attempts used' % ATTEMPTS)


def main(argv=None):
    host_priority.lower()      # the landing gate and its builds yield the disk and CPUs to the board runner (tools/host_priority.py)
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('worktree', type=Path)
    parser.add_argument('--reason', required=True)
    parser.add_argument('--approved-by')
    parser.add_argument('--resume-gate', metavar='LABEL',
                        help='finish an interrupted landing whose selected gate passed with the exact same inputs')
    parser.add_argument('--restores', action='append', default=[], metavar='PATH',
                        help='a file whose older version this landing deliberately restores; repeat for each')
    parser.add_argument('--wait', type=float, default=0, help='seconds to wait for the lock (default: refuse at once)')
    parser.add_argument('--cache', type=Path, default=CACHE)
    parser.add_argument('--main-worktree', type=Path, default=MAIN_WORKTREE)
    parser.add_argument('--remote', default='origin')
    # The commands are replaceable so that checks/land.py can run without a real gate.
    parser.add_argument('--gate-command', default=os.environ.get('LAND_GATE_COMMAND'),
                        help='gate command; WORKTREE LABEL --reason TEXT --affected RANGE --keep-going are appended; '
                        'default: tools/integration-gate.py of the integration worktree')
    parser.add_argument('--evidence-command', default=os.environ.get('LAND_EVIDENCE_COMMAND'))
    parser.add_argument('--links-command', default=os.environ.get('LAND_LINKS_COMMAND'))
    parser.add_argument('--full-gate', action='store_true',
                        help='start the full suite in the background after a code landing')
    parser.add_argument('--full-gate-command', default=os.environ.get('LAND_FULL_GATE_COMMAND'),
                        help='command used by --full-gate; empty: do not start it')
    parser.add_argument('--registry-command', default=os.environ.get('LAND_REGISTRY_COMMAND'))
    parser.add_argument('--affected-command', default=os.environ.get('LAND_AFFECTED_COMMAND'))
    args = parser.parse_args(argv)
    if args.resume_gate and any((args.gate_command, args.affected_command, args.registry_command, args.links_command)):
        parser.error('--resume-gate requires the default validation commands')
    try:
        host_space.preflight(args.cache / 'build')
        host_space.use_disk_tmp(args.cache / 'build')       # the gate, its compilers and the evidence tools inherit TMPDIR
    except host_space.SpaceShortage as error:
        print('REFUSED: %s' % error, file=sys.stderr)
        return 1
    args.gate_command = shlex.split(args.gate_command) if args.gate_command else None
    args.evidence_command = shlex.split(args.evidence_command or '%s tools/evidence.py' % sys.executable)
    args.links_command = shlex.split(args.links_command or '%s -B checks/docs-links.py' % sys.executable)
    args.full_gate_command = shlex.split(args.full_gate_command if args.full_gate_command is not None else '%s %s' % (sys.executable, ROOT / 'tools/full-gate.py'))
    args.registry_command = shlex.split(args.registry_command or '%s -B checks/gate-inputs.py' % sys.executable)
    args.affected_command = shlex.split(args.affected_command or '%s -B checks/affected.py' % sys.executable)
    try:
        land(args)
    except Refused as error:
        print('REFUSED: %s' % error, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
