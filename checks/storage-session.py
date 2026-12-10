#!/usr/bin/env python3
"""Check the SD owner's bounds against the platform's recovery state machine, and the storage-write session built from them.

The platform steps down a mode at most three times per session, never steps back up, ends at the lowest mode, and identifies again at
the same mode only after the first error since the last completed read (a733_mmc_platform_recover). A session's recovery time is one
walk of the ladder, not one per piece (apps/os/sd_hw.h). Cases:
  terms      the header's macros equal the sums of their deadlines written out here; the table of request_bound_us has every kind;
  machine    a model of the recover policy walks the ladder: it makes the 8 calls of A733_MMC_RECOVERIES (7 restarts and a refusal), a
             completed read resets the count, and no sequence of errors costs a session more than one ladder plus a progress path
             for each error that a completed read follows (the model is run over all error patterns of up to 12 pieces);
  bounds     each kind's bound covers the model's worst path for its units and is the unit's progress path, and a loader read served
             ahead is covered by the larger of the two walks;
  session    the storage-write run deadline is own work + one ladder walk + the progress window, the lifetime derived from it admits
             it, tools/session.py refuses a shorter run_us and leaves other applications' run_us alone, and the open's bound fits the own work;
  sources    the application defines the progress window it declares to supervision, and the guard of the long modes stops one ladder walk and the window before the session's end, and the owner waits up to the request's bound.
Usage: storage-session.py --output DIR
"""
import argparse
import itertools
import importlib.util
import json
from pathlib import Path
import re
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['tools/storage_session.py', 'tools/session.py', 'tools/session_lifetime.py', 'apps/os/sd_hw.h', 'apps/os/sd_owner.c',
                'apps/storage-write-test/main.c', 'include/a733_mmc_platform.h', 'drivers/storage/a733_mmc_platform.c']
US = 1_000_000
RESERVE = 5 * US
MODES = 4                    # SDR104, SDR50, SDR25, SDR12 at 1.8 V


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def terms(c):
    """The header's derivation written out term by term, independent of the evaluator."""
    pause, step, read, write = 1032, 1000, 500_000, 2_000_000
    recover, identify, pmic, gic, tries = 3_000_000, 5_000_000, 10_000, 100, 8
    recovery = gic * pause + recover + pause + gic * pause
    refused = gic * pause
    read_worst = tries * (read + pause) + (tries - 1) * recovery + refused
    write_worst = tries * (write + pause) + (tries - 1) * recovery + refused
    close_worst = 250_000 + 10_000 + 7 * pause
    opened = (pmic + 1) * pause + gic * pause + 2 * (identify + pause) + read_worst + close_worst + gic * pause
    assert (c['OS_SD_READ_WORST_US'], c['OS_SD_WRITE_WORST_US'], c['OS_SD_OPEN_BOUND_US']) == (read_worst, write_worst, opened), c
    progress_read, progress_write = 2 * (read + pause) + recovery, 2 * (write + pause) + recovery
    assert (c['OS_SD_PROGRESS_READ_US'], c['OS_SD_PROGRESS_WRITE_US'], c['OS_SD_SESSION_LADDER_US']) == (progress_read, progress_write, write_worst)
    sector = -(-progress_write // 256)
    expected = {'K_READ': (step + read_worst, 0, 0), 'K_ASYNC_READ': (step + read_worst, 0, 0), 'K_WRITE': (step + write_worst, 0, 0),
                'K_CLASSIFIED_WRITE': (step + write_worst, 0, 0), 'K_ENABLE': (step, progress_read, read_worst - progress_read),
                'K_UNIT': (step + read + pause, 0, 0), 'K_REGION': (step, 0, 0), 'K_TRANSACTION': (step, 0, 0),
                # A drained region release checks its identity and clears its registration without a card command.
                'K_RELEASE_REGION': (step, 0, 0),
                'K_CLOSE': (step + gic * pause + close_worst, 0, 0), 'K_WRITE_RANGE': (step + write_worst + progress_write, sector, 0)}
    assert table(c) == expected, (table(c), expected)
    assert c['OS_SD_BOUND_LOADER_US'] == step + progress_read
    kinds = re.search(r'enum kind \{([^}]*)\}', (ROOT / 'apps/os/sd_owner.c').read_text()).group(1).replace(' ', '').split(',')
    assert set(kinds) == set(expected), (kinds, sorted(expected))
    return len(expected) + 3


def table(c):
    """request_bound_us of apps/os/sd_owner.c: {kind: (fixed_us, per_unit_us, first_unit_us)}."""
    owner = (ROOT / 'apps/os/sd_owner.c').read_text()
    start = owner.index('static uint64_t request_bound_us')
    body = owner[start:owner.index('uint64_t us =', start)]
    rows = re.findall(r'\[(K_\w+)\]\s*=\s*\{(\w+),\s*(\w+),\s*(\w+)\}', body)
    assert rows, 'request_bound_us has no bound table'
    return {kind: tuple(c[t] if t in c else int(t) for t in terms_) for kind, *terms_ in rows}


class Platform:
    """The recovery policy of a733_mmc_platform_recover and the reset of a completed read, as the platform has them."""
    def __init__(self):
        self.mode, self.errors = MODES - 1, 0
        self.restarts = 0

    def recover(self):
        """True when a restart began; False when the call is refused (an error at the lowest mode, again)."""
        self.errors += 1
        if self.errors >= 2:
            if self.mode == 0:
                return False
            self.mode -= 1
            self.errors = 0
        self.restarts += 1
        return True

    def completed(self):
        self.errors = 0


def machine(c):
    """Walk the ladder, then every error pattern of a run of pieces, and cost them with the header's terms."""
    p = Platform()
    calls = 0
    while True:
        calls += 1
        if not p.recover():
            break
    assert (calls, p.restarts) == (8, 7) and calls == c['OS_SD_RECOVERIES'], (calls, p.restarts)
    attempt_w = c['OS_SD_WRITE_US'] + c['OS_SD_PAUSE_US']
    recovery = c['OS_SD_RECOVERY_US']
    cases = 0
    # A piece fails some times (0 to 3 here: a piece with eight failures is the ladder itself) and then completes, unless the ladder ends it.
    for pieces in range(1, 13):
        for pattern in itertools.product((0, 1, 2, 3), repeat=min(pieces, 4)):
            pattern = (pattern + (0,) * pieces)[:pieces]
            p, spent, failed = Platform(), 0, False
            for errors in pattern:
                for _ in range(errors):
                    spent += attempt_w
                    if not p.recover():
                        failed = True
                        break
                    spent += recovery
                if failed:
                    spent += c['OS_SD_REFUSED_US']
                    break
                spent += attempt_w
                p.completed()
            # The session's ladder, and a progress path per piece beyond its walk, cover the pattern.
            assert spent <= c['OS_SD_WRITE_WORST_US'] + (pieces - 1) * c['OS_SD_PROGRESS_WRITE_US'] + attempt_w, (pattern, spent)
            cases += 1
    # The walks together are one: at most three step-downs, so no pattern has more than the ladder's recovery calls plus the pieces that
    # complete after exactly one error at a mode.
    return cases + 1


def bounds(c):
    t = table(c)
    # One ladder walk plus the other units' progress paths bounds a request of n units, and a ladder walk exceeds a progress path.
    assert c['OS_SD_READ_WORST_US'] > c['OS_SD_PROGRESS_READ_US'] and c['OS_SD_WRITE_WORST_US'] > c['OS_SD_PROGRESS_WRITE_US']
    for n in range(1, 40):
        enable = t['K_ENABLE'][0] + n * t['K_ENABLE'][1] + t['K_ENABLE'][2]
        assert enable == c['OS_SD_STEP_US'] + c['OS_SD_READ_WORST_US'] + (n - 1) * c['OS_SD_PROGRESS_READ_US']
    assert t['K_ENABLE'][0] == c['OS_SD_STEP_US']                       # a scratch blob lists none: the step only
    for sectors in (1, 256, 257, 16384):
        pieces_after_first = -(-sectors // 256)                         # a run that starts inside a piece has at most this many more
        run = t['K_WRITE_RANGE'][0] + sectors * t['K_WRITE_RANGE'][1]
        assert run >= c['OS_SD_STEP_US'] + c['OS_SD_WRITE_WORST_US'] + pieces_after_first * c['OS_SD_PROGRESS_WRITE_US'], sectors
    # A loader read served ahead: the walk is spent by it or by this request. Either way the total is covered by this request's own
    # walk and the loader's progress path.
    for own_walk, own_progress in ((c['OS_SD_WRITE_WORST_US'], c['OS_SD_PROGRESS_WRITE_US']), (c['OS_SD_READ_WORST_US'], c['OS_SD_PROGRESS_READ_US'])):
        covered = c['OS_SD_STEP_US'] + own_walk + c['OS_SD_BOUND_LOADER_US']
        assert covered >= c['OS_SD_STEP_US'] + c['OS_SD_READ_WORST_US'] + own_progress, (own_walk, own_progress)
    return 6


def session(c, ss, lt):
    need, detail = ss.required_run_us('storage-write', RESERVE, lt)
    assert detail['ladder_us'] == c['OS_SD_WRITE_WORST_US'] and detail['progress_window_us'] == 2_000_000
    assert detail['own_work_us'] == (lt.FLOOR_SECONDS - lt.STARTUP_SECONDS - lt.SETUP_SECONDS) * US - RESERVE
    assert need == detail['own_work_us'] + c['OS_SD_WRITE_WORST_US'] + detail['progress_window_us']
    assert need >= c['OS_SD_OPEN_BOUND_US'] + detail['progress_window_us']          # the open fits the own work
    seconds = lt.derive(need, RESERVE)
    lt.check(need, RESERVE, seconds)
    assert seconds * US >= (lt.STARTUP_SECONDS + lt.SETUP_SECONDS) * US + need + RESERVE and seconds < 2 * lt.FLOOR_SECONDS
    tool = load('session_check_tool', ROOT / 'tools/session.py')
    plan = {'application': 'storage-write'}
    assert tool.storage_run_us(plan, None, None) == need and tool.storage_run_us(plan, need, None) == need
    error = harness.refused(lambda: tool.storage_run_us(plan, need - 1, None), 'shorter than', tool.SessionError)
    assert 'SD ladder' in error, error
    assert tool.storage_run_us({'application': 'hello-compute'}, None, None) is None
    # A changed deadline in the header changes the run deadline: the builder reads the owner's constants.
    text = (ROOT / 'apps/os/sd_hw.h').read_text()
    changed = text.replace('#define OS_SD_WRITE_US UINT64_C(2000000)', '#define OS_SD_WRITE_US UINT64_C(2100000)')
    assert changed != text and ss.constants(changed)['OS_SD_SESSION_LADDER_US'] - c['OS_SD_SESSION_LADDER_US'] == 8 * 100_000
    return 8


def sources():
    app = (ROOT / 'apps/storage-write-test/main.c').read_text()
    assert 'ss_progress_window(PROGRESS_WINDOW_US);' in app
    assert '#define CLOSE_RESERVE_US (OS_SD_SESSION_LADDER_US + PROGRESS_WINDOW_US)' in app, 'the guard is not derived from the ladder walk and the window'
    owner = (ROOT / 'apps/os/sd_owner.c').read_text()
    assert 'main_wait(bound_from_now(request_bound_us(r)), main_request_done);' in owner
    mmc = (ROOT / 'drivers/storage/a733_mmc_platform.c').read_text()
    assert 'if(p->recover_errors>=2){' in mmc and 'if(taken)p->recover_errors=0;' in mmc and 'if(!timing)return A733_MMC_INVALID;' in mmc, \
        'the recovery policy that the model and the bounds rest on has changed'
    return 4


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    ss = load('storage_session_check', ROOT / 'tools/storage_session.py')
    lt = load('storage_session_lifetime', ROOT / 'tools/session_lifetime.py')
    c = ss.constants()
    cases = terms(c) + machine(c) + bounds(c) + session(c, ss, lt) + sources()
    (args.output / 'result.json').write_text(json.dumps({'status': 'PASS', 'cases': cases}, indent=2) + '\n')
    print(f'PASS storage session: {cases} cases; the bounds follow the recovery state machine and the session holds its own work, one ladder walk and the progress window')


if __name__ == '__main__':
    main()
