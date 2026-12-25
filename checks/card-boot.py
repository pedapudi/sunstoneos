#!/usr/bin/env python3
"""Exercise the card tools (apps/os/card.py) with actual OS and stage-2 artifacts on ordinary files.

The boot bundle: the 128 MiB ordinary card has two 20 MiB slots and a preserved 64 MiB partition. The card and its
record are model fixtures. The card files: firmware, the radio profile and application inputs written into a mounted
partition directory.
"""
import argparse
import copy
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
from types import SimpleNamespace
from unittest.mock import patch
import importlib.util

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/card.py', 'tools/card-boot.py', 'tools/boot-slots.py',
                'apps/sd-backup-probe/input.py', 'checks/sd_status_fixture.py', 'tools/card_ddr_layout.py',
                'tools/prepare-microsd-boot.py', 'tools/sunstone-image-link.py', 'tools/radio_scan_prepare.py',
                'tools/sunstone_card.py', 'tools/board_images.py']
GATE_RUNS = [[
    '--image', '{elf:card-profile}',
    '--link-check', '{build:card-profile}/os-image/sunstone-a733-os-hello/link-check.json',
    '--second-image', '{elf:sup}',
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


def fixture(root, args):
    root.mkdir()
    backup = root/'backup.img'
    with backup.open('xb') as source:
        source.seek((128 << 20)-1)
        source.write(b'\0')
        source.seek(0)
        mbr = bytearray(512)
        struct.pack_into('<B3xII', mbr, 450, 0x0c, 131072, 131072)
        mbr[510:512] = b'\x55\xaa'
        source.write(mbr)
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
    card_identity = {'kind': 1, 'host': 0, 'cid': [11, 22, 33, 44],
                     'sectors': (128 << 20)//512, 'target': {'port': '3-1', 'sysfs': '/MODEL/3-1'}}
    identified = record(root/'card.json', card_identity)
    return SimpleNamespace(image=args.image, link_check=args.link_check,
                           stage2=args.stage2, stage2_elf=args.stage2_elf, boot0=args.boot0, packer=None,
                           allocation=allocation, backup=backup, card_image=current, card=identified,
                           output=root/'bundle')


def refusal(base, root, name, changes=None, report_edit=None):
    args = copy.copy(base)
    args.output = root/('refuse-'+name)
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
    card build wrote: the ELF's extents are the plan's extents, byte for byte by digest, and one changed instruction byte at
    the entry is refused."""
    images = module('check_card_board_images', 'tools/board_images.py')
    plan = base.output/'slot/plan.json'
    planned = json.loads(plan.read_text())['extents']
    # Every chain row has a measured recovery (tools/boot_chain.py), so the image checks decide.
    record = images.boot_once_slot(SimpleNamespace(image=base.image, boot_once_slot=plan))
    held = card.slot_extents(base.image)
    assert record['extents_sha256'] == card.extents_sha256(planned) == card.extents_sha256(held) and record['entry'] == 0x41000000, record
    assert record['payload_bytes'] == sum(e['bytes'] for e in planned) == sum(len(e['data']) for e in held), record
    # A manifest that drops an extent, or names the extents in another order, is another image.
    for name, wrong in (('dropped', planned[:-1]), ('reordered', planned[::-1]), ('extra', planned + planned[-1:])):
        if wrong == planned:continue
        odd = write(base.output.parent/('boot-once-%s.json' % name), json.dumps({**json.loads(plan.read_text()), 'extents': wrong}).encode())
        try:images.boot_once_slot(SimpleNamespace(image=base.image, boot_once_slot=odd))
        except ValueError as error:assert 'another image' in str(error), error
        else:raise AssertionError('A boot-once slot with %s extents was admitted' % name)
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



def sparse_extents(image, held):
    """Every byte of an extent is a load segment's file byte or a zero gap, and every segment byte lies in one extent. No
    byte outside the extents is loaded, so none of the image's start-up may rely on a gap being zero: each memory range
    past a segment's file bytes must be a .bss the start-up clears, or the one section whose writer is named."""
    elf, loads, inside = card.runtime_elf(image)
    segments = [p for p in loads + inside if p['p_filesz']]
    covered = bytearray()
    for e in held:
        expect = bytearray(len(e['data']))
        for p in segments:
            if e['load'] <= p['p_vaddr'] < e['load'] + len(e['data']):
                assert p['p_vaddr'] + p['p_filesz'] <= e['load'] + len(e['data']), 'a segment straddles two extents'
                expect[p['p_vaddr'] - e['load']:p['p_vaddr'] - e['load'] + p['p_filesz']] = p.data()
                covered += b'%d,' % p['p_vaddr']
        assert bytes(expect) == e['data'], 'an extent holds bytes that no segment does'
    assert sorted(covered.decode().split(',')[:-1], key=int) == sorted(str(p['p_vaddr']) for p in segments), 'a segment is in no extent'
    # What the flat images used to write and the extents do not: the zero gaps between a group's first and last file byte.
    # An allocated NOBITS section inside such a gap would have read as zero before and now holds what the DRAM held. The
    # one such section is .os_boot, which EL3 admission writes whole (apps/os/admission.c os_boot_prepare, with the
    # ready word last) before any read. The .bss is outside every extent, as it always was, and the start-up clears it.
    symbols = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
    spans = []
    for group in (slots.IMAGE, slots.AREA):
        mine = [e for e in held if e['kind'] == group or (group == slots.IMAGE and e['kind'] == slots.ASSET)]
        if mine:
            spans.append((min(e['load'] for e in mine), max(e['load'] + len(e['data']) for e in mine)))
    # With the area as one extent, its own gaps are inside the extent and written as zeros, so only the runtime and the
    # area's spans of extents that are not contiguous are gaps.
    gaps = []
    for low, high in spans:
        at = low
        for e in sorted((e for e in held if low <= e['load'] < high), key=lambda e: e['load']):
            if e['load'] > at:
                gaps.append((at, e['load']))
            at = max(at, e['load'] + len(e['data']))
    written_by_owner = {'.os_boot'}
    for section in elf.iter_sections():
        if section['sh_type'] != 'SHT_NOBITS' or not section['sh_flags'] & 2 or not section['sh_size']:
            continue
        low, high = section['sh_addr'], section['sh_addr'] + section['sh_size']
        if any(low < b and a < high for a, b in gaps):
            assert section.name in written_by_owner, ('a section in a gap that nothing writes', section.name, hex(low))
    assert symbols['__bss_start'] <= elf.get_section_by_name('.bss')['sh_addr'] and \
        elf.get_section_by_name('.bss')['sh_addr'] + elf.get_section_by_name('.bss')['sh_size'] <= symbols['__bss_end'], \
        'the start-up does not clear the whole .bss'
    passed('sparse-extents-hold-only-segment-bytes-and-no-start-up-relies-on-a-zero-gap')


def end_to_end(base, root, second):
    result = card.prepare(base)
    image = base.image.read_bytes()
    held = card.slot_extents(image)
    assert [(e['kind'], e['load'], e['bytes'], e['sha256']) for e in result['extents']] == \
        [(e['kind'], e['load'], len(e['data']), card.sha(e['data'])) for e in held]
    # The slot holds the image's runtime extents and its application area's extents, and nothing else.
    kinds = [e['kind'] for e in result['extents']]
    assert kinds[0] == slots.IMAGE and set(kinds[1:]) <= {slots.ASSET, slots.AREA} and kinds == sorted(kinds), kinds
    assert kinds.count(slots.AREA) <= slots.AREA_EXTENTS and len(kinds) <= slots.EXTENTS, kinds
    sparse_extents(image, held)
    runtime_bytes = sum(len(e['data']) for e in held)
    print('slot payload bytes', runtime_bytes, 'extents', [(e['kind'], hex(e['load']), len(e['data'])) for e in held])
    assert result['card_cid'] == [11, 22, 33, 44] and result['target']['port'] == '3-1'
    assert result['original_backup'] == json.loads(base.allocation.read_text())['backup']
    # The header names the image's build ID: the bytes the link check read from the ELF, which the flat runtime holds.
    build_id = checker.check(base.image)['build_id']
    header = (base.output/'slot/header.bin').read_bytes()
    assert result['build_id'] == build_id and header[slots.BUILD_ID].hex() == build_id
    assert any(bytes.fromhex(build_id) in path.read_bytes() for path in base.output.glob('runtime*.bin'))
    assert sorted(p.name for p in base.output.glob('*.bin') if p.name.startswith(('runtime', 'area'))) == sorted(
        e['name'] for e in result['extents'])
    for path in base.output.rglob('*'):
        if path.is_file():assert path.stat().st_mode & 0o222 == 0
    with base.card_image.open('rb') as source:
        source.seek(24576*512); stock = source.read(8192*512)
        source.seek(64 << 20); partition = hashlib.sha256(source.read(64 << 20)).digest()
    boot_once_real_elf(base)
    slots.apply(SimpleNamespace(plan=base.output/'slot/plan.json', card_image=base.card_image, stop_after=None))
    first = slots.verify(SimpleNamespace(card_image=base.card_image, allocation_unit_sectors=8192))
    assert first['selected'] == result['slot'] == 'A'
    with base.card_image.open('rb') as source:
        source.seek(24576*512); assert source.read(8192*512) == stock
        source.seek(64 << 20); assert hashlib.sha256(source.read(64 << 20)).digest() == partition
        source.seek(40960*512); active = source.read(40960*512)
        source.seek(8192*512); header = source.read(512)
    # The same image again is the selected slot's contents: the planner refuses to copy it into the standby slot.
    refusal(base, root, 'the-selected-slots-own-image')
    # Another image goes to slot B with the next generation and its own build ID; slot A stays as the fallback.
    next_args = copy.copy(base); next_args.output = root/'next-bundle'
    next_args.image = second
    next_args.link_check = record(root/'second-link.json', dict(checker.check(second), passed=True))
    next_result = card.prepare(next_args)
    assert next_result['slot'] == 'B' and next_result['generation'] == 2
    assert next_result['build_id'] == checker.check(second)['build_id'] != build_id
    slots.apply(SimpleNamespace(plan=next_args.output/'slot/plan.json', card_image=base.card_image, stop_after=None))
    assert slots.verify(SimpleNamespace(card_image=base.card_image, allocation_unit_sectors=8192))['selected'] == 'B'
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


def card_files(args, root):
    """The card's files (apps/os/card.py files): firmware under the catalogue's names, the radio profile and
    application inputs under the application's directory, written into a mounted partition directory."""
    root.mkdir()
    scan = module('check_card_radio', 'tools/radio_scan_prepare.py')
    image = args.image.read_bytes()
    # The firmware is the set whose Wi-Fi image hash the OS image's catalogue carries; a model firmware directory
    # stands for the vendor's files, with a catalogue of its own in a model image.
    names = [name for name, _, _ in scan.FIRMWARE]
    blobs = {name: ('MODEL firmware ' + name).encode() * 9 for name in names}
    model = [(name, len(blobs[name]), card.sha(blobs[name])) for name in names]
    firmware = root/'firmware'; firmware.mkdir()
    for name, data in blobs.items():
        write(firmware/name, data)
    model_image = image + model[3][2].encode()
    with patch.object(scan, 'FIRMWARE_SETS', [('firmware', model)]), patch.object(scan, 'FIRMWARE_ROOT', root), \
            patch.object(card, 'module', side_effect=lambda name, path: scan if path == 'tools/radio_scan_prepare.py'
                         else module(name, path)):
        found = card.firmware_files(model_image)
        assert found == {'sunstone/firmware/' + name: blobs[name] for name in names}, sorted(found)
        # A firmware file that differs from the catalogue is refused, and so is an image that names no known set.
        write(firmware/names[0], blobs[names[0]][:-1] + b'!')
        for bad in (model_image, image):
            try:card.firmware_files(bad)
            except ValueError:pass
            else:raise AssertionError('Firmware outside the image\'s catalogue was accepted')
        write(firmware/names[0], blobs[names[0]])
        profile = bytes(range(256)) * 7
        inputs = [('all-services/config.bin', b'c' * 32), ('all-services/models.region', b'm' * 70000),
                  ('all-services/hfp.bin', b'h' * 20), ('all-services/lan-peer.bin', b'p' * 16)]
        files = card.card_files(model_image, profile, inputs)
    assert files['sunstone/firmware/radio-profile.bin'] == profile and len(files) == len(names) + 1 + len(inputs)
    for name, bad in (('two-sources-one-path', [('SUNSTONE/firmware/Radio-Profile.bin', b'x')]),):
        try:card.card_files(None, profile, bad)
        except ValueError:pass
        else:raise AssertionError(name)
    try:card.card_files()
    except ValueError:pass
    else:raise AssertionError('An empty file set was accepted')
    # A mounted partition: the files appear at their paths, an earlier file of the same name is replaced, and
    # everything else on the volume stays.
    mounted = root/'mounted'
    (mounted/'sunstone/wifi').mkdir(parents=True)
    write(mounted/'sunstone/wifi/home', b'existing credential record')
    (mounted/'all-services').mkdir()
    write(mounted/'all-services/config.bin', b'previous configuration')
    write(mounted/'all-services.bin', b'previous result')
    card.write_files(mounted, files)
    for path, data in files.items():
        assert (mounted/path).read_bytes() == data, path
    assert (mounted/'sunstone/wifi/home').read_bytes() == b'existing credential record'
    assert (mounted/'all-services.bin').read_bytes() == b'previous result'
    assert sorted(p.name for p in mounted.rglob('*') if p.name.startswith('.init-')) == []
    # Paths stay inside the volume, and a directory in the path that is a symbolic link is refused.
    for bad in ('../outside', '/absolute', 'a//b', 'a/./b', 'a\\b'):
        try:card.write_files(mounted, {bad: b'x'})
        except ValueError:pass
        else:raise AssertionError('Card path accepted: ' + bad)
    assert not (root/'outside').exists()
    (mounted/'linked').symlink_to(root)
    try:card.write_files(mounted, {'linked/file': b'x'})
    except ValueError:pass
    else:raise AssertionError('A symbolic link in a card path was followed')
    assert not (root/'file').exists()
    # The command: CARD_PATH=FILE pairs, with sizes and digests printed and no contents.
    source = write(root/'config.bin', b'c' * 32)
    cli = root/'cli'; cli.mkdir()
    assert card.main(['files', str(cli), '--radio-profile', str(write(root/'profile.bin', profile)),
                      '--file', '/hello/config.bin=' + str(source)]) == 0
    assert (cli/'hello/config.bin').read_bytes() == b'c' * 32 and (cli/'sunstone/firmware/radio-profile.bin').read_bytes() == profile
    passed('card-files-%d-firmware-profile-and-%d-inputs-in-a-mounted-partition' % (len(names), len(inputs)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('image', 'link-check', 'second-image', 'stage2', 'stage2-elf', 'boot0', 'output'):
        parser.add_argument('--'+name, type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    base = fixture(args.output/'fixture', args)
    runtime = base.image.read_bytes()
    for name, offset, fmt, value in (('machine',18,'H',0),('type',16,'H',3),('entry',24,'Q',0x41000004)):
        changed=bytearray(runtime);struct.pack_into('<'+fmt,changed,offset,value)
        try:card.slot_extents(bytes(changed))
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
    try:card.slot_extents(bytes(changed))
    except ValueError:pass
    else:raise AssertionError('Uninitialized or nonexecutable entry accepted')
    elf, _, _ = card.runtime_elf(runtime)
    stack = next(index for index, section in enumerate(elf.iter_sections()) if section.name == '.os_el1_stacks')
    section_header = elf['e_shoff'] + stack * elf['e_shentsize']
    changed = bytearray(runtime)
    struct.pack_into('<I', changed, section_header + 4, 1)  # SHT_PROGBITS
    try:
        card.slot_extents(bytes(changed))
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
    # Refusals run before the model applies any plan.
    refusal(base,args.output,'bad-link-report',report_edit=lambda d:d.update(build_id='0'*64))
    card_record = json.loads(base.card.read_text()); card_record['sectors'] -= 1
    refusal(base,args.output,'wrong-card-capacity',{'card':record(args.output/'bad-card.json',card_record)})
    allocation = json.loads(base.allocation.read_text()); allocation['backup']['sha256'] = '0'*64
    refusal(base,args.output,'wrong-original-backup',{'allocation':record(args.output/'bad-allocation.json',allocation)})
    monitor = bytearray(base.stage2.read_bytes()); monitor[-1] ^= 1
    refusal(base,args.output,'stage2-binary-mismatch',{'stage2':write(args.output/'bad-monitor.bin',monitor)})
    boot0 = bytearray(base.boot0.read_bytes()); boot0[-1] ^= 1
    refusal(base,args.output,'boot0-mismatch',{'boot0':write(args.output/'bad-boot0.bin',boot0)})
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
    end_to_end(base,args.output,args.second_image)
    card_files(args,args.output/'files')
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
