#!/usr/bin/env python3
"""Check the session lifetime rule and the named admission refusals without a build.

An OS session carries its lifetime (lifetime_seconds of the board prefix); tools/session.py writes the one
tools/session_lifetime.py derives from the run description's run time and return reserve unless it is given another. The OS
session decoder (apps/os/session.c) refuses a session whose run deadline ends later than the lifetime minus the return reserve.
Cases:
  rule        derive() never returns a lifetime that check() refuses, at every boundary of run_us and return_reserve_us
              (exactly at the decoder's bound, one microsecond over, a reserve of the whole lifetime, a lifetime over the limit);
  limits      host and board use the board prefix's lifetime field. The thermal report has its own byte count.
              A capture must match the admitted session's row allocation;
  table       the refusal terms and sub-terms in include/a733_admission_refusal.h are the ones tools/a733-crumbs.py decodes,
              every detail fits the 12-bit breadcrumb detail, and a breadcrumb word of an EL3 stop names its term;
  sources     the OS consumers take the lifetime from the session (a733_board_session_seconds), none compiles
              A733_BOARD_SUPERVISED_SECONDS or a lifetime figure, and the image build derives no lifetime.
Usage: session-lifetime.py --output DIR
"""
import argparse
import importlib.util
import json
from pathlib import Path
import re
import struct
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['tools/session_lifetime.py', 'include/a733_admission_refusal.h', 'include/a733_board_application.h',
                'tools/a733-crumbs.py', 'apps/os/thermal-report.py', 'apps/os/host.py', 'apps/os/thermal.c', 'apps/os/session.c',
                'apps/board/prepare.py', 'apps/os/thermal-report.h', 'apps/os/cpu-return-thermal.py',
                'apps/board/radio_profile.c', 'apps/board/admission.c', 'apps/os/cpu-return.c', 'platform/qemu-os/board.c',
                'cmake/sunstone-image.cmake']


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def rule(lt):
    cases = 0
    for run_us in (0, 1, 2_000_000, 55_000_000, 59_999_999, 60_000_000, 120_000_000, 300_000_000, 3_000_000_000):
        for reserve_us in (0, 1, 5_000_000, 30_000_000):
            if lt.required_seconds(run_us, reserve_us) > lt.MAX_SECONDS:
                harness.refused(lambda: lt.derive(run_us, reserve_us), 'longest session',
                                lt.LifetimeError)
                cases += 1
                continue
            seconds = lt.derive(run_us, reserve_us)
            lt.check(run_us, reserve_us, seconds)            # the derived lifetime is admitted
            assert seconds >= lt.FLOOR_SECONDS and seconds * 1_000_000 >= run_us + reserve_us + (lt.STARTUP_SECONDS + lt.SETUP_SECONDS) * 1_000_000 - 999_999
            cases += 1
    # The decoder's bound, exactly: lifetime minus reserve admits, one microsecond more is refused with its term.
    lt.check(55_000_000, 5_000_000, 60)
    error = harness.refused(lambda: lt.check(55_000_001, 5_000_000, 60), 'exceeds the 60 s session lifetime', lt.LifetimeError)
    assert 'by 1 us' in error and 'at least 61 s' in error, error
    for call, term in ((lambda: lt.check(1, 60_000_000, 60), 'return_reserve'), (lambda: lt.check(1, 5_000_000, 0), 'lifetime_range'),
                       (lambda: lt.check(1, 5_000_000, lt.MAX_SECONDS + 1), 'lifetime_range'),
                       (lambda: lt.check(61_000_000, 5_000_000, 60), 'run_deadline')):
        try:
            call()
        except lt.LifetimeError as exc:
            assert exc.term == term, (exc.term, term)
        else:
            raise AssertionError(term)
    assert lt.derive(300_000_000, 5_000_000) == 308
    longest = (lt.THERMAL_MAX_ROWS - lt.THERMAL_EXTRA_ROWS) // lt.THERMAL_ROWS_PER_SECOND
    for run_us, reserve_us, seconds in ((3601 * lt.US, 5 * lt.US, 3609),
                                        ((longest - 3) * lt.US, 0, longest)):
        assert lt.derive(run_us, reserve_us) == seconds
        lt.check(run_us, reserve_us, seconds)
    harness.refused(lambda: lt.derive((longest - 2) * lt.US, 0),
                    '32-bit report byte count', lt.LifetimeError)
    harness.refused(lambda: lt.check(1, 0, longest + 1),
                    '32-bit report byte count', lt.LifetimeError)
    return cases + 10


def limits(lt):
    header = (ROOT / 'include/a733_board_application.h').read_text()
    assert '#define A733_BOARD_LIFETIME_MAX_SECONDS UINT32_MAX' in header
    assert re.search(r'uint32_t [^;]*\blifetime_seconds;', header) and lt.MAX_SECONDS == 2**32 - 1
    host = load('lifetime_host', ROOT / 'apps/os/host.py')
    assert host.session_lifetime.MAX_SECONDS == lt.MAX_SECONDS
    report = load('lifetime_thermal', ROOT / 'apps/os/thermal-report.py')
    assert report.ROW_BYTES == lt.THERMAL_ROW_BYTES
    assert report.MAX_BYTES <= 2**32 - 1 < report.MAX_BYTES + report.ROW_BYTES
    capture = load('lifetime_thermal_capture', ROOT / 'apps/os/cpu-return-thermal.py')
    layout = {'readings': {'bytes': 16, 'members': {'rows': 0, 'capacity': 8, 'count': 12}}}
    seconds = 3601
    capacity = lt.thermal_rows(seconds)
    address = 0x48000000
    copied = {'thermal-readings': struct.pack('<QII', address, capacity, 1)}
    assert capture.rows_capture(layout, copied, lifetime_seconds=seconds) == (
        'thermal-rows', address, report.ROW_BYTES)
    harness.refused(lambda: capture.rows_capture(layout, copied, lifetime_seconds=seconds + 1),
                    'capacity differs from the admitted session', ValueError)


def table():
    crumbs = load('lifetime_crumbs', ROOT / 'tools/a733-crumbs.py')
    terms, subs = crumbs.refusal_terms()
    header = (ROOT / 'include/a733_admission_refusal.h').read_text()
    assert len(terms) == len(re.findall(r'A733_REFUSAL_[A-Z_]+ = \d+,', header)) and terms[6] == 'session_decode'
    for number, group in subs.items():
        assert all(0 < sub <= 15 for sub in group), (number, group)
    assert all(0 < number <= 15 for number in terms)
    named = crumbs.refusal_detail(0x168)
    assert named['term'] == 'session_decode' and named['sub'] == 'run_deadline', named
    assert crumbs.refusal_detail(0x1) is None and crumbs.refusal_detail(0x2) is None and crumbs.refusal_detail(0x200) is None
    for number, group in subs.items():
        for sub, name in group.items():
            detail = 0x100 | number << 4 | sub
            assert 0x100 <= detail <= 0x1ff and crumbs.refusal_detail(detail)['sub'] == name
    # An EL3 stop word as the board records it: status 1 in bits 12..15, the detail below.
    word = dict(tag=0x5c0d0001, last=crumbs.EL3_STOP << 16 | 1 << 12 | 0x168, time=0, fault=0, esr=0, elr=0, far=0)
    decoded = crumbs.decode(word, 1)
    assert decoded['last']['admission_refusal']['sub'] == 'run_deadline', decoded['last']
    assert 'session_decode (run_deadline)' in decoded['summary'], decoded['summary']
    legacy = crumbs.decode({**word, 'last': crumbs.EL3_STOP << 16 | 1 << 12 | 1}, 1)
    assert 'unnamed admission refusal' in legacy['last']['admission_refusal']['meaning']
    return len(terms), sum(len(g) for g in subs.values())


def sources():
    """The OS consumers read the session's lifetime; none compiles one."""
    readers = ['apps/os/session.c', 'apps/os/thermal.c', 'apps/board/radio_profile.c', 'apps/board/admission.c']
    for name in readers + ['apps/os/cpu-return.c', 'platform/qemu-os/board.c']:
        text = (ROOT / name).read_text()
        assert ('a733_board_session_seconds' in text) == (name in readers), name
        assert not re.search(r'(?<![\w.])(?:lifetime|session)[\w_]*\s*=\s*60\b', text), f'{name} compiles a lifetime figure'
    for name in ('apps/os/session.c', 'apps/os/thermal.c', 'apps/os/cpu-return.c', 'platform/qemu-os/board.c'):
        assert 'A733_BOARD_SUPERVISED_SECONDS' not in (ROOT / name).read_text(), f'{name} compiles the lifetime'
    assert 'session_lifetime' not in (ROOT / 'cmake/sunstone-image.cmake').read_text(), 'the image build derives a lifetime'


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    lt = load('lifetime_rule', ROOT / 'tools/session_lifetime.py')
    cases = rule(lt)
    limits(lt)
    terms, subs = table()
    sources()
    (args.output / 'result.json').write_text(json.dumps({'status': 'PASS', 'rule_cases': cases, 'terms': terms, 'sub_terms': subs}, indent=2) + '\n')
    print(f'PASS session lifetime: {cases} rule cases; {terms} refusal terms with {subs} sub-terms agree with the decoder table')


if __name__ == '__main__':
    main()
