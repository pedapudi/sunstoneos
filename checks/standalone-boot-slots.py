#!/usr/bin/env python3
"""Exercise tools/boot-slots.py on sparse ordinary card image files.

Covers allocation against a backup, standby-slot planning, header-last
application with interruption, compare-before-write refusal, container
extents, resume instead of re-planning, foreign headers, address limits,
rollback, the image's build ID and header admission rules. No block device is opened.
"""
import argparse
import contextlib
import hashlib
import importlib.util
import json
import os
from pathlib import Path
from harness import CLANG, artifact_refused, environment
import shutil
import struct
import subprocess
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['checks/resident-completion.py']
spec = importlib.util.spec_from_file_location('boot_slots', ROOT / 'tools/boot-slots.py')
slots = importlib.util.module_from_spec(spec)
spec.loader.exec_module(slots)
CARD_SECTORS = 131072
SLOT_A, SLOT_B = '40960:8192', '49152:8192'
# The build ID of every image these plans name; the planner takes it from --build-id or from the image's ELF.
BUILD_ID = bytes(range(0x60, 0x80))


def refused(action):
    try:
        action()
    except SystemExit as stop:
        if stop.code:
            return
        raise AssertionError('Command succeeded unexpectedly')
    except ValueError:
        return
    raise AssertionError('Command succeeded unexpectedly')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='New ordinary evidence directory')
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    log = (out / 'boot-slots.log').open('w')

    def tool(*argv, build_id=BUILD_ID.hex()):
        if argv[0] in ('plan', 'stage') and build_id is not None:
            argv += ('--build-id', build_id)
        with contextlib.redirect_stdout(log):
            slots.main([str(v) for v in argv])

    def verify(path):
        fd, count = slots.open_image(path)
        try:
            return slots.public(slots.inspect(fd, count))
        finally:
            os.close(fd)

    def card(name, partitions=()):
        path = out / name
        with path.open('xb') as stream:
            stream.truncate(CARD_SECTORS * 512)
            if partitions:
                mbr = bytearray(512)
                for i, (kind, first, count) in enumerate(partitions):
                    struct.pack_into('<4xB3xII', mbr, 446 + 16 * i, kind, first, count)
                mbr[510:512] = b'\x55\xaa'
                stream.write(mbr)
        return path

    cases = []
    existing=out/'existing-output';existing.mkdir();(existing/'keep').write_bytes(b'previous-evidence')
    artifact_refused(lambda:slots.new_directory(existing),existing)
    fresh=slots.new_directory(out/'new-output')
    assert fresh==out/'new-output' and fresh.stat().st_mode & 0o777 == 0o700
    cases.append('existing-output-refused-without-changes')
    output_link=out/'output-directory-link';output_link.symlink_to(existing,target_is_directory=True)
    refused(lambda:slots.new_directory(output_link))
    backup = card('backup.img', [(0x83, 65536, 65536)])
    allocation = out / 'allocation.json'
    tool('allocate', '--backup', backup, '--slot-a', SLOT_A, '--slot-b', SLOT_B,
         '--allocation-unit-sectors', 8192, '--output', allocation)
    recorded = json.loads(allocation.read_text())
    assert recorded['partition_table'] == 'mbr' and recorded['card_sectors'] == CARD_SECTORS
    assert recorded['backup']['sha256'] == hashlib.sha256(backup.read_bytes()).hexdigest()
    cases.append('allocate-against-mbr-backup')
    sector_slots = {'A': {'first': 40961, 'blocks': 29}, 'B': {'first': 41000, 'blocks': 1}}
    sector_allocation = out / 'sector-allocation.json'
    refused(lambda: tool('allocate', '--backup', backup, '--slot-a', '40961:29', '--slot-b', '41000:1',
                         '--output', sector_allocation))
    assert not sector_allocation.exists()
    cases.append('allocation-requires-geometry')
    tool('allocate', '--backup', backup, '--slot-a', '40961:29', '--slot-b', '41000:1',
         '--allocation-unit-sectors', 32, '--output', sector_allocation)
    assert json.loads(sector_allocation.read_text())['slots'] == sector_slots
    for unit, b in ((32, '40990:1'), (31, SLOT_B), (16384, SLOT_B)):
        refused(lambda: tool('allocate', '--backup', backup, '--slot-a', '40961:29', '--slot-b', b,
                             '--allocation-unit-sectors', unit, '--output', out / 'refused-unit.json'))
    assert not (out / 'refused-unit.json').exists()
    mbr = backup.open('rb').read(512)
    unmeasured = {key: value for key, value in recorded.items() if key != 'allocation_unit_sectors'}
    refused(lambda: slots.check_allocation(unmeasured, CARD_SECTORS, mbr))
    legacy = dict(unmeasured, schema=1)
    assert slots.check_allocation(legacy, CARD_SECTORS, mbr) == recorded['slots']
    refused(lambda: slots.check_allocation(dict(legacy, slots=sector_slots), CARD_SECTORS, mbr))
    cases.append('allocate-separates-reported-units-and-keeps-legacy-layout')
    for name, a, b, table in (('slot-in-partition', SLOT_A, '65536:8192', [(0x83, 65536, 65536)]),
                              ('slot-in-boot-area', '32768:8192', SLOT_B, []),
                              ('overlapping-slots', SLOT_A, '40960:8192', []),
                              ('partition-in-boot-area', SLOT_A, SLOT_B, [(0x0c, 8192, 32768)]),
                              ('gpt', SLOT_A, SLOT_B, [(0xee, 1, CARD_SECTORS - 1)])):
        source = card('refuse-%s.img' % name, table)
        refused(lambda: tool('allocate', '--backup', source, '--slot-a', a, '--slot-b', b,
                             '--allocation-unit-sectors', 8192, '--output', out / ('refuse-%s.json' % name)))
        assert not (out / ('refuse-%s.json' % name)).exists()
        cases.append('allocate-refuses-' + name)
    foreign = card('foreign-header.img')
    with foreign.open('r+b') as stream:
        stream.seek(slots.HEADER_SECTORS['B'] * 512)
        stream.write(b'user data')
    refused(lambda: tool('allocate', '--backup', foreign, '--slot-a', SLOT_A, '--slot-b', SLOT_B,
                         '--allocation-unit-sectors', 8192, '--output', out / 'refuse-foreign.json'))
    link = out / 'backup-link.img'
    link.symlink_to(backup.name)
    refused(lambda: tool('allocate', '--backup', link, '--slot-a', SLOT_A, '--slot-b', SLOT_B,
                         '--allocation-unit-sectors', 8192, '--output', out / 'refuse-link.json'))
    refused(lambda: tool('verify', '--card-image', out, '--allocation-unit-sectors', 8192))
    cases.append('allocate-refuses-foreign-header-symlink-and-directory')

    payloads = {}
    for name, size in (('image1', 9000), ('asset1', 5000), ('image2', 4100), ('asset2', 700)):
        payloads[name] = bytes((i * 7 + size) & 255 for i in range(size))
        (out / name).write_bytes(payloads[name])

    def plan(source, number, name, *extra):
        tool('plan', '--allocation', allocation, '--card-image', source,
             '--image', '%s@0x41000000' % (out / ('image%d' % number)), '--entry', '0x41000100',
             '--asset', '%s@0x44000000' % (out / ('asset%d' % number)), *extra, '--output', out / name)
        return out / name / 'plan.json'

    # A released card may have unrelated data at both headers. Capture the
    # previous bytes even when all zero, including the last payload sector.
    from storage_bounds import scratch_mbr
    capacity = 124735488
    old = b'x' * 512
    monitor = bytearray(3 * 512)
    monitor[1288:1296] = b'SSAU0001'
    records = {0: scratch_mbr(capacity), 16384: old, 49152: old,
               **{32800 + i: monitor[i*512:(i+1)*512] for i in range(3)},
               **{65536 + i: bytes(512) for i in range(18)}}

    def capture(name, data):
        path = out / name
        path.write_bytes(b''.join(struct.pack('<Q', i) + data[i] for i in sorted(data)))
        return path

    model = out / 'scratch.img'
    wide = ('plan', '--scratch-sectors', capacity, '--allocation-unit-sectors', 16384,
            '--image', '%s@0x41000000' % (out / 'image1'), '--entry', '0x41000100')
    scratch = (*wide, '--card-image', model, '--output', out / 'scratch')
    last = records.pop(65553)
    partial = capture('partial.bin', records)
    refused(lambda: tool(*scratch, '--capture', partial))
    assert not model.exists()
    tool(*scratch, '--capture', partial, '--capture', capture('last.bin', {65553: last}))
    planned = json.loads((out / 'scratch/plan.json').read_text())
    assert [w['previous_sha256'] for w in planned['writes']] == [slots.sha(bytes(18*512)), slots.sha(old)]
    with model.open('rb') as image:
        image.seek(49152 * 512)
        assert image.read(512) == old and model.stat().st_size == capacity * 512
    # With a valid A header, missing A data cannot justify overwriting A.
    records[49152] = (out / 'scratch/header.bin').read_bytes()
    from harness import refused as expect_refusal
    expect_refusal(lambda: slots.inspect(records, capacity, 16384), 'Missing captured sector 65553')
    cases.append('scratch-planning-requires-captured-preimages')

    # A serving B:2 and a pending A:3. An absent fallback sector cannot
    # stand for zeros. Bytes after its last partial extent are padding.
    records[65553] = last
    data = payloads['image2']
    image = {'first_sector': 98304, 'bytes': len(data), 'load': 0x41000000,
             'kind': slots.IMAGE, 'sha256': slots.sha(data)}
    records[16384] = slots.pack_header('B', 2, 0x41000100, [image], BUILD_ID, slots.AUTONOMOUS)
    candidate = out / 'scratch-trial'
    pending = (*wide, '--card-image', out / 'pending.img', '--output', candidate, '--compatible-with', 'B:2')
    refused(lambda: tool(*pending, '--capture', capture('missing-peer.bin', records)))
    assert not candidate.exists()
    for n in range(slots.sectors(len(data))):
        records[98304 + n] = data[512*n:512*(n+1)].ljust(512, b'x')
    tool(*pending, '--capture', capture('both.bin', records))
    intent = json.loads((candidate / 'plan.json').read_text())
    assert intent['fallback'] == slots.fallback_binding(records, capacity, 16384, 'B') == {
        'slot': 'B', 'generation': 2, 'header_sha256': slots.sha(records[16384])}
    assert [w['first_sector'] for w in intent['writes']] == [65536, 49152]
    state, parsed = slots.check_header((candidate / 'header.bin').read_bytes(), 'A', capacity, unit=16384)
    assert state == 'pending' and parsed['generation'] == 3
    cases.append('scratch-trial-binds-serving-peer-from-captured-sectors')

    # Failed A:3 never confirmed. Retain B:2, even if the pending image
    # no longer matches its header, and never reuse the failed generation.
    replacement = out / 'replacement'
    retry = (*wide, '--card-image', out / 'replacement.img', '--output', replacement)
    peer = ('--compatible-with', 'B:2')
    target = ('--replace-pending', 'A:3')
    refused(lambda: tool(*retry, *peer, *target, '--capture', out / 'both.bin'))
    records[49152] = (candidate / 'header.bin').read_bytes()
    previous = capture('failed.bin', records)
    refused(lambda: tool(*retry, *target, '--capture', previous))
    refused(lambda: tool(*retry, *peer, '--replace-pending', 'A:2', '--capture', previous))
    refused(lambda: tool(*retry, *peer, '--replace-pending', 'B:3', '--capture', previous))
    records[49152] = slots.pack_header('A', slots.MASK64, parsed['entry'], parsed['extents'], BUILD_ID,
                                      slots.AUTONOMOUS | slots.PENDING)
    refused(lambda: tool(*retry, *peer, '--replace-pending', 'A:%d' % slots.MASK64,
                         '--capture', capture('last-generation.bin', records)))
    tool(*retry, *peer, *target, '--capture', previous)
    newer = json.loads((replacement / 'plan.json').read_text())
    assert newer['fallback'] == intent['fallback'] and newer['before']['selected'] == 'B'
    assert newer['writes'][1]['previous_sha256'] == intent['writes'][1]['sha256']
    state, parsed = slots.check_header((replacement / 'header.bin').read_bytes(), 'A', capacity, unit=16384)
    assert state == 'pending' and parsed['generation'] == 4
    cases.append('explicitly-replace-only-the-named-pending-generation')

    # A synthetic container exercises only the manifest extents, not boot0.
    container = bytearray(20 << 20)
    boot0, package = os.urandom(245760), os.urandom(16384 + 1024)
    container[8192:8192 + len(boot0)] = boot0
    container[16793600:16793600 + len(package)] = package
    (out / 'synthetic.microsd-monitor-container.bin').write_bytes(container)
    manifest = {'kind': 'a733-microsd-monitor-container',
                'files': {'microsd-monitor-container.bin': {
                    'bytes': len(container), 'sha256': hashlib.sha256(container).hexdigest()}},
                'card_writes': [
                    {'name': 'boot0', 'offset': 8192, 'bytes': len(boot0),
                     'sha256': hashlib.sha256(boot0).hexdigest()},
                    {'name': 'monitor-package', 'offset': 16793600, 'bytes': len(package),
                     'sha256': hashlib.sha256(package).hexdigest()}]}
    (out / 'synthetic.manifest.json').write_text(json.dumps(manifest))

    working = out / 'working.img'
    shutil.copyfile(backup, working)
    first = plan(working, 1, 'plan-1', '--container', out / 'synthetic.manifest.json')
    plan_1 = json.loads(first.read_text())
    assert plan_1['slot'] == 'A' and plan_1['generation'] == 1
    assert [w['name'] for w in plan_1['writes']] == ['payload', 'header', 'boot0', 'monitor-package']
    assert verify(working)['selected'] is None
    tool('apply', '--plan', first, '--card-image', working)
    state = verify(working)
    assert state['selected'] == 'A' and state['slots']['B']['header'] == 'absent'
    data = working.read_bytes()
    assert data[8192:8192 + len(boot0)] == boot0
    assert data[16793600:16793600 + len(package)] == package
    assert data[:512] == backup.read_bytes()[:512]
    cases.append('install-slot-a-then-monitor-extents-only')

    # Every planned slot carries the autonomous-boot flag (power-plan D3), whatever its image, and the option is gone.
    flagged = out / 'flagged.img'
    shutil.copyfile(working, flagged)
    refused(lambda: plan(flagged, 2, 'plan-flag-refused', '--autonomous'))
    assert not (out / 'plan-flag-refused').exists()
    assert plan_1['autonomous'] and struct.unpack_from('<I', (first.parent / 'header.bin').read_bytes(), 36)[0] == slots.AUTONOMOUS
    tool('plan', '--allocation', allocation, '--card-image', flagged, '--image', '%s@0x41000000' % (out / 'image2'),
         '--entry', '0x41000100', '--asset', '%s@0x44000000' % (out / 'asset2'), '--output', out / 'plan-flag')
    plan_flag = json.loads((out / 'plan-flag/plan.json').read_text())
    assert plan_flag['autonomous'] and plan_flag['slot'] == 'B'
    header = (out / 'plan-flag/header.bin').read_bytes()
    assert struct.unpack_from('<I', header, 36)[0] == slots.AUTONOMOUS
    tool('apply', '--plan', out / 'plan-flag/plan.json', '--card-image', flagged)
    assert verify(flagged)['selected'] == 'B'
    cases.append('every-slot-autonomous')

    # The header carries the image's build ID (bytes 448..479), which stage 2 copies into the OS contract. A plan names
    # it with exactly one of --build-id and --elf, and refuses a zero or short one.
    assert plan_flag['build_id'] == BUILD_ID.hex() and header[slots.BUILD_ID] == BUILD_ID
    assert verify(flagged)['selected'] == 'B' and slots.check_header(header, 'B', CARD_SECTORS)[1]['build_id'] == BUILD_ID.hex()
    for name, extra, build_id in (('none', [], None), ('zero', [], '00' * 32), ('short', [], 'ab' * 31),
                                  ('both', ['--elf', out / 'image1'], BUILD_ID.hex())):
        refused(lambda: tool('plan', '--allocation', allocation, '--card-image', working,
                             '--image', '%s@0x41000000' % (out / 'image1'), '--entry', '0x41000100', *extra,
                             '--output', out / ('plan-build-id-' + name), build_id=build_id))
        assert not (out / ('plan-build-id-' + name)).exists(), name
    # From an ELF the ID is the 32 bytes that the flat image holds at the symbol a733_smp_build_id. The object file
    # here places the symbol at an offset of its section, so the image is read as loaded at address 0.
    source = out / 'build-id.c'
    source.write_text('const unsigned char pad[64] = {1};\nconst unsigned char a733_smp_build_id[32] = {%s};\n'
                      'const unsigned char a733_short_id[16] = {2};\n' % ', '.join(str(b) for b in BUILD_ID))
    subprocess.run([str(CLANG), '-c', '-fno-common', str(source), '-o', str(out / 'build-id.o')], check=True, env=environment())
    flat = bytes(64) + BUILD_ID + bytes(64)
    assert slots.elf_build_id(out / 'build-id.o', flat, 0) == BUILD_ID
    refused(lambda: slots.elf_build_id(out / 'build-id.o', flat[:80], 0))      # the symbol lies beyond the image
    refused(lambda: slots.elf_build_id(out / 'build-id.o', flat, 0x1000))      # and below its load address
    slots.BUILD_ID_SYMBOL = 'a733_short_id'
    refused(lambda: slots.elf_build_id(out / 'build-id.o', flat, 0))           # not 32 bytes
    slots.BUILD_ID_SYMBOL = 'a733_absent_id'
    refused(lambda: slots.elf_build_id(out / 'build-id.o', flat, 0))
    slots.BUILD_ID_SYMBOL = 'a733_smp_build_id'
    # A sparse image holds the symbol in any one of its extents, never across two or in a gap.
    assert slots.elf_build_id(out / 'build-id.o', [(bytes(16), 0x1000), (flat, 0)], 0) == BUILD_ID
    assert slots.elf_build_id(out / 'build-id.o', [(flat, 0), (bytes(16), 0x1000)], 0) == BUILD_ID
    refused(lambda: slots.elf_build_id(out / 'build-id.o', [(flat[:80], 0), (flat[80:], 80)], 0))
    cases.append('build-id-from-argument-or-elf')

    # An install that stopped after its header must be resumed: planning the
    # same contents again would overwrite the slot that holds the old image.
    partial = out / 'partial.img'
    shutil.copyfile(backup, partial)
    container_plan = plan(partial, 1, 'plan-partial', '--container', out / 'synthetic.manifest.json')
    tool('apply', '--plan', container_plan, '--card-image', partial, '--stop-after', 'header')
    assert verify(partial)['selected'] == 'A'
    assert partial.read_bytes()[8192:8192 + len(boot0)] != boot0
    refused(lambda: plan(partial, 1, 'plan-partial-again', '--container', out / 'synthetic.manifest.json'))
    assert not (out / 'plan-partial-again').exists()
    tool('apply', '--plan', container_plan, '--card-image', partial)
    data = partial.read_bytes()
    assert data[8192:8192 + len(boot0)] == boot0 and data[16793600:16793600 + len(package)] == package
    cases.append('interrupted-install-refuses-replan-and-resumes')

    def forged_header(name, generation, shift):
        path = out / name
        shutil.copyfile(working, path)
        extents = [dict(e, first_sector=e['first_sector'] + shift) for e in plan_1['extents']]
        with path.open('r+b') as stream:
            if shift:
                stream.seek(40960 * 512)
                region = stream.read(8192 * 512)
                stream.seek((40960 + shift) * 512)
                stream.write(region)
            stream.seek(slots.HEADER_SECTORS['A'] * 512)
            stream.write(slots.pack_header('A', generation, plan_1['entry'], extents, BUILD_ID))
        assert verify(path)['selected'] == 'A'
        return path

    # A valid header whose extents lie in the standby region keeps that region.
    foreign_extent = forged_header('foreign-extent.img', 1, 8192)
    refused(lambda: plan(foreign_extent, 2, 'plan-foreign-extent'))
    assert not (out / 'plan-foreign-extent').exists()
    cases.append('plan-refuses-standby-region-used-by-valid-header')
    legacy_card = forged_header('legacy-slot.img', 1, 0)
    refused(lambda: plan(legacy_card, 2, 'legacy-trial', '--compatible-with', 'A:1'))
    update = plan(legacy_card, 2, 'legacy-update')
    tool('apply', '--plan', update, '--card-image', legacy_card)
    assert verify(legacy_card)['selected'] == 'B'
    cases.append('nonautonomous-fallback-allows-ordinary-update-only')
    # Values that do not fit the 64-bit header fields refuse without a traceback.
    last = forged_header('last-generation.img', slots.MASK64, 0)
    refused(lambda: plan(last, 2, 'plan-last-generation'))
    refused(lambda: tool('plan', '--allocation', allocation, '--card-image', working,
                         '--image', '%s@0x41000000' % (out / 'image2'), '--entry', hex(1 << 64),
                         '--output', out / 'plan-wide-entry'))
    refused(lambda: tool('plan', '--allocation', allocation, '--card-image', working,
                         '--image', '%s@%#x' % (out / 'image2', 1 << 64), '--entry', '0x41000000',
                         '--output', out / 'plan-wide-load'))
    assert not any((out / n).exists() for n in ('plan-last-generation', 'plan-wide-entry', 'plan-wide-load'))
    cases.append('plan-refuses-64-bit-overflow-cleanly')

    second = plan(working, 2, 'plan-2')
    plan_2 = json.loads(second.read_text())
    assert plan_2['slot'] == 'B' and plan_2['generation'] == 2 and plan_2['before']['selected'] == 'A'
    assert plan_1['provision_sha256'] == slots.sha(bytes(512))
    assert plan_2['fallback_sha256'] == slots.sha((first.parent / 'header.bin').read_bytes())
    for path, field in ((first, 'provision_sha256'), (second, 'fallback_sha256')):
        unbound = json.loads(path.read_text())
        del unbound[field]
        old = path.parent / 'old.json'
        old.write_text(json.dumps(unbound))
        with patch.object(os, 'pwrite', side_effect=AssertionError('unbound write')):
            refused(lambda: tool('apply', '--plan', old, '--card-image', working))
    # Work on the same slot pair as ordinary plan/apply below.
    trial = out / 'trial.img'
    shutil.copyfile(working, trial)

    def stage(fallback='A:1', number=2):
        tool('stage', '--allocation', allocation, '--card-image', trial, '--compatible-with', fallback,
             '--image', '%s@0x41000000' % (out / ('image%d' % number)), '--entry', '0x41000100',
             '--asset', '%s@0x44000000' % (out / ('asset%d' % number)))

    rtc = slots.TrialState()

    def boot(run=None):
        return slots.trial_boot(trial, recorded, rtc, run)

    def once(run):
        rtc.once = ('B', 2)
        return boot(run)

    refused(lambda: stage('A:2'))
    option = ('--compatible-with', 'A:1')
    refused(lambda: plan(trial, 2, 'trial-container', *option, '--container', out / 'synthetic.manifest.json'))
    refusal = 'trial-refused'
    refused(lambda: plan(trial, 2, refusal, '--compatible-with', 'A:2'))
    intent = plan(trial, 2, 'trial-plan', *option)
    pending = json.loads(intent.read_text())
    assert pending['fallback'] == {'slot': 'A', 'generation': 1,
                                   'header_sha256': slots.sha((first.parent / 'header.bin').read_bytes())}
    refused(lambda: tool('apply', '--plan', intent, '--card-image', trial))
    del pending['fallback']
    stripped = intent.parent / 'stripped.json'
    stripped.write_text(json.dumps(pending))
    refused(lambda: tool('apply', '--plan', stripped, '--card-image', trial))
    assert verify(trial) == verify(working)
    stage()
    with trial.open('rb') as stream:
        for w in pending['writes']:
            stream.seek(w['first_sector'] * 512)
            assert stream.read(w['sectors'] * 512) == (intent.parent / w['file']).read_bytes()
    refused(stage)
    refused(lambda: plan(trial, 2, refusal, *option))
    refused(lambda: plan(trial, 2, refusal))
    cases.append('trial-plan-matches-offline-stage-and-refuses-unguarded-application')
    state = verify(trial)
    assert state['selected'] == 'A' and state['slots']['B'] == {
        'header': 'pending', 'generation': 2, 'load': 'none', 'extent': 0}
    assert boot() == 'A'  # Staging alone requests nothing.
    rtc.once = ('B', 1)
    assert boot() == 'A' and rtc.once is None

    def ready(identity):
        assert identity[:2] == ('B', 2) and rtc.once is None
        assert verify(trial) == state
        return slots.TrialReport(identity, progress=False, healthy=True)

    damage = plan_1['extents'][-1]['first_sector'] * 512 + 100  # Slot A asset.

    def flip(path, offset=damage):
        with path.open('r+b') as stream:
            stream.seek(offset)
            value = stream.read(1)[0]
            stream.seek(offset)
            stream.write(bytes([value ^ 0x40]))

    # The candidate still loads, but a stall would leave no usable image.
    flip(trial)
    expect_refusal(lambda: once(ready), 'Trial fallback payload')
    assert rtc.running is None and rtc.once is None
    flip(trial)
    with patch.object(os, 'pwrite', side_effect=AssertionError('write before confirmation')):
        assert once(ready) == 'B'
        first_attempt = rtc.running
        assert boot() == 'A' and rtc.previous_worker is None
        # A fresh request for the identical image must reject old progress.
        assert once(lambda current: slots.TrialReport(first_attempt, True, True)) == 'B'
        assert rtc.running != first_attempt and boot() == 'A'
        assert once(lambda current: slots.TrialReport(('A', 2, current[2]), True, True)) == 'B'
        assert once(lambda current: slots.TrialReport(('B', 1, current[2]), True, True)) == 'B'
    damage_b = plan_2['extents'][0]['first_sector'] * 512
    flip(trial, damage_b)
    assert once(ready) == 'A' and rtc.once is None
    flip(trial, damage_b)
    assert boot() == 'A'
    cases.append('read-only-one-shot-trial')

    supervisor = importlib.import_module('resident-completion').build(out / 'supervisor')

    def supervised(identity, mode):
        result = subprocess.check_output([supervisor, str(mode), *map(str, identity)], env=environment(), text=True)
        slot, generation, attempt, completed, healthy, worker = result.split()
        return slots.TrialReport((slot, int(generation), int(attempt)), int(completed) > 0,
                                 bool(int(healthy)), int(worker))

    assert once(lambda current: supervised(current, 8)) == 'B'
    failed = rtc.report
    assert failed.progress and not failed.healthy and failed.worker
    assert boot() == 'A' and rtc.previous_worker == (*failed.identity, failed.worker)
    assert boot() == 'A' and rtc.previous_worker is None
    assert once(ready) == 'B'
    rtc.report = failed  # A retained stop from a different attempt.
    assert boot() == 'A' and rtc.previous_worker is None
    assert once(ready) == 'B'
    rtc = slots.TrialState()  # Complete loss of RTC power.
    assert boot() == 'A' and rtc.previous_worker is None
    cases.append('worker-stop-bound-to-previous-attempt')

    def confirm(current):
        return supervised(current, 10)

    with patch.object(os, 'pwrite', return_value=512):
        expect_refusal(lambda: once(confirm), 'Trial header readback failed')
    assert boot() == 'A'
    # Interrupt publication after the flags change but before the digest.
    write = os.pwrite
    with patch.object(os, 'pwrite', lambda fd, data, offset: write(fd, data[:480], offset)):
        expect_refusal(lambda: once(confirm), 'Short card image write')
    rtc = slots.TrialState()
    assert boot() == 'A' and verify(trial)['slots']['B']['header'] == 'digest'
    stage()
    assert once(confirm) == 'B'
    rtc = slots.TrialState()
    assert verify(trial)['selected'] == 'B' and boot() == 'B'
    # Damaged A would take priority on a tie as soon as its payload revived.
    with trial.open('r+b') as stream:
        stream.seek(slots.HEADER_SECTORS['A'] * 512)
        stream.write(slots.pack_header('A', 2, plan_1['entry'], plan_1['extents'], BUILD_ID, slots.AUTONOMOUS))
        stream.seek(plan_1['extents'][0]['first_sector'] * 512)
        stream.write(b'bad')
    assert verify(trial)['selected'] == 'B'
    refused(lambda: stage('B:2', 1))
    refused(lambda: plan(trial, 1, refusal, '--compatible-with', 'B:2'))
    assert not (out / refusal).exists()
    cases.append('single-use-trial-requires-live-progress')

    tool('apply', '--plan', second, '--card-image', working, '--stop-after', 'payload')
    state = verify(working)
    assert state['selected'] == 'A' and state['slots']['B']['header'] == 'absent'
    cases.append('interrupted-before-header-keeps-slot-a')
    tool('apply', '--plan', second, '--card-image', working)
    state = verify(working)
    assert state['selected'] == 'B' and state['slots']['A']['header'] == 'valid'
    cases.append('resumed-header-commit-selects-slot-b')

    # B is no longer the empty peer recorded at first installation.
    refused(lambda: tool('apply', '--plan', first, '--card-image', working))
    third = plan(working, 2, 'plan-3', '--asset', '%s@0x45000000' % (out / 'asset1'))
    assert json.loads(third.read_text())['slot'] == 'A'
    flip(working)
    before = working.read_bytes()
    refused(lambda: tool('apply', '--plan', third, '--card-image', working))
    assert working.read_bytes() == before
    cases.append('changed-image-refused-before-any-write')
    refused(lambda: tool('rollback', '--card-image', working, '--allocation', allocation, '--output', out / 'rollback-refused'))
    assert not (out / 'rollback-refused').exists()
    cases.append('rollback-refuses-damaged-previous-slot')

    flip(working)
    slot_b = working.read_bytes()[49152 * 512:57344 * 512]
    rollback = out / 'rollback'
    tool('rollback', '--card-image', working, '--allocation', allocation, '--output', rollback)
    assert [w['name'] for w in json.loads((rollback / 'plan.json').read_text())['writes']] == ['invalidate-B']

    def apply_rollback():
        slots.apply(argparse.Namespace(plan=rollback / 'plan.json', card_image=working, stop_after=None))

    flip(working)
    expect_refusal(apply_rollback, 'Slot A failed fallback verification')
    assert verify(working)['selected'] == 'B'
    flip(working)
    # A valid replacement at the same generation is a different fallback.
    with working.open('r+b', buffering=0) as stream:
        stream.seek(slots.HEADER_SECTORS['A'] * 512)
        stream.write(slots.pack_header('A', 1, plan_1['entry'], plan_1['extents'], BUILD_ID[::-1], slots.AUTONOMOUS))
        expect_refusal(apply_rollback, 'Fallback changed since planning')
        stream.seek(slots.HEADER_SECTORS['A'] * 512)
        stream.write((first.parent / 'header.bin').read_bytes())
    cases.append('rollback-rechecks-fallback-before-invalidation')
    tool('apply', '--plan', rollback / 'plan.json', '--card-image', working)
    state = verify(working)
    assert state['selected'] == 'A' and state['slots']['B']['header'] == 'absent'
    assert working.read_bytes()[49152 * 512:57344 * 512] == slot_b
    cases.append('rollback-invalidates-active-header-only')
    with patch.object(os, 'pwrite', side_effect=AssertionError('stale plan wrote a sector')):
        refused(lambda: tool('apply', '--plan', third, '--card-image', working, '--stop-after', 'payload'))
    assert verify(working) == state
    cases.append('stale-update-after-rollback-cannot-overwrite-the-only-bootable-slot')

    changed = out / 'changed-table.img'
    shutil.copyfile(working, changed)
    with changed.open('r+b') as stream:
        stream.seek(446 + 8)
        stream.write(struct.pack('<I', 65537))
    refused(lambda: plan(changed, 2, 'plan-changed-table'))
    refused(lambda: tool('plan', '--allocation', allocation, '--card-image', working,
                         '--image', '%s@0x41000000' % (out / 'image1'), '--entry', '0x41000000',
                         *sum((['--asset', '%s@%#x' % (out / 'asset1', 0x44000000 + i * 0x100000)]
                               for i in range(6)), []), '--output', out / 'plan-too-many'))
    big = out / 'big.bin'
    big.write_bytes(bytes(8192 * 512 + 1))
    refused(lambda: tool('plan', '--allocation', allocation, '--card-image', working,
                         '--image', '%s@0x41000000' % big, '--entry', '0x41000000',
                         '--output', out / 'plan-big'))
    refused(lambda: tool('plan', '--allocation', allocation, '--card-image', working,
                         '--image', '%s@0x41000000' % (out / 'image1'), '--entry', '0x41003000',
                         '--output', out / 'plan-entry'))
    cases.append('plan-refuses-changed-table-extent-count-size-and-entry')

    # Header admission mirrors the loader; each case changes one rule.
    extents = [{'first_sector': 40960, 'bytes': 4096, 'load': 0x41000000, 'kind': 1, 'sha256': '00' * 32}]
    good = slots.pack_header('A', 5, 0x41000000, extents, BUILD_ID)
    assert slots.check_header(good, 'A', CARD_SECTORS)[0] == 'valid'
    assert slots.check_header(good, 'B', CARD_SECTORS)[0] == 'fields'
    # Pending is admitted only alongside the autonomous flag.
    state, parsed = slots.check_header(slots.pack_header('A', 5, 0x41000000, extents, BUILD_ID, slots.AUTONOMOUS), 'A', CARD_SECTORS)
    assert state == 'valid' and parsed['autonomous'] and not slots.check_header(good, 'A', CARD_SECTORS)[1]['autonomous']
    assert slots.check_header(bytes(512), 'A', CARD_SECTORS)[0] == 'absent'

    def resealed(offset, value):
        raw = bytearray(good)
        raw[offset:offset + len(value)] = value
        raw[480:] = hashlib.sha256(raw[:480]).digest()
        return bytes(raw)

    for name, raw in (('version', resealed(8, struct.pack('<I', 2))),
                      ('inverse', resealed(24, struct.pack('<Q', 5))),
                      ('no-build-id', resealed(448, bytes(32))),
                      ('unused-extent', resealed(128 + 8, b'\x01')),
                      ('asset-kind-first', resealed(64 + 24, struct.pack('<I', 2))),
                      ('boot-area', resealed(64, struct.pack('<Q', 40959))),
                      ('beyond-card', resealed(64, struct.pack('<Q', CARD_SECTORS - 7))),
                      ('below-window', resealed(64 + 16, struct.pack('<Q', 0x40fff000))),
                      ('entry', resealed(40, struct.pack('<Q', 0x41001000))),
                      ('unknown-flag', resealed(36, struct.pack('<I', 2)))):
        assert slots.check_header(raw, 'A', CARD_SECTORS)[0] == 'fields', name
    assert slots.check_header(good[:16] + b'\x04' + good[17:], 'A', CARD_SECTORS)[0] == 'digest'
    overlap = extents + [{'first_sector': 40968, 'bytes': 100, 'load': 0x41000800, 'kind': 2, 'sha256': '00' * 32}]
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, overlap, BUILD_ID), 'A', CARD_SECTORS)[0] == 'fields'
    cases.append('header-rules-match-loader')

    # The application image area: extents of kind 3 after extent 0, loaded inside app_area; never extent 0, never
    # outside the area, never overlapping another extent in memory or on the card. Stage 2 admits as many as the header
    # holds after extent 0, and so does the host tool (AREA_EXTENTS).
    area_base, area_limit = slots.AREA_BASE, slots.AREA_LIMIT
    area = extents + [{'first_sector': 40968, 'bytes': 3 << 21, 'load': area_base, 'kind': slots.AREA, 'sha256': '00' * 32}]
    state, parsed = slots.check_header(slots.pack_header('A', 5, 0x41000000, area, BUILD_ID), 'A', CARD_SECTORS)
    assert state == 'valid' and parsed['extents'][1]['kind'] == slots.AREA, state
    tail = [{'first_sector': 40968, 'bytes': 4096, 'load': area_limit - 4096, 'kind': slots.AREA, 'sha256': '00' * 32}]
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, extents + tail, BUILD_ID), 'A', CARD_SECTORS)[0] == 'valid'
    second = area + [{'first_sector': 60000, 'bytes': 4096, 'load': area_base + (8 << 20), 'kind': slots.AREA, 'sha256': '00' * 32}]
    second_state = 'valid' if getattr(slots, 'AREA_EXTENTS', 1) > 1 else 'fields'
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, second, BUILD_ID), 'A', CARD_SECTORS)[0] == second_state
    for name, wrong in (('second-area-overlap', area + [dict(second[-1], load=area_base + (4 << 20))]),
                        ('area-first', [dict(area[1], first_sector=40960), dict(extents[0], first_sector=60000)]),
                        ('below-area', extents + [dict(area[1], load=area_base - 4096)]),
                        ('above-area', extents + [dict(tail[0], load=area_limit - 4095)]),
                        ('asset-in-area', extents + [dict(area[1], kind=slots.ASSET)]),
                        ('area-in-load-window', extents + [dict(area[1], load=0x44000000, bytes=4096)]),
                        ('area-card-overlap', extents + [dict(area[1], first_sector=40960)]),
                        ('unknown-kind', extents + [dict(area[1], kind=4)])):
        entry = 0x41000000 if name != 'area-first' else area_base
        assert slots.check_header(slots.pack_header('A', 5, entry, wrong, BUILD_ID), 'A', CARD_SECTORS)[0] == 'fields', name
    (out / 'area1').write_bytes(bytes(range(256)) * 64)
    tool('plan', '--allocation', allocation, '--card-image', working,
         '--image', '%s@0x41000000' % (out / 'image1'), '--entry', '0x41000100',
         '--asset', '%s@0x44000000' % (out / 'asset1'), '--area', '%s@%#x' % (out / 'area1', area_base),
         '--output', out / 'plan-area')
    planned = json.loads((out / 'plan-area' / 'plan.json').read_text())
    assert [(e['kind'], e['load']) for e in planned['extents']] == [(1, 0x41000000), (2, 0x44000000), (3, area_base)], planned
    refused(lambda: tool('plan', '--allocation', allocation, '--card-image', working,
                         '--image', '%s@0x41000000' % (out / 'image1'), '--entry', '0x41000100',
                         '--area', '%s@%#x' % (out / 'area1', area_limit - 4096), '--output', out / 'plan-area-beyond'))
    cases.append('area-extent-rules-match-loader')

    # Stage 2 admits an area extent in every header entry after extent 0 (AREA_EXTENTS), so a plan with two is written.
    # A tool limited to fewer (area_extents) refuses the header that exceeds it; the extents stay disjoint in memory and
    # on the card, and the same rules hold for each.
    tool('plan', '--allocation', allocation, '--card-image', working,
         '--image', '%s@0x41000000' % (out / 'image1'), '--entry', '0x41000100',
         '--area', '%s@%#x' % (out / 'area1', area_base), '--area', '%s@%#x' % (out / 'area1', area_base + (2 << 20)),
         '--output', out / 'plan-two-areas')
    assert [e['kind'] for e in json.loads((out / 'plan-two-areas' / 'plan.json').read_text())['extents']] == [1, 3, 3]
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, second, BUILD_ID), 'A', CARD_SECTORS)[0] == 'valid'
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, second, BUILD_ID), 'A', CARD_SECTORS, area_extents=1)[0] == 'fields'
    third = second + [dict(second[2], first_sector=70000, load=area_base + (12 << 20))]
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, third, BUILD_ID), 'A', CARD_SECTORS, area_extents=2)[0] == 'fields'
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, third, BUILD_ID), 'A', CARD_SECTORS, area_extents=3)[0] == 'valid'
    overlap_area = second[:2] + [dict(second[2], load=area_base + 4096, first_sector=70000)]
    assert slots.check_header(slots.pack_header('A', 5, 0x41000000, overlap_area, BUILD_ID), 'A', CARD_SECTORS, area_extents=2)[0] == 'fields'
    # Sparse runtime and area together, as `apps/os/card.py prepare` plans them: the image, two
    # further runtime extents and three area extents fill the six extents of the header, and the build ID may lie in any
    # runtime extent.
    (out / 'rt0').write_bytes(bytes(range(256)) * 16)
    (out / 'rt1').write_bytes(bytes(16) + BUILD_ID + bytes(16))
    (out / 'rt2').write_bytes(b'\x07' * 700)
    for index in range(3):
        (out / ('ar%d' % index)).write_bytes(bytes([index + 1]) * (1000 + index))
    tool('plan', '--allocation', allocation, '--card-image', working, '--image', '%s@0x41000000' % (out / 'rt0'),
         '--entry', '0x41000100', '--asset', '%s@0x41400000' % (out / 'rt1'), '--asset', '%s@0x41600000' % (out / 'rt2'),
         *sum((['--area', '%s@%#x' % (out / ('ar%d' % i), area_base + (i << 21))] for i in range(3)), []),
         '--output', out / 'plan-sparse')
    sparse = json.loads((out / 'plan-sparse' / 'plan.json').read_text())
    assert [(e['kind'], e['load'], e['bytes']) for e in sparse['extents']] == [
        (1, 0x41000000, 4096), (2, 0x41400000, 64), (2, 0x41600000, 700),
        (3, area_base, 1000), (3, area_base + (2 << 20), 1001), (3, area_base + (4 << 20), 1002)], sparse['extents']
    sparse_card = out / 'card-sparse.img'
    shutil.copyfile(working, sparse_card)
    tool('apply', '--plan', out / 'plan-sparse' / 'plan.json', '--card-image', sparse_card)
    assert verify(sparse_card)['selected'] == sparse['slot']
    cases.append('sparse-runtime-and-area-extents')
    log.close()
    (out / 'result.json').write_text(json.dumps({
        'passed': True, 'cases': cases, 'block_devices_opened': False,
        'scope': 'Host slot tool on sparse ordinary files; loader agreement is checked by standalone-boot-loader.py.'},
        indent=2) + '\n')
    print('PASS boot-slot tool:', len(cases), 'cases')


if __name__ == '__main__':
    main()
