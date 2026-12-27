#!/usr/bin/env python3
"""Install a slot plan and the card's files onto a model card through apps/card-install, as a bench run installs them on
the card that stays in a board, and check what the card then holds.

The model card is a sparse ordinary file with the boards' layout (docs/designs/card-boot.md, "What is written where"): a
first stage at sector 16, an earlier slot A whose header has no build ID (the format before the slot header named one),
an earlier monitor package at 32800 and a FAT32 partition from 139264 made by mkfs.fat. tools/boot-slots.py plans the
standby slot with the real stage-2 container, `apps/os/card.py install` packs that plan and the files into the
application's input, and checks/card-install.c runs the application's main.c unchanged; every write it makes passes the
card's write fence as the SD0 owner binds it (drivers/storage/a733_storage_fence.c and a733_storage_bounds.c).

The cases:
- the install: every sector below the partition then equals what `boot-slots.py apply` of the same plan writes, except
  the first stage, which the install never writes; boot-slots.py verify selects the new slot; fsck.fat finds the partition
  clean; a second run finds everything in place and writes nothing;
- a reset at every write command of the install (the command writes half its sectors): the card then holds, at each boot
  target, the previous header, a zero header or the complete new target, a new monitor package only after a complete new
  slot, and an unchanged first stage and partition table; running the installer again completes the install;
- a run with a Wi-Fi network (--wifi) also installs that file, reports no digest of it and leaves its key in no buffer;
- a card that changed since the plan is refused before any write;
- an input that names the first stage or a payload past the floor is refused by the fence's window and writes nothing;
- the host command refuses the board's private settings and a card image other than the plan's.
- the runner requires --storage-write, the port's listed scratch card, its exact capacity and its coordinator record.
  An image that calls ss_card_boot_begin also requires boot-area approval and the card's restore point.
"""
import argparse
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

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness
from fat_fixture import fsck_partition

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--stage2', '{build:stage2}/a733-stage2.bin',
              '--boot0', '{cache}/sources/board-boot/boot0_sdcard_orangepizero3w.fex', '--output', '{output}']]
MKFS = '/usr/sbin/mkfs.fat'
FLOOR, PARTITION = 139264, 200000
CARD = FLOOR + PARTITION
FIRST_STAGE = (16, 482)          # sectors 16..497 (docs/designs/card-boot.md)
MONITOR = 32800


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    loaded = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded


slots = module('install_slots', 'tools/boot-slots.py')
card_tool = module('install_card', 'apps/os/card.py')
package = module('install_package', 'tools/prepare-microsd-boot.py')
host = module('install_host', 'apps/card-install/host.py')
sys.path.insert(0, str(ROOT / 'tools'))
import storage_bounds
rows = []


def passed(name):
    rows.append(name)
    print('PASS', name)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pattern(n, seed):
    return bytes((i * 131 + seed * 29 + i // 509) & 255 for i in range(n))


def sectors(path, first, count):
    with open(path, 'rb') as f:
        f.seek(first * 512)
        return f.read(count * 512)


def put(path, first, data):
    with open(path, 'r+b') as f:
        f.seek(first * 512)
        f.write(data)


def copy(source, target):
    subprocess.run(['cp', '--sparse=always', str(source), str(target)], check=True)
    return target


def fixture(work, output):
    """The card before the install, and its partition made by mkfs.fat."""
    card = work / 'before.img'
    with card.open('xb') as f:
        f.truncate(CARD * 512)
    mbr = bytearray(512)
    struct.pack_into('<B3xII', mbr, 450, 0x0c, FLOOR, PARTITION)
    mbr[510:512] = b'\x55\xaa'
    put(card, 0, bytes(mbr))
    put(card, FIRST_STAGE[0], pattern(FIRST_STAGE[1] * 512, 1))          # the first stage with the gate
    put(card, MONITOR, pattern(96 * 512, 2))                              # an earlier monitor package
    part = work / 'partition.img'
    with part.open('xb') as f:
        f.truncate(PARTITION * 512)
    subprocess.run([MKFS, '-F', '32', '-s', '1', '-h', str(FLOOR), str(part)], check=True, capture_output=True)
    put(card, FLOOR, part.read_bytes())
    os.replace(part, work / 'trash-partition.img')
    allocation = output / 'allocation.json'
    slots.allocate(SimpleNamespace(backup=card, slot_a='40960:40960', slot_b='81920:40960', allocation_unit_sectors=8192,
                                   training_record=None, training_record_a=None, training_record_b=None, output=allocation))
    # An earlier slot A, valid but for its build ID: the header format before the build ID, which this loader rejects.
    old = pattern(70000, 3)
    put(card, 40960, old + bytes(-len(old) % 512))
    header = bytearray(slots.pack_header('A', 5, 0x41000000, [{'first_sector': 40960, 'bytes': len(old), 'load': 0x41000000,
                                                               'kind': slots.IMAGE, 'sha256': sha(old)}], bytes(range(32)), slots.AUTONOMOUS))
    header[448:480] = bytes(32)
    header[480:512] = hashlib.sha256(header[:480]).digest()
    put(card, 8192, bytes(header))
    return card, allocation


def plan(work, card, allocation, args):
    """The standby slot's plan with the real stage-2 container, as tools/card-boot.py makes it. The container tool refuses
    paths under /dev, so the plan lies in the output directory and the card images in RAM."""
    work = args.output
    monitor = work / 'monitor-input.json'
    shutil.copyfile(args.stage2, work / 'stage2.bin')
    monitor.write_text(json.dumps({'schema': 1, 'kind': package.INPUT_KIND,
                                   'monitor': {'format': package.MONITOR_FORMAT, 'path': 'stage2.bin',
                                               'bytes': args.stage2.stat().st_size, 'sha256': sha(args.stage2.read_bytes())}}))
    package.prepare(SimpleNamespace(input=monitor, boot0=args.boot0, packer=None, restore_variant=None, output=work / 'boot'))
    runtime = work / 'runtime.bin'
    runtime.write_bytes(pattern(3 << 20 | 300, 4))                       # several flush buffers long, a partial last sector
    result = slots.plan(SimpleNamespace(allocation=allocation, card_image=card, image='%s@0x41000000' % runtime,
                                        entry=0x41000000, elf=None, build_id=bytes(range(0x60, 0x80)), asset=[], area=None,
                                        container=work / 'boot.manifest.json', output=work / 'plan'))
    names = [w['name'] for w in result['writes']]
    assert names == ['payload', 'header', 'boot0', 'monitor-package'] and result['slot'] == 'A', names
    return work / 'plan', result


def files():
    return {'sunstone/firmware/radio-profile.bin': pattern(1872, 5), 'sunstone/firmware/fmacfw_8800d80_u02.bin': pattern(300000, 6),
            'all-services/config.bin': pattern(32, 7), 'all-services/models.region': pattern(5 << 20, 8),
            'all-services/empty.bin': b'', 'all-services/a long name with spaces.bin': pattern(4097, 9)}


class Model:
    def __init__(self, work):
        self.binary = work / 'card-install'
        cc = [str(harness.CLANG), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
              '-I', str(ROOT / 'include'), str(ROOT / 'checks/card-install.c'), str(ROOT / 'drivers/storage/fat32_rw.c'),
              str(ROOT / 'drivers/storage/storage_digest.c'), str(ROOT / 'drivers/storage/a733_storage_fence.c'),
              str(ROOT / 'drivers/storage/a733_storage_bounds.c'), '-o', str(self.binary)]
        r = subprocess.run(cc, capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        self.work = work

    def run(self, card, data, cut=None, network=None, unit=8192):
        """(exit code, decoded result or None, write commands)."""
        result = self.work / 'result.bin'
        if result.exists():
            os.replace(result, self.work / 'result.previous')
        env = dict(harness.environment(), BOOT_UNIT=str(unit), **({'CUT': str(cut)} if cut else {}),
                   **({'NETWORK': str(network)} if network else {}))
        r = subprocess.run([str(self.binary), str(card), str(data), str(result)], capture_output=True, text=True, env=env)
        writes = [int(line.split()[1]) for line in r.stderr.splitlines() if line.startswith('writes ')]
        assert r.returncode in (0, 77), r.stdout + r.stderr
        return r.returncode, host.decode(result.read_bytes()) if r.returncode == 0 else None, writes[0] if writes else None


def fsck(card):
    r = fsck_partition(card, FLOOR, PARTITION)
    assert r.returncode == 0 and len(r.stdout.strip().splitlines()) == 2 and not r.stderr, r.stdout + r.stderr


def boot_area(card):
    return sectors(card, 0, FLOOR)


def trial(work, model, wide, allocation, network):
    """Stage A:3 on B:2. Ordinary and trial updates verify the same fallback."""
    runtime = work / 'candidate.bin'
    runtime.write_bytes(pattern(3 << 20 | 300, 10))
    batch = work / 'stage.bin'
    card = work / 'stage.img'
    def stage(name, compatible):
        plan = work / name
        slots.plan(SimpleNamespace(allocation=allocation, card_image=wide, image='%s@0x41000000' % runtime,
                                   entry=0x41000000, elf=None, build_id=b'C' * 32, asset=[], area=None,
                                   container=None, compatible_with=compatible, output=plan))
        data, _ = card_tool.install_input(None, plan, wide)
        batch.write_bytes(data)
        code, result, writes = model.run(copy(wide, card), batch, unit=16384)
        assert code == 0 and result['status'] == 'ok' and result['records'][0]['done'] == 'written', result
        return data, result, writes

    def no_writes(status, unit=16384, network=None):
        code, reply, commands = model.run(card, batch, unit=unit, network=network)
        assert code == 0 and reply['status_code'] == status and commands == 0, reply

    ordinary, baseline, commands = stage('ordinary', None)
    no_writes(0)
    batch.write_bytes(ordinary * 2)
    no_writes(1)
    batch.write_bytes(b'SSINST02' + ordinary[8:])
    no_writes(1)
    data, result, writes = stage('trial', 'B:2')
    n = len(data) // 512 - 2
    peer = sectors(wide, 16384, 1)
    state, fallback = slots.check_header(peer, 'B', CARD, unit=16384)
    assert state == 'valid' and data[172:204].hex() == ordinary[172:204].hex() == sha(peer)
    f = sum(slots.sectors(e['bytes']) for e in fallback['extents'])
    assert len(data) == len(ordinary) and writes == commands
    assert result['written_sectors'] == baseline['written_sectors'] == n + 2
    assert result['read_sectors'] == baseline['read_sectors'] == 3 * n + 4 + f + 1
    assert result['records'][0]['kind'] == 'trial' and result['records'][0]['target'] == 'slot A'
    assert sectors(card, 49152, 1) == data[-512:]
    assert slots.verify(SimpleNamespace(card_image=card, allocation_unit_sectors=16384))['selected'] == 'B'
    passed('trial-%d-bytes-%d-write-commands-%d-sectors-written-%d-ordinary-reads-%d-trial-reads' %
           (len(data), writes, n + 2, baseline['read_sectors'], result['read_sectors']))

    no_writes(0)
    # Verify the live fallback even when the target is already in place.
    extent = fallback['extents'][-1]
    last = extent['first_sector'] + slots.sectors(extent['bytes']) - 1
    put(card, last, bytes(512))
    no_writes(5)
    put(card, 49152, ordinary[-512:])
    batch.write_bytes(ordinary)
    no_writes(5)
    batch.write_bytes(data)
    put(card, last, sectors(wide, last, 1))
    no_writes(5)  # confirmed A:3

    # A different but valid B:2 must fail at both packaging and installation.
    copy(wide, card)
    put(card, 16384, slots.pack_header('B', 2, fallback['entry'], fallback['extents'], b'X' * 32, slots.AUTONOMOUS))
    for name, record in (('ordinary', ordinary), ('trial', data)):
        try: card_tool.install_input(None, work / name, card)
        except ValueError as error: assert 'fallback' in str(error), error
        else: raise AssertionError('Packaged a different fallback')
        batch.write_bytes(record)
        no_writes(5)
    copy(wide, card)
    no_writes(1, network=network)
    batch.write_bytes(card_tool.install_input({'boot.txt': b'x'})[0] + data)
    no_writes(1)
    batch.write_bytes(data[:8] + struct.pack('<I', card_tool.INSTALL_BOOT) + data[12:])
    no_writes(1)

    # Legacy slot B starts just beyond the proposed write, still in A's last allocation unit.
    peer = slots.pack_header('B', 2, fallback['entry'], [dict(extent, first_sector=65536 + n, bytes=1,
                             sha256=sha(bytes(1)))], b'B' * 32, slots.AUTONOMOUS)
    put(card, 16384, peer)
    for record in (ordinary, data):
        batch.write_bytes(record[:136] + hashlib.sha256(sectors(card, 8192, 1)).digest() +
                          struct.pack('<I', 8192) + hashlib.sha256(peer).digest() + record[204:])
        no_writes(8, unit=8192)
    # Keep a file and network ahead of the slot so a stale update must stop before FAT32 writes.
    batch.write_bytes(card_tool.install_input({'boot.txt': b'x'}, work / 'ordinary', wide)[0])
    copy(wide, card)
    put(card, 16384, bytes(512))
    no_writes(5, network=network)
    passed('trial-replay-rechecks-fallback-and-refuses-confirmation-mixed-inputs-and-shared-allocation-units')


def admission(root):
    """The runner's admission of an OS image that opens the card (tools/storage_bounds.py admit_os)."""
    root.mkdir()
    cid, port = '00112233445566778899aabbccddeeff', '3-3'
    backup = root / 'backup.bin'
    backup.write_bytes(bytes(520))
    scratch, approvals, points = root / 'scratch.json', root / 'approvals', root / 'points.json'
    scratch.write_text(json.dumps({cid: {'port': port, 'partition': [FLOOR, PARTITION], 'sectors': CARD}}))
    proof = (0x00112233, 0x44556677, 0x8899aabb, 0xccddeeff, CARD)
    approvals.mkdir()
    storage_bounds.register_restore_point(cid, port, backup, sha(backup.read_bytes()), points)
    record = storage_bounds.card_approval_path(cid, approvals)
    def admit(boot_area, **options):
        run = SimpleNamespace(**dict({'storage_write': True, 'port': port}, **options))
        return storage_bounds.admit_os(run, boot_area, approvals, scratch, points)
    def refused(boot_area, words, **options):
        try:admit(boot_area, **options)
        except ValueError as error:assert words in str(error), error
        else:raise AssertionError(('admitted', boot_area, options, words))
    refused(False, 'coordinator approval record')
    record.write_text(json.dumps({'card_cid': cid, 'port': port}))
    assert admit(False) == proof
    refused(False, '--storage-write', storage_write=False)
    refused(False, 'not listed', port='3-1')
    refused(True, 'boot_area')
    record.write_text(json.dumps({'card_cid': cid, 'port': port, 'boot_area': True}))
    assert admit(True) == proof
    points.write_text('{}')
    refused(True, 'No restore point')
    passed('the-runner-admits-a-card-writer-only-with-storage-write-a-listed-scratch-card-its-record-and-for-boot-writes-boot-area')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--stage2', type=Path, required=True)
    ap.add_argument('--boot0', type=Path, required=True)
    ap.add_argument('--output', type=Path, required=True)
    args = ap.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    work = harness.ram_directory('card-install-')
    model = Model(work)
    before, allocation = fixture(work, args.output)
    plan_dir, planned = plan(work, before, allocation, args)
    wanted = files()
    # The replacement card reports 4 MiB in high speed and 8 MiB in UHS.
    # A file precedes the boot record to exercise preflight before FAT writes.
    wide = copy(before, work / 'wide.img')
    alloc = args.output / 'wide.json'
    slots.allocate(SimpleNamespace(backup=wide, slot_a='65536:32768', slot_b='98304:32768',
                                   allocation_unit_sectors=16384, training_record=None, training_record_a=None,
                                   training_record_b=None, output=alloc))
    previous = sectors(wide, 8192, 1)
    try:
        slots.check_monitor(sectors(wide, MONITOR, 3), 16384)
    except ValueError:
        pass
    else:
        raise AssertionError('Accepted a fixed-map monitor on an 8 MiB card')
    for name in ('A', 'B'):
        output = args.output / ('slot-' + name)
        plan_wide = slots.plan(SimpleNamespace(allocation=alloc, card_image=wide,
                               image='%s@0x41000000' % (args.output / 'runtime.bin'), entry=0x41000000,
                               elf=None, build_id=bytes([ord(name)]) * 32, asset=[], area=None,
                               container=args.output / 'boot.manifest.json' if name == 'A' else None, output=output))
        assert plan_wide['slot'] == name
        batch = work / 'wide-install.bin'
        batch.write_bytes(card_tool.install_input({'boot.txt': b'disable=display\n'}, output, wide)[0])
        if name == 'A':
            assert batch.read_bytes()[:8] == b'SSINST03'
            code, result, _ = model.run(wide, batch, unit=8192)
            assert code == 0 and result['status'] == 'boot window refused' and not result['written_sectors'], result
        else:
            # A slot-only update must still match the live monitor.
            entry = sectors(wide, MONITOR + 2, 1)
            put(wide, MONITOR + 2, bytes(512))
            code, result, _ = model.run(wide, batch, unit=16384)
            assert code == 0 and result['status'] == 'boot window refused' and not result['written_sectors'], result
            put(wide, MONITOR + 2, entry)
        code, result, _ = model.run(wide, batch, unit=16384)
        assert code == 0 and result['status'] == 'ok', result
        assert slots.verify(SimpleNamespace(card_image=wide, allocation_unit_sectors=16384))['selected'] == name
        assert sectors(wide, 49152 if name == 'A' else 16384, 1) == (output / 'header.bin').read_bytes()
        assert sectors(wide, 8192, 1) == previous
    credential = module('install_wifi', 'tools/wifi-credential.py')
    network_record = credential.card_file({'ssid': 'check network', 'pmk': hashlib.sha256(b'an invented key').digest(),
                                           'password': 'an invented passphrase'})
    network = work / 'network'
    network.write_bytes(network_record)
    trial(work, model, wide, alloc, network)
    rollback = args.output / 'wide-rollback'
    slots.rollback(SimpleNamespace(card_image=wide, allocation=alloc, output=rollback))
    slots.apply(SimpleNamespace(card_image=wide, plan=rollback / 'plan.json', stop_after=None))
    assert slots.verify(SimpleNamespace(card_image=wide, allocation_unit_sectors=16384))['selected'] == 'A'
    passed('8-MiB-card-preflight-install-both-slots-and-rollback')

    # The slot and monitor each occupy one result alongside the files.
    limit = {'f%d' % i: b'' for i in range(16)}
    assert len(card_tool.install_input(limit)[1]) == 16
    del limit['f0']
    try:
        card_tool.install_input(limit, plan_dir, before)
    except ValueError as error:
        assert '16 records' in str(error), error
    else:
        raise AssertionError('packaged 17 install records')
    data, summary = card_tool.install_input(wanted, plan_dir, before)
    install = work / 'install.bin'
    install.write_bytes(data)
    assert [s[0] for s in summary][-2:] == ['slot A', 'monitor'], summary

    # The install, and the card `boot-slots.py apply` makes from the same plan.
    installed = copy(before, work / 'installed.img')
    code, result, writes = model.run(installed, install)
    assert code == 0 and result['status'] == 'ok' and result['card'] == 2, result
    assert all(r['done'] == 'written' for r in result['records']), result['records']
    by_path = {'/' + p: sha(d) for p, d in wanted.items()}
    for record, (what, size, digest) in zip(result['records'], summary):
        assert record['bytes'] == (size if record['kind'] == 'file' else size), (record, size)
        if record['kind'] == 'file':
            assert record['sha256'] == by_path[what], what
    applied = copy(before, work / 'applied.img')
    slots.apply(SimpleNamespace(plan=plan_dir / 'plan.json', card_image=applied, stop_after=None))
    mine, theirs, original = boot_area(installed), boot_area(applied), boot_area(before)
    lo, hi = FIRST_STAGE[0] * 512, (FIRST_STAGE[0] + FIRST_STAGE[1]) * 512
    assert mine[:lo] == theirs[:lo] and mine[hi:] == theirs[hi:], 'the install differs from boot-slots.py apply below the partition'
    assert mine[lo:hi] == original[lo:hi] != theirs[lo:hi], 'the install wrote the first stage'
    verified = slots.verify(SimpleNamespace(card_image=installed, allocation_unit_sectors=8192))
    assert verified['selected'] == planned['slot'] and verified['slots'][planned['slot']]['generation'] == planned['generation'], verified
    fsck(installed)
    passed('install-%d-files-slot-%s-and-monitor-equal-to-apply-except-the-first-stage-%d-writes' % (len(wanted), planned['slot'], writes))

    final = boot_area(installed)
    again = copy(installed, work / 'again.img')
    code, result, _ = model.run(again, install)
    assert code == 0 and result['status'] == 'ok' and result['written_sectors'] == 0, result
    assert all(r['done'] == 'already on the card' for r in result['records']), result['records']
    assert sectors(again, 0, CARD) == sectors(installed, 0, CARD)
    passed('a-second-run-finds-everything-in-place-and-writes-nothing')

    # The run's Wi-Fi network, beside the input's records: an invented one, installed on a card that holds the rest.
    card = copy(installed, work / 'network.img')
    code, result, _ = model.run(card, install, network=network)
    assert code == 0 and result['status'] == 'ok', result
    assert result['records'][-1] == {'kind': 'wifi network', 'target': None, 'done': 'written', 'recoveries': 0, 'bytes': 260,
                                     'first_sector': None, 'sha256': None}, result['records'][-1]
    assert all(r['done'] == 'already on the card' for r in result['records'][:-1]), result['records']
    assert sectors(card, FLOOR, PARTITION).count(network_record) == 1
    code, result, commands = model.run(card, install, network=network)
    assert code == 0 and result['status'] == 'ok' and commands == 0, result
    assert result['records'][-1]['done'] == 'already on the card' and result['records'][-1]['sha256'] is None
    fsck(card)
    passed('wifi-install-then-replay-with-zero-writes-no-digest-and-no-retained-key')

    # A reset at each write command. The header sectors and what each may hold.
    old = {at: sectors(before, at, 1) for at in (8192, MONITOR)}
    new = {at: sectors(installed, at, 1) for at in (8192, MONITOR)}
    zero = bytes(512)
    package_sectors = next(w['sectors'] for w in planned['writes'] if w['name'] == 'monitor-package')
    for cut in range(1, writes + 1):
        card = copy(before, work / 'cut.img')
        code, _, _ = model.run(card, install, cut)
        assert code == 77, cut
        now = boot_area(card)
        assert now[:512] == original[:512] and now[lo:hi] == original[lo:hi], cut
        for at in (8192, MONITOR):
            assert sectors(card, at, 1) in (old[at], zero, new[at]), (cut, at)
        slot_new = sectors(card, 8192, 1) == new[8192]
        if slot_new:
            assert slots.verify(SimpleNamespace(card_image=card, allocation_unit_sectors=8192))['selected'] == 'A', cut
        if sectors(card, MONITOR, 1) == new[MONITOR]:
            assert slot_new and sectors(card, MONITOR, package_sectors) == sectors(installed, MONITOR, package_sectors), cut
        code, result, _ = model.run(card, install)
        assert code == 0 and result['status'] == 'ok', (cut, result)
        assert boot_area(card)[:lo] == final[:lo] and boot_area(card)[hi:] == final[hi:], cut
        fsck(card)
        os.replace(card, work / 'trash-cut.img')
    passed('a-reset-at-each-of-%d-writes-leaves-old-zero-or-complete-headers-and-a-rerun-completes' % writes)

    # A card that changed since the plan: an earlier slot A header that is not the one the plan read.
    changed = copy(before, work / 'changed.img')
    header = bytearray(old[8192]); header[100] ^= 1
    put(changed, 8192, bytes(header))
    snapshot = sectors(changed, 0, CARD)
    code, result, _ = model.run(changed, install)
    assert code == 0 and result['status'] == 'card changed since the plan' and result['written_sectors'] == 0, result
    assert sectors(changed, 0, CARD) == snapshot
    passed('a-card-that-changed-since-the-plan-is-refused-before-any-write')

    # Inputs that name sectors outside a target's area: the first stage as the monitor's payload, a slot payload past the
    # floor. Their digests and the previous contents are right, so only the fence's window refuses them.
    def boot_record(target, first, payload, header_at):
        found = sectors(before, first, len(payload) // 512)
        head = (card_tool.INSTALL_MAGIC + struct.pack('<IIQQQ', 1, target, len(payload) + 512, first, len(payload) // 512) +
                hashlib.sha256(payload).digest() + hashlib.sha256(found).digest() +
                hashlib.sha256(zero).digest() + hashlib.sha256(sectors(before, header_at, 1)).digest() + struct.pack('<I', 8192))
        return head.ljust(512, b'\0') + payload + zero
    for name, record in (('first-stage', boot_record(2, 16, bytes(512 * 4), MONITOR)),
                         ('past-the-floor', boot_record(0, FLOOR - 2, bytes(512 * 4), 8192))):
        bad = work / ('bad-%s.bin' % name)
        bad.write_bytes(record)
        card = copy(before, work / 'bad.img')
        snapshot = sectors(card, 0, CARD)
        code, result, _ = model.run(card, bad)
        assert code == 0 and result['status'] == 'boot window refused' and result['written_sectors'] == 0, (name, result)
        assert sectors(card, 0, CARD) == snapshot, name
        os.replace(card, work / 'trash-bad.img')
    passed('the-fence-refuses-a-window-over-the-first-stage-or-past-the-floor')

    for path in ('sunstone/wifi/home', 'SUNSTONE/BT/keys', 'sunstone/ssh/identity'):
        try:card_tool.install_input({path: b'x'})
        except ValueError:pass
        else:raise AssertionError('A private setting was packed: ' + path)
    try:card_tool.install_input(None, plan_dir, installed)
    except ValueError as error:assert 'not the one the plan was made on' in str(error), error
    else:raise AssertionError('A plan was packed against another card image')
    passed('the-host-command-refuses-private-settings-and-another-card-image')
    admission(args.output / 'admission')
    (args.output / 'results.json').write_text(json.dumps({'cases': rows, 'device_access': False}, indent=2) + '\n')
    print('%d checks passed; no device access' % len(rows))


if __name__ == '__main__':
    main()
