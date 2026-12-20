#!/usr/bin/env python3
"""Host side of the returning memory qualification image.

prepare   choose the next run's contract from the session run log, run the
          image's own admission (apps/memtest/plan.c, compiled for the host)
          and write the upload bundle: image, contract and a zero record page.
verify    check a returned result record (magic, checksum, sequence and
          contract digest) and print its decoded fields as JSON, with the
          blocks to exclude after an abort.
verdict   decode a returned record against the contract that started it and
          give a pass, fail or incomplete verdict with a result for every
          physical range the run was meant to test.

execute() performs one run through the transaction and wait_return callbacks
of tools/a733-returning-host.py. The caller holds the port lock and checks
current device state; no command here opens a USB device.
"""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import secrets
import struct
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from host_evidence import new_directory, unique_directory

ROOT = Path(__file__).resolve().parents[2]
K = 0xa5c35a3c00000000
DRAM_BASE = 0x40000000
BLOCK_SHIFT = 21
FIRST_BLOCK, END_BLOCK = 32, 6144
COUNTER_HZ = 24000000
IMAGE_ADDRESS = 0x41000000
RESULT_ADDRESS, RESULT_BYTES = 0x42000000, 16384
RECORD_ADDRESS, RECORD_BYTES = 0x42003000, 4096
CONTRACT_MAGIC = 0x314e4f4354534d4d
RECORD_MAGIC = 0x3144524f4345524d
WRITERS_MAGIC = 0x57525452
HASH_SEED, HASH_PRIME = 0xcbf29ce484222325, 0x100000001b3
MASK = {'data': 1, 'address': 2, 'signature': 4, 'march': 8, 'harness': 16, 'dma-cache': 32, 'dma-reach': 64}
REFUSALS = ['admitted', 'contract', 'mask', 'mask-unbuilt', 'slice-empty', 'slice-outside', 'slice-excluded',
            'excluded-count', 'excluded-empty', 'excluded-order', 'excluded-outside', 'fixed-outside',
            'fixed-excluded', 'grouping', 'seed', 'budget', 'dczid', 'dcache', 'writers-unsampled', 'writers',
            'mapping', 'record']
TESTS = ['scan', 'data', 'address', 'signature', 'march', 'harness', 'dma-cache', 'dma-reach']
RESULTS = ['not-run', 'pass', 'fail', 'insensitive', 'stopped']
RUN_STATUS = ['running', 'pass', 'fail', 'refused', 'stopped']
STOPS = ['none', 'scan', 'decode', 'digest', 'budget']
# Refusals that depend on the CPU, the monitor or the live translation tables;
# only the image can decide them.
IMAGE_ONLY = {'dczid', 'dcache', 'writers-unsampled', 'writers', 'mapping', 'record'}
# Residuals recorded as optional notes: a write by
# OR100, CE or USB0 during a run; a denied access that stalls the bus with no
# watchdog; a partial-page or multi-stuck-bit alias that the scan misses and a
# later write sends into the monitor.
RESIDUALS = ('remote-writers-or100-ce-usb0', 'bus-stall', 'partial-page-alias')
# Run statuses a verified record can carry; any other entry has no trusted record.
TRUSTED_STATUS = {'pass', 'fail', 'refused', 'stopped'}


class Range(ctypes.Structure):
    _fields_ = [('start', ctypes.c_uint32), ('end', ctypes.c_uint32)]


class Contract(ctypes.Structure):
    _fields_ = [('magic', ctypes.c_uint64), ('sequence', ctypes.c_uint64), ('slice_start', ctypes.c_uint32),
                ('slice_end', ctypes.c_uint32), ('mask', ctypes.c_uint32), ('excluded_count', ctypes.c_uint32),
                ('budget_ticks', ctypes.c_uint64), ('seed', ctypes.c_uint64), ('excluded', Range * 10)]


class Facts(ctypes.Structure):
    _fields_ = [('dczid', ctypes.c_uint64), ('dcache_bytes', ctypes.c_uint64), ('writers_sample', ctypes.c_uint64)]


class Extent(ctypes.Structure):
    _fields_ = [('address', ctypes.c_uint64), ('bytes', ctypes.c_uint64)]


class Geometry(ctypes.Structure):
    _fields_ = [('first_block', ctypes.c_uint32), ('end_block', ctypes.c_uint32), ('piece_blocks', ctypes.c_uint32),
                ('others_blocks', ctypes.c_uint32), ('fixed', Extent * 4)]


class Piece(ctypes.Structure):
    _fields_ = [('first', ctypes.c_uint32), ('blocks', ctypes.c_uint32)]


class Group(ctypes.Structure):
    _fields_ = [('first_piece', ctypes.c_uint32), ('pieces', ctypes.c_uint32)]


class Plan(ctypes.Structure):
    _fields_ = [('pieces', ctypes.c_uint32), ('groups', ctypes.c_uint32), ('budget_ticks', ctypes.c_uint64),
                ('piece', Piece * 64), ('group', Group * 32)]


class Result(ctypes.Structure):
    _fields_ = [('status', ctypes.c_uint32), ('reserved', ctypes.c_uint32), ('words', ctypes.c_uint64),
                ('ticks', ctypes.c_uint64)]


class Mismatch(ctypes.Structure):
    _fields_ = [('address', ctypes.c_uint64), ('expected', ctypes.c_uint64), ('observed', ctypes.c_uint64),
                ('test', ctypes.c_uint32), ('element', ctypes.c_uint32)]


class Sample(ctypes.Structure):
    _fields_ = [('bytes', ctypes.c_uint64), ('ticks', ctypes.c_uint64 * 3)]


class ChasePoint(ctypes.Structure):
    _fields_ = [('bytes', ctypes.c_uint64), ('loads', ctypes.c_uint64), ('ticks', ctypes.c_uint64)]


_RECORD_WORDS = ['magic', 'version', 'writers_sample', 'sequence', 'contract_digest', 'status', 'refusal', 'stop',
                 'phase', 'progress', 'resume', 'remote_writers', 'daif', 'dcache_bytes', 'dczid', 'address_tested',
                 'address_failed', 'scan_page', 'scan_value', 'digest_admission', 'digest_last', 'groups',
                 'slowest_per_mib', 'mismatch_count', 'unconfirmed', 'renewals', 'budget_ticks', 'start_ticks',
                 'end_ticks', 'dma_phase']


class Record(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint64) for name in _RECORD_WORDS] + [
        ('dma_polls', ctypes.c_uint64 * 8), ('clock', ctypes.c_uint32 * 8), ('test', Result * 8),
        ('sample', Sample * 4), ('chase', ChasePoint * 8), ('mismatch', Mismatch * 32), ('checksum', ctypes.c_uint64)]


assert ctypes.sizeof(Contract) == 128 and ctypes.sizeof(Record) <= RECORD_BYTES


def board_geometry():
    return Geometry(FIRST_BLOCK, END_BLOCK, 128, 128, (Extent * 4)(
        Extent(0x44000000, 64), Extent(0x4c000000, 1 << 26), Extent(0x100000000, 192 << 20),
        Extent(0x120000000, 256 << 20)))


def library(directory):
    """Compile the image's admission and planner for the host and load it."""
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    output = directory / 'libmemtest-plan.so'
    subprocess.run(['clang-21', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', f'-I{ROOT}/apps/memtest',
                    f'-I{ROOT}/include', str(ROOT / 'apps/memtest/plan.c'), '-o', str(output)], check=True)
    lib = ctypes.CDLL(str(output))
    lib.memtest_admit.restype = ctypes.c_int
    lib.memtest_admit.argtypes = [ctypes.POINTER(Geometry), ctypes.POINTER(Contract), ctypes.POINTER(Facts),
                                  ctypes.POINTER(Plan)]
    lib.memtest_dcache_bytes.restype = ctypes.c_uint64
    lib.memtest_dcache_bytes.argtypes = [ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.c_uint]
    return lib


def admit(lib, contract, facts=None, geometry=None):
    """Return (refusal name, plan) from the image's own admission function."""
    facts = facts or Facts(4, 1, WRITERS_MAGIC << 32)
    plan = Plan()
    code = lib.memtest_admit(ctypes.byref(geometry or board_geometry()), ctypes.byref(contract),
                             ctypes.byref(facts), ctypes.byref(plan))
    return REFUSALS[code], plan


def make_contract(sequence, mask, seed, budget_ticks, slice_blocks=(0, 0), excluded=()):
    c = Contract(CONTRACT_MAGIC, sequence, slice_blocks[0], slice_blocks[1], mask, len(excluded), budget_ticks, seed)
    for i, (start, end) in enumerate(excluded):
        c.excluded[i] = Range(start, end)
    return c


def fnv(words, value=HASH_SEED):
    for word in words:
        value = ((value ^ word) * HASH_PRIME) & (2**64 - 1)
    return value


def near_k(value):
    """Bits 34-63 of value, or of its complement, lie within one of K's."""
    def close(v):
        return ((K >> 34) - (v >> 34) + 1) & ((1 << 30) - 1) <= 2
    return close(value) or close(~value & (2**64 - 1))


def choose_seed():
    while True:
        seed = secrets.randbits(64)
        if not near_k(seed):
            return seed


def contract_digest(contract):
    return fnv(struct.unpack('<16Q', bytes(contract)))


def decode(raw, contract=None):
    """Verify and decode a result record; raise ValueError when it cannot be trusted."""
    if len(raw) < ctypes.sizeof(Record):
        raise ValueError('short record')
    r = Record.from_buffer_copy(raw[:ctypes.sizeof(Record)])
    words = struct.unpack_from(f'<{ctypes.sizeof(Record) // 8}Q', raw)
    if r.magic != RECORD_MAGIC:
        raise ValueError('record magic differs')
    if r.version != 1 | (ctypes.sizeof(Record) << 16):
        raise ValueError('record version or size differs')
    if fnv(words[:-1]) != r.checksum:
        raise ValueError('record checksum differs')
    if contract is not None and (r.sequence != contract.sequence or r.contract_digest != contract_digest(contract)):
        raise ValueError('record names another contract')
    out = {name: getattr(r, name) for name in _RECORD_WORDS}
    out['status'] = RUN_STATUS[r.status] if r.status < len(RUN_STATUS) else r.status
    out['refusal'] = REFUSALS[r.refusal] if r.refusal < len(REFUSALS) else r.refusal
    out['stop'] = STOPS[r.stop] if r.stop < len(STOPS) else r.stop
    out['tests'] = {TESTS[i]: {'status': RESULTS[t.status] if t.status < len(RESULTS) else t.status,
                               'words': t.words, 'ticks': t.ticks} for i, t in enumerate(r.test)}
    out['mismatches'] = [{'address': m.address, 'expected': m.expected, 'observed': m.observed,
                          'test': TESTS[m.test], 'element': m.element}
                         for m in r.mismatch[:min(r.mismatch_count, 32)]]
    out['samples'] = [{'bytes': s.bytes, 'ticks': list(s.ticks)} for s in r.sample]
    out['chase'] = [{'bytes': c.bytes, 'loads': c.loads, 'ticks': c.ticks} for c in r.chase if c.bytes]
    out['clock'] = list(r.clock)
    out['dma_polls'] = list(r.dma_polls)
    return out


def abort_exclusion(progress, phase):
    """Blocks to exclude after an abort or SError: the block the progress word
    names and the one before it in the pass's travel order. A march walk may
    run either way through a member, so for the march both neighbors are
    excluded."""
    block = (progress - DRAM_BASE) >> BLOCK_SHIFT
    near = {block - 1, block, block + 1} if (phase >> 4) == TESTS.index('march') else {block - 1, block}
    return sorted(near & set(range(FIRST_BLOCK, END_BLOCK)))


def unsafe_reason(run, session, excluded):
    """A concrete unresolved memory or current-session state hazard, if known.

    Old DMA and uncertain outcomes do not establish current hardware state.
    A new session still requires the launcher's live idle/reset checks. Review
    notes never clear an active DMA marker or a damaged recovery map.
    """
    current = run['session'] == session
    status, stop = run.get('status'), run.get('stop')
    if stop in ('decode', 'digest'):
        return 'address decode or recovery digest remains unsafe'
    if current and run.get('dma_phase'):
        return 'DMA0 phase marker set in the current session'
    if current and status not in TRUSTED_STATUS:
        return 'untrusted or missing record in the current session'
    addresses = [m['address'] for m in run.get('mismatches', []) if 'address' in m]
    if stop == 'scan':
        if current:
            return 'scan fault requires reinitialization before reuse'
        if not run.get('scan_page'):
            return 'scan fault has no physical exclusion address'
        addresses.append(run['scan_page'])
    progress = run.get('progress', 0)
    if status not in TRUSTED_STATUS and progress:
        blocks = abort_exclusion(progress, run.get('phase', 0))
        if not blocks:
            return 'abort progress is outside the tested map'
    else:
        blocks = []
    for address in addresses:
        if type(address) is not int or not DRAM_BASE + (FIRST_BLOCK << BLOCK_SHIFT) <= address < DRAM_BASE + (END_BLOCK << BLOCK_SHIFT):
            return 'fault address is outside the tested map'
        blocks.append((address - DRAM_BASE) >> BLOCK_SHIFT)
    if any(not any(first <= block < end for first, end in excluded) for block in blocks):
        return 'known fault blocks are not excluded'
    if status == 'fail' and not addresses:
        return 'failed run has no physical exclusion address'
    if current and status == 'stopped' and stop not in ('budget', 'scan'):
        return 'stopped run has uncertain current-session state'
    return None


def acceptance(log):
    """Return optional residual notes unchanged; notes do not authorize a run."""
    return log.get('acceptance')


def next_contract(log, lib, mask_names, budget_seconds):
    """Make bounded input while preserving known fault exclusions and progress.

    The session log supplies sequence and safe resume positions. Its review
    and acceptance notes are optional metadata. Native admission checks the
    current writer, mapping, recovery and cache state at execution.
    """
    excluded = [tuple(x) for x in log.get('excluded', [])]
    blocked = [(r['sequence'], reason) for r in log.get('runs', [])
               if (reason := unsafe_reason(r, log['session'], excluded))]
    if blocked:
        raise ValueError('unsafe memory state after run ' + ', '.join(f'{s} ({why})' for s, why in blocked))
    runs = [r for r in log.get('runs', []) if r['session'] == log['session'] and
            (r.get('status') == 'pass' or (r.get('status') == 'stopped' and r.get('stop') == 'budget'))]
    resumes = [r['resume'] for r in runs if r.get('resume')]
    sequence = 1 + max((r['sequence'] for r in log.get('runs', [])), default=0)
    mask = sum(MASK[name] for name in mask_names) | MASK['march'] | MASK['data'] | MASK['address']
    if not runs:
        mask |= MASK['signature'] | MASK['harness']
    resume = (resumes[-1] - DRAM_BASE) >> BLOCK_SHIFT if resumes else FIRST_BLOCK
    end = min([s for s, _ in excluded if s >= resume] + [END_BLOCK])
    for start, stop in excluded:
        if start <= resume < stop:
            resume, end = stop, min([s for s, _ in excluded if s >= stop] + [END_BLOCK])
    if resume >= end:
        mask &= ~MASK['march']
    contract = make_contract(sequence, mask, choose_seed(), int(budget_seconds * COUNTER_HZ),
                             (resume, end) if mask & MASK['march'] else (0, 0), excluded)
    refusal, plan = admit(lib, contract)
    if refusal != 'admitted':
        raise ValueError(f'contract refused: {refusal}')
    return contract, plan


def image_layout(elf):
    """Contract and recovery addresses from the linked image's symbol table."""
    from elftools.elf.elffile import ELFFile
    with Path(elf).open('rb') as f:
        symbols = {s.name: int(s['st_value']) for s in ELFFile(f).get_section_by_name('.symtab').iter_symbols()}
    return {name: symbols[name] for name in ('memtest_contract', '__memtest_recovery_start', '__memtest_recovery_end',
                                             'monitor_entry')}


def prepare(args):
    args.output = new_directory(args.output)
    lib = library(args.output / 'host-build')
    log = json.loads(args.run_log.read_text())
    contract, plan = next_contract(log, lib, args.mask, args.budget)
    accepted = acceptance(log)
    layout = image_layout(args.elf)
    image = args.image.read_bytes()
    (args.output / 'image.bin').write_bytes(image)
    (args.output / 'contract.bin').write_bytes(bytes(contract))
    (args.output / 'record-zero.bin').write_bytes(bytes(RECORD_BYTES))
    prepared = {'output_directory': str(args.output.resolve()), 'image_sha256': hashlib.sha256(image).hexdigest(), 'image_address': IMAGE_ADDRESS,
                'entry': layout['monitor_entry'], 'contract_address': layout['memtest_contract'],
                'record_address': RECORD_ADDRESS, 'sequence': contract.sequence, 'mask': contract.mask,
                'slice': [contract.slice_start, contract.slice_end], 'seed': contract.seed,
                'budget_ticks': plan.budget_ticks, 'groups': plan.groups,
                'contract_digest': contract_digest(contract), 'acceptance': accepted,
                'prior_faults': [r for r in log.get('runs', []) if r.get('status') != 'pass' or r.get('dma_phase')],
                'physical_access': False}
    (args.output / 'prepared.json').write_text(json.dumps(prepared, indent=2) + '\n')
    print(json.dumps(prepared, indent=2))


def execute(transaction, wait_return, ready, p, record, journal, bundle, evidence):
    """One run: upload the image, the contract and a zero record page, start the
    monitor entry, wait for the returned ROM and read the result block."""
    ready()
    image, contract = bundle / 'image.bin', bundle / 'contract.bin'
    if hashlib.sha256(image.read_bytes()).hexdigest() != p['image_sha256']:
        raise ValueError('image differs from the prepared bundle')
    record['dirty'] = True
    journal()
    transaction('write', hex(p['image_address']), image, 'write', hex(p['contract_address']), contract,
                'write', hex(p['record_address']), bundle / 'record-zero.bin')
    record['launch_attempted'] = True
    journal()
    transaction('reset64', hex(p['entry']))
    wait_return()
    result = evidence / 'result.bin'
    transaction('read', hex(RESULT_ADDRESS), RESULT_BYTES, result)
    raw = result.read_bytes()
    decoded = decode(raw[RECORD_ADDRESS - RESULT_ADDRESS:], Contract.from_buffer_copy(contract.read_bytes()))
    record.update(memtest=decoded, monitor_status=struct.unpack_from('<Q', raw, 16)[0], complete=True)
    journal()
    return decoded


def verify(args):
    contract = Contract.from_buffer_copy(args.contract.read_bytes()) if args.contract else None
    raw = args.result.read_bytes()
    if len(raw) == RESULT_BYTES:
        raw = raw[RECORD_ADDRESS - RESULT_ADDRESS:]
    try:
        out = decode(raw, contract)
    except ValueError as error:
        # A record that fails verification never counts as a pass. The
        # progress word may still name the block an abort hit.
        progress, phase = struct.unpack_from('<Q', raw, 72)[0], struct.unpack_from('<Q', raw, 64)[0]
        print(json.dumps({'trusted': False, 'reason': str(error),
                          'exclude_blocks': abort_exclusion(progress, phase) if progress else []}, indent=2))
        raise SystemExit(1)
    out['trusted'] = True
    print(json.dumps(out, indent=2))
    raise SystemExit(0 if out['status'] == 'pass' else 2)


BAD_ADDRESS_BITS = ((1 << 34) - 1) & ~63
# Address bits 6-33 are tested by the address-line test (6-25) and the window scan (26-33).
FIXED_EXTENTS = {'data': (0x44000000, 64), 'address': (0x4c000000, 1 << 26)}
PROTECTED = (DRAM_BASE, DRAM_BASE + (FIRST_BLOCK << BLOCK_SHIFT))
WRITER_BITS = {1, 4, 12}


def block_address(block):
    return DRAM_BASE + (block << BLOCK_SHIFT)


def tested_spans(contract):
    """The tested map less the contract's excluded ranges, as block pairs."""
    spans, block = [], FIRST_BLOCK
    for r in list(contract.excluded)[:contract.excluded_count] + [Range(END_BLOCK, END_BLOCK)]:
        if block < r.start:
            spans.append((block, r.start))
        block = max(block, r.end)
    return spans


def verdict_of(record, contract):
    """Judge a decoded, contract-bound record. Pass requires that every selected
    test passed, that each test's own count shows it visited every page or word
    the contract names, and that the march reached the end of its slice; a
    record that merely says pass for less is incomplete."""
    spans = tested_spans(contract)
    pages = sum(end - start for start, end in spans) << (BLOCK_SHIFT - 12)
    tests, problems, ranges = record['tests'], [], []

    def span_ranges(test, expected_count, unit):
        status = tests[test]['status']
        words = tests[test]['words']
        for start, end in spans:
            ranges.append({'test': test, 'start': block_address(start), 'end': block_address(end), 'result': status})
        if status == 'pass' and words != expected_count:
            problems.append(f'{test} counted {words} {unit}, the contract names {expected_count}')

    def require_pass(test):
        if tests[test]['status'] != 'pass':
            problems.append(f'{test} test: {tests[test]["status"]}')

    require_pass('scan')
    span_ranges('scan', 2 * pages, 'words')
    for name, bit in (('data', 1), ('address', 2)):
        if contract.mask & bit:
            require_pass(name)
            start, size = FIXED_EXTENTS[name]
            ranges.append({'test': name, 'start': start, 'end': start + size, 'result': tests[name]['status']})
    if contract.mask & MASK['signature']:
        require_pass('signature')
        span_ranges('signature', pages, 'pages')
    marched = 0
    if contract.mask & MASK['march']:
        first, last = block_address(contract.slice_start), block_address(contract.slice_end)
        reached = min(max(record['resume'], first), last)
        marched = reached - first
        failed = tests['march']['status'] == 'fail' or record['mismatch_count'] > 0
        if reached > first:
            ranges.append({'test': 'march', 'start': first, 'end': reached, 'result': 'fail' if failed else 'pass'})
        if reached < last:
            ranges.append({'test': 'march', 'start': reached, 'end': last, 'result': 'not-run'})
            problems.append(f'march stopped at {reached:#x} of {last:#x}')
        elif tests['march']['status'] != 'pass':
            problems.append(f'march test: {tests["march"]["status"]}')
        if tests['march']['status'] == 'pass' and reached == last and tests['march']['words'] != 5 * (last - first) // 8:
            problems.append('march counted a word total that differs from five read elements over its slice')
    if record['status'] != 'pass' or record['stop'] != 'none':
        problems.append(f'run status {record["status"]}, stop {record["stop"]}' +
                        (f', refusal {record["refusal"]}' if record['status'] == 'refused' else ''))
    if record['mismatch_count']:
        problems.append(f'{record["mismatch_count"]} mismatches')
    if record['unconfirmed']:
        problems.append(f'{record["unconfirmed"]} unconfirmed hits')
    if not record['digest_admission'] or record['digest_last'] != record['digest_admission']:
        problems.append('recovery digest changed or was never taken')
    if record['address_failed']:
        problems.append(f'address bits failed: {record["address_failed"]:#x}')
    if contract.mask & MASK['address'] and record['address_tested'] & BAD_ADDRESS_BITS != BAD_ADDRESS_BITS:
        problems.append(f'address bits tested {record["address_tested"]:#x}, not 6-33')
    sample = record['remote_writers']
    if sample >> 32 != WRITERS_MAGIC or {b for b in range(32) if sample >> b & 1} - WRITER_BITS:
        problems.append(f'remote-writer sample {sample:#x} names another writer or is absent')
    if record['daif'] & 0x100:
        problems.append('SError was masked')
    if record['status'] == 'pass' and not problems:
        verdict = 'pass'
    elif record['status'] == 'stopped' and record['stop'] == 'budget' and not record['mismatch_count']:
        verdict = 'incomplete'
    else:
        verdict = 'fail'
    hz = COUNTER_HZ
    t = {k: v['ticks'] / hz for k, v in tests.items()}
    m = lambda name, value, unit='': {'name': name, 'value': value, 'unit': unit}
    measurements = [m('image_run', round((record['end_ticks'] - record['start_ticks']) / hz, 3), 's'),
                    m('scan_time', round(t['scan'], 3), 's'), m('signature_time', round(t['signature'], 3), 's'),
                    m('march_time', round(t['march'], 3), 's'),
                    m('scan_words', tests['scan']['words']), m('signature_pages', tests['signature']['words']),
                    m('march_words', tests['march']['words']), m('marched_mib', marched >> 20, 'MiB'),
                    m('tested_mib', pages >> 8, 'MiB'), m('mismatches', record['mismatch_count']),
                    m('unconfirmed_hits', record['unconfirmed']), m('renewals', record['renewals']),
                    m('slowest_march_per_256mib', round(record['slowest_per_mib'] * 256 / hz, 3), 's')]
    return {'verdict': verdict, 'problems': problems, 'ranges': ranges,
            'excluded': [{'start': block_address(r.start), 'end': block_address(r.end)}
                         for r in list(contract.excluded)[:contract.excluded_count]],
            'not_tested': [{'start': PROTECTED[0], 'end': PROTECTED[1],
                            'why': 'protected window: boot0 and launcher memory, the image, the result block and the recovery pages'}],
            'mismatches': record['mismatches'], 'measurements': measurements}


def verdict(args):
    contract = Contract.from_buffer_copy(args.contract.read_bytes())
    raw = args.result.read_bytes()
    if len(raw) == RESULT_BYTES:
        raw = raw[RECORD_ADDRESS - RESULT_ADDRESS:]
    try:
        record = decode(raw, contract)
    except ValueError as error:
        print(json.dumps({'verdict': 'untrusted', 'problems': [str(error)]}, indent=2))
        raise SystemExit(1)
    out = verdict_of(record, contract)
    if args.json:
        print(json.dumps(out, indent=2))
    else:
        print(f'verdict: {out["verdict"]}')
        for problem in out['problems']:
            print(f'  problem: {problem}')
        for r in out['ranges']:
            print(f'  {r["test"]:<9} {r["start"]:#013x}-{r["end"]:#013x} {(r["end"] - r["start"]) >> 20:>6} MiB  {r["result"]}')
        for r in out['excluded'] + out['not_tested']:
            print(f'  not tested {r["start"]:#013x}-{r["end"]:#013x} {r.get("why", "excluded by the contract")}')
        print('  ' + ' '.join(f'{x["name"]}={x["value"]}{x["unit"]}' for x in out['measurements']))
    raise SystemExit(0 if out['verdict'] == 'pass' else 2)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('prepare')
    p.add_argument('--elf', type=Path, required=True)
    p.add_argument('--image', type=Path, required=True)
    p.add_argument('--run-log', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--mask', action='append', default=[], choices=sorted(MASK))
    p.add_argument('--budget', type=float, default=18.0)
    d = sub.add_parser('verdict')
    d.add_argument('--result', type=Path, required=True)
    d.add_argument('--contract', type=Path, required=True)
    d.add_argument('--json', action='store_true')
    v = sub.add_parser('verify')
    v.add_argument('--result', type=Path, required=True)
    v.add_argument('--contract', type=Path)
    args = parser.parse_args()
    if args.command == 'prepare':
        prepare(args)
    elif args.command == 'verdict':
        verdict(args)
    else:
        verify(args)


if __name__ == '__main__':
    main()
