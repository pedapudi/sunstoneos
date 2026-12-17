#!/usr/bin/env python3
"""The host's gate slots, the landing priority and the timing lock (tools/gate_slots.py, tools/gate-slots.json).

Every case runs real processes on a temporary home directory, so the file locks and the tickets are the ones a gate uses:
  derivation   the slot count and the jobs per slot follow from the measured numbers of tools/gate-slots.json: the stated host gives
               three slots, a host with less memory or fewer cores gives fewer, and a different measurement gives a different count;
  image-builds the images a gate builds at once and the -j of each follow from the same JSON: the measured count, never more
               builds than fit in the gate's measured peak, the slot's build cores divided across them, one at a time without an entry;
  two-gates    three worker gates start: two run at once in slots 1 and 2, never in slot 0, and the third waits until one ends;
  timing-lock  two gates enter the timing lock: the second waits until the first leaves, and a gate that holds a slot is not
               blocked by it; the soak and the SERIAL_CHECKS of the index are timing steps, the scheduler perturbation sweep is not;
  timing-landing-first  a worker holds the timing lock, another worker waits, then a landing waits: the landing enters when the
               holder leaves, the worker after the landing, and no ticket stays;
  landing-jump slots held by a landing and two workers; an older worker and a newer landing wait: the slot a worker frees goes to
               the landing, then the next free slot to the worker, and a landing takes slot 0 when it frees;
  perturb-limit the kill limit of the perturbation sweep is a multiple of its slowest measured point in the same JSON;
  footprint-run the tick-footprint check runs QEMU on one thread with a fixed icount, so host load cannot change how many busy
               ticks it traces, and kills it at a multiple of its slowest measured run in the same JSON;
  board-hold   a gate holds its step while a runner is in its FEL work, a dead runner holds nothing, and gates keep off the reserved CPUs;
  stale-ticket a waiting gate that is killed leaves no ticket behind that holds the queue;
  board-cache  every check that loads tools/board.py points the runner's CACHE at a directory of its own, so that no check takes
               CACHE/board-fel.lock, which holds every running gate, or writes run evidence or scratch into the real cache.
Usage: gate-slots.py --output DIR
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import gate_slots

CONFIG = gate_slots.load_config()
WAIT = 60        # seconds a positive wait allows: a gate under load starts processes slowly, and an event that comes returns at once

HOLDER = '''
import sys
sys.path.insert(0, %r)
import gate_slots
config = gate_slots.load_config()
queue = gate_slots.SlotQueue(%r, config, slots=%d, poll=0.05)
slot = queue.acquire(%r, %r, announce=None)
print("SLOT %%d" %% slot.index, flush=True)
sys.stdin.readline()
slot.close()
print("DONE", flush=True)
'''
TIMER = '''
import sys
sys.path.insert(0, %r)
import gate_slots
with gate_slots.timing_lock(%r, %r, announce=lambda message: print("WAIT", flush=True), priority=%r, poll=0.05):
    print("IN", flush=True)
    sys.stdin.readline()
print("OUT", flush=True)
'''


class Process:
    def __init__(self, source):
        self.process = subprocess.Popen([sys.executable, '-B', '-c', source], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def line(self, timeout):
        """The next output line, or None when none arrives within timeout seconds."""
        ready, _, _ = select.select([self.process.stdout], [], [], timeout)
        return self.process.stdout.readline().strip() if ready else None

    def release(self):
        self.process.stdin.write('\n')
        self.process.stdin.flush()

    def end(self):
        self.process.kill()
        self.process.wait()


def wait_ticket(home, label):
    """Block until the gate with this label has queued (its ticket exists), so that a negative check starts from a waiter."""
    deadline = time.monotonic() + WAIT
    while time.monotonic() < deadline:
        for path in (home / 'gate-queue').glob('*.ticket'):
            if label in path.read_text():
                return
        time.sleep(0.05)
    raise AssertionError('%s never queued' % label)


def holder(home, slots, priority, label):
    return Process(HOLDER % (str(ROOT / 'tools'), str(home), slots, priority, label))


def timer(home, label, priority=gate_slots.WORKER):
    return Process(TIMER % (str(ROOT / 'tools'), str(home), label, priority))


def wait_timing_ticket(home, label):
    """Block until the gate with this label waits for the timing lock (its ticket exists)."""
    deadline = time.monotonic() + WAIT
    while time.monotonic() < deadline:
        for path in (home / 'gate-timing-queue').glob('*.ticket'):
            if label in path.read_text():
                return
        time.sleep(0.05)
    raise AssertionError('%s never waited for the timing lock' % label)


def case_derivation():
    n = gate_slots.slot_count(CONFIG, 24, 122)
    assert n == 3, 'the measured host should give three slots, not %d' % n
    assert gate_slots.slot_count(CONFIG, 24, 40) < n, 'less memory must give fewer slots'
    assert gate_slots.slot_count(CONFIG, 12, 122) < n, 'fewer cores must give fewer slots'
    assert gate_slots.slot_count(CONFIG, 8, 8) == 1, 'a small host keeps one slot'
    heavier = json.loads(json.dumps(CONFIG))
    heavier['gate']['mean_cores'] = CONFIG['gate']['mean_cores'] * 2
    assert gate_slots.slot_count(heavier, 24, 122) < n, 'a heavier measured gate must give fewer slots'
    jobs = gate_slots.jobs_per_slot(CONFIG, n, 24)
    assert 2 <= jobs <= 24 and jobs * n <= 24, 'the jobs per slot oversubscribe the cores: %d x %d' % (jobs, n)
    assert gate_slots.reserved_slots(CONFIG, n) == 1 and gate_slots.reserved_slots(CONFIG, 1) == 0


def case_image_builds():
    measured = CONFIG['image_builds']
    count, jobs, peak = gate_slots.image_builds(CONFIG, 7)
    assert count == measured['concurrency'] and peak == measured['peak_rss_gb'], (count, peak)
    assert count * peak <= CONFIG['gate']['peak_rss_gb'], 'the builds at once exceed the measured gate peak'
    assert jobs * count >= 7 and (jobs - 1) * count < 7, 'the -j of each build should divide the slot\'s 7 build cores: %d' % jobs
    heavier = json.loads(json.dumps(CONFIG))
    heavier['image_builds']['peak_rss_gb'] = CONFIG['gate']['peak_rss_gb'] / 2
    assert gate_slots.image_builds(heavier, 7)[0] == min(2, measured['concurrency']), 'a heavier build must lower the count'
    del heavier['image_builds']
    assert gate_slots.image_builds(heavier, 7) == (1, 7, 0.0), 'no entry builds one at a time with all the slot\'s cores'


def case_two_gates(home):
    first = second = third = None
    try:
        first = holder(home, 3, gate_slots.WORKER, 'worker-0')           # one at a time: which gate waits is not a race
        assert first.line(WAIT) == 'SLOT 1'
        second = holder(home, 3, gate_slots.WORKER, 'worker-1')
        assert second.line(WAIT) == 'SLOT 2', 'two workers should run at once in slots 1 and 2, never in 0'
        third = holder(home, 3, gate_slots.WORKER, 'worker-2')
        wait_ticket(home, 'worker-2')
        assert third.line(1.0) is None, 'a third worker must wait while both worker slots are held'
        first.release()
        assert first.line(WAIT) == 'DONE'
        assert third.line(WAIT) in ('SLOT 1', 'SLOT 2'), 'the waiting worker did not take the slot that was freed'
        for process in (second, third):
            process.release()
    finally:
        for process in (first, second, third):
            if process:
                process.end()


def case_timing_landing_first(home):
    """A landing that starts waiting after a worker takes the timing lock first when the step that holds it ends."""
    holding = worker = landing = None
    try:
        holding = timer(home, 'holding')
        assert holding.line(WAIT) == 'IN'
        worker = timer(home, 'waiting-worker')
        wait_timing_ticket(home, 'waiting-worker')
        landing = timer(home, 'landing', gate_slots.LANDING)
        wait_timing_ticket(home, 'landing')
        assert worker.line(WAIT) == 'WAIT' and landing.line(WAIT) == 'WAIT'
        holding.release()
        assert holding.line(WAIT) == 'OUT'
        assert landing.line(WAIT) == 'IN', 'the landing did not take the timing lock first'
        assert worker.line(1.0) is None, 'the worker entered while the landing held the timing lock'
        landing.release()
        assert landing.line(WAIT) == 'OUT'
        assert worker.line(WAIT) == 'IN', 'the worker did not enter after the landing left'
        worker.release()
        assert worker.line(WAIT) == 'OUT'
        assert not list((home / 'gate-timing-queue').glob('*.ticket')), 'a ticket stayed after its gate took the lock'
    finally:
        for process in (holding, worker, landing):
            if process:
                process.end()


def case_timing_lock(home):
    one = timer(home, 'one')
    two = worker = None
    try:
        assert one.line(WAIT) == 'IN'
        two = timer(home, 'two')                 # started after the first holds the lock, so which gate wins is not a race
        worker = holder(home, 3, gate_slots.WORKER, 'beside the timing lock')
        assert worker.line(WAIT) is not None, 'a gate in a slot was blocked by the timing lock'
        assert two.line(WAIT) == 'WAIT', 'the second gate did not wait for the timing lock'
        assert two.line(1.0) is None, 'two gates ran a wall-time step at once'
        one.release()
        assert one.line(WAIT) == 'OUT'
        assert two.line(WAIT) == 'IN', 'the second gate did not enter after the first left'
        two.release()
    finally:
        for process in (one, two, worker):
            if process:
                process.end()
    serial = set(('cpu-pmu-smp.py', 'pcie-qemu.py'))
    for name, script in (('check-soak8', None),
                         ('indexed-smp-ticket-lock', 'smp-ticket-lock.py'), ('indexed-pcie-qemu', 'pcie-qemu.py')):
        assert gate_slots.is_timing_step(CONFIG, name, script, serial), name + ' is a wall-time step'
    assert not gate_slots.is_timing_step(CONFIG, 'indexed-memory-layout', 'memory-layout.py', serial)
    # The yield models' wake bound is a critical path in instructions (tools/qemu-critical-path.c), the same in every run whatever the
    # host load, so the sweep and the linked models run beside other work: they hold no timing lock.
    assert not gate_slots.is_timing_step(CONFIG, 'image-scheduler-control-linked', 'scheduler-control-linked.py', serial)
    for script in CONFIG['timing_checks']:
        assert (ROOT / 'checks' / script).is_file(), script + ' is listed as a timing check but is not in checks/'
    spec = importlib.util.spec_from_file_location('check_index', ROOT / 'checks/check-index.py')
    index = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(index)
    assert set(index.SERIAL_CHECKS) <= gate_slots.timing_scripts(CONFIG, index.SERIAL_CHECKS)


def case_landing_jump(home):
    landing = worker_one = worker_two = None
    waiting = []
    try:
        landing = holder(home, 3, gate_slots.LANDING, 'landing-1')
        assert landing.line(WAIT) == 'SLOT 0', 'a landing should take the slot that only landings use'
        worker_one = holder(home, 3, gate_slots.WORKER, 'worker-1')      # one at a time: which worker gets which slot is not a race
        assert worker_one.line(WAIT) == 'SLOT 1'
        worker_two = holder(home, 3, gate_slots.WORKER, 'worker-2')
        assert worker_two.line(WAIT) == 'SLOT 2'
        older_worker = holder(home, 3, gate_slots.WORKER, 'worker-3')
        waiting.append(older_worker)
        wait_ticket(home, 'worker-3')
        assert older_worker.line(1.0) is None
        time.sleep(0.2)
        newer_landing = holder(home, 3, gate_slots.LANDING, 'landing-2')
        waiting.append(newer_landing)
        wait_ticket(home, 'landing-2')
        assert newer_landing.line(1.0) is None, 'every slot is held; the landing must wait'
        worker_one.release()
        assert worker_one.line(WAIT) == 'DONE'
        assert newer_landing.line(WAIT) == 'SLOT 1', 'the landing did not go ahead of the worker that waited longer'
        assert older_worker.line(1.0) is None, 'the older worker took a slot before the landing'
        worker_two.release()
        assert worker_two.line(WAIT) == 'DONE'
        assert older_worker.line(WAIT) == 'SLOT 2', 'the worker did not take the next free worker slot'
        landing.release()
        assert landing.line(WAIT) == 'DONE'
        for process in (newer_landing, older_worker):
            process.release()
    finally:
        for process in (landing, worker_one, worker_two, *waiting):
            if process:
                process.end()


def case_stale_ticket(home):
    blocker = holder(home, 2, gate_slots.WORKER, 'blocker')
    dead = nxt = None
    try:
        assert blocker.line(WAIT) == 'SLOT 1'
        dead = holder(home, 2, gate_slots.WORKER, 'killed while waiting')
        wait_ticket(home, 'killed while waiting')
        assert dead.line(1.0) is None
        time.sleep(0.2)
        nxt = holder(home, 2, gate_slots.WORKER, 'next')
        wait_ticket(home, 'next')
        assert nxt.line(1.0) is None
        dead.end()
        blocker.release()
        assert blocker.line(WAIT) == 'DONE'
        assert nxt.line(WAIT) == 'SLOT 1', 'a killed gate left a ticket that held the queue'
        assert not [p for p in (home / 'gate-queue').glob('*.ticket') if 'killed' in p.read_text()], 'the stale ticket stayed'
        nxt.release()
    finally:
        for process in (blocker, dead, nxt):
            if process:
                process.end()


def case_perturb_limit():
    """The kill limit of the perturbation sweep is a multiple of its slowest measured point, from the same JSON, not a literal."""
    measured = CONFIG['perturb']
    assert measured['slowest_point_seconds'] > 0 and measured['kill_multiplier'] >= 4, measured
    text = (ROOT / 'checks/scheduler-control-linked.py').read_text()
    assert 'timeout=QEMU_KILL_SECONDS' in text and 'timeout=120' not in text, 'the sweep kills a QEMU run on a literal limit'
    assert "['perturb']" in text and 'gate-slots.json' in text


def case_footprint_run():
    """The tick-footprint check runs QEMU on one thread with a fixed icount and a kill limit from the same JSON, not a literal.
    Under multi-threaded TCG a landing gate kept 195 busy ticks, below the check's minimum of 200, when other gates loaded the host."""
    measured = CONFIG['tick_footprint']
    assert measured['slowest_run_seconds'] > 0 and measured['kill_multiplier'] >= 4, measured
    text = (ROOT / 'checks/tick-footprint-budget.py').read_text()
    assert "'tcg,thread=single', '-icount', 'shift=0,sleep=off'" in text and 'thread=multi' not in text, \
        'the footprint model runs with guest time taken from the host'
    assert '> QEMU_KILL_SECONDS' in text and 'timeout=600' not in text and 'process.kill()' in text, 'the footprint run is killed on a literal limit'
    assert "['tick_footprint']" in text and 'gate-slots.json' in text


def case_board_hold(home):
    """A gate holds its next step while any runner is in its FEL work, a dead runner holds nothing, two runners that hold together
    write nothing into the shared lock file, and a gate stays off the CPUs that config reserves."""
    assert gate_slots.wait_for_board(home, announce=None) == 0.0
    code = ("import sys,time; sys.path.insert(0,%r); import gate_slots; h=gate_slots.BoardFel(%r); h.acquire(); "
            "print('HELD', flush=True); sys.stdin.readline(); h.release(); print('FREE', flush=True); time.sleep(30)")
    runner = Process(code % (str(ROOT / 'tools'), str(home)))
    try:
        assert runner.line(WAIT) == 'HELD'
        # The waiter reports STARTED before it waits, so the hold below is measured from the wait's start and not from
        # the interpreter's start, which takes over half a second on a host loaded by other gates.
        waiter = Process("import sys,time; sys.path.insert(0,%r); import gate_slots; t=time.time(); print('STARTED', flush=True); "
                         "gate_slots.wait_for_board(%r, announce=None); print('WAITED %%.2f' %% (time.time()-t), flush=True)"
                         % (str(ROOT / 'tools'), str(home)))
        assert waiter.line(WAIT) == 'STARTED'
        assert waiter.line(1.0) is None, 'a step started beside a runner in its FEL work'
        runner.release()
        assert runner.line(WAIT) == 'FREE'
        line = waiter.line(WAIT)
        assert line and line.startswith('WAITED') and float(line.split()[1]) >= 0.9, line     # held until the runner released it
        waiter.end()
    finally:
        runner.end()
    crashed = Process(code % (str(ROOT / 'tools'), str(home)))
    try:
        assert crashed.line(WAIT) == 'HELD'
        crashed.end()                                                                     # killed: the kernel frees its lock
        assert gate_slots.wait_for_board(home, announce=None) < 5.0, 'a dead runner held a gate'
    finally:
        crashed.end()
    # Two runners hold the shared lock together; the gate waits for both, and the lock file stays empty (a holder that wrote into it
    # would truncate the other's record).
    first, second = Process(code % (str(ROOT / 'tools'), str(home))), Process(code % (str(ROOT / 'tools'), str(home)))
    try:
        assert first.line(WAIT) == 'HELD' and second.line(WAIT) == 'HELD'
        waiter = Process("import sys,time; sys.path.insert(0,%r); import gate_slots; print('STARTED', flush=True); "
                         "gate_slots.wait_for_board(%r, announce=None); print('WAITED', flush=True)" % (str(ROOT / 'tools'), str(home)))
        assert waiter.line(WAIT) == 'STARTED'
        first.release()
        assert first.line(WAIT) == 'FREE'
        assert waiter.line(1.0) is None, 'a step started while one runner still held the lock'
        second.release()
        assert waiter.line(WAIT) == 'WAITED'
        assert (home / gate_slots.BOARD_FEL_LOCK).stat().st_size == 0, 'a runner wrote into the shared lock file'
        waiter.end()
    finally:
        first.end()
        second.end()
    keep = Process("import sys,os; sys.path.insert(0,%r); import gate_slots; "
                   "print(sorted(gate_slots.reserve_cpus({'reserved_cpus': [%d]})) == sorted(os.sched_getaffinity(0)), %d in os.sched_getaffinity(0), flush=True)"
                   % (str(ROOT / 'tools'), min(os.sched_getaffinity(0)), min(os.sched_getaffinity(0))))
    assert keep.line(WAIT) == 'True False', 'reserve_cpus left the reserved CPU in the gate'
    keep.end()
    assert gate_slots.load_config()['reserved_cpus'], 'no CPU is reserved for the USB interrupt'


# A check loads the board runner by name (import board, import board as NAME) or from its path (NAME = load(..., 'tools/board.py')).
BOARD_IMPORT = re.compile(r"^\s*import board(?: as (\w+))?\s*(?:#.*)?$|^\s*(\w+)\s*=\s*\w+\([^\n]*tools/board\.py'\)", re.M)


def board_cache_offenders(checks):
    """{check: module name} for each check that loads tools/board.py and never assigns that module's CACHE.

    tools/board.py resolves CACHE when it runs: run_image takes CACHE/board-fel.lock (gate_slots.BoardFel) and writes its default evidence
    under CACHE, and the queue and the pre-flight put trash and scratch there. One assignment after the check makes its output directory
    keeps all of them in that directory."""
    offenders = {}
    for path in checks:
        text = path.read_text()
        for match in BOARD_IMPORT.finditer(text):
            name = match.group(1) or match.group(2) or 'board'
            if not re.search(r'\b%s\.CACHE\s*=(?!=)' % re.escape(name), text):
                offenders[path.name] = name
    return offenders


def case_board_cache(home):
    """No check takes the real board lock: every check that loads the runner redirects its CACHE. The rule finds a check that does not."""
    bare = home / 'bare.py'
    bare.write_text("import board\nboard.run_image(args)\n")
    loaded = home / 'loaded.py'
    loaded.write_text("runner = load('x', ROOT / 'tools/board.py')\nrunner.CACHE = out / 'board-cache'\n")
    patched = home / 'patched.py'
    patched.write_text("import board as b\nwith patch.object(b, 'CACHE', root):\n    pass\n")
    assert board_cache_offenders([bare, loaded, patched]) == {'bare.py': 'board', 'patched.py': 'b'}, board_cache_offenders([bare, loaded, patched])
    offenders = board_cache_offenders(sorted((ROOT / 'checks').glob('*.py')))
    assert not offenders, 'checks that load tools/board.py and leave its CACHE at the real cache, where run_image takes ' \
        'board-fel.lock and holds every gate: %s' % ', '.join(sorted(offenders))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    case_derivation()
    print('PASS derivation')
    case_image_builds()
    print('PASS image-builds')
    case_perturb_limit()
    print('PASS perturb-limit')
    case_footprint_run()
    print('PASS footprint-run')
    for name, case in (('two-gates', case_two_gates), ('timing-lock', case_timing_lock), ('timing-landing-first', case_timing_landing_first),
                       ('landing-jump', case_landing_jump), ('stale-ticket', case_stale_ticket), ('board-hold', case_board_hold),
                       ('board-cache', case_board_cache)):
        home = args.output / name
        home.mkdir()
        case(home)
        print('PASS ' + name)


if __name__ == '__main__':
    main()
