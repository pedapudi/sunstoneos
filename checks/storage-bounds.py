#!/usr/bin/env python3
"""Check the runner's bounded card-write admission (tools/storage_bounds.py, policy() in tools/board_images.py).

Builds linked AArch64 images, classifies them (read-only, no SD core, write-capable), runs the real policy()
on every submission shape against coordinator approval records in a temporary directory, and follows the
first input through the real queue (submit, frozen inventory, claim, post-freeze verification).
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from types import SimpleNamespace
from unittest.mock import patch

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import board
import board_images as images
import storage_bounds as bounds


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, required=True)
    a = ap.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    # The board runner's FEL lock, run evidence and scratch go to this check's own directory (checks/gate-slots.py).
    board.CACHE = out / 'board-cache'; board.CACHE.mkdir()
    count = [0]
    refused = harness.refused

    def no(action, reason):
        count[0] += 1
        return refused(action, reason)

    def link(name, source):
        c, elf = out / f'{name}.c', out / f'{name}.elf'
        c.write_text(source)
        r = subprocess.run(['/usr/bin/clang-21', '--target=aarch64-none-elf', '-ffreestanding', '-nostdlib', '-O1', '-g',
                            '-fuse-ld=lld', f'--ld-path={harness.LLD}', '-Wl,-Ttext=0x41000000', '-Wl,--build-id=none',
                            str(c), '-o', str(elf)], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        return elf

    base = bounds.smhc0_base()
    assert base == 0x04020000 and bounds.BASE_SOURCE.name == 'a733_mmc_platform.h'
    # Classification.
    readonly = link('readonly', 'volatile const unsigned sunxi_mmc_read_only_build = 0x52444f4e;\n'
                                'int sunxi_mmc_read(void) { return 1; }\nvoid _start(void) {}\n')
    nocore = link('nocore', 'void _start(void) {}\n')
    table = link('table', 'const unsigned masters[2] = {0x04020000, 1};\nvoid _start(void) { (void)masters; }\n')
    blob = link('blob', 'const unsigned weights[2048] = {0x04020000, 1};\nvoid _start(void) { (void)weights; }\n')
    named = link('named', 'int sunxi_mmc_write(void) { return 1; }\nvoid _start(void) {}\n')
    renamed = link('renamed', 'void quiet(void) { *(volatile unsigned *)0x04020000 = 1; }\nvoid _start(void) { quiet(); }\n')
    literal = link('literal', 'const unsigned window[4] = {0x04020000, 0x04020100};\nvoid _start(void) { (void)window; }\n')
    cls = {name: bounds.classify(path) for name, path in
           [('readonly', readonly), ('nocore', nocore), ('table', table), ('blob', blob), ('named', named),
            ('renamed', renamed), ('literal', literal)]}
    assert cls == {'readonly': 'read-only', 'nocore': 'no-core', 'table': 'no-core', 'blob': 'no-core',
                   'named': 'write-capable', 'renamed': 'write-capable', 'literal': 'write-capable'}, cls
    raw = out / 'raw.bin'
    raw.write_bytes(b'MODEL ONLY')
    assert bounds.classify(raw) == 'write-capable'
    # The read-only image must still pass the repository's own scan.
    assert not bounds._scan_module().scan(readonly.read_bytes()), 'read-only stand-in fails the write-path scan'

    # A card backup: sector records in increasing order: the MBR, the boot sector and the first FSInfo sector. This
    # card's partition starts at 32,768 and holds 1,000,000 sectors; 64 reserved sectors and two FATs of 14,912 sectors
    # put its data area at 62,656 (the check expects exactly those values, derived from the tables).
    def card_backup(path, start=32768, total=1_000_000, ptype=0x0c, extra_entry=None, mbr_ok=True):
        mbr = bytearray(512)
        mbr[446 + 4] = ptype
        struct.pack_into('<II', mbr, 446 + 8, start, total)
        if extra_entry:
            mbr[462 + 4] = extra_entry
            struct.pack_into('<II', mbr, 462 + 8, start + total, 100)
        mbr[510:512] = b'\x55\xaa'
        boot = bytearray(512)
        struct.pack_into('<H', boot, 14, 64)
        boot[16] = 2
        struct.pack_into('<II', boot, 32, total, 14912)
        boot[510:512] = b'\x55\xaa'
        root = start + 64 + 2 * 14912                                       # the root cluster: 64 sectors at the data start
        records = (struct.pack('<Q', 0) + bytes(mbr) if mbr_ok else b'') + struct.pack('<Q', start) + bytes(boot) + \
            struct.pack('<Q', start + 1) + bytes(512) + b''.join(struct.pack('<Q', root + i) + bytes(512) for i in range(64))
        path.write_bytes(records)
        return path
    backup = card_backup(out / 'backup.bin')
    digest = hashlib.sha256(backup.read_bytes()).hexdigest()
    assert bounds.partition_bounds(bounds.parse_backup(backup, digest)) == (32768, 32768 + 1_000_000)
    end = 32768 + 1_000_000
    ranges = [[32768, 2], [62656, 64], [62720, 64], [65536, 900000]]          # boot+FSInfo, root cluster, new directory, data
    backup_ranges = [[0, 1], [32768, 2], [62656, 64]]
    data_ranges = [[62720, 64], [65536, 900000]]                              # far beyond the earlier 1 GiB cap
    approvals = out / 'approvals'
    approvals.mkdir()

    cid = '0123456789abcdef0123456789abcdef'
    # The restore point of this card (its first full capture), on port 3-1.
    registry = out / 'restore-points.json'
    bounds.register_restore_point(cid, '3-1', backup, digest, registry)

    def blob_of(rs, bk, h, card=None):
        return bounds.encode_input([tuple(r) for r in rs], [tuple(r) for r in bk], h, card or cid)

    def record(rs=ranges, bk=backup_ranges, h=digest, backup_file=backup, data=data_ranges, port='3-1',
               image=bounds.ANY_IMAGE, directory=approvals):
        path = bounds.approval_path(blob_of(rs, bk, h), directory)
        path.write_text(json.dumps({'ranges': rs, 'backup_ranges': bk, 'data_ranges': data, 'backup_sha256': h,
                                    'backup': str(backup_file), 'port': port, 'image': image, 'card_cid': cid}))
        return path

    counter = [0]

    def case(rs=ranges, bk=backup_ranges, h=digest, backup_file=backup, data=data_ranges, **kw):
        """Write the record and the input blob for these bounds; return (descriptor, input path)."""
        record(rs, bk, h, backup_file, data, **kw)
        counter[0] += 1
        blob_file = _write(out / f'case-{counter[0]}.bin', blob_of(rs, bk, h))
        return {'storage_bounds': {'ranges': rs, 'backup_ranges': bk, 'backup_sha256': h, 'card_cid': cid}}, blob_file

    def submit(image, descriptor=None, *, flag=True, port='3-1', inputs=None, directory=approvals, approved='coordinator'):
        args = SimpleNamespace(approved_by=approved, storage_write=flag, port=port, image=image,
                               input=list(inputs if inputs is not None else ()), host_tree=None)
        with patch.dict(os.environ, {'SUNSTONE_STORAGE_APPROVALS': str(directory), 'SUNSTONE_RESTORE_POINTS': str(registry),
                                     'SUNSTONE_SCRATCH_CARDS': str(out / 'scratch-cards.json')}):
            images.policy({'descriptor': descriptor or {}, 'symbols': {}}, args)
        return args

    blob_path = _write(out / 'bounds.bin', blob_of(ranges, backup_ranges, digest))
    other = _write(out / 'other.bin', blob_path.read_bytes()[:-1] + b'\x01')
    good = {'storage_bounds': {'ranges': ranges, 'backup_ranges': backup_ranges, 'backup_sha256': digest, 'card_cid': cid}}
    # Read-only images and images without an SD core pass with no flags and no records.
    for image in (readonly, nocore, table, blob):
        submit(image, flag=False, approved=None)
    # Everything else needs admission: no flag, no record, no descriptor, wrong input, wrong port.
    for image in (named, renamed, literal, raw):
        no(lambda: submit(image, flag=False, approved=None), 'needs --storage-write')
        no(lambda: submit(image, good, inputs=(blob_path,)), 'No coordinator approval record')
        record()
        no(lambda: submit(image, good, port='3-3', inputs=(blob_path,)), 'another port')
        no(lambda: submit(image, {}, inputs=(blob_path,)), 'storage_bounds')
        no(lambda: submit(image, good), 'first input')
        no(lambda: submit(image, good, inputs=(other,)), 'first input')
        no(lambda: submit(image, good, inputs=(blob_path,), directory=out / 'empty'), 'No coordinator approval record')
        submit(image, good, inputs=(blob_path,))                      # the approval record admits it
        submit(image, good, approved=None, inputs=(blob_path,))       # --approved-by plays no part: the record is the approval
        bounds.approval_path(blob_path.read_bytes(), approvals).unlink()
    # The record must match the descriptor, the port, the image and the partition.
    sha = images.sha(named)
    d, i = case(image='deadbeef')
    no(lambda: submit(named, d, inputs=(i,)), 'does not name this image')
    d, i = case(image=sha)
    submit(named, d, inputs=(i,))
    d, i = case(port='3-3')
    no(lambda: submit(named, d, inputs=(i,)), 'another port')
    d, i = case()
    submit(named, d, inputs=(i,))
    # Write ranges: below the start, overlapping, unsorted, empty, past the end; the last two sectors are admitted.
    for name, rs in {'below the partition': [[32767, 1]], 'overlap': [[40000, 100], [40050, 10]], 'unsorted': [[50000, 1], [40000, 1]],
                     'empty range': [[40000, 0]], 'past the partition end': [[end - 1, 2]], 'empty list': []}.items():
        d, i = case(rs=rs, data=[])
        no(lambda: submit(named, d, inputs=(i,)), '')
    d, i = case(rs=[[end - 2, 2]], data=[[end - 2, 2]])
    submit(named, d, inputs=(i,))
    # Backup ranges: listed sectors must be the file's sectors, in the partition or sector 0, sorted and disjoint.
    for label, bk, text in (('a sector the file lacks', [[0, 1], [32768, 3], [62656, 64]], 'exactly the listed'),
                            ('a sector the list lacks', [[0, 1], [32768, 1], [62656, 64]], 'exactly the listed'),
                            ('outside the partition', [[0, 1], [32768, 2], [62656, 64], [end, 1]], 'outside the partition'),
                            ('sector 1 is not sector 0', [[1, 1], [32768, 2], [62656, 64]], 'outside the partition'),
                            ('unsorted', [[32768, 2], [0, 1], [62656, 64]], 'sorted'),
                            ('empty list', [], 'at least one backup range')):
        d, i = case(bk=bk)
        no(lambda: submit(named, d, inputs=(i,)), text)
    # Metadata inside the write ranges must be backed up; the data exemption cannot cover the boot, FSInfo or FAT area.
    d, i = case(rs=[[32768, 2], [32770, 1]], data=[])
    no(lambda: submit(named, d, inputs=(i,)), 'not backed up')
    d, i = case(data=[[32768, 2]])
    no(lambda: submit(named, d, inputs=(i,)), 'metadata')
    d, i = case(data=[[62720, 64], [65536, 950_000]])
    no(lambda: submit(named, d, inputs=(i,)), 'not inside a write range')
    d, i = case(rs=[[32768, 2], [62656, 64], [65536, 900000]], bk=[[0, 1], [32768, 2], [62656, 32]], data=[[65536, 900000]])
    no(lambda: submit(named, d, inputs=(i,)), 'exactly the listed')
    d, i = case(rs=[[32768, 2], [62656, 64], [65536, 900000]], bk=[[0, 1], [32768, 2], [62656, 64]], data=[[62656, 64], [65536, 900000]])
    submit(named, d, inputs=(i,))                                          # a directory declared as data is the approval's choice
    d, i = case(rs=[[32768, 2], [62688, 32], [65536, 900000]], bk=[[0, 1], [32768, 2], [62656, 64]], data=[[65536, 900000]])
    submit(named, d, inputs=(i,))                                          # half the root cluster, backed up in full
    # Replacement cards: another start and size move both limits.
    moved = card_backup(out / 'moved.bin', start=8192, total=500_000)
    mv = hashlib.sha256(moved.read_bytes()).hexdigest()
    mrs = [[8192, 2], [9000, 100], [507_000, 1]]
    d, i = case(rs=mrs, bk=[[0, 1], [8192, 2], [38080, 64]], h=mv, backup_file=moved, data=[[9000, 100], [507_000, 1]])
    no(lambda: submit(named, d, inputs=(i,)), 'metadata')                  # 9,000 is below the moved card's data area (8,192 + 64 + 29,824)
    mrs = [[8192, 2], [40000, 100], [507_000, 1]]
    d, i = case(rs=mrs, bk=[[0, 1], [8192, 2], [38080, 64]], h=mv, backup_file=moved, data=[[40000, 100], [507_000, 1]])
    submit(named, d, inputs=(i,))
    for label, rs in {'below the moved start': [[8191, 1]], 'past the moved end': [[508_191, 2]],
                      'the old constant start is not special': [[32768, 1_000_000]]}.items():
        d, i = case(rs=rs, bk=[[0, 1], [8192, 2], [38080, 64]], h=mv, backup_file=moved, data=[])
        no(lambda: submit(named, d, inputs=(i,)), '')
    nombr = card_backup(out / 'nombr.bin', mbr_ok=False)
    two = card_backup(out / 'two.bin', extra_entry=0x0b)
    notfat = card_backup(out / 'notfat.bin', ptype=0x83)
    for label, bk_file, bk, text in (('no MBR', nombr, [[32768, 2], [62656, 64]], 'sector 0'), ('two FAT32 entries', two, [[0, 1], [32768, 2], [62656, 64]], 'exactly one'),
                                     ('no FAT32 entry', notfat, [[0, 1], [32768, 2], [62656, 64]], 'exactly one')):
        h2 = hashlib.sha256(bk_file.read_bytes()).hexdigest()
        d, i = case(rs=[[40000, 1]], bk=bk, h=h2, backup_file=bk_file, data=[[40000, 1]])
        no(lambda: submit(named, d, inputs=(i,)), text)
    # Hash and file: a changed file, a short file, a bad hash string, an extra descriptor key.
    flipped = out / 'flipped.bin'
    flipped.write_bytes(bytes([backup.read_bytes()[0] ^ 1]) + backup.read_bytes()[1:])
    d, i = case(backup_file=flipped)
    no(lambda: submit(named, d, inputs=(i,)), 'differs from the approved hash')
    for h in ('', 'ab', digest.upper(), digest[:-1]):
        no(lambda: submit(named, {'storage_bounds': {'ranges': ranges, 'backup_ranges': backup_ranges, 'backup_sha256': h, 'card_cid': cid}},
                          inputs=(blob_path,)), 'Invalid storage_bounds')
    no(lambda: submit(named, {'storage_bounds': {'ranges': ranges, 'backup_ranges': backup_ranges, 'backup_sha256': digest, 'card_cid': cid, 'extra': 1}},
                      inputs=(blob_path,)), 'storage_bounds')
    no(lambda: submit(named, {'storage_bounds': {'ranges': ranges, 'backup_sha256': digest, 'card_cid': cid}}, inputs=(blob_path,)), 'backup_ranges')
    # An unordered backup file is refused even when its hash is right.
    unordered = out / 'unordered.bin'
    recs = backup.read_bytes()
    unordered.write_bytes(recs[520:1040] + recs[:520] + recs[1040:])
    d, i = case(backup_file=unordered, h=hashlib.sha256(unordered.read_bytes()).hexdigest())
    no(lambda: submit(named, d, inputs=(i,)), 'increasing order')
    record()
    submit(named, good, inputs=(blob_path,))

    boot_area_cases(out, named, submit, no, approvals, registry, cid)
    card_volume_cases(no, cid)

    # Lifecycle: the real queue freezes the first input; a changed byte or a swapped blob cannot run.
    queue_root = out / 'queue'
    source = out / 'source.elf'
    source.write_bytes(named.read_bytes())
    parser = argparse.ArgumentParser()
    board.run_options(parser, True)
    parser.add_argument('--evidence', type=Path)
    parser.add_argument('--worker', default='storage-write')
    parser.add_argument('--hypothesis', default='bounds reach the image unchanged')
    argv = [str(source), '--port', '3-1', '--evidence', str(out / 'run'), '--kind', 'probe',
            '--reference', 'docs/board-runner.md#submit-a-frozen-image-and-hypothesis', '--storage-write',
            '--approved-by', 'coordinator', '--preserve-dram']
    with patch.object(board, 'port_idle', return_value=True):
        queue = board.Queue(queue_root)
        job = queue.submit(parser.parse_args(argv + ['--input', str(blob_path)]))
        entry = Path(job['directory'])
        frozen_input = Path(job['options']['input'][0])
        assert frozen_input.read_bytes() == blob_path.read_bytes(), 'the queue froze other bytes than the admitted blob'
        assert job['frozen'][str(frozen_input.relative_to(entry))] == images.sha(blob_path), 'the frozen inventory omits the input'
        # Policy sees the frozen copy, and the post-freeze check passes on it.
        args = SimpleNamespace(approved_by='coordinator', storage_write=True, port='3-1', image=named, input=[frozen_input], host_tree=None)
        with patch.dict(os.environ, {'SUNSTONE_STORAGE_APPROVALS': str(approvals), 'SUNSTONE_RESTORE_POINTS': str(registry)}):
            images.policy({'descriptor': good, 'symbols': {}}, args)
        bounds.verify_delivered(args)
        # A swap after admission is caught by verify_delivered ...
        args.input = [other]
        no(lambda: bounds.verify_delivered(args), 'differs from the admitted storage bounds')
        # ... and a swap inside the queue entry stops the claim.
        frozen_input.write_bytes(other.read_bytes())
        assert queue.claim('3-1') is None, 'a queue entry with a swapped input was claimed'
        assert 'Queued input bytes changed' in json.dumps(queue.job(job['id'])), 'the swap was not recorded as a refusal'
        # A resubmission with other bytes is a new entry whose own blob needs its own record.
        second = queue.submit(parser.parse_args(argv + ['--input', str(other), '--hypothesis', 'a different blob']))
        assert Path(second['directory']) != entry and Path(second['options']['input'][0]).read_bytes() == other.read_bytes()
        args = SimpleNamespace(approved_by='coordinator', storage_write=True, port='3-1', image=named,
                               input=[Path(second['options']['input'][0])], host_tree=None)
        with patch.dict(os.environ, {'SUNSTONE_STORAGE_APPROVALS': str(approvals), 'SUNSTONE_RESTORE_POINTS': str(registry)}):
            no(lambda: images.policy({'descriptor': good, 'symbols': {}}, args), 'first input')
    print(f'storage-bounds: classification of 7 images; read-only and no-core pass unchanged; {count[0]} refusals; '
          'complete submission admitted; first input frozen byte for byte and unswappable')


def boot_area_cases(out, named, submit, no, approvals, registry, cid):
    """The boot-area class on a listed scratch card under its standing record (storage-card-<cid>.json, boot_area): a first
    stage in sectors 16..511, an MBR that moves the partition start, and extents from sector 512 below the partition."""
    card = '2750485344333247120000029d014c47'
    stranger = 'fedcba9876543210fedcba9876543210'
    listing = out / 'scratch-cards.json'                              # submit() points the runner's listing here

    def listed(port='3-3'):
        listing.write_text(json.dumps({card: {'port': port, 'partition': [2048, 61065216]}}))

    def standing(**changes):
        bounds.card_approval_path(card, approvals).write_text(json.dumps({'card_cid': card, 'port': '3-3', 'boot_area': True, **changes}))

    def mbr(start):
        sector = bytearray(512)
        sector[446 + 4] = 0x0c
        struct.pack_into('<II', sector, 446 + 8, start, 61065216)
        sector[510:512] = b'\x55\xaa'
        return bytes(sector)

    def backup_file(name, start=2048, extra=()):
        content = {0: mbr(start)}
        content.update({s: bytes([s & 0xff]) * 512 for s in range(16, 512)})
        content.update({s: bytes(512) for s in extra})
        path = out / name
        path.write_bytes(b''.join(struct.pack('<Q', s) + content[s] for s in sorted(content)))
        return path, hashlib.sha256(path.read_bytes()).hexdigest()

    old, old_sha = backup_file('boot-area-old.bin')
    new, new_sha = backup_file('boot-area-new.bin', start=139264)
    bounds.register_restore_point(card, '3-3', old, old_sha, registry)
    listed()
    standing()
    serial = [0]

    def case(first, count, data=None, h=new_sha, backup_path=new, bk=bounds.BOOT_AREA_BACKUP, card_id=card, cand=None):
        data = bytes((first + n) & 0xff for n in range(count * 512)) if data is None else data
        blob = bounds.encode_input([(first, count)], [tuple(r) for r in bk], h, card_id)
        serial[0] += 1
        blob_path = _write(out / f'boot-area-{serial[0]}.bin', blob)
        extent = _write(out / f'boot-area-{serial[0]}-extent.bin', bounds.write_extent_input(first, data))
        descriptor = {'storage_boot_area': {'ranges': [[first, count]], 'backup_ranges': bk, 'backup_sha256': h, 'backup': str(backup_path),
                                            'card_cid': card_id, 'candidate_sha256': cand or hashlib.sha256(data).hexdigest()}}
        return descriptor, blob_path, extent

    def run(d, i, e, port='3-3'):
        return submit(named, d, port=port, inputs=(i, e))

    # Admitted: a first stage before the MBR move, the move, then the TOC1, a slot header, a slot and the records.
    d, i, e = case(16, 481, h=old_sha, backup_path=old)
    args = run(d, i, e)
    assert args.storage_candidate == d['storage_boot_area']['candidate_sha256']
    bounds.verify_delivered(args)
    args.input = [i, case(16, 481, data=bytes(481 * 512))[2]]
    no(lambda: bounds.verify_delivered(args), 'delivered candidate differs')
    moved = bytearray(mbr(2048)); struct.pack_into('<II', moved, 446 + 8, 139264, 61065216 + 2048 - 139264); moved = bytes(moved)
    assert run(*case(0, 1, data=moved, h=old_sha, backup_path=old)).storage_candidate == hashlib.sha256(moved).hexdigest()
    for first, count in ((8192, 1), (32800, 96), (40960, 40960), (122880, 16384)):
        run(*case(first, count))
    # The MBR: only a later start with the same end, the same boot code, type, other entries and signature.
    for name, change, reason in (
            ('end', lambda m: struct.pack_into('<I', m, 446 + 12, 61065216 - 139264), 'keep its end'),
            ('earlier', lambda m: struct.pack_into('<II', m, 446 + 8, 1024, 61065216 + 1024), 'move the partition start later'),
            ('inside-backup', lambda m: struct.pack_into('<II', m, 446 + 8, 256, 61065216 + 1792), 'move the partition start later'),
            ('boot-code', lambda m: m.__setitem__(0, 0xea), 'changes more than'),
            ('type', lambda m: m.__setitem__(446 + 4, 0x07), 'changes more than'),
            ('second-entry', lambda m: m.__setitem__(462 + 4, 0x0c), 'changes more than'),
            ('signature', lambda m: m.__setitem__(511, 0), 'boot signature')):
        bad = bytearray(moved); change(bad)
        no(lambda: run(*case(0, 1, data=bytes(bad), h=old_sha, backup_path=old)), reason)
    # The extent: outside the backed-up sectors, sector 0 with more, or over the partition.
    no(lambda: run(*case(16, 2040, h=old_sha, backup_path=old)), 'outside the backed-up sectors')
    no(lambda: run(*case(1, 481, h=old_sha, backup_path=old)), 'outside the backed-up sectors')
    no(lambda: run(*case(0, 2, h=old_sha, backup_path=old)), 'neither sector 0 alone')
    no(lambda: run(*case(139263, 2)), 'below the FAT32 partition start')
    no(lambda: run(*case(32800, 96, h=old_sha, backup_path=old)), 'below the FAT32 partition start')   # before the MBR move
    low, low_sha = backup_file('boot-area-low-partition.bin', start=400)
    no(lambda: run(*case(16, 481, h=low_sha, backup_path=low)), 'overlaps the FAT32 partition')
    # The backup: exactly sector 0 and sectors 16..511, in the ranges and in the named file, which must match its hash.
    no(lambda: run(*case(8192, 1, bk=[[16, 496]])), 'exactly sector 0 and sectors 16..511')
    no(lambda: run(*case(8192, 1, bk=[[0, 1], [16, 496], [2048, 1]])), 'exactly sector 0 and sectors 16..511')
    wide, wide_sha = backup_file('boot-area-wide.bin', extra=(2048,))
    no(lambda: run(*case(8192, 1, h=wide_sha, backup_path=wide)), 'exactly the listed backup sectors')
    no(lambda: run(*case(8192, 1, h=old_sha)), 'differs')
    # The candidate, the mode word and the inputs.
    no(lambda: run(*case(8192, 1, cand='1' * 64)), 'candidate differs from storage_boot_area')
    d, i, e = case(8192, 1)
    no(lambda: run(d, i, case(8193, 1)[2]), 'raw-extent mode for the extent')
    no(lambda: run(d, i, _write(out / 'short-extent.bin', bounds.write_extent_input(8192, b''))), 'whole number of sectors')
    no(lambda: submit(named, d, port='3-3', inputs=(i,)), 'takes the bounds blob and the raw-extent mode input')
    for other in ({'storage_bounds': {}}, {'storage_scratch': {}}):
        no(lambda: submit(named, dict(d, **other), port='3-3', inputs=(i, e)), 'one of storage_bounds, storage_scratch and storage_boot_area')
    extra = json.loads(json.dumps(d)); extra['storage_boot_area']['extra'] = 1
    no(lambda: run(extra, i, e), 'storage_boot_area needs')
    # The standing approval: the card's record must cover the boot area, on this port; the card must be a scratch card on
    # this port and have its restore point here.
    standing(boot_area=False)
    no(lambda: run(d, i, e), 'does not cover the boot area')
    standing(port='3-1')
    no(lambda: run(d, i, e), 'another card or port')
    bounds.card_approval_path(card, approvals).unlink()
    no(lambda: run(d, i, e), 'No coordinator approval record for the card')
    standing()
    no(lambda: run(d, i, e, port='3-1'), 'scratch card on this port')
    listed('3-1')
    no(lambda: run(d, i, e), 'scratch card on this port')
    listing.write_text('{}')
    no(lambda: run(d, i, e), 'scratch card on this port')
    listing.write_text(json.dumps({stranger: {'port': '3-3', 'partition': [2048, 61065216]}}))
    bounds.card_approval_path(stranger, approvals).write_text(json.dumps({'card_cid': stranger, 'port': '3-3', 'boot_area': True}))
    no(lambda: run(*case(8192, 1, card_id=stranger)), 'No restore point')
    listed()
    run(d, i, e)
    print('storage-bounds: boot-area first stage, mbr and layout admitted under the card\'s standing record; extent, backup, '
          'candidate, record and class refusals hold')


def card_volume_cases(no, cid):
    """The write bounds of a card boot (storage_bounds.volume, card_write_input, admit_card_input): the card's FAT32 volume
    from its MBR entry and the boot sector's BPB, one range for this card; a range inside the volume is admitted and one
    that leaves it is refused. The OS's object then holds each write to the range (checks/card-boot.py device_writes)."""
    def card(start=8192, entry=500_000, total=500_000, ptype=0x0c, reserved=32, fat=3900, signature=True):
        mbr, boot = bytearray(512), bytearray(512)
        struct.pack_into('<B3xII', mbr, 446 + 4, ptype, start, entry)
        mbr[510:512] = b'\x55\xaa'
        struct.pack_into('<BH', boot, 13, 8, reserved); boot[16] = 2
        struct.pack_into('<II', boot, 32, total, fat)
        if signature:
            boot[510:512] = b'\x55\xaa'
        sectors = {0: bytes(mbr), start: bytes(boot)}
        return lambda sector: sectors.get(sector, bytes(512))
    assert bounds.volume(card()) == (8192, 508192)
    assert bounds.volume(card(total=400_000)) == (8192, 408192)            # a volume smaller than its entry
    blob = bounds.card_write_input(card(), cid)
    assert blob == bounds.encode_scratch((8192, 500_000), cid)
    assert bounds.admit_card_input(blob, (8192, 508192), cid) == (8192, 500_000)
    assert bounds.admit_card_input(bounds.encode_scratch((9000, 10), cid), (8192, 508192)) == (9000, 10)
    assert bounds.cid_hex([11, 22, 33, 44]) == '0000000b' '00000016' '00000021' '0000002c'    # word 0 first, each big-endian
    no(lambda: bounds.volume(card(total=500_001)), 'runs past its MBR partition entry')
    no(lambda: bounds.volume(card(ptype=0x83)), 'exactly one FAT32 partition entry')
    no(lambda: bounds.volume(card(signature=False)), 'partition boot sector')
    no(lambda: bounds.volume(card(reserved=0)), 'not a FAT32 boot sector')
    no(lambda: bounds.volume(card(fat=250_000)), 'no data area')
    for name, (first, count) in {'past the end': (8192, 500_001), 'before the start': (8191, 10), 'the boot area': (16, 1),
                                 'after the end': (508192, 1)}.items():
        no(lambda: bounds.admit_card_input(bounds.encode_scratch((first, count), cid), (8192, 508192), cid), 'leave the card')
    no(lambda: bounds.admit_card_input(blob, (8192, 508192), 'f' * 32), 'another card')
    no(lambda: bounds.admit_card_input(bounds.encode_input([[8192, 10]], [[0, 1]], '0' * 64, cid), (8192, 508192), cid),
       'SSBW0004')
    no(lambda: bounds.admit_card_input(blob + b'\0', (8192, 508192), cid), 'SSBW0004')
    print('storage-bounds: card write bounds are the FAT32 volume from the MBR entry and BPB; inside admitted, outside refused')


def _write(path, data):
    path.write_bytes(data)
    return path


if __name__ == '__main__':
    main()
