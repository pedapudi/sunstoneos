#!/usr/bin/env python3
"""Exercise the ordinary-file card producer with actual OS and stage-2 artifacts.

All board identity and evidence in this check are explicit model fixtures.
Optional prepacked assets carry the real linked application's inputs. The
128 MiB ordinary card has two 20 MiB slots and a preserved 64 MiB partition.
"""
import argparse
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
from types import SimpleNamespace
from unittest.mock import patch
from sd_status_fixture import backup_status
import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/card.py', 'apps/npu-soak/npu.json', 'tools/card-boot.py', 'tools/boot-slots.py', 'tools/storage-update.py',
                'apps/sd-backup-probe/input.py', 'checks/sd_status_fixture.py', 'tools/card_ddr_layout.py',
                'tools/prepare-microsd-boot.py', 'tools/sunstone-image-link.py', 'tools/session_lifetime.py',
                'drivers/clock/a733_cpu_clock.c', 'tools/radio_scan_prepare.py', 'apps/cpu-npu-concurrency/npu.json',
                'tools/storage_bounds.py', 'include/a733_storage_bounds.h', 'drivers/storage/a733_storage_bounds.c',
                'drivers/storage/storage_digest.c']
GATE_RUNS = [[
    '--image', '{elf:card-profile}',
    '--link-check', '{build:card-profile}/os-image/sunstone-a733-os-hello/link-check.json',
    '--cpu-image', '{elf:card-profile}', '--diagnostic-image', '{elf:resident-stop}',
    '--npu-image', '{elf:ret-npu-load}', '--npu', '{source}/apps/cpu-npu-concurrency/npu.json',
    '--bluetooth-image', '{elf:ret-bluetooth-check}',
    '--stage2', '{build:stage2}/a733-stage2.bin', '--stage2-elf', '{elf:stage2}',
    '--boot0', '{cache}/sources/board-boot/boot0_sdcard_orangepizero3w.fex', '--output', '{output}',
]]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


card = module('check_card_producer', 'apps/os/card.py')
slots = module('check_card_slots', 'tools/boot-slots.py')
session_tool = module('check_card_session', 'tools/session.py')
checker = module('check_card_link', 'tools/sunstone-image-link.py')
rows = []


def passed(name):
    rows.append({'name': name, 'passed': True})
    print('PASS', name)


def write(path, data):
    path.write_bytes(data)
    return path


def record(path, data):
    return write(path, (json.dumps(data, indent=2) + '\n').encode())


def fixture(root, args, image=None, link_check=None, card_write=None):
    """With card_write, a function of the card's sector reader that returns the write bounds, the session grants
    card-write with those bounds as its one input; otherwise its one input is ordinary data."""
    root.mkdir()
    image = image or args.image
    linked = checker.check(image)
    if link_check is None:
        link_check = args.link_check if image == args.image else record(root/'link.json', dict(linked, passed=True))
    backup = root/'backup.img'
    with backup.open('xb') as source:
        source.seek((128 << 20)-1)
        source.write(b'\0')
        source.seek(0)
        mbr = bytearray(512)
        struct.pack_into('<B3xII', mbr, 450, 0x0c, 131072, 131072)
        mbr[510:512] = b'\x55\xaa'
        source.write(mbr)
        # The partition's FAT32 boot sector: 32 reserved sectors, two FATs of 1009 sectors, the volume fills the entry.
        boot = bytearray(512)
        struct.pack_into('<BH', boot, 13, 8, 32); boot[16] = 2
        struct.pack_into('<II', boot, 32, 131072, 1009)
        boot[510:512] = b'\x55\xaa'
        source.seek(131072*512)
        source.write(boot)
        source.seek(24576*512)
        source.write(b'preserved stock backup package')
        source.seek((64 << 20)+512)
        source.write(b'preserved existing partition')
    allocation = root/'allocation.json'
    slots.allocate(SimpleNamespace(backup=backup, slot_a='40960:40960', slot_b='81920:40960',
                   allocation_unit_sectors=8192,
                   training_record=None, training_record_a=None, training_record_b=None, output=allocation))
    current = root/'current.img'
    shutil.copyfile(backup, current)
    # One input, which the session tool places; its asset is loaded at the address of the session's input fact.
    if card_write is None:
        inputs, devices = [write(root/'input-0.bin', b'ordinary card input 0\n')], ()
    else:
        with current.open('rb') as source:
            bounds = card_write(lambda sector: (source.seek(sector*512), source.read(512))[1])
        inputs, devices = [write(root/'input-0.bin', bounds)], ('card-write',)
    # A bench card session bounds its run: tools/boot-slots.py refuses a slot session with neither a run time nor
    # usb-device (docs/designs/card-boot.md, rule 3).
    session_tool.build(image, root/'session-build', inputs=inputs, devices=devices, clock_grant=True, run_us=60000000)
    facts = card.host.session_decode((root/'session-build/template/session.bin').read_bytes())['extents'][card.host.INPUTS]
    assets = [(address, (root/'input-0.bin').read_bytes()) for address, _, _ in card.host.INPUT.iter_unpack(facts)]
    asset_files = [write(root/('packed-%d.bin' % index), data) for index, (_, data) in enumerate(assets)]
    raw = bytearray((root/'session-build/template/session.bin').read_bytes())
    decoded = card.host.session_decode(raw)
    struct.pack_into('<2Q', raw, 24, 0, 0)
    words = [1, 2, 3, 4]
    struct.pack_into('<Q', raw, 312, 99)
    raw[320:352] = hashlib.sha256(struct.pack('<4I', *words)).digest()
    evidence = {}
    offsets = dict(card.EVIDENCE)
    offsets.update({name: decoded['offsets'][card.host.THERMAL]+offset for name, offset in card.THERMAL_EVIDENCE.items()})
    for name, offset in offsets.items():
        data = ('MODEL cold reset evidence\n' if name in ('qualification', 'recovery') else 'MODEL '+name+'\n').encode()
        path = write(root/(name+'.evidence'), data)
        raw[offset:offset+32] = hashlib.sha256(data).digest()
        evidence[name] = {'path': path.name, 'sha256': card.sha(data)}
    policy = {'schema': card.POLICY, 'scope': card.SCOPE, 'evidence_class': 'model-fixture',
              'identity': 'model-card-fixture', 'target': {'port': '3-1', 'sysfs': '/MODEL/3-1'},
              'sid_words': words, 'sid_authority': 99, 'image_sha256': card.sha(image.read_bytes()),
              'stage2_sha256': card.sha(args.stage2.read_bytes()), 'evidence': evidence}
    if card.host.CPU_GRANT in decoded['offsets']:
        offset = decoded['offsets'][card.host.CPU_GRANT]
        raw[offset+32:offset+48] = bytes(16)
        raw[offset+64:offset+96] = bytes(32)
        b1 = {'schema': 'a733-os-cpu-clock-b1-v1', 'passed': True, 'identity': policy['identity'], 'port': '3-1',
              'grant_clusters': 0, 'pattern_lfm_clear': True, 'sid_word': 0x0400,
              'dcdc3_mv': 800, 'dcdc5_mv': 800, 'modeled': True, 'physical_authority': False}
        b1_path = record(root/'cpu-b1.json', b1)
        evidence['cpu_b1'] = {'path': b1_path.name, 'sha256': card.sha(b1_path.read_bytes())}
        vendor = card.vendor_cpu_points(b1['sid_word'])
        clusters, little, big = struct.unpack_from('<3I', raw, offset+48)
        policy['cpu'] = {'clusters': clusters, 'max_mhz': [little, big], 'vendor_mv': [p['mv'] for p in vendor['points']],
                         'bin_column': vendor['bin_column']}
    policy['canonical_session_sha256'] = card.sha(card.canonical_session(raw))
    raw_path = write(root/'cold-session.bin', raw)
    policy_path = record(root/'policy.json', policy)
    card_identity = {'kind': 1, 'host': 0, 'cid': [11, 22, 33, 44],
                     'sectors': (128 << 20)//512, 'target': policy['target']}
    identified = record(root/'card.json', card_identity)
    sd_status_report = write(root/'status.bin', backup_status(card_identity, 9, 8192))
    return SimpleNamespace(image=image, link_check=link_check, session=raw_path, policy=policy_path,
                           stage2=args.stage2, stage2_elf=args.stage2_elf, boot0=args.boot0, packer=None,
                           allocation=allocation, backup=backup, card_image=current, card=identified, sd_status_report=sd_status_report,
                           asset=[str(path)+'@'+hex(load) for path, (load, _) in zip(asset_files, assets)],
                           output=root/'bundle', model_fixture=True)


def refusal(base, root, name, changes=None, session_edit=None, policy_edit=None, report_edit=None):
    args = copy.copy(base)
    args.output = root/('refuse-'+name)
    if session_edit:
        raw = bytearray(base.session.read_bytes())
        session_edit(raw)
        args.session = write(root/(name+'.session'), raw)
    if policy_edit:
        policy = json.loads(base.policy.read_text())
        policy_edit(policy)
        # Keep relative references rooted beside the model's evidence files.
        args.policy = record(base.policy.parent/(name+'.policy.json'), policy)
    if report_edit:
        report = json.loads(base.link_check.read_text())
        report_edit(report)
        args.link_check = record(root/(name+'.link.json'), report)
    for key, value in (changes or {}).items():
        setattr(args, key, value)
    try:
        card.prepare(args)
    except (ValueError, AssertionError, OSError):
        assert not os.path.lexists(args.output), 'A refusal published the requested bundle directory.'
        passed('refuses-'+name)
    else:
        raise AssertionError('Producer accepted '+name)


def boot_once_real_elf(base):
    """The runner's boot-once admission (tools/board_images.py boot_once_slot) on the real runtime ELF and the slot plan the
    card build wrote: the ELF flattens to the plan's kind 1 extent, and one changed instruction byte at the entry is refused."""
    images = module('check_card_board_images', 'tools/board_images.py')
    plan = base.output/'slot/plan.json'
    runtime = [e for e in json.loads(plan.read_text())['extents'] if e['kind'] == 1]
    # Every chain row has a measured recovery (tools/boot_chain.py), so the image checks decide.
    record = images.boot_once_slot(SimpleNamespace(image=base.image, boot_once_slot=plan))
    assert len(runtime) == 1 and record['runtime_sha256'] == runtime[0]['sha256'] and record['entry'] == 0x41000000, record
    changed = bytearray(base.image.read_bytes())
    phoff = struct.unpack_from('<Q', changed, 32)[0]
    stride, count = struct.unpack_from('<2H', changed, 54)
    for i in range(count):
        kind, _, offset, load, _, size = struct.unpack_from('<II4Q', changed, phoff + i*stride)
        if kind == 1 and load <= 0x41000000 < load + size:
            changed[offset + 0x41000000 - load] ^= 1
            break
    else:
        raise AssertionError('The runtime ELF has no load segment at the entry')
    damaged = write(base.output.parent/'boot-once-damaged.elf', bytes(changed))
    try:images.boot_once_slot(SimpleNamespace(image=damaged, boot_once_slot=plan))
    except ValueError as error:assert 'another image' in str(error), error
    else:raise AssertionError('A boot-once run of an ELF the slot does not hold was admitted')
    passed('boot-once-slot-admits-the-real-runtime-elf-only')


def end_to_end(base, root):
    result = card.prepare(base)
    assert result['physical_qualified'] is False and result['evidence_class'] == 'model-fixture'
    area = card.flat_area(base.image)
    expected_area = [] if area is None else [(area[0], len(area[1]), card.sha(area[1]))]
    assert [(e['load'], e['bytes'], e['sha256']) for e in result['extents'] if e['kind'] == slots.AREA] == expected_area
    assert len(result['extents']) == 2 + len(base.asset) + len(expected_area)
    assert result['card_cid'] == [11, 22, 33, 44] and result['target']['port'] == '3-1'
    assert result['original_backup'] == json.loads(base.allocation.read_text())['backup']
    assert result['cpu_authority'] == (card.host.CPU_GRANT in card.host.session_decode(base.session.read_bytes())['extents'])
    assert set(result['evidence_files']) == set(json.loads(base.policy.read_text())['evidence'])
    for role, name in result['evidence_files'].items():
        assert card.sha((base.output/name).read_bytes()) == json.loads(base.policy.read_text())['evidence'][role]['sha256']
    bound = (base.output/'slot/os-session.bin').read_bytes()
    assert struct.unpack_from('<2Q', bound, 24) == (0, result['generation'])
    assert card.canonical_session(bound) == card.canonical_session(base.session.read_bytes())
    for path in base.output.rglob('*'):
        if path.is_file():assert path.stat().st_mode & 0o222 == 0
    with base.card_image.open('rb') as source:
        source.seek(24576*512); stock = source.read(8192*512)
        source.seek(64 << 20); partition = hashlib.sha256(source.read(64 << 20)).digest()
    boot_once_real_elf(base)
    slots.apply(SimpleNamespace(plan=base.output/'slot/plan.json', card_image=base.card_image, stop_after=None))
    first = slots.verify(SimpleNamespace(card_image=base.card_image))
    assert first['selected'] == result['slot'] == 'A'
    with base.card_image.open('rb') as source:
        source.seek(24576*512); assert source.read(8192*512) == stock
        source.seek(64 << 20); assert hashlib.sha256(source.read(64 << 20)).digest() == partition
        source.seek(40960*512); active = source.read(40960*512)
        source.seek(8192*512); header = source.read(512)
    next_args = copy.copy(base); next_args.output = root/'next-bundle'
    next_result = card.prepare(next_args)
    assert next_result['slot'] == 'B' and next_result['generation'] == 2
    slots.apply(SimpleNamespace(plan=next_args.output/'slot/plan.json', card_image=base.card_image, stop_after=None))
    assert slots.verify(SimpleNamespace(card_image=base.card_image))['selected'] == 'B'
    with base.card_image.open('rb') as source:
        source.seek(40960*512); assert source.read(40960*512) == active
        source.seek(8192*512); assert source.read(512) == header
        source.seek(24576*512); assert source.read(8192*512) == stock
        source.seek(64 << 20); assert hashlib.sha256(source.read(64 << 20)).digest() == partition
    # Planning never changes the original full backup.
    package = card.module('check_card_package', 'tools/prepare-microsd-boot.py')
    original = card.OrdinaryCard(base.backup, package)
    try:assert original.sha256 == result['original_backup']['sha256']
    finally:original.close()
    passed('end-to-end-%d-extents-two-generations-and-preservation' % len(result['extents']))


def cold_from(root, image, radio_stage_limit=None, **build):
    """A cold card session of IMAGE from a typed FEL session (tools/session.py build), as apps/os/card.py cold-session
    makes it; with radio_stage_limit, the radio owner's session and its radio asset."""
    session_tool.build(image, root, **build)
    raw, asset = (root/'template/session.bin').read_bytes(), None
    if radio_stage_limit is not None:
        raw, asset = card.radio_cold(raw, image.read_bytes(), radio_stage_limit)
    return card.cold_session(raw, [1, 2, 3, 4]), asset


def npu_beside_capture(args):
    """The NPU beside live I2S capture in the resident lifetime (apps/os/grants.c has no NPU|AUDIO row: the two share no
    clock, interrupt, owner or DMA channel). The image's own EL3 admission admits the session; the capture owner taking
    the NPU's owner identity is refused, and another unused identity is admitted (the control). The NPU declaration is
    asks for no observation, which only the returning lifetime admits."""
    root = args.output/'npu-capture'
    root.mkdir()
    inputs = [write(root/('input-%d.bin' % i), b'model capture input %d\n' % i) for i in range(2)]
    session_tool.build(args.npu_image, root, npu=ROOT/'apps/npu-soak/npu.json', inputs=inputs, devices=('audio-i2s',),
                       capture_samples=16000)
    raw = (root/'template/session.bin').read_bytes()
    decoded = card.host.session_decode(raw)
    npu_owner, = struct.unpack_from('<Q', raw, decoded['offsets'][card.host.NPU] + session_tool.offset('npu', 'owner'))
    at = decoded['offsets'][card.host.AUDIO] + session_tool.offset('audio', 'owner')
    owner, = struct.unpack_from('<Q', raw, at)
    assert session_tool.admit(args.npu_image, raw, lifetime='resident')['admitted']
    for value, admitted in ((npu_owner, False), (owner ^ 0x40, True)):
        changed = bytearray(raw)
        struct.pack_into('<Q', changed, at, value)
        assert session_tool.admit(args.npu_image, bytes(changed), lifetime='resident')['admitted'] == admitted, hex(value)
    passed('npu-beside-capture-resident-owner-alias-refused')
def device_writes(root, blob, cid, writes):
    """Which (first sector, sectors) writes the OS's bounds object (drivers/storage/a733_storage_bounds.c), built for the
    host, admits under blob as a card boot's enable opens it: parse, verify (a version 4 blob reads nothing back) and the
    card's identity, as apps/os/sd_owner.c os_sd_writes_enable does."""
    import ctypes as c
    library = root/'bounds.so'
    if not library.exists():
        subprocess.run([str(harness.CLANG), '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT/'include'),
                        str(ROOT/'drivers/storage/a733_storage_bounds.c'), str(ROOT/'drivers/storage/storage_digest.c'),
                        '-o', str(library)], check=True)
    lib = c.CDLL(str(library))
    read = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint64, c.c_void_p)
    lib.a733_storage_bounds_parse.argtypes = (c.c_void_p, c.c_char_p, c.c_size_t)
    lib.a733_storage_bounds_verify.argtypes = (c.c_void_p, read, c.c_void_p)
    lib.a733_storage_bounds_card_is.argtypes = (c.c_void_p, c.POINTER(c.c_uint32))
    lib.a733_storage_bounds_allows.argtypes = (c.c_void_p, c.c_uint64, c.c_uint64)
    state = c.create_string_buffer(256)                    # struct a733_storage_bounds; zero is A733_BOUNDS_EMPTY
    held = c.create_string_buffer(blob, len(blob))
    reads = []
    reader = read(lambda context, sector, out: reads.append(sector) or 0)
    words = (c.c_uint32 * 4)(*cid)
    assert lib.a733_storage_bounds_parse(state, held, len(blob)) == 1
    assert lib.a733_storage_bounds_verify(state, reader, None) == 1 and not reads
    assert lib.a733_storage_bounds_card_is(state, words) == 1
    other = (c.c_uint32 * 4)(cid[0] ^ 1, *cid[1:])
    assert lib.a733_storage_bounds_card_is(state, other) == 0
    return [lib.a733_storage_bounds_allows(state, first, count) == 1 for first, count in writes]


def cold_card_write(args):
    """A card slot whose session grants card-write (apps/os/card.py cold_profile and card-bounds, tools/boot-slots.py
    plan): the product writes its own files on a card boot, with the session's first input as the write bounds. The
    bounds come from the card's own MBR entry and FAT32 boot sector; the bundle path admits them, and the OS's bounds
    object admits a write inside the FAT32 volume and refuses one outside it. Bounds that leave the volume, name another
    card, are not the session's first input or are missing are refused, by cold_profile and by the slot planner."""
    root = args.output/'cold-card-write'
    root.mkdir()
    bounds = card.storage_bounds
    words = [11, 22, 33, 44]                                # the fixture's card record (fixture card.json)
    cid = bounds.cid_hex(words)
    base = fixture(root/'file-area', args, card_write=lambda read: bounds.card_write_input(read, cid))
    with base.card_image.open('rb') as source:
        extent = bounds.volume(lambda sector: (source.seek(sector*512), source.read(512))[1])
    first, end = extent
    assert extent == (131072, 262144), extent           # the MBR entry's start, the BPB's TotSec32
    result = card.prepare(base)
    session = (base.output/'slot/os-session.bin').read_bytes()
    facts = card.host.session_decode(session)['extents'][card.host.INPUTS]
    address, length, digest = card.host.INPUT.unpack_from(facts)
    slot_bounds = [(base.output/('asset-%d.bin' % i)).read_bytes() for i in range(len(base.asset))]
    blob = next(data for data in slot_bounds if hashlib.sha256(data).digest() == digest)
    assert len(blob) == length and bounds.admit_card_input(blob, extent, cid) == (first, end - first)
    assert any(e['load'] == address and e['sha256'] == card.sha(blob) for e in result['extents'])
    # On the card boot: the boot sector, the first FAT sector, the last sector and the whole volume are writable; the
    # sector before the volume, the one after it, writes across either edge, the MBR and a slot sector are not.
    inside = [(first, 1), (first + 32, 8), (end - 1, 1), (first, end - first)]
    outside = [(first - 1, 1), (end, 1), (end - 1, 2), (first - 1, 2), (0, 1), (40960, 8)]
    assert device_writes(root, blob, words, inside + outside) == [True]*len(inside) + [False]*len(outside)
    passed('cold-card-write-bounds-from-the-card-admit-%d-writes-inside-the-volume-refuse-%d-outside' % (len(inside), len(outside)))
    linked = checker.check(args.image)
    raw = base.session.read_bytes()
    for name, given in (('no-card', None), ('not-the-first-input', (bounds.encode_scratch((first, 8), cid), extent, cid)),
                        ('wider-than-the-volume', (blob, (first, first + 8), cid))):
        try:card.cold_profile(raw, args.image, linked, card_write=given)
        except ValueError:pass
        else:raise AssertionError('Cold card-write session accepted: ' + name)
    leaving = {'past-the-volume-end': (first, end - first + 1), 'before-the-volume': (first - 1, end - first),
               'whole-card': (1, (128 << 20)//512 - 1)}
    refused = 0
    for name, (start, count) in leaving.items():
        changed = fixture(root/name, args, card_write=lambda read, start=start, count=count: bounds.encode_scratch((start, count), cid))
        refusal(changed, root, 'card-write-' + name)
        # The slot planner refuses the same slot on its own (tools/boot-slots.py card_write_check).
        try:
            slots.plan(SimpleNamespace(allocation=changed.allocation, card_image=changed.card_image, image=str(changed.session)+'@0x41000000',
                                       entry=0x41000000, os_session=changed.session, legacy_os_session=False, asset=changed.asset,
                                       area=None, container=None, output=root/(name+'-plan')))
        except ValueError as error:
            assert 'FAT32 volume' in str(error), error
            refused += 1
        else:
            raise AssertionError('Slot planner accepted card bounds ' + name)
    other = bounds.encode_scratch((first, end - first), bounds.cid_hex([11, 22, 33, 45]))
    changed = fixture(root/'other-card', args, card_write=lambda read: other)
    refusal(changed, root, 'card-write-bounds-of-another-card')
    passed('cold-card-write-refuses-%d-bounds-and-the-planner-%d' % (3 + len(leaving) + 1, refused))
    # The command-line steps of docs/designs/board-setup.md: card-bounds writes the same bounds, cold-session admits a
    # template built with them and refuses one without the grant.
    tool = [sys.executable, '-B', str(ROOT/'apps/os/card.py')]
    made = root/'cli-bounds.bin'
    subprocess.run(tool + ['card-bounds', '--card-image', str(base.card_image), '--cid', cid, '--output', str(made)],
                   check=True, capture_output=True)
    assert made.read_bytes() == blob
    for name, inputs, devices, admitted in (('granted', [made], ('card-write',), True), ('without-grant', [made], (), False)):
        session_tool.build(args.image, root/('cli-' + name), inputs=inputs, devices=devices, clock_grant=True)
        ran = subprocess.run(tool + ['cold-session', str(root/('cli-' + name)/'template/session.bin'), '--image', str(args.image),
                                     '--link-check', str(args.link_check), '--sid', '1', '2', '3', '4', '--card-image',
                                     str(base.card_image), '--cid', cid, '--bounds', str(made),
                                     '--output', str(root/('cli-' + name + '.bin'))], capture_output=True, text=True)
        assert (ran.returncode == 0) == admitted, (name, ran.stdout + ran.stderr)
    passed('card-bounds-and-cold-session-commands')


def cold_npu_and_bluetooth(args):
    """The NPU record and the bluetooth device in the cold card profile (apps/os/card.py cold_profile): an NPU session with
    a CPU grant and a Bluetooth controller session without one pass; each term the two branches add is refused, and so is
    a CPU grant beside the radio owner (the resident CPU_CLOCK|RADIO row of apps/os/grants.c)."""
    root = args.output/'cold-npu-bluetooth'
    root.mkdir()
    inputs = [write(root/('input-%d.bin' % i), b'model card input %d\n' % i) for i in range(2)]
    raw, _ = cold_from(root/'npu', args.npu_image, npu=args.npu, inputs=inputs, clock_grant=True)
    linked = checker.check(args.npu_image)
    card.cold_profile(raw, args.npu_image, linked)
    decoded = card.host.session_decode(raw)
    npu, thermal = decoded['offsets'][card.host.NPU], decoded['offsets'][card.host.THERMAL]
    thermal_owner, = struct.unpack_from('<Q', raw, thermal + 24)
    board_pck, = struct.unpack_from('<I', raw, card.PCK_CLIENT)
    edits = [('owner', 24, '<Q', 0), ('owner-is-thermal', 24, '<Q', thermal_owner),
             ('clock-client-is-board', 48, '<I', board_pck),
             ('pool-in-slot-extents', 64, '<2Q', (0x44000000, 0x100000))]
    for name, offset, fmt, value in edits:
        changed = bytearray(raw)
        struct.pack_into(fmt, changed, npu + offset, *(value if isinstance(value, tuple) else (value,)))
        try:card.cold_profile(bytes(changed), args.npu_image, linked)
        except ValueError:pass
        else:raise AssertionError('Cold NPU term accepted: ' + name)
    raw, asset = cold_from(root/'bluetooth', args.bluetooth_image, radio_stage_limit=3, devices=('bluetooth',),
                           device_profile='radio-scan')
    linked = checker.check(args.bluetooth_image)
    card.cold_profile(raw, args.bluetooth_image, linked, asset)
    refusals = {'no-radio-asset': (raw, None), 'other-radio-profile': (raw, bytes([asset[0] ^ 1]) + asset[1:])}
    refusals['bluetooth-with-CPU-grant'] = cold_from(root/'bluetooth-cpu', args.bluetooth_image, radio_stage_limit=3,
                                                     devices=('bluetooth',), device_profile='radio-scan', clock_grant=True)
    for name, (changed, given) in refusals.items():
        try:card.cold_profile(changed, args.bluetooth_image, linked, given)
        except ValueError:pass
        else:raise AssertionError('Cold Bluetooth term accepted: ' + name)
    passed('cold-NPU-%d-and-Bluetooth-%d-refusals' % (len(edits), len(refusals)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('image', 'link-check', 'stage2', 'stage2-elf', 'boot0', 'output'):
        parser.add_argument('--'+name, type=Path, required=True)
    parser.add_argument('--cpu-image', type=Path, help='Optional actual image whose session takes a CPU clock grant.')
    parser.add_argument('--diagnostic-image', type=Path, help='Actual stop-on-finish ELF for the production-image refusal.')
    parser.add_argument('--npu-image', type=Path, help='Actual NPU image for the cold NPU profile.')
    parser.add_argument('--npu', type=Path, help="The NPU image's npu.json (tools/session.py --npu).")
    parser.add_argument('--bluetooth-image', type=Path, help='Actual radio-owner image with the Classic profiles, for the cold Bluetooth profile.')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    base = fixture(args.output/'fixture', args)
    runtime = base.image.read_bytes()
    for name, offset, fmt, value in (('machine',18,'H',0),('type',16,'H',3),('entry',24,'Q',0x41000004)):
        changed=bytearray(runtime);struct.pack_into('<'+fmt,changed,offset,value)
        try:card.flat_runtime(bytes(changed))
        except ValueError:pass
        else:raise AssertionError('Invalid runtime ELF '+name+' accepted')
    changed=bytearray(runtime)
    phoff=struct.unpack_from('<Q',changed,32)[0]
    stride,count=struct.unpack_from('<2H',changed,54)
    for i in range(count):
        at=phoff+i*stride
        kind,flags,_,load,_,size=struct.unpack_from('<II4Q',changed,at)
        if kind==1 and load<=0x41000000<load+size:
            struct.pack_into('<I',changed,at+4,flags&~1)
    try:card.flat_runtime(bytes(changed))
    except ValueError:pass
    else:raise AssertionError('Uninitialized or nonexecutable entry accepted')
    elf, _, _ = card.runtime_elf(runtime)
    stack = next(index for index, section in enumerate(elf.iter_sections()) if section.name == '.os_el1_stacks')
    section_header = elf['e_shoff'] + stack * elf['e_shentsize']
    changed = bytearray(runtime)
    struct.pack_into('<I', changed, section_header + 4, 1)  # SHT_PROGBITS
    try:
        card.flat_runtime(bytes(changed))
    except ValueError as error:
        assert str(error) == 'Invalid fixed runtime reservation: .os_el1_stacks'
    else:
        raise AssertionError('EL1 stack backing with initialized bytes accepted')
    package=card.module('monitor_entry_package','tools/prepare-microsd-boot.py')
    changed=bytearray(args.stage2_elf.read_bytes());struct.pack_into('<Q',changed,24,0x47000004)
    try:card.monitor_check(bytes(changed),args.stage2.read_bytes(),package)
    except ValueError:pass
    else:raise AssertionError('Wrong stage-2 ELF entry accepted')
    passed('runtime-and-stage2-entry-contract-refusals')
    original = base.session.read_bytes()
    linked = checker.check(base.image)
    thermal_offset = card.host.session_decode(original)['offsets'][card.host.THERMAL]
    invalid = [(name, offset, fmt, value) for name, offset, fmt, value in (
        ('minimum-reload',112,'Q',1),('maximum-recovery',120,'Q',1),('guard',128,'Q',1),('reset-by',136,'Q',1),
        ('RTC-control',144,'I',1),('RTC-divider',148,'I',1),('RTC-source',152,'I',1),
        ('thermal-table-size',156,'I',card.host.session_lifetime.MAX_SECONDS),
        ('deadline',160,'Q',1),('session-start',168,'Q',1),('reload-after',176,'Q',1),
        ('topology',184,'Q',0),('cold-master',192,'Q',0),('memory-authority',200,'Q',0),('recovery-authority',208,'Q',0),
        ('host-authority',472,'Q',1),('latch-incomplete',424,'I',1),('radio-authority',352,'Q',1),('prefix-reserved',582,'B',1),
        ('USB-supply',512,'I',1),('fabric-rate',500,'I',0))]
    invalid += [('thermal-'+name, thermal_offset+offset, fmt, value) for name,offset,fmt,value in (
        ('owner',24,'Q',0),('authority',32,'Q',0),('APB-parent',168,'I',1<<24),('APB-rate',172,'I',1),
        ('ADC-config',176,'B',2),('alarm-mask',177,'B',0),('critical-mask',178,'B',0),
        ('reserved',179,'B',1),('low-trip',180,'H',0),('high-trip',182,'H',4096),('hysteresis',184,'H',0),
        ('tail-reserved',210,'H',1),('CPU-critical',212,'I',110001))]
    for name, offset, fmt, value in invalid:
        changed = bytearray(original);struct.pack_into('<'+fmt,changed,offset,value)
        try:card.cold_profile(bytes(changed),base.image,linked)
        except ValueError:pass
        else:raise AssertionError('Native session invariant accepted: '+name)
    passed('cold-native-prefix-and-thermal-invariants-%d-refusals' % len(invalid))
    extended = bytearray(original)
    struct.pack_into('<I', extended, 156, 3601)
    card.cold_profile(bytes(extended), base.image, linked)
    passed('extended-cold-session-lifetime')
    # A card session grants any device the image's decode accepts, as a FEL session does: here the wired host channel and the
    # GPU, alone and together. USB storage without the USB host workload (0) is refused by the decode, and so is a session
    # without SID binding. (A host workload also needs the usb-host profile's board facts, which this control template
    # does not carry.)
    devices_at, flags_at = card.host.PREFIX_BYTES + 24, card.host.PREFIX_BYTES + 28
    D = card.host.abi.DEVICES
    for name, devices, workload, admitted in (('usb-device', D['usb-device'], 2, True), ('gpu', D['gpu'], 2, True),
                                              ('gpu-and-usb-device', D['gpu'] | D['usb-device'], 2, True),
                                              ('usb-storage-without-host', D['usb-storage'], 2, False)):
        changed = bytearray(original);struct.pack_into('<I', changed, devices_at, devices)
        struct.pack_into('<I', changed, 400, workload)
        try:card.cold_profile(bytes(changed), base.image, linked)
        except ValueError as error:assert not admitted, (name, 'refused', error)
        else:assert admitted, (name, 'admitted')
    changed = bytearray(original);struct.pack_into('<I', changed, flags_at, struct.unpack_from('<I', original, flags_at)[0] & ~card.host.BIND_SID)
    try:card.cold_profile(bytes(changed), base.image, linked)
    except ValueError:pass
    else:raise AssertionError('card session without SID binding admitted')
    passed('cold-profile-admits-decoded-devices')
    # Refusals run before the model applies any plan.
    refusal(base,args.output,'model-without-explicit-flag',{'model_fixture':False})
    refusal(base,args.output,'bad-link-report',report_edit=lambda d:d.update(build_id='0'*64))
    if args.diagnostic_image:
        diagnostic = dict(checker.check(args.diagnostic_image),passed=True)
        refusal(base,args.output,'stop-on-finish-production-image',{
            'image':args.diagnostic_image,'link_check':record(args.output/'diagnostic-link.json',diagnostic)})
    refusal(base,args.output,'bad-policy-SID',policy_edit=lambda d:d['sid_words'].__setitem__(0,99))
    refusal(base,args.output,'bad-policy-target',policy_edit=lambda d:d['target'].update(port='3-3'))
    refusal(base,args.output,'bad-evidence-hash',policy_edit=lambda d:d['evidence']['memory'].update(sha256='0'*64))
    refusal(base,args.output,'bad-evidence-binding',session_edit=lambda r:r.__setitem__(slice(248,280),bytes(32)))
    refusal(base,args.output,'qualification-recovery-mismatch',session_edit=lambda r:r.__setitem__(slice(80,112),bytes(32)))
    refusal(base,args.output,'stale-board-epoch',session_edit=lambda r:struct.pack_into('<Q',r,24,1))
    refusal(base,args.output,'persisted-board-generation',session_edit=lambda r:struct.pack_into('<Q',r,32,1))
    refusal(base,args.output,'unsupported-policy-schema',policy_edit=lambda d:d.update(schema='a733-os-card-policy-v1'))
    card_record = json.loads(base.card.read_text()); card_record['sectors'] -= 1
    refusal(base,args.output,'wrong-card-capacity',{'card':record(args.output/'bad-card.json',card_record)})
    allocation = json.loads(base.allocation.read_text()); allocation['backup']['sha256'] = '0'*64
    refusal(base,args.output,'wrong-original-backup',{'allocation':record(args.output/'bad-allocation.json',allocation)})
    first, load = slots.parse_load(base.asset[0])
    damaged = bytearray(first.read_bytes()); damaged[0] ^= 1
    bad_asset = write(args.output/'bad-asset.bin',damaged)
    refusal(base,args.output,'bad-asset-slice',{'asset':[str(bad_asset)+'@'+hex(load)]+base.asset[1:]})
    padded = write(args.output/'bad-padding.bin',first.read_bytes()+b'\x01')
    refusal(base,args.output,'nonzero-asset-padding',{'asset':[str(padded)+'@'+hex(load)]+base.asset[1:]})
    facts=card.host.session_decode(base.session.read_bytes())['extents'][card.host.INPUTS]
    spans=[]
    for address,length,_ in card.host.INPUT.iter_unpack(facts):
        if load<=address and address+length<=load+len(first.read_bytes()):
            spans.append((address-load,address-load+length))
    for before,after in zip(sorted(spans),sorted(spans)[1:]):
        if before[1]<after[0]:
            changed=bytearray(first.read_bytes());changed[before[1]]=1
            gap=write(args.output/'bad-gap.bin',changed)
            refusal(base,args.output,'nonzero-internal-asset-gap',{'asset':[str(gap)+'@'+hex(load)]+base.asset[1:]})
            break
    refusal(base,args.output,'missing-asset',{'asset':base.asset[1:]})
    monitor = bytearray(base.stage2.read_bytes()); monitor[-1] ^= 1
    refusal(base,args.output,'stage2-binary-mismatch',{'stage2':write(args.output/'bad-monitor.bin',monitor)})
    boot0 = bytearray(base.boot0.read_bytes()); boot0[-1] ^= 1
    refusal(base,args.output,'boot0-mismatch',{'boot0':write(args.output/'bad-boot0.bin',boot0)})
    if args.cpu_image:
        cpu = fixture(args.output/'cpu-fixture',args,image=args.cpu_image)
    else:
        cpu = base
    raw = cpu.session.read_bytes(); decoded = card.host.session_decode(raw)
    if card.host.CPU_GRANT in decoded['offsets']:
        offset = decoded['offsets'][card.host.CPU_GRANT]
        canonical = card.canonical_session(raw)
        for name, relative in (('perf',64),('reserved',68)):
            changed = bytearray(raw);changed[offset+relative]=1
            assert card.canonical_session(changed) != canonical
            refusal(cpu,args.output,'CPU-'+name,session_edit=lambda r,p=offset+relative:r.__setitem__(p,1))
        for relative in (32,40):
            changed = bytearray(raw);struct.pack_into('<Q',changed,offset+relative,7)
            assert card.canonical_session(changed) == canonical
            refusal(cpu,args.output,'stale-CPU-'+str(relative),session_edit=lambda r,p=offset+relative:struct.pack_into('<Q',r,p,7))
        refusal(cpu,args.output,'CPU-B1-wrong-identity',policy_edit=lambda d:d.update(identity='another-model-board'))
        refusal(cpu,args.output,'CPU-wrong-vendor-maximum',policy_edit=lambda d:d['cpu']['max_mhz'].__setitem__(0,416))
        result = card.prepare(cpu) if cpu is not base else None
        if result:assert result['physical_qualified'] is False
        passed('CPU-canonical-hash-binds-perf-reserved-and-vendor-policy')
    else:
        raise AssertionError('Provide --cpu-image to cover the CPU grant ABI.')
    if not (args.npu_image and args.npu and args.bluetooth_image):
        raise AssertionError('Provide --npu-image, --npu and --bluetooth-image to cover the cold NPU and Bluetooth profiles.')
    cold_npu_and_bluetooth(args)
    npu_beside_capture(args)
    cold_card_write(args)
    # The stream guard detects truncation and same-size writes before helper reuse.
    package = card.module('guard_package', 'tools/prepare-microsd-boot.py')
    with patch.object(card.os,'pread',return_value=b''):
        try:card.OrdinaryCard(base.backup,package)
        except ValueError:pass
        else:raise AssertionError('short full-card read accepted')
    guarded = card.OrdinaryCard(base.card_image,package)
    try:
        with base.card_image.open('r+b') as source:
            source.seek(1024);source.write(b'changed')
        try:guarded.check()
        except ValueError:pass
        else:raise AssertionError('changed source accepted')
    finally:guarded.close()
    # Restore the ordinary working model from the unchanged full backup.
    shutil.copyfile(base.backup,base.card_image)
    passed('full-card-short-read-and-source-mutation-refused')
    # Mutation by a reused planner must fail before publication too.
    load_module=card.module
    def mutating_module(name,path):
        loaded=load_module(name,path)
        if str(path)=='tools/boot-slots.py':
            plan=loaded.plan
            def mutate(values):
                result=plan(values)
                with Path(values.card_image).open('r+b') as source:
                    source.seek(1024);source.write(b'changed by planner')
                return result
            loaded.plan=mutate
        return loaded
    changed_args=copy.copy(base);changed_args.output=args.output/'changed-during-planning'
    with patch.object(card,'module',side_effect=mutating_module):
        try:card.prepare(changed_args)
        except ValueError:pass
        else:raise AssertionError('Planner source mutation was accepted')
    assert not os.path.lexists(changed_args.output)
    shutil.copyfile(base.backup,base.card_image)
    passed('source-mutation-across-helper-reuse-refused-before-publication')
    end_to_end(base,args.output)
    staging=args.output/'.publish-test.partial';staging.mkdir()
    destination=args.output/'existing-output';destination.mkdir()
    record(destination/'keep.json',{'keep':True})
    try:card.publish(staging,destination)
    except OSError:pass
    else:raise AssertionError('Atomic publication replaced an existing destination')
    assert json.loads((destination/'keep.json').read_text())=={'keep':True} and staging.exists()
    empty=args.output/'existing-empty';empty.mkdir()
    try:card.publish(staging,empty)
    except OSError:pass
    else:raise AssertionError('Atomic publication replaced an empty destination')
    assert empty.is_dir() and not list(empty.iterdir()) and staging.exists()
    failed=copy.copy(base);failed.output=args.output/'failed-publication'
    with patch.object(card,'publish',side_effect=OSError('injected publication failure')):
        try:card.prepare(failed)
        except OSError:pass
        else:raise AssertionError('Publication failure was ignored')
    assert not os.path.lexists(failed.output)
    assert any((path/'bundle.json').exists() for path in args.output.glob('.failed-publication.partial-*'))
    passed('atomic-publication-refuses-existing-destination')
    record(args.output/'results.json', {'physical_access':False,'model_fixture':True,'cases':rows})
    print('%d checks passed; no device access' % len(rows))


if __name__ == '__main__':
    main()
