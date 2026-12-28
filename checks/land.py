#!/usr/bin/env python3
"""tools/land.py against a temporary bare origin: landing by risk, refusals, approval and the lock.

Covers a code landing gated in affected mode and explicit full-suite opt-in, the reuse of a recorded gate and two landings
in a row, the docs-only landing that
runs the evidence and link checks and no gate, a landing after main moved during the gate, the unmerged-path,
registry, failed-gate, protected-path, dirty-worktree, nothing-to-land and concurrent-lander refusals, the
coordinator approval of a protected path, tools/full-gate.py, Git merges of evidence logs and status prose, the
gate slots of tools/integration-gate.py, and tools/land-queue.py.
"""
import argparse
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import time
# Complete inputs. The scratch origin supplies its own boot evidence, status
# pages and product code. Only the fixtures below read from this checkout.
CHECK_INPUTS = (
    'tools/land.py', 'tools/land-queue.py', 'tools/land-protected.txt', 'tools/full-gate.py',
    'tools/integration-gate.py', 'tools/gate_slots.py', 'tools/gate-slots.json',
    'tools/build_graph.py', 'tools/gate_images.py', 'tools/check_output.py',
    'tools/host_evidence.py', 'tools/host_priority.py', 'tools/host_space.py',
    'tools/evidence.py', 'docs/evidence/schema.json', '.gitattributes',
    # default_gate copies these checks and supplies malformed data in scratch.
    'checks/vendor-firmware-sources.py', 'checks/harness.py', 'checks/usb-serial-capture.py',
    'checks/card-boot-chain.py', 'checks/gpu-conformance.py', 'tools/boot_chain.py',
    'tools/fetch-vendor-firmware.py', 'tools/gpu-conformance.py',
    'apps/gpu-render/draw.py', 'apps/gpu-render/texture.py',
    'docs/vendor-firmware/sources.json', 'docs/usb-serial-traffic-sources.json', 'docs/gpu-conformance.md',
)
GATE_RUNS = [['--output', '{output}']]

if not __debug__:
    raise SystemExit('checks require assertions')
ROOT = Path(__file__).resolve().parents[1]
LAND = Path(os.environ.get('LAND_UNDER_TEST', ROOT / 'tools/land.py'))   # an older copy shows a new case failing
ENV = {**os.environ, 'GIT_CONFIG_GLOBAL': os.devnull, 'GIT_CONFIG_SYSTEM': os.devnull,
       'SUNSTONE_HOST_SPACE': 'off',     # the fake cache is in a scratch directory (tools/host_space.py)
       # A landing gate runs this check with SUNSTONE_GATE_PRIORITY=landing (tools/land.py); the gates and landings this check
       # starts are workers unless a case says otherwise, so the class is never inherited from the gate running the check.
       'SUNSTONE_GATE_PRIORITY': 'worker',
       'GIT_AUTHOR_NAME': 'check', 'GIT_AUTHOR_EMAIL': 'check@example.invalid',
       'GIT_COMMITTER_NAME': 'check', 'GIT_COMMITTER_EMAIL': 'check@example.invalid'}

# Stub gate: records a run, writes the summary the real gate writes, and can fail or move main.
GATE = '''import os, sys
from pathlib import Path
cache = Path(os.environ["LAND_CHECK_CACHE"])
worktree, label = sys.argv[1], sys.argv[2]
with open(cache / "gate-args", "a") as log:
    log.write(" ".join(sys.argv[3:]) + "\\n")
runs = cache / "gate-runs"
runs.write_text(runs.read_text() + label + "\\n" if runs.exists() else label + "\\n")
build_root = Path(sys.argv[sys.argv.index("--build-root") + 1]) if "--build-root" in sys.argv else cache / "build"
output = build_root / ("gate-" + label)
output.mkdir(parents=True)
# The record of a passing gate on a clean tree: the real gate writes one for --affected, and for --changed with --record-base,
# and an index in CACHE/gate-records. The stub emulates the old full copy for a gate with --build-root, so that
# the glob of CACHE/build/gate-*/, which finds records written before the copy existed, stays covered.
if (cache / "record-on").exists() and ("--affected" in sys.argv or "--record-base" in sys.argv):
    import json, subprocess
    git = lambda *a: subprocess.run(["git", "-C", worktree, *a], capture_output=True, text=True).stdout.strip()
    base = git("rev-parse", sys.argv[sys.argv.index("--record-base") + 1] if "--record-base" in sys.argv
               else sys.argv[sys.argv.index("--affected") + 1].split("..")[0])
    record = {"tree": git("rev-parse", "HEAD^{tree}"), "base": base, "checks": {},
              "scope": "affected" if "--affected" in sys.argv else "selected"}
    (output / "gate-record.json").write_text(json.dumps(record))
    if "--build-root" in sys.argv:
        (cache / "gate-records").mkdir(exist_ok=True)
        (cache / "gate-records" / ("gate-" + label + ".json")).write_text(json.dumps({**record, "output": str(output)}))
failed = (cache / "gate-fail").exists() or (Path(worktree) / "bad.txt").exists()
summary = "FAIL kernel\\n" if failed else "PASS selected\\n"
if (cache / "retry").exists():
    checks = sys.argv[sys.argv.index("--only") + 1:]
    steps = ["os-sup-build"] + ["indexed-" + Path(name).stem for name in checks]
    if failed:
        (output / "host-passes.json").write_text(json.dumps({
            "base": base, "revision": git("rev-parse", "HEAD"),
            "checks": [name for name in checks if name != "input-failed.py"]}))
    (output / "timing.txt").write_text("".join("1.0 " + name + "\\n" for name in steps))
    summary += "".join("PASS " + name + "\\n" for name in steps if not (failed and name == "indexed-input-failed"))
    summary += "steps: %d passed, %d failed; 7 s\\n" % (len(steps) - failed, failed)
    summary += "CACHED img-one: already built\\nCACHED img-two-configure: reuse\\n"
    summary += "host I/O write_bytes=400 cancelled_write_bytes=25\\n"
(output / "summary.txt").write_text(summary)
advance = cache / "advance"
if advance.exists():
    advance.unlink()
    import subprocess
    main = os.environ["LAND_CHECK_MAIN"]
    Path(main, "moved.txt").write_text("moved\\n")
    subprocess.run(["git", "-C", main, "add", "moved.txt"], check=True)
    subprocess.run(["git", "-C", main, "commit", "-qm", "moved during the gate"], check=True)
sys.exit(1 if failed else 0)
'''


# Each path under tools/input selects its own check. Two inputs under tools/pair/ can select the same check.
AFFECTED = '''import json, sys
from pathlib import Path
assert sys.argv[1:] == ["--comparisons"]
print(json.dumps([sorted({Path(p).stem + ".py" for p in paths if p.startswith("tools/input")} |
                         {"pair.py" for p in paths if p.startswith("tools/pair/")} |
                         {"input-model.py" for p in paths if p == "platform/qemu-os/absent.c"} |
                         {"input-host.py" for p in paths if p == "checks/input-host.c"} |
                         {"usb-serial-capture.py" for p in paths if p == "docs/usb-serial-traffic-sources.json"} |
                         {"retired.py" for p in paths if p == "checks/retired.py" and tree})
                  for tree, paths in json.load(sys.stdin)]))
'''


STEP = '''import os, sys
from pathlib import Path
with open(Path(os.environ["LAND_CHECK_CACHE"]) / "steps", "a") as log:
    log.write(" ".join(["TAG"] + sys.argv[1:2]) + "\\n")
'''


def git(cwd, *args):
    done = subprocess.run(['git', '-C', str(cwd), *args], capture_output=True, text=True, env=ENV)
    assert done.returncode == 0, (args, done.stderr)
    return done.stdout.strip()


def commit(cwd, name, text, message):
    Path(cwd, name).parent.mkdir(parents=True, exist_ok=True)
    Path(cwd, name).write_text(text)
    git(cwd, 'add', name)
    git(cwd, 'commit', '-qm', message)


class Fixture:
    def __init__(self, root):
        self.root = root
        self.cache = root / 'cache'
        (self.cache / 'build').mkdir(parents=True)
        for tag in ('registry', 'evidence', 'links'):          # stubs that log the step they stand for
            (root / (tag + '.py')).write_text(STEP.replace('TAG', tag))
        (root / 'unregistered.py').write_text('import sys\nprint("checks with no registry answer: new-check.py")\nsys.exit(1)\n')
        (root / 'gate.py').write_text(GATE)
        (root / 'affected.py').write_text(AFFECTED)
        # The marker is written to a temporary name and renamed, so a reader that sees it also sees its whole content.
        (root / 'full.py').write_text('import os, sys, time\nfrom pathlib import Path\ncache = Path(sys.argv[sys.argv.index("--cache") + 1])\n'
                                      '(cache / "full-started.tmp").write_text(" ".join(sys.argv[1:]))\n'
                                      'os.replace(cache / "full-started.tmp", cache / "full-started")\n'
                                      'for _ in range(600):\n'
                                      '    if (cache / "release-full").exists(): break\n'
                                      '    time.sleep(.05)\n'
                                      'else: (cache / "full-blocked").touch()\n')
        self.origin = root / 'origin.git'
        git(root, 'init', '-q', '--bare', str(self.origin))
        self.main = root / 'main'
        git(root, 'clone', '-q', str(self.origin), str(self.main))
        git(self.main, 'checkout', '-qb', 'main')
        commit(self.main, 'tools/land-protected.txt', (ROOT / 'tools/land-protected.txt').read_text(), 'protected list')
        commit(self.main, 'shared.txt', 'base\n', 'base')
        git(self.main, 'push', '-q', 'origin', 'main')
        self.count = 0

    def worker(self, name):
        path = self.root / name
        git(self.main, 'worktree', 'add', '-q', '-b', 'work/' + name, str(path), 'main')
        return path

    def land(self, worker, *extra, reason='check', full_gate=None):
        if full_gate is None:
            full_gate = '%s %s' % (sys.executable, self.root / 'full.py')
        env = {**ENV, 'LAND_CHECK_CACHE': str(self.cache), 'LAND_CHECK_MAIN': str(self.main)}
        command = [sys.executable, str(LAND), str(worker), '--reason', reason, '--cache', str(self.cache),
                   '--main-worktree', str(self.main),
                   '--gate-command', '%s %s' % (sys.executable, self.root / 'gate.py'),
                   '--evidence-command', '%s %s' % (sys.executable, self.root / 'evidence.py'),
                   '--links-command', '%s %s' % (sys.executable, self.root / 'links.py'),
                   '--registry-command', '%s %s' % (sys.executable, self.root / 'registry.py'),
                   '--affected-command', '%s %s' % (sys.executable, self.root / 'affected.py'),
                   '--full-gate-command', full_gate, *extra]
        return subprocess.run(command, capture_output=True, text=True, env=env)

    def gate_runs(self):
        runs = self.cache / 'gate-runs'
        return len(runs.read_text().split()) if runs.exists() else 0

    def gate_args(self):
        path = self.cache / 'gate-args'
        return path.read_text().splitlines() if path.exists() else []

    def steps(self):
        path = self.cache / 'steps'
        return path.read_text().splitlines() if path.exists() else []

    def records(self):
        return [json.loads(line) for line in (self.cache / 'landings.jsonl').read_text().splitlines()]

    def origin_tip(self):
        return git(self.origin, 'rev-parse', 'main')


def is_ancestor(cwd, older, newer):
    return subprocess.run(['git', '-C', str(cwd), 'merge-base', '--is-ancestor', older, newer], env=ENV).returncode == 0


def passed(name):
    print('PASS', name)


def run(root):
    fx = Fixture(root)

    # A clean landing: main moved after the branch was cut, so the tool merges first.
    w = fx.worker('clean')
    commit(w, 'feature.txt', 'feature\n', 'feature')
    commit(fx.main, 'other.txt', 'other\n', 'other')
    git(fx.main, 'push', '-q', 'origin', 'main')
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    tip = git(w, 'rev-parse', 'HEAD')
    assert git(fx.main, 'rev-parse', 'main') == tip == fx.origin_tip()
    assert git(fx.main, 'rev-parse', 'HEAD') == tip
    assert tip in result.stdout and 'land-clean-' in result.stdout, result.stdout
    assert (fx.main / 'feature.txt').exists() and (fx.main / 'other.txt').exists()
    record = json.loads((fx.cache / 'landings.jsonl').read_text().splitlines()[-1])
    assert record['tip'] == tip and record['branch'] == 'work/clean' and record['reason'] == 'check'
    assert record['approved_by'] is None and record['gate'].startswith('land-clean-')
    assert fx.gate_runs() == 1
    assert '--full' not in fx.gate_args()[0] and '--affected' in fx.gate_args()[0], fx.gate_args()
    assert '--keep-going' in fx.gate_args()[0]
    assert fx.steps() == ['links', 'registry --output'], fx.steps()   # every landing checks links on the merged tree; evidence checks belong to the docs path
    passed('code landing gated in affected mode')

    # Nothing left to land.
    result = fx.land(w)
    assert result.returncode and 'nothing to land' in result.stderr, result.stderr
    passed('nothing-to-land refusal')

    # Unmerged paths: refused, merge state left in place, main unchanged.
    w = fx.worker('conflict')
    commit(w, 'shared.txt', 'worker\n', 'worker edit')
    commit(fx.main, 'shared.txt', 'main\n', 'main edit')
    git(fx.main, 'push', '-q', 'origin', 'main')
    before, runs = fx.origin_tip(), fx.gate_runs()
    result = fx.land(w)
    assert result.returncode and 'unmerged paths' in result.stderr and 'shared.txt' in result.stderr, result.stderr
    assert git(w, 'diff', '--name-only', '--diff-filter=U') == 'shared.txt'
    assert (Path(git(w, 'rev-parse', '--absolute-git-dir')) / 'MERGE_HEAD').exists()
    assert fx.origin_tip() == before and fx.gate_runs() == runs
    passed('unmerged-path refusal leaves the merge state')

    # Dirty worktree.
    w = fx.worker('dirty')
    commit(w, 'dirty.txt', 'x\n', 'dirty work')
    (w / 'untracked.txt').write_text('stray\n')
    result = fx.land(w)
    assert result.returncode and 'not clean' in result.stderr, result.stderr
    assert fx.origin_tip() == before and fx.gate_runs() == runs
    passed('dirty worktree refusal')

    # Failed gate.
    w = fx.worker('failing')
    commit(w, 'failing.txt', 'x\n', 'failing work')
    (fx.cache / 'gate-fail').write_text('')
    result = fx.land(w)
    assert result.returncode and 'gate did not pass' in result.stderr, result.stderr
    assert fx.origin_tip() == before and fx.gate_runs() == runs + 1
    (fx.cache / 'gate-fail').unlink()
    passed('failed gate refusal')

    # A gate that exits at argument validation writes no summary: the refusal quotes the end of the gate's log.
    w = fx.worker('early-exit')
    commit(w, 'early.txt', 'x\n', 'early exit work')
    (fx.root / 'early.py').write_text('import sys\nprint("line1")\nfor n in range(40):\n    print("noise", n)\nsys.stdout.flush()\nprint("error: names the unknown image npu-graphs", file=sys.stderr)\nsys.exit(2)\n')
    before, runs = fx.origin_tip(), fx.gate_runs()
    result = fx.land(w, '--gate-command', '%s %s' % (sys.executable, fx.root / 'early.py'))
    assert result.returncode and 'names the unknown image npu-graphs' in result.stderr, result.stderr
    assert 'wrote no summary' in result.stderr and 'exit 2' in result.stderr and 'line1' not in result.stderr, result.stderr
    assert any('land-early-exit-' in p.name and p.name.endswith('-gate.log') for p in (fx.cache / 'build').iterdir())
    assert fx.origin_tip() == before
    passed('a gate that exits early is refused with the end of its log')

    # A check without a registry answer: refused after the merge and before the gate.
    w = fx.worker('unregistered')
    commit(w, 'unregistered.txt', 'x\n', 'unregistered check')
    runs = fx.gate_runs()
    result = fx.land(w, '--registry-command', '%s %s' % (sys.executable, fx.root / 'unregistered.py'))
    assert result.returncode and 'checks/gate-inputs.py failed' in result.stderr and 'new-check.py' in result.stderr, result.stderr
    assert fx.origin_tip() == before          # the gate may have started beside the registry check; it is stopped and unread
    passed('unregistered check refused')

    # Protected path: refused before the gate, then landed with the coordinator approval.
    w = fx.worker('protected')
    commit(w, 'tools/board.py', '# changed\n', 'touch the board runner')
    runs = fx.gate_runs()
    result = fx.land(w)
    assert result.returncode and 'tools/board.py' in result.stderr and 'protected' in result.stderr, result.stderr
    assert fx.origin_tip() == before and fx.gate_runs() == runs
    result = fx.land(w, '--approved-by', 'coordinator')
    assert result.returncode == 0, result.stderr
    assert fx.origin_tip() == git(w, 'rev-parse', 'HEAD')
    assert json.loads((fx.cache / 'landings.jsonl').read_text().splitlines()[-1])['approved_by'] == 'coordinator'
    passed('protected path refusal and coordinator approval')

    # A branch that edits the protected list is refused; its own edit does not widen the list.
    w = fx.worker('listedit')
    commit(w, 'tools/land-protected.txt', '# emptied\n', 'empty the list')
    commit(w, 'tools/land.py', '# changed\n', 'change the tool')
    result = fx.land(w)
    assert result.returncode and 'protected' in result.stderr and 'tools/land.py' in result.stderr, result.stderr
    passed('the list and the tool are protected')

    # Concurrent lander: the lock refuses a second lander.
    w = fx.worker('locked')
    commit(w, 'locked.txt', 'x\n', 'locked work')
    before, runs = fx.origin_tip(), fx.gate_runs()
    with open(fx.cache / 'land.lock', 'a+') as handle:
        fcntl.flock(handle, fcntl.LOCK_EX)
        result = fx.land(w)
    assert result.returncode and 'another lander' in result.stderr, result.stderr
    assert fx.origin_tip() == before and fx.gate_runs() == runs
    passed('concurrent lander blocked by the lock')

    # Main moves during the gate: merge again and gate again.
    (fx.cache / 'advance').write_text('')
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    assert fx.gate_runs() == runs + 2, fx.gate_runs()
    assert 'merging again' in result.stdout
    tip = git(w, 'rev-parse', 'HEAD')
    assert fx.origin_tip() == tip
    assert (fx.main / 'moved.txt').exists() and (fx.main / 'locked.txt').exists()
    passed('main moved during the gate: merged and gated again')

    docs_only(fx)
    background_full_gate(fx)
    full_gate(fx)
    union_merge(root / 'union')
    gate_lock(root / 'gatelock')
    reuse_gate(fx)
    verify_reuse_records(fx)
    intersect_gate(fx)
    stale_guard(fx)
    default_gate(root / 'defaultgate')
    protected_list()
    land_queue(root / 'queue')


def land_queue(root):
    """tools/land-queue.py: entries land in order, an entry already on main is skipped, a moved worktree is refused
    while the next entry still lands, and an add while a runner is active joins that runner."""
    fx = Fixture(root)
    (fx.root / 'slow.py').write_text('import subprocess, sys, time\nfrom pathlib import Path\n'
                                     'while (Path(sys.argv[0]).parent / "cache" / "hold").exists():\n    time.sleep(0.1)\n'
                                     'sys.exit(subprocess.run([sys.executable, str(Path(sys.argv[0]).parent / "gate.py"), *sys.argv[1:]]).returncode)\n')
    stubs = {'gate': 'slow', 'evidence': 'evidence', 'links': 'links', 'registry': 'registry', 'affected': 'affected', 'full-gate': 'full'}
    land_args = ['--cache', str(fx.cache), '--main-worktree', str(fx.main)]
    for option, script in stubs.items():
        land_args += ['--%s-command' % option, '%s %s' % (sys.executable, fx.root / (script + '.py'))]
    env = {**ENV, 'SUNSTONE_CACHE': str(fx.cache), 'LAND_QUEUE_MAIN': str(fx.main), 'LAND_CHECK_CACHE': str(fx.cache),
           'LAND_CHECK_MAIN': str(fx.main), 'LAND_QUEUE_LAND_ARGS': ' '.join(map(__import__('shlex').quote, land_args))}
    tool = [sys.executable, str(ROOT / 'tools/land-queue.py')]

    def add(worker, sha):
        done = subprocess.run([*tool, 'add', str(worker), sha, '--reason', 'queue check'], capture_output=True, text=True, env=env)
        assert done.returncode == 0, done.stderr

    def states():
        done = subprocess.run([*tool, 'status'], capture_output=True, text=True, env=env)
        assert done.returncode == 0 and done.stdout.splitlines()[-1].startswith('log '), done.stdout + done.stderr
        return [line.split()[1] for line in done.stdout.splitlines()[:-1]]

    def wait_for(wanted):
        for _ in range(600):
            if states() == wanted:
                return
            time.sleep(0.2)
        raise AssertionError((states(), wanted))

    report = fx.cache / 'full-gate.txt'
    report.write_text('full gate PASSED on c0ffee00\n')
    status = subprocess.check_output([*tool, 'status'], text=True, env=env)
    assert 'Last full gate PASSED on c0ffee00' in status and not (fx.cache / 'land-queue/queue.json').exists()
    report.unlink()
    pid_file = fx.cache / 'land-queue/runner.lock'
    workers = {}
    for name in ('qa', 'qb'):
        workers[name] = fx.worker(name)
        commit(workers[name], name + '.txt', name + '\n', name)
    (fx.cache / 'hold').write_text('')
    add(workers['qa'], git(workers['qa'], 'rev-parse', 'HEAD'))
    wait_for(['landing'])
    runner = pid_file.read_text()
    add(workers['qb'], git(workers['qb'], 'rev-parse', 'HEAD'))
    assert pid_file.read_text() == runner and states() == ['landing', 'queued']
    (fx.cache / 'hold').unlink()
    wait_for(['landed', 'landed'])
    assert [r['branch'] for r in fx.records()] == ['work/qa', 'work/qb']
    assert git(fx.main, 'rev-parse', 'main') == fx.origin_tip()
    passed('queued entries land in order under one runner, which a second add joins')

    runs = fx.gate_runs()
    moved, after = fx.worker('qmoved'), fx.worker('qafter')
    commit(moved, 'moved.txt', 'x\n', 'reviewed')
    reviewed = git(moved, 'rev-parse', 'HEAD')
    commit(moved, 'moved.txt', 'y\n', 'unreviewed edit')
    commit(after, 'after.txt', 'x\n', 'after')
    add(workers['qa'], git(workers['qa'], 'rev-parse', 'HEAD'))
    add(moved, reviewed)
    add(after, git(after, 'rev-parse', 'HEAD'))
    wait_for(['landed', 'landed', 'landed', 'refused', 'landed'])
    status = subprocess.run([*tool, 'status'], capture_output=True, text=True, env=env).stdout.splitlines()
    assert 'already on main' in status[2] and 'not the reviewed' in status[3], status
    assert not is_ancestor(fx.main, reviewed, 'main') and fx.gate_runs() == runs + 1
    assert (fx.main / 'after.txt').exists() and not (fx.main / 'moved.txt').exists()
    passed('an entry already on main is skipped and a moved worktree is refused while the next entry lands')


def agent_gate(fx, worker, *extra):
    """A worker's own affected gate on its branch, as the stub writes it."""
    env = {**ENV, 'LAND_CHECK_CACHE': str(fx.cache), 'LAND_CHECK_MAIN': str(fx.main)}
    done = subprocess.run([sys.executable, str(fx.root / 'gate.py'), str(worker), 'agent-' + worker.name, '--reason', 'x',
                           '--affected', 'main..HEAD', *extra], env=env, cwd=worker, capture_output=True, text=True)
    assert done.returncode == 0, done.stderr


def only(args):
    """The checks a landing gate was narrowed to, or None when its command has no --only."""
    words = args.split()
    return words[words.index('--only') + 1:] if '--only' in words else None


def reuse_gate(fx):
    """A landing reuses a passing affected gate: no rerun when nothing it covered changed, a partial rerun when a merged path
    affects a check, a full affected run when no prior gate exists."""
    agent = lambda worker: agent_gate(fx, worker)
    def move_main(name):
        commit(fx.main, name, 'x\n', 'main moves: ' + name)
        git(fx.main, 'push', '-q', 'origin', 'main')
    git(fx.main, 'rm', '-q', 'bad.txt')            # the full-gate case left a commit that fails the stub gate
    git(fx.main, 'commit', '-qm', 'remove bad.txt')
    git(fx.main, 'push', '-q', 'origin', 'main')
    w = fx.worker('noprior')
    commit(w, 'noprior.txt', 'x\n', 'branch work')
    runs = fx.gate_runs()
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    assert fx.gate_runs() == runs + 1 and '--affected' in fx.gate_args()[-1], fx.gate_args()[-2:]
    passed('no prior gate: the affected gate runs in full')
    (fx.cache / 'record-on').write_text('')
    w = fx.worker('reuse')
    commit(w, 'reuse.txt', 'x\n', 'branch work')
    agent(w)
    move_main('docs/unrelated.md')        # a path outside docs/ would make the OS baseline build (intersect_gate)
    runs, steps = fx.gate_runs(), len(fx.steps())
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    assert fx.gate_runs() == runs and 'reusing gate' in result.stdout, result.stdout
    assert fx.records()[-1]['gate'] == 'reused-gate-agent-reuse' and fx.steps()[steps:] == ['links', 'registry --output']
    assert fx.origin_tip() == git(w, 'rev-parse', 'HEAD')
    passed('a passing gate is reused when the merge affects no check')
    w = fx.worker('partial')
    commit(w, 'partial.txt', 'x\n', 'branch work')
    agent(w)
    capture = 'docs/usb-serial-traffic-sources.json'
    move_main(capture)
    runs = fx.gate_runs()
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    args = fx.gate_args()[-1]
    assert fx.gate_runs() == runs + 1 and '--changed ' + capture in args and '--affected' not in args, args
    assert only(args) == ['usb-serial-capture.py'], args
    assert fx.records()[-1]['gate'].startswith('land-partial-')
    passed('a changed capture invalidates the worker gate for its consumer')
    # Two landings in a row. Both branches start from the same main commit and each changes one input; the first lands,
    # and the second merges it. The first landing's gate records the landed tree, so the second differs from a recorded
    # tree only by its own file and reruns only the check that file affects. Without that record the nearest recorded tree
    # is older, and the first branch's file counts as changed too.
    first, second = fx.worker('first'), fx.worker('second')
    commit(first, 'tools/input-first.py', 'x\n', 'first input')
    commit(second, 'tools/input-second.py', 'x\n', 'second input')
    result = fx.land(first)
    assert result.returncode == 0, result.stderr
    landed = fx.records()[-1]['gate']
    record = json.loads((fx.cache / 'build' / ('gate-' + landed) / 'gate-record.json').read_text())
    assert record['tree'] == git(first, 'rev-parse', 'HEAD^{tree}'), record
    assert is_ancestor(fx.main, record['base'], 'main') and record['base'] != git(first, 'rev-parse', 'HEAD'), record
    runs = fx.gate_runs()
    result = fx.land(second)
    assert result.returncode == 0, result.stderr
    args = fx.gate_args()[-1].split()
    changed = args[args.index('--changed') + 1:args.index('--record-base')]
    assert fx.gate_runs() == runs + 1 and changed == ['tools/input-second.py'], args
    selected = args[args.index('--only') + 1:]
    assert selected == ['input-second.py'], selected
    print('measured: the second of two landings selected %d check' % len(selected))
    passed('a landing gate records the landed tree: the next landing reruns only the checks its own files affect')

    retry = fx.worker('retry')
    commit(retry, capture, 'draft\n', 'change the capture facts')
    for name in ('good', 'edited', 'failed', 'model', 'host'):
        commit(retry, 'tools/input-' + name + '.py', 'x\n', name)
    commit(retry, 'checks/retired.py', 'old fixture\n', 'add a check')
    (fx.cache / 'retry').touch()
    (fx.cache / 'gate-fail').touch()
    result = fx.land(retry)
    assert result.returncode and 'gate did not pass' in result.stderr, result.stderr
    rerun = ['input-edited.py', 'input-failed.py', 'input-host.py', 'input-model.py', 'usb-serial-capture.py']
    assert only(fx.gate_args()[-1]) == sorted([*rerun, 'input-good.py', 'retired.py'])
    (fx.cache / 'gate-fail').unlink()
    git(retry, 'mv', 'checks/retired.py', 'checks/input-host.c')
    commit(retry, capture, 'corrected\n', 'repair a capture input that passed the first attempt')
    commit(retry, 'tools/input-edited.py', 'y\n', 'repair')
    commit(retry, 'platform/qemu-os/absent.c', 'fixture\n', 'repair the virtual board')
    result = fx.land(retry)
    assert result.returncode == 0, result.stderr
    (fx.cache / 'retry').unlink()
    assert only(fx.gate_args()[-1]) == rerun, fx.gate_args()[-1]
    measured = fx.records()[-1]['validation']
    assert len(measured.pop('gates')) == 2 and measured == dict(seconds=14, steps=14, repeated_steps=6, repeated_passes=5,
        reused_host_checks=1, cached_images=2, cached_configures=2, write_bytes=800, cancelled_write_bytes=50), measured
    receipt = fx.cache / 'build' / ('gate-' + fx.records()[-1]['gate']) / 'reused-host.json'
    assert json.loads(receipt.read_text())['checks'] == ['input-good.py']
    passed('a fixture repair reruns affected and failed checks and counts both attempts')


def verify_reuse_records(fx):
    """An index entry can locate a gate but cannot replace its full record or final verdict."""
    import importlib.util
    from types import SimpleNamespace

    spec = importlib.util.spec_from_file_location('land_reuse_records', LAND)
    land = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(land)
    cache = fx.root / 'reuse-records'
    index = cache / 'gate-records'
    index.mkdir(parents=True)
    ticket = index / 'alternate.json'
    output = fx.root / 'alternate-root/gate-test'
    output.mkdir(parents=True)
    tip = git(fx.main, 'rev-parse', 'main')
    tree = git(fx.main, 'rev-parse', 'main^{tree}')
    last = json.loads((fx.cache / 'land-retry.json').read_text())

    def retry(cache=fx.cache, protected=(), commands=last['commands'], revision=tip):
        return land.retry_passes(cache, fx.main, last, revision, protected, commands)

    cached = cache / 'build/gate-cached'
    cached.mkdir(parents=True)
    (cached / 'summary.txt').write_text('revision: ' + tip + f'\nselection: {fx.main} cached --reason test --keep-going --only one.py\n'
        'CACHED os-sup: intact\nsteps: 1 passed; 0 s\nPASS selected integration checks\n')
    (cached / 'timing.txt').write_text('')
    assert land.validation_totals(cache, ['cached'])['cached_images'] == 1
    (cached / 'gate-record.json').write_text(json.dumps(dict(tree=tree, base=tip, scope='selected', checks={'one.py': []})))
    scope = ['--only', 'one.py']
    assert land.completed_gate(cached, fx.main, tip, tip, scope)
    assert not land.completed_gate(cached, fx.main, tip, tip, scope + ['two.py'])
    assert not land.completed_gate(cached, fx.main, tip, 'other', scope)
    assert retry()
    assert not retry(cache=cache), 'missing host passes'
    assert not retry(commands=[['other-gate.py']]), 'changed gate command'
    assert not retry(protected=['checks/input-host.c']), 'protected input'
    commit(fx.root / 'retry', 'apps/os/model.c', 'code\n', 'repair a shipping source')
    assert not retry(revision=git(fx.root / 'retry', 'rev-parse', 'HEAD')), 'product repair'
    passed('host reuse requires the original commands, matching records and a test-only repair')
    record = {'tree': tree, 'base': tip, 'checks': {}, 'scope': 'affected'}
    (cache / 'landings.jsonl').write_text(json.dumps({'tip': tip}) + '\n')
    ticket.write_text(json.dumps({'tree': tree, 'base': tip, 'output': str(output)}))
    full, summary = output / 'gate-record.json', output / 'summary.txt'

    def reusable():
        return land.prior_records(SimpleNamespace(cache=cache), fx.main, tip)

    summary.write_text('PASS selected integration checks\n')
    assert not reusable(), 'an index with no full record was accepted'
    full.write_text(json.dumps({**record, 'scope': 'selected'}))
    assert not reusable(), 'an arbitrary subset passed as an affected range'
    full.write_text(json.dumps({**record, 'tree': git(fx.main, 'rev-parse', 'main^1^{tree}')}))
    assert not reusable(), 'a mismatched tree was accepted'
    full.write_text(json.dumps({**record, 'base': git(fx.main, 'rev-parse', 'main^1')}))
    assert not reusable(), 'a mismatched base was accepted'
    full.write_text(json.dumps(record))
    for verdict in ('PASS kernel', 'FAIL kernel', 'PASS selected\nINCOMPLETE kernel'):
        summary.write_text(verdict + '\n')
        assert not reusable(), verdict
    summary.unlink()
    assert not reusable(), 'a missing summary was accepted'
    summary.write_text('PASS selected integration checks\n')
    assert reusable() == [(output.name, tree, [])]
    passed('reuse requires matching full evidence and a passing summary at the indexed output')


def intersect_gate(fx):
    """A landing runs only the checks whose inputs differ from every usable recorded tree: the worker's and main's last landing.
    Each case lands a branch whose worker gate ran before main moved, and main moves by a landing, so both records count."""
    builds = fx.root / 'worker-builds'
    def pair(name, main_files, branch_files):
        """Two workers from one main commit: the branch's gate runs first, then the main side lands, then the branch lands."""
        side, branch = fx.worker(name + '-main'), fx.worker(name + '-branch')
        for path, text in branch_files:
            commit(branch, path, text, 'branch: ' + path)
        agent_gate(fx, branch, '--build-root', str(builds))
        for path, text in main_files:
            commit(side, path, text, 'main: ' + path)
        result = fx.land(side)
        assert result.returncode == 0, result.stderr
        runs = fx.gate_runs()
        result = fx.land(branch)
        assert result.returncode == 0, result.stderr
        return result, fx.gate_runs() - runs

    w = fx.worker('rooted')
    commit(w, 'tools/input-rooted.py', 'x\n', 'branch work')
    agent_gate(fx, w, '--build-root', str(builds))
    assert (builds / 'gate-agent-rooted' / 'gate-record.json').exists() and not (fx.cache / 'build' / 'gate-agent-rooted').exists()
    runs = fx.gate_runs()
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    assert fx.gate_runs() == runs and fx.records()[-1]['gate'] == 'reused-gate-agent-rooted', (result.stdout, fx.records()[-1])
    passed('a worker gate recorded under a --build-root is found and reused')

    result, ran = pair('disjoint', [('tools/pair/m.txt', 'x\n'), ('tools/input-dm.py', 'x\n')],
                       [('tools/pair/b.txt', 'x\n'), ('tools/input-db.py', 'x\n')])
    assert ran == 1 and only(fx.gate_args()[-1]) == ['pair.py'], fx.gate_args()[-1]
    passed('disjoint changes on the two sides rerun only the check that both affect')

    result, ran = pair('apart', [('tools/input-am.py', 'x\n')], [('tools/input-ab.py', 'x\n')])
    assert ran == 1 and only(fx.gate_args()[-1]) == [], fx.gate_args()[-1]
    passed('no check common to the two sides: no check reruns, and the OS baseline builds')

    result, ran = pair('docside', [('docs/side.md', 'x\n')], [('tools/input-ds.py', 'x\n')])
    assert ran == 0 and fx.records()[-1]['gate'] == 'reused-gate-agent-docside-branch', (result.stdout, fx.records()[-1])
    passed('the main side changed only docs/: the worker gate is reused and nothing builds')

    w = fx.worker('both-base')
    commit(w, 'tools/input-both.py', 'a\n1\n2\n3\nb\n', 'a file both sides edit')
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    result, ran = pair('both', [('tools/input-both.py', 'a\n1\n2\n3\nmain\n')], [('tools/input-both.py', 'branch\n1\n2\n3\nb\n')])
    assert (fx.main / 'tools/input-both.py').read_text() == 'branch\n1\n2\n3\nmain\n'
    assert ran == 1 and only(fx.gate_args()[-1]) == ['input-both.py'], fx.gate_args()[-1]
    passed('a file changed on both sides differs from both recorded trees, so its check reruns')


def stale_guard(fx):
    """A landing that would restore an older version of a file main has since changed is refused; a new edit passes, and a
    deliberate revert passes with --restores."""
    for name in ('one.txt', 'two.txt'):
        commit(fx.main, 'series/' + name, 'v1 ' + name + '\n', 'series v1')
    first = git(fx.main, 'rev-parse', 'HEAD')
    for name in ('one.txt', 'two.txt'):
        commit(fx.main, 'series/' + name, 'v2 ' + name + '\n', 'series v2')
    second = git(fx.main, 'rev-parse', 'HEAD')
    git(fx.main, 'push', '-q', 'origin', 'main')
    # The stale copy: the branch sets the files back to the content they had before main's series landed.
    w = fx.worker('stale')
    for name in ('one.txt', 'two.txt'):
        commit(w, 'series/' + name, 'v1 ' + name + '\n', 'stale copy')
    commit(w, 'mine.txt', 'x\n', 'real work')
    before, runs = fx.origin_tip(), fx.gate_runs()
    result = fx.land(w)
    assert result.returncode and 'restore older versions' in result.stderr, result.stderr
    assert 'series/one.txt restores the version of %s' % git(fx.main, 'rev-parse', '--short=12', first + '^{commit}') in result.stderr or \
        'series/one.txt restores the version of ' in result.stderr, result.stderr
    assert 'mine.txt' not in result.stderr and fx.origin_tip() == before and fx.gate_runs() == runs
    passed('a landing that restores older versions of files is refused, naming the paths')
    # The same branch lands when the revert is deliberate and named.
    result = fx.land(w, '--restores', 'series/one.txt', '--restores', 'series/two.txt')
    assert result.returncode == 0, result.stderr
    assert fx.origin_tip() == git(w, 'rev-parse', 'HEAD') and (fx.main / 'series/one.txt').read_text() == 'v1 one.txt\n'
    passed('a deliberate revert lands with --restores')
    # A genuine new edit passes: content no earlier version had.
    w = fx.worker('edit')
    commit(w, 'series/one.txt', 'v3 one.txt\n', 'a new edit')
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    passed('a genuine new edit passes the stale-copy guard')
    # Speed: 167 stale paths are found by one bounded history walk.
    for number in range(167):
        commit(fx.main, 'bulk/f%03d.txt' % number, 'old %d\n' % number, 'bulk old')
    for number in range(167):
        commit(fx.main, 'bulk/f%03d.txt' % number, 'new %d\n' % number, 'bulk new')
    git(fx.main, 'push', '-q', 'origin', 'main')
    w = fx.worker('bulk')
    for number in range(167):
        (w / 'bulk').mkdir(exist_ok=True)
        (w / ('bulk/f%03d.txt' % number)).write_text('old %d\n' % number)
    git(w, 'add', '-A')
    git(w, 'commit', '-qm', 'stale bulk')
    started = time.monotonic()
    result = fx.land(w)
    elapsed = time.monotonic() - started
    assert result.returncode and result.stderr.count('restores the version of') == 167, result.stderr[-500:]
    print('measured: 167 stale paths refused in %.2f s including the merge' % elapsed)
    passed('167 stale paths are refused in %.1f s' % elapsed)


def docs_only(fx):
    """Only documentation and guidance use the evidence and link checks alone."""
    w = fx.worker('docs')
    commit(w, 'docs/note.md', 'note\n', 'a note')
    commit(w, 'README.md', '# Overview\n', 'entry point')
    commit(w, 'tools/README.md', '# Tools\n', 'tool instructions')
    commit(w, 'apps/example/README.md', '# Example\n', 'application instructions')
    commit(w, 'AGENTS.md', '# Rules\n', 'guidance')
    commit(w, '.agents/skills/example/SKILL.md', '# Skill\n', 'skill')
    runs, steps = fx.gate_runs(), len(fx.steps())
    result = fx.land(w, '--full-gate', full_gate='%s %s' % (sys.executable, fx.root / 'full.py'))
    assert result.returncode == 0, result.stderr
    assert fx.gate_runs() == runs, 'a docs-only landing ran the gate'
    assert fx.steps()[steps:] == ['evidence validate', 'links'], fx.steps()
    assert fx.records()[-1]['gate'] == 'docs-only' and fx.origin_tip() == git(w, 'rev-parse', 'HEAD')
    assert not (fx.cache / 'full-started').exists(), 'a docs-only landing started the full suite'
    # Unknown data, adjacent scripts and other Markdown files can be build inputs.
    for name, path in (('recipe', 'apps/example/data.md'), ('mixed', '.agents/skills/example/helper.py'),
                       ('unknown', 'docs/unclassified.json')):
        w = fx.worker('docs-' + name)
        commit(w, 'docs/note-%s.md' % name, 'note\n', 'a note')
        commit(w, path, '# x\n', 'possible build input')
        result = fx.land(w)
        assert result.returncode == 0, result.stderr
        runs += 1
        assert fx.gate_runs() == runs
        assert fx.steps()[-3:] == ['evidence validate', 'links', 'registry --output']
    # A move into docs also removes a code input at the source path.
    w = fx.worker('docs-move')
    git(w, 'mv', '.agents/skills/example/helper.py', 'docs/moved.md')
    git(w, 'commit', '-qm', 'move code into docs')
    result = fx.land(w)
    assert result.returncode == 0 and fx.gate_runs() == runs + 1, result.stderr
    passed('docs-only landing runs the evidence and link checks and no gate')


def background_full_gate(fx):
    """A code landing starts the full suite only with --full-gate, without waiting for it."""
    # Earlier code landings supplied a valid full-suite command but did not opt in.
    assert not (fx.cache / 'full-started').exists(), 'a default code landing started the full suite'
    w = fx.worker('full-default')
    commit(w, 'full-default.txt', 'x\n', 'code without a full suite')
    result = fx.land(w)
    assert result.returncode == 0, result.stderr
    # Allow the stub time to write its marker if an unintended background process was launched.
    time.sleep(0.2)
    assert not (fx.cache / 'full-started').exists(), 'a default code landing started the full suite'
    passed('a default code landing does not start the full suite')
    w = fx.worker('full-start')
    commit(w, 'full-start.txt', 'x\n', 'code')
    result = fx.land(w, '--full-gate')
    (fx.cache / 'release-full').touch()
    assert result.returncode == 0, result.stderr
    assert not (fx.cache / 'full-blocked').exists(), 'the landing waited for the full suite'
    for _ in range(100):
        if (fx.cache / 'full-started').exists():
            break
        time.sleep(0.1)
    started = (fx.cache / 'full-started').read_text().split()
    assert 'main' in git(fx.main, 'rev-parse', '--abbrev-ref', 'HEAD') and str(fx.cache) in started, started
    passed('an explicit code landing starts the full suite in the background')


def full_gate(fx):
    """The full gate on the main tip records its result; a failure names the failing steps and the commit range since the last pass."""
    def full():
        env = {**ENV, 'LAND_CHECK_CACHE': str(fx.cache), 'LAND_CHECK_MAIN': str(fx.main)}
        return subprocess.run([sys.executable, str(ROOT / 'tools/full-gate.py'), '--cache', str(fx.cache),
                               '--main-worktree', str(fx.main),
                               '--gate-command', '%s %s' % (sys.executable, fx.root / 'gate.py')],
                              capture_output=True, text=True, env=env)
    result = full()
    assert result.returncode == 0 and 'PASSED' in result.stdout, result.stdout + result.stderr
    assert '--full' in fx.gate_args()[-1] and '--affected' not in fx.gate_args()[-1]
    passing = git(fx.main, 'rev-parse', 'main')
    good = fx.worker('after-pass')
    commit(good, 'after-pass.txt', 'x\n', 'a landing after the pass')
    assert fx.land(good).returncode == 0
    commit(fx.main, 'bad.txt', 'x\n', 'a commit that breaks the gate')
    tip = git(fx.main, 'rev-parse', 'main')
    result = full()
    assert result.returncode == 1 and 'FAILED' in result.stdout, result.stdout + result.stderr
    assert 'failing steps: FAIL kernel' in result.stdout, result.stdout
    assert '%s..%s' % (passing[:8], tip[:8]) in result.stdout, result.stdout
    assert (fx.cache / 'full-gate.txt').read_text() == result.stdout
    lines = (fx.cache / 'full-gate.jsonl').read_text().splitlines()
    assert [json.loads(l)['passed'] for l in lines] == [True, False] and json.loads(lines[-1])['commit'] == tip
    # A second run while one holds the lock exits at once.
    with open(fx.cache / 'full-gate.lock', 'a+') as handle:
        fcntl.flock(handle, fcntl.LOCK_EX)
        runs = fx.gate_runs()
        result = full()
    assert result.returncode == 0 and 'another full gate' in result.stdout and fx.gate_runs() == runs
    passed('full gate on main records the result and names the commit range since the last pass')


def gate_lock(root):
    """tools/integration-gate.py waits for a free gate slot; a landing may take slot 0; the full suite takes its own lock."""
    import select
    sys.path.insert(0, str(ROOT / 'tools'))
    import gate_slots
    source = root / 'src'
    source.mkdir(parents=True)
    git(source, 'init', '-q')
    commit(source, 'CMakeLists.txt', '', 'Source')        # the gate refuses a source with no commit or with local changes
    cache = root / 'cache'
    (cache / 'build').mkdir(parents=True)
    gate = [sys.executable, str(ROOT / 'tools/integration-gate.py'), str(source), 'lock-check', '--cache', str(cache)]
    env = {**ENV, 'SUNSTONE_HOST_SPACE': 'off'}
    slots = gate_slots.SlotQueue(cache).slots
    handles = [open(cache / ('gate.lock.%d' % index), 'a+') for index in range(slots)]
    try:
        for handle in handles[1:]:                      # every slot a worker may use is held; slot 0 is the landings'
            fcntl.flock(handle, fcntl.LOCK_EX)
        waiting = subprocess.Popen(gate + ['--check', 'kernel'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        try:
            line = waiting.stdout.readline()
            assert 'waiting for a gate slot' in line, line
            assert waiting.poll() is None, 'the gate ran past held slots'
        finally:
            waiting.terminate()
            waiting.communicate()
        landing = subprocess.Popen(gate + ['--check', 'kernel'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                   env={**env, 'SUNSTONE_GATE_PRIORITY': 'landing'})
        try:
            ready, _, _ = select.select([landing.stdout], [], [], 20)
            first = landing.stdout.readline() if ready else ''
            assert 'waiting for' not in first, 'a landing waited behind the workers: ' + first
        finally:
            landing.terminate()
            landing.communicate()
        for handle in handles[:1]:
            fcntl.flock(handle, fcntl.LOCK_EX)
        full = subprocess.run(gate + ['--full'], capture_output=True, text=True, env=env)
        assert 'waiting for' not in full.stdout + full.stderr, 'the full suite waited behind the landing gate'
    finally:
        for handle in handles:
            handle.close()
    passed('every gate waits for a free slot; a landing takes slot 0; the full suite has its own lock')


def default_gate(root):
    """With no --gate-command the landing and the full gate start tools/integration-gate.py of the worktree they gate, with no wrapper."""
    import importlib.util
    import types
    spec = importlib.util.spec_from_file_location('land_default_gate', LAND)
    land = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(land)
    tree = root / 'tree'
    (tree / 'docs/vendor-firmware').mkdir(parents=True)
    (tree / 'tools').symlink_to(ROOT / 'tools')
    (tree / 'checks').mkdir()
    for name in ('vendor-firmware-sources.py', 'harness.py', 'usb-serial-capture.py', 'gpu-conformance.py', 'card-boot-chain.py'):
        (tree / 'checks' / name).write_bytes((ROOT / 'checks' / name).read_bytes())
    noop = [sys.executable, '-c', 'pass']
    args = types.SimpleNamespace(evidence_command=noop, links_command=noop)

    def rejected(name, reason):
        try:
            land.verify(args, tree, 'docs', None, None, [name], 'docs', [])
        except land.Refused as error:
            assert reason in str(error), error
        else:
            raise AssertionError('the landing accepted an invalid input: ' + name)

    # Only the first item is read before the field check fails, so the fixture
    # needs neither the referenced firmware nor its consumers.
    manifest = 'docs/vendor-firmware/sources.json'
    data = json.loads((ROOT / manifest).read_text())
    del data['items'][0]['sha256']
    (tree / manifest).write_text(json.dumps(data))
    rejected(manifest, 'sha256 must be str')
    # Simulate a corrupt capture in an isolated cache. The hash check precedes decoding and compilation.
    from unittest.mock import patch
    capture = 'docs/usb-serial-traffic-sources.json'
    (tree / capture).write_bytes((ROOT / capture).read_bytes())
    filename = Path(json.loads((tree / capture).read_text())['capture']['cache_path']).name
    blob = root / '.cache/sunstoneos/sources/usb-serial-traffic' / filename
    blob.parent.mkdir(parents=True)
    blob.write_bytes(b'corrupt')
    with patch.dict(os.environ, HOME=str(root)):
        rejected(capture, 'capture hash differs')
    # A deleted evidence log must still select the check that reads boot recovery citations.
    rejected('docs/evidence/card-fel-recovery.jsonl', 'after boot0 on software reset')
    gpu = 'docs/gpu-conformance.md'
    table = (ROOT / gpu).read_text()
    (tree / gpu).write_text(table)
    assert land.verify(args, tree, 'docs', None, None, [gpu], 'docs', []) == ('docs-only', None)
    (tree / gpu).write_text(table.replace('| Fixed clear |', '| Unknown feature |'))
    rejected(gpu, 'coverage table differs')
    passed('documentation checks reject invalid firmware, capture, boot evidence and GPU feature rows without an image')
    assert land.gate_argv(types.SimpleNamespace(gate_command=None), tree) == [sys.executable, str(tree / 'tools/integration-gate.py')]
    assert land.gate_argv(types.SimpleNamespace(gate_command=['gate.py']), tree) == ['gate.py']
    for name in ('tools/land.py', 'tools/full-gate.py'):
        assert 'integration-gate.sh' not in (ROOT / name).read_text(), name
    passed('the default gate command is tools/integration-gate.py of the gated worktree, not a wrapper script')
    # A verdict counts at the start of a line: the header quotes the reason and the command, which may say FAIL or PASS selected.
    def verdict(text):
        root.mkdir(parents=True, exist_ok=True)
        path = root / 'summary.txt'
        path.write_text(text)
        return land.gate_passes(path), land.gate_failures(path)
    header = 'reason: fix FAIL handling\nsource: /x\ncheckout: /y\nselection: --reason \'fix FAIL handling\'\n'
    assert verdict(header + 'PASS kernel\nPASS selected integration checks; unselected behavior is not revalidated\n') == (True, [])
    assert verdict('reason: PASS selected\nFAIL kernel\n') == (False, ['FAIL kernel'])
    for word in ('SKIP', 'INCOMPLETE', 'INCONCLUSIVE'):
        assert not verdict(header + 'PASS selected integration checks\n%s kernel\n' % word)[0], word
    assert not land.gate_passes(root / 'absent.txt')
    passed('a gate passes on a verdict at the start of a line, not on free text that quotes FAIL or PASS selected')


def protected_list():
    """The real protected list covers the files that decide which sectors the card may take and which checks a landing runs."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('land_protected', LAND)
    land = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(land)
    patterns = land.protected_patterns((ROOT / 'tools/land-protected.txt').read_text())
    protect = ['apps/os/sd_owner.c', 'apps/os/large_sd.c', 'include/a733_card_layout.h', 'include/a733_card_trial.h',
               'apps/os/thermal.c', 'apps/os/cpu-return.c', 'drivers/thermal/a733_thermal.c', 'include/a733_thermal.h',
               'docs/designs/radio-vendor-power-sequence.md', 'apps/os/boot.c', 'apps/os/os-boot.h', 'apps/os/watchdog.c',
               'boot/a733/card-fel-gate.S', 'include/a733_card_fel_gate.h', 'boot/a733/cold-entry.S',
               'boot/a733/stage2/admission.c', 'boot/a733/stage2/loader.c', 'boot/a733/stage2/cpu.c', 'boot/a733/stage2/link.ld',
               'drivers/storage/a733_storage_fence.c', 'drivers/storage/a733_storage_bounds.c', 'include/a733_storage_fence.h',
               'include/a733_storage_bounds.h', 'tools/storage_bounds.py', 'tools/land-queue.py', 'tools/integration-gate.py',
               'checks/affected.py', 'checks/check-index.py', 'checks/gate-inputs.py']
    free = ['drivers/storage/fat32_rw.c', 'boot/a733/stage2/README.md', 'apps/os/storage.c', 'checks/land.py', 'tools/gate_images.py']
    assert land.protected_hits(protect + free, patterns) == sorted(protect), land.protected_hits(protect + free, patterns)
    passed('the protected list covers storage authority, thermal shutdown, power, boot recovery and gate selection')


def union_merge(root):
    """Independent evidence additions merge with their status prose in both Git merge paths."""
    root.mkdir()
    repo = root / 'repo'
    git(root, 'init', '-q', '-b', 'main', str(repo))
    for name in ('tools/evidence.py', 'docs/evidence/schema.json', '.gitattributes'):
        Path(repo, name).parent.mkdir(parents=True, exist_ok=True)
        Path(repo, name).write_text((ROOT / name).read_text())

    record = {"id": "base", "subsystem": "gpu", "hypothesis": "h", "outcome": "returned", "verdict": "passed",
              "measurements": [], "conditions": {}, "evidence": [], "narrative": "n"}
    log = repo / 'docs/evidence/gpu.jsonl'
    log.write_text(json.dumps(record) + '\n')
    name = 'docs/status/gpu.md'
    status = repo / name
    status.parent.mkdir()
    status.write_text('# GPU\n\nThe GPU initializes.\n\n## Evidence\n\nSee the GPU log.\n\nThe GPU shuts down.\n')
    git(repo, 'add', '-A')
    git(repo, 'commit', '-qm', 'base')
    for branch, date, before, after in (
        ('one', '2026-12-11', 'The GPU initializes.', 'The GPU initializes on demand.'),
        ('two', '2026-12-10', 'The GPU shuts down.', 'The GPU shuts down after use.'),
    ):
        git(repo, 'checkout', '-qb', branch, 'main')
        with open(log, 'a') as stream:
            stream.write(json.dumps({**record, 'id': branch, 'date': date}) + '\n')
        (log.with_name('rtc.jsonl')).write_text(json.dumps({**record, 'subsystem': 'rtc', 'id': 'rtc-' + branch}) + '\n')
        status.write_text(status.read_text().replace(before, after))
        git(repo, 'add', 'docs')
        git(repo, 'commit', '-qm', branch)
        git(repo, 'checkout', '-q', 'main')

    expected = git(repo / 'docs', 'merge-tree', '--write-tree', 'one', 'two')
    worktree = root / 'linked worktree'
    git(repo, 'worktree', 'add', '-q', '--detach', str(worktree), 'one')
    git(worktree / 'docs', 'merge', '-q', '--no-edit', 'two')
    assert git(worktree, 'rev-parse', 'HEAD^{tree}') == expected
    assert [json.loads(l)['id'] for l in (worktree / log.relative_to(repo)).read_text().splitlines()] == ['base', 'one', 'two']
    merged = (worktree / name).read_text()
    assert 'The GPU initializes on demand.' in merged and 'The GPU shuts down after use.' in merged
    rtc = worktree / 'docs/evidence/rtc.jsonl'
    assert {json.loads(line)['id'] for line in rtc.read_text().splitlines()} == {'rtc-one', 'rtc-two'}
    done = subprocess.run([sys.executable, '-B', str(worktree / 'tools/evidence.py'), 'validate'],
                          capture_output=True, text=True, env=ENV)
    assert done.returncode == 0, done.stdout + done.stderr
    passed('Git merge-tree and a linked worktree merge produce the same valid evidence logs')

    git(repo, 'checkout', '-qb', 'prose', 'two')
    status.write_text(status.read_text().replace('The GPU initializes.', 'The GPU initializes at boot.'))
    git(repo, 'commit', '-qam', 'edit the same paragraph')
    git(worktree, 'checkout', '-q', '--detach', 'one')
    for cwd, command in ((repo, ('merge-tree', '--write-tree', 'one', 'prose')),
                         (worktree, ('merge', '--no-edit', 'prose'))):
        done = subprocess.run(['git', '-C', str(cwd), *command], capture_output=True, text=True, env=ENV)
        assert done.returncode == 1 and 'CONFLICT' in done.stdout, (command, done.stdout, done.stderr)
    assert git(worktree, 'diff', '--name-only', '--diff-filter=U') == name
    conflicted = (worktree / name).read_text()
    assert ('<<<<<<< HEAD\nThe GPU initializes on demand.\n=======\nThe GPU initializes at boot.\n>>>>>>> prose'
            in conflicted), conflicted
    assert conflicted.count('<<<<<<<') == 1
    assert 'The GPU shuts down after use.' in conflicted
    passed('a real status prose conflict keeps Git markers and independent edits')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--output', type=Path, required=True, help='new scratch directory')
    arguments = parser.parse_args()
    arguments.output.mkdir(parents=True)
    run(arguments.output.resolve())
