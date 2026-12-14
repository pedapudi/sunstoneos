#!/usr/bin/env python3
"""Check that the host pre-flight runs an OS image's own EL3 admission and names the failing term.

A session the image refuses once reached the board and stopped at EL3 admission with the unnamed
a733_smp_stop(1, 1). tools/host_admission.py builds the image's admission code for the host (apps/os/
admission.c or its cpu-return copy, apps/os/session.c, apps/board/admission.c, the image's build ID and application
name, the compile definitions of the image's own configured build) and runs it on the session and contract the
runner prepares. This check prepares the session and contract of each built image with the runner's own code
(tools/board_images.py, with captured board words in place of a live read) and requires:
  accepted    the image's own session and contract are admitted;
  run fact    a session whose run fact (the RUN extent) has another size, such as the 24 bytes of a session that
              carried a run time and return reserve, is refused as session_decode (run_fact);
  build ID    a contract naming another build is refused as build_id;
  magic       a contract with another magic is refused as magic_version (magic);
  lifetimes   a contract with the supervised or the resident OS magic is refused as magic_version (magic) by a
              returning-only image; any other image admits the supervised contract and refuses the resident one as
              timing (expiry), because the returning contract has no expiry and a resident one expires with its WDT0
              arming;
  identity    a contract whose epoch differs from the session's is refused as contract_field (identity);
  digest      a contract with another session digest is refused as session_bind (digest);
  launcher    a launcher that sets a diagnostic deadline (an OS session has none) is refused as timing (diagnostic);
  startup     an admission check after the startup deadline is refused as timing (startup);
  radio       for an image whose session grants the radio device (the scanning radio image, board workload 3): the
              radio device with the full station's workload 1, or with the storage-free workload 2, is refused as
              session_decode (devices), and a session without the radio device as session_decode (workload); the
              bluetooth device in place of the radio device grants the radio owner alone and is admitted, and with the
              retired headset device as well it is refused as session_decode (devices);
and that the stop the board records for the unnamed (1, 1) admission stop equals the refusal in every case.
The cases above run on every build, because each depends on the image: its profile, its session and its admission
definitions. Two parts test the runner's tools and not the image, and run on the first build only: a queued copy of the
ELF uses its frozen admission harness (tools/host_admission.py), and the submission path (tools/board.py submit) admits
the image, refuses a template the admission refuses (a thermal record without its owner), refuses an unavailable pre-flight and records
an override. Each submission inspects and prepares the image again (several seconds a time), so running them per image
doubled the check's time and tested nothing more.
Usage: admission-preflight.py --build BUILD_DIR [--build BUILD_DIR ...] --output DIR, where each BUILD_DIR is a configured
build of one OS image with an application, built with its sunstone-a733-os-*.elf target.
"""
import argparse
import hashlib
import importlib.util
from pathlib import Path
import shutil
import struct
import sys
import types
GATE_RUNS = [['--build', '{build:ret-latency}', '--build', '{build:ret-radio-scan}', '--output', '{output}']]

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
CHECK_INPUTS = ['tools/host_admission.py', 'tools/host_admission.c', 'tools/host_admission_io.c',
                'include/a733_admission_refusal.h', 'apps/os/admission.c', 'apps/os/session.c', 'apps/board/admission.c',
                'apps/os/lifetime.c', 'apps/os/host-admission-units.txt']
# struct a733_smp_contract: reserved[] starts at 176; reserved[2..5] hold the session digest.
CONTRACT_MAGIC, CONTRACT_EPOCH, CONTRACT_BUILD_ID, CONTRACT_DIGEST = 0, 24, 48, 192
# A733_OS_CONTRACT_MAGIC and A733_OS_RESIDENT_CONTRACT_MAGIC (include/a733_board_application.h)
SUPERVISED_CONTRACT_MAGIC, RESIDENT_CONTRACT_MAGIC = 0x415337334f534331, 0x415337334f524331
SESSION_DEVICES, PREFIX_WORKLOAD = 592 + 24, 400  # devices in struct ss_session_header; workload in the board prefix


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def admission_only_policy(info, args, session=None):
    """Decode grants for the host fixture. Its write-capable images never reach a board."""
    if session is not None:
        records = load('admission_preflight_policy_records', ROOT / 'apps/os/host.py')
        return records.session_decode(session)


def prepare(board, image, out, inputs=0):
    """The runner's session and contract for the image, as tools/board_images.py builds them."""
    import argparse as ap
    images = board.images
    parser = ap.ArgumentParser()
    board.run_options(parser, False)
    parser.add_argument('--evidence', type=Path)
    paths = []
    for i in range(inputs):
        path = out / f'input-{i}.bin'
        path.write_bytes(b'x')
        paths.append(str(path))
    values = [str(image), '--port', '3-1', '--evidence', str(out / 'run'), '--kind', 'cpu-return', '--preserve-dram']
    for path in paths:
        values += ['--input', path]
    args = parser.parse_args(values)
    words = images.offline_words()
    assert words, 'the captured board words are not on this machine'
    info = images.inspect(image, 'cpu-return')
    keep = images.policy
    images.policy = admission_only_policy
    try:
        images.prepare(args, info, {'words': words}, out / 'bundle')
    finally:
        images.policy = keep
    return (out / 'bundle/session.bin').read_bytes(), (out / 'bundle/contract.bin').read_bytes()


def refused_template(board, out):
    """A session template whose thermal record names no owner: the runner keeps the template's service records apart from
    the live clock fields, so a record the image refuses reaches the submission pre-flight."""
    host = board.images.load('admission_preflight_template_records', ROOT / 'apps/os/host.py')
    raw = board.images.session_template(types.SimpleNamespace(template=None, kind='cpu-return', records=None))[1].read_bytes()
    if struct.unpack_from('<Q', raw, host.PREFIX_BYTES)[0] == host.SESSION_MAGIC:
        old = host.session_decode(raw)
        run_kinds = (host.INPUTS, host.OUTPUTS, host.RUN_FACT)
        services, devices, flags = {k: v for k, v in old['extents'].items() if k not in run_kinds}, old['devices'], old['flags']
    else:   # the control template's session is the board prefix, the thermal record and the CPU clock grant (tools/board_images.py)
        services, devices, flags = {host.THERMAL: raw[592:808], host.CPU_GRANT: raw[808:904]}, 0, host.BIND_SID
    thermal = bytearray(services[host.THERMAL])
    struct.pack_into('<Q', thermal, 24, 0)      # the thermal owner (struct os_session's thermal record)
    services[host.THERMAL] = bytes(thermal)
    # One input, the bytes the runner gives hello-compute (tools/board_images.py prepare) and reads for any other image
    # from the template directory.
    data = b'SunstoneOS board control\n'
    session = host.session_bytes(raw[:host.PREFIX_BYTES], services, host.run_description([data]), devices, flags)
    out.mkdir(parents=True, exist_ok=True)
    (out / 'session.bin').write_bytes(session)
    (out / 'input-0.bin').write_bytes(data)
    return out


def with_run_fact(session, host, fact):
    """The session with its run fact (the RUN extent, struct ss_run_fact) replaced by the bytes fact."""
    decoded = host.session_decode(session)
    records = {**decoded['extents'], host.RUN_FACT: fact}
    body = bytearray()
    for kind, data in records.items():     # the framing of apps/os/host.py session_bytes, without its decode
        body += host.EXTENT.pack(kind, len(data)) + bytes(data) + bytes((-len(data)) % 8)
    prefix = session[:host.PREFIX_BYTES]
    return bytearray(prefix + host.HEADER.pack(host.SESSION_MAGIC, host.SESSION_VERSION,
                                               host.PREFIX_BYTES + host.HEADER.size + len(body), len(records),
                                               decoded['devices'], decoded['flags'], bytes(prefix[48:80])) + body)


def one_build(build, out, tools=True):
    admission = load('admission_preflight_host_admission', ROOT / 'tools/host_admission.py')
    crumbs = load('admission_preflight_crumbs', ROOT / 'tools/a733-crumbs.py')
    board = load('admission_preflight_board', ROOT / 'tools/board.py')
    # The board runner's FEL lock, run evidence and scratch go to this check's own directory (checks/gate-slots.py).
    board.CACHE = out.resolve() / ('board-cache-' + build.name); board.CACHE.mkdir(parents=True, exist_ok=True)
    host = load('admission_preflight_session_records', ROOT / 'apps/os/host.py')
    found = list(build.glob('sunstone-a733-os-*.elf'))
    assert len(found) == 1, f'{build}: expected one sunstone-a733-os-*.elf, found {len(found)}'
    image = found[0]
    work = out / build.name
    work.mkdir(parents=True)
    cache = out / 'cache-root' / 'preflight'          # where tools/host_admission.py looks for a harness (SUNSTONE_CACHE)
    located = admission.find_build(image)
    session, contract = prepare(board, image, work)
    facts = admission.image_facts(image)
    # An OS session has no length: the board prefix's lifetime field is zero.
    assert not struct.unpack_from('<I', session, 156)[0], 'the runner wrote a session lifetime'
    described = host.decode_run(host.session_decode(session)['extents'])
    report = admission.preflight(image, session, contract, build=located, cache=cache)
    assert report['admitted'], report
    cases = ['accepted']

    symbols = host.image_info(image)['symbols']
    if '__os_sealed_payload' in symbols and host.session_capacity(symbols) > 65 * 1024:
        wire = host.session_decode(session)
        services = {kind: data for kind, data in wire['extents'].items()
                    if kind not in (host.INPUTS, host.OUTPUTS, host.RUN_FACT)}
        # Use disjoint one-byte outputs to exceed the host model's former 64 KiB mapping.
        first_output = host.LAYOUT['window'][0]
        # The decoded inputs name their digests, not their bytes; the size case needs none of them.
        extended_run = {**described, 'inputs': [], 'outputs': [(first_output + i, 1) for i in range(4096)]}
        large = host.session_bytes(session[:host.PREFIX_BYTES], services, extended_run, wire['devices'], wire['flags'],
                                   capacity=host.session_capacity(symbols))
        assert len(large) > 64 * 1024
        template = bytearray(contract)
        struct.pack_into('<Q', template, CONTRACT_DIGEST - 8, len(large))
        template[CONTRACT_DIGEST:CONTRACT_DIGEST + 32] = hashlib.sha256(large).digest()
        assert admission.preflight(image, large, template, build=located, cache=cache)['admitted']
        cases.append('typed session larger than the former host mapping')

    if tools:
        queued(admission, image, session, contract, report, work, cases)

    # The image's harness, built (or found) once: each case below changes only the session and the contract it is given.
    binary = admission.build_harness(image, located, cache)

    def run(label, expected, run_fact=None, edit=None, delay=0, edit_session=None):
        """Run the admission of a variant; expected is None (admitted) or (term, sub) of the board's stop."""
        variant = bytearray(session) if run_fact is None else with_run_fact(session, host, run_fact)
        if edit_session:
            edit_session(variant)
        completed, now = admission.completed_contract(contract, facts['contract_magic'])
        completed = bytearray(completed)
        struct.pack_into('<Q', completed, CONTRACT_DIGEST - 8, len(variant))                        # the session's size
        completed[CONTRACT_DIGEST:CONTRACT_DIGEST + 32] = hashlib.sha256(bytes(variant)).digest()   # the runner digests the session it sends
        if edit:
            edit(completed)
        result = admission.evaluate(binary, variant, bytes(completed), now + delay)
        assert result['detail'] == result['stop'], (label, 'the recorded stop differs from the refusal', result)
        named = crumbs.refusal_detail(result['detail'])
        got = (named['term'], named.get('sub')) if named else None
        assert got == expected, (label, got, expected)
        cases.append(label)
        return result

    fact = host.RUN.pack(described['result_bytes'])
    run('run fact rebuilt', None, run_fact=fact)
    run('run fact with a run time and return reserve', ('session_decode', 'run_fact'),
        run_fact=struct.pack('<2Q', 2_000_000, 5_000_000) + fact)
    run('another build ID', ('build_id', None), edit=lambda c: c.__setitem__(CONTRACT_BUILD_ID, c[CONTRACT_BUILD_ID] ^ 1))
    run('another contract magic', ('magic_version', 'magic'), edit=lambda c: c.__setitem__(CONTRACT_MAGIC, c[CONTRACT_MAGIC] ^ 1))
    # The image admits the magics its os_contract_profile names. A returning-only image (SUNSTONE_A733_OS_RETURN_ONLY)
    # refuses the supervised and resident ones. Any other image admits the supervised one; this contract has the returning
    # lifetime's absent expiry, which the resident timing rule refuses (a resident contract expires with its WDT0). The radio
    # with a CPU clock grant is no longer a refused resident composition (f3e6ece16), so the radio station's session
    # reaches that rule too.
    resident = ('timing', 'expiry')
    for name, magic, admitted in (('supervised', SUPERVISED_CONTRACT_MAGIC, None),
                                  ('resident', RESIDENT_CONTRACT_MAGIC, resident)):
        run('the %s contract magic' % name, admitted if magic in facts['profile'] else ('magic_version', 'magic'),
            edit=lambda c, magic=magic: struct.pack_into('<Q', c, CONTRACT_MAGIC, magic))
    # A CPU clock grant that names clusters names this boot's epoch: another value is refused, and the zero of an
    # unassigned card grant takes the board's epoch (apps/os/session.c).
    # The session of this build carries such a grant; a session without one would skip the case, so its absence fails.
    grant = host.session_decode(session)['offsets'].get(host.CPU_GRANT)
    assert grant is not None and struct.unpack_from('<I', session, grant + 48)[0], 'the session has no CPU clock grant that names clusters'

    def grant_epoch(value):
        return lambda s: struct.pack_into('<Q', s, grant + 32, value(struct.unpack_from('<Q', s, grant + 32)[0]))
    run('grant names another epoch', ('session_decode', 'service'), edit_session=grant_epoch(lambda e: e ^ 1))
    run('grant with an unassigned epoch', None, edit_session=grant_epoch(lambda e: 0))
    run('another epoch', ('contract_field', 'identity'), edit=lambda c: c.__setitem__(CONTRACT_EPOCH, c[CONTRACT_EPOCH] ^ 1))
    run('another session digest', ('session_bind', 'digest'), edit=lambda c: c.__setitem__(CONTRACT_DIGEST, c[CONTRACT_DIGEST] ^ 1))
    run('launcher sets a diagnostic deadline', ('timing', 'diagnostic'),
        edit=lambda c: struct.pack_into('<Q', c, admission.CONTRACT_OFFSETS['diagnostic_deadline'],
                                        struct.unpack_from('<Q', c, admission.CONTRACT_OFFSETS['armed_at'])[0] +
                                        60 * admission.COUNTER_HZ))
    run('check after the startup deadline', ('timing', 'startup'), delay=admission.COUNTER_HZ * 2)
    radio = host.abi.DEVICES['radio']
    if struct.unpack_from('<I', session, SESSION_DEVICES)[0] & radio:
        # The radio device grants the station only with this image's radio workload (apps/os/session.c).
        assert struct.unpack_from('<I', session, PREFIX_WORKLOAD)[0] == 3 and struct.unpack_from('<I', session, SESSION_DEVICES)[0] & radio
        for workload in (1, 2):
            run('radio device with workload %d' % workload, ('session_decode', 'devices'),
                edit_session=lambda s, w=workload: struct.pack_into('<I', s, PREFIX_WORKLOAD, w))
        run('radio workload without the radio device', ('session_decode', 'workload'),
            edit_session=lambda s: struct.pack_into('<I', s, SESSION_DEVICES, struct.unpack_from('<I', s, SESSION_DEVICES)[0] & ~radio))
        # The radio owner serves either client of the module: the bluetooth device alone grants it, with the station off
        # (board_radio_station, apps/os/radio.c, runs the radio only to the firmware stage then). The headset device is
        # retired (a headset is a Hands-Free peer of the bluetooth device), and every session that names it is refused.
        bluetooth, headset = host.abi.DEVICES['bluetooth'], host.abi.DEVICES['audio-headset']
        def devices(edit):
            return lambda s: struct.pack_into('<I', s, SESSION_DEVICES, edit(struct.unpack_from('<I', s, SESSION_DEVICES)[0]))
        run('bluetooth device without the radio device', None, edit_session=devices(lambda d: d & ~radio | bluetooth))
        run('bluetooth device with the retired headset device', ('session_decode', 'devices'),
            edit_session=devices(lambda d: d & ~radio | bluetooth | headset))
    # The message the runner prints names the refused term and its stop.
    variant = with_run_fact(session, host, struct.pack('<2Q', 2_000_000, 5_000_000) + fact)
    variant_contract = bytearray(contract)
    struct.pack_into('<Q', variant_contract, CONTRACT_DIGEST - 8, len(variant))
    variant_contract[CONTRACT_DIGEST:CONTRACT_DIGEST + 32] = hashlib.sha256(bytes(variant)).digest()
    try:
        admission.preflight(image, bytes(variant), bytes(variant_contract), build=located, cache=cache)
        raise AssertionError('a run fact of another size was admitted')
    except admission.AdmissionRefused as error:
        assert (error.term, error.sub) == ('session_decode', 'run_fact'), (error.term, error.sub)
        message = str(error)
    assert f'a733_smp_stop(1, {0x168:#x})' in message and 'run_fact' in message, message
    cases.append('refusal message')
    # The submission path: `submit` runs the same admission on the frozen inputs, and a refusal queues nothing. The template
    # names no thermal owner, which every image refuses (apps/os/session.c os_session_valid) and the runner passes through.
    if tools:
        refused = refused_template(board, work / 'refused')
        submit(board, admission, image, refused, located, cache, work, cases)
    return cases, message


def queued(admission, image, session, contract, report, work, cases):
    """A copied image has no CMake build. A legacy cache identifies harnesses by image digest.
    A pinned submission must identify the harness by both its image and source revision."""
    queued_image = work / 'image.elf'
    shutil.copyfile(image, queued_image)
    pinned_cache = work / 'harness-cache'
    legacy = pinned_cache / Path(report['harness']).parent.name
    legacy.mkdir(parents=True)
    shutil.copy2(report['harness'], legacy / 'host_admission')
    try:
        admission.build_harness(queued_image, cache=pinned_cache, source_tree=ROOT)
    except admission.Unavailable as error:
        assert 'submitted revision' in str(error), str(error)
    else:
        raise AssertionError('a copied image used an unversioned admission harness')
    built = admission.build_harness(queued_image, cache=pinned_cache, source_tree=ROOT, image_origin=image)
    assert admission.build_harness(queued_image, cache=pinned_cache, source_tree=ROOT) == built
    frozen = work / 'host_admission'
    shutil.copy2(built, frozen)
    replay = admission.preflight(queued_image, session, contract, cache=work / 'empty-cache',
                                 source_tree=ROOT, binary=frozen)
    assert replay['admitted'] and replay['harness'] == str(frozen), replay
    cases.append('queued ELF uses its frozen admission harness')


def submit(board, admission, image, refused_template, located, cache, work, cases):
    import argparse as ap
    parser = ap.ArgumentParser()
    board.run_options(parser, True)
    parser.add_argument('--evidence', type=Path)
    parser.add_argument('--worker', default='worker')
    parser.add_argument('--hypothesis', default='h')

    def arguments(hypothesis, template=None):
        return parser.parse_args([str(image), '--port', 'any', '--kind', 'cpu-return', '--preserve-dram',
                                  '--reference', 'docs/board-runner.md#submit-a-frozen-image-and-hypothesis',
                                  '--worker', 'worker', '--hypothesis', hypothesis,
                                  *(['--template', str(template)] if template else [])])

    queue = board.Queue(work / 'queue')
    keep = board.images.policy
    board.images.policy = admission_only_policy
    try:
        job = queue.submit(arguments('the unchanged image is admitted'))
        assert job['preflight'].get('admitted') is True, job['preflight']
        cases.append('submit admits the image')
        with queue.locked() as state:
            before = len(state['jobs']) + len(state['history'])
        try:
            queue.submit(arguments('a session the image refuses is not queued', refused_template))
        except ValueError as error:
            assert 'session_decode (service)' in str(error), str(error)
        else:
            raise AssertionError('submit queued an image the board would refuse')
        with queue.locked() as state:
            after = len(state['jobs']) + len(state['history'])
        assert before == after, 'a refused submission was queued'
        leftover = [d for d in (queue.root / 'entries').iterdir() if not (d / 'entry.json').exists()]
        assert not leftover, f'a refused submission left a half-built entry directory: {leftover}'
        cases.append('submit refuses a session the image refuses')
        # With no recorded board words the pre-flight cannot run: the submission refuses, and only a recorded reason queues it.
        with queue.locked() as state:
            before = len(state['jobs']) + len(state['history'])

        def refused_unavailable():
            try:
                queue.submit(arguments('no recorded words'))
            except board.PreflightUnavailable as error:
                assert 'Pre-flight cannot run' in str(error), str(error)
                return True
            return False

        from unittest.mock import patch
        with patch.object(board.images, 'offline_words', return_value=None):
            assert refused_unavailable(), 'submit queued an image whose pre-flight could not run'
            with queue.locked() as state:
                assert before == len(state['jobs']) + len(state['history']), 'a refused submission was queued'
            with patch.object(board, 'apply_override', lambda args, record: record):
                assert not refused_unavailable(), 'the check does not detect warn-and-continue'
            cases.append('submit refuses an unavailable pre-flight; warn-and-continue fails this check')
            overridden = arguments('override')
            overridden.no_preflight = 'words rebuilt by the next run'
            job = queue.submit(overridden)
            assert job['preflight']['override'] == 'words rebuilt by the next run' and job['preflight']['unavailable'], job['preflight']
            cases.append('submit --no-preflight records its reason')
    finally:
        board.images.policy = keep


def main():
    import os
    ap = argparse.ArgumentParser()
    ap.add_argument('--build', type=Path, action='append', required=True)
    ap.add_argument('--output', type=Path, required=True)
    a = ap.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    os.environ['SUNSTONE_CACHE'] = str(a.output / 'cache-root')     # the harness cache of this run, read by tools/host_admission.py
    for index, build in enumerate(a.build):
        cases, message = one_build(build, a.output, tools=index == 0)
        print(f'PASS admission pre-flight {build.name}: ' + '; '.join(cases))
        print('  example refusal: ' + message)


if __name__ == '__main__':
    main()
