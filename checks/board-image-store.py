#!/usr/bin/env python3
"""Check that tools/board_image_store.py keeps each queue image once and that every path keeps its bytes.

It builds a miniature queue in the output directory: entries that hold the same image at the four places an entry holds one
(image.elf, run/image.elf, run/bundle/image.elf, template/board/image.elf), an entry with another image, a queued and a running
entry, and an entry whose copy differs from the stored file of its name. The check requires:
  dry run    fold without --apply changes nothing and reports the copies and bytes it would fold;
  fold       after fold --apply every copy of a done entry is a hard link to QUEUE/images/SHA256.elf, the stored files are
             read-only, each path holds exactly the bytes it held before, and the bytes freed are the copies beyond the first;
  active     a queued or running entry, or one whose entry.json does not say done, is left as it is;
  mismatch   a stored file whose bytes differ from its name refuses the copies it would replace, and those copies keep their bytes;
  repeat     a second fold changes nothing and frees nothing; verify reports the stored files and the mismatching one;
  read-only  a write through any link fails, so no entry can change another entry's image;
  place      a submission and a run hold an image as links to one stored file, written once; a mismatching stored file is refused;
  inputs     an entry's input copies, at the paths of every entry layout, are held the same way, and nothing else is.
Usage: board-image-store.py --output DIR
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
from unittest.mock import patch

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import board_image_store as store

CHECK_INPUTS = ['tools/board_image_store.py', 'tools/host_evidence.py']
PLACES = ('image.elf', 'run/image.elf', 'run/bundle/image.elf', 'template/board/image.elf')


def snapshot(queue):
    """{path: SHA-256} of every image copy under the queue's entries."""
    return {str(p.relative_to(queue)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in sorted((queue / 'entries').rglob('image.*')) if p.is_file()}


def check_compact(queue):
    evidence = queue / 'evidence'
    evidence.mkdir(parents=True)
    (evidence / 'schema.json').touch()
    with patch.object(store, 'evidence_directory', return_value=evidence):
        check_retirement(queue, evidence)


def check_retirement(queue, evidence):
    entries = queue / 'entries'
    entries.mkdir()
    for name in ('queue.lock', 'admission.lock'):
        (queue / name).touch()
    ids = [f'{i}-aaaaaaaa' for i in range(13)]
    # ID 9 has no prediction, ID 10 has conflicting predictions, ID 11 was stopped.
    verdicts = [{'entry_id': key, 'verdict': 'passed'} for key in ids if key != ids[9]]
    verdicts.append({'entry_id': ids[10], 'verdict': 'inconclusive'})
    (evidence / 'runs.jsonl').write_text(''.join(json.dumps(v) + '\n' for v in verdicts))
    state = {'jobs': [], 'history': [{'id': ids[1]}], 'pauses': {}}
    (queue / 'state.json').write_text(json.dumps(state))
    for i, identifier in enumerate(ids):
        entry = entries / identifier
        run = entry / 'run'
        (run / 'bundle').mkdir(parents=True)
        image = store.place(entry / 'image.elf', b'ELF', queue / 'images')
        result = {'image_sha256': image, 'outcome': 'returned', 'normal_return': True, 'dram_mode': 'development'}
        result.update({2: {'decoder_failures': ['bad']}, 3: {'first_failure': {'site': 'USB'}},
                       4: {'outcome': 'watchdog-reset'}, 5: {'decoded': {'passed': False}},
                       11: {'host_stop': {'host_retired': True}}}.get(i, {}))
        job = {'id': identifier, 'state': 'done', 'directory': str(entry), 'result': result, 'kind': 'cpu-return',
               'image_sha256': image, 'frozen': {'image.elf': image},
               'options': {'storage_write': i == 6, 'keep_transfers': i == 7}}
        if i == 8:
            job['options']['input'] = ['missing.bin']
        (entry / 'entry.json').write_text(json.dumps(job))
        (run / 'result.json').write_text(json.dumps(result))
        for path in ('bundle/segment-0.bin', 'bundle/volume.bin', 'readback-1.bin', 'output.bin'):
            (run / path).write_bytes(b'same')
        (run / 'readback-2.bin').write_bytes(b'different')

    run = entries / ids[0] / 'run'
    alias = run / 'bundle/segment-2.bin'
    alias.symlink_to('../output.bin')
    keep = [ids[-1]]
    reviewed = store.compact_queue(queue, keep)
    assert not (run / 'transfers.json').exists()
    (run / 'bundle/volume.bin').write_bytes(b'changed')
    try:
        store.compact_queue(queue, keep, reviewed)
        raise AssertionError('a stale plan was accepted')
    except SystemExit as error:
        assert 'plan changed' in str(error)
    assert (run / 'readback-1.bin').exists() and not (run / 'transfers.json').exists()
    plan = store.compact_queue(queue, keep)
    assert store.main(['compact', '--queue', str(queue), '--apply', '--expect', plan, '--keep', keep[0]]) == 0
    record = json.loads((run / 'transfers.json').read_text())
    assert set(record) == {'bundle/segment-0.bin', 'bundle/volume.bin'}
    assert (run / 'readback-1.bin').read_bytes() == b'same'  # Same bytes do not prove launch provenance.
    assert record['bundle/volume.bin'] == {'sha256': hashlib.sha256(b'changed').hexdigest(), 'bytes': 7}
    assert all(not (run / name).exists() for name in record)
    assert (run / 'readback-2.bin').read_bytes() == b'different' and alias.read_bytes() == b'same'
    assert all((entries / name / 'run/bundle/volume.bin').is_file() for name in ids[1:])
    assert all((entries / name / 'image.elf').read_bytes() == b'ELF' for name in ids)
    assert store.compact_queue(queue, keep) == hashlib.sha256(b'{}').hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True)
    queue = out / 'queue'
    first, second = b'\x7fELF' + bytes(70000), b'\x7fELF' + b'\x01' * 50000
    entries = {'done-a': first, 'done-b': first, 'done-c': second, 'queued': first, 'running': first}
    for name, data in entries.items():
        (queue / 'entries' / name).mkdir(parents=True)
        if name.startswith('done'):
            (queue / 'entries' / name / 'entry.json').write_text(json.dumps({'id': name, 'state': 'done'}))
        for place in PLACES:
            path = queue / 'entries' / name / place
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
    (queue / 'state.json').write_text(json.dumps({'jobs': [{'id': 'queued', 'state': 'queued'}, {'id': 'running', 'state': 'running'},
                                                           {'id': 'done-a', 'state': 'done'}], 'history': [], 'pauses': {}}))
    before = snapshot(queue)
    passed = []

    assert store.main(['fold', '--queue', str(queue)]) == 0
    summary = store.fold_queue(queue, apply=False)
    assert snapshot(queue) == before and not (queue / 'images').exists(), 'a dry run changed the queue'
    blocks = (queue / 'entries/done-a/image.elf').lstat().st_blocks * 512
    assert summary['copies'] == 12 and summary['skipped_active'] == 2, summary
    assert summary['freed_bytes'] == 7 * blocks + 3 * (queue / 'entries/done-c/image.elf').lstat().st_blocks * 512, summary
    passed.append('a dry run changes nothing and counts the copies beyond the first of each image')

    summary = store.fold_queue(queue, apply=True)
    assert not summary['mismatches'] and summary['copies'] == 12, summary
    assert snapshot(queue) == before, 'a path changed its bytes'
    stored = {p.name: p for p in (queue / 'images').iterdir()}
    names = {hashlib.sha256(first).hexdigest() + '.elf', hashlib.sha256(second).hexdigest() + '.elf'}
    assert set(stored) == names, stored
    for name in ('done-a', 'done-b', 'done-c'):
        data = entries[name]
        target = stored[hashlib.sha256(data).hexdigest() + '.elf']
        for place in PLACES:
            assert os.path.samefile(queue / 'entries' / name / place, target), (name, place)
    assert stored[hashlib.sha256(first).hexdigest() + '.elf'].stat().st_nlink == 9          # the stored name and eight copies
    assert all(p.stat().st_mode & 0o777 == 0o444 for p in stored.values())
    assert not list((queue / 'entries').rglob('.*store-link*')), 'a temporary link stayed'
    passed.append('fold holds every copy of a done entry as a hard link to its read-only stored file, and every path keeps its bytes')
    for name in ('queued', 'running'):
        for place in PLACES:
            assert (queue / 'entries' / name / place).stat().st_nlink == 1, (name, place)
    passed.append('queued and running entries are left as they are')

    again = store.fold_queue(queue, apply=True)
    assert again['freed_bytes'] == 0 and not again['mismatches'] and snapshot(queue) == before, again
    passed.append('a second fold changes nothing')

    try:
        (queue / 'entries/done-b/run/image.elf').write_bytes(b'changed')
        raise AssertionError('a write through a link succeeded')
    except PermissionError:
        pass
    assert snapshot(queue) == before
    passed.append('a write through a link fails and changes no entry')

    # A stored file that does not match its name: the copies that would be replaced by it are refused and keep their bytes.
    third = b'\x7fELF' + b'\x02' * 30000
    (queue / 'entries/done-d').mkdir()
    (queue / 'entries/done-d/entry.json').write_text(json.dumps({'id': 'done-d', 'state': 'done'}))
    for place in PLACES:
        path = queue / 'entries/done-d' / place
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(third)
    corrupt = queue / 'images' / (hashlib.sha256(third).hexdigest() + '.elf')
    corrupt.write_bytes(b'\x7fELF' + b'\x03' * 30000)
    before = snapshot(queue)
    assert store.main(['fold', '--queue', str(queue), '--apply']) == 1
    summary = store.fold_queue(queue, apply=True)
    assert len(summary['mismatches']) == 4 and all('done-d' in line for line in summary['mismatches']), summary
    assert snapshot(queue) == before
    assert all((queue / 'entries/done-d' / place).stat().st_nlink == 1 for place in PLACES)
    files, size, unreferenced, bad = store.verify_store(queue)
    assert files == 3 and unreferenced == 1 and bad == [corrupt.name], (files, unreferenced, bad)
    passed.append('a stored file that does not match its name refuses the copies, which keep their bytes; verify names it')

    # place: a submission and a run hold the image as links to one stored file, written once.
    placed = out / 'place'
    fourth = b'\x7fELF' + bytes(256 * 1024 - 5) + b'X' + bytes(128 * 1024)
    for name in ('one/image.elf', 'one/run/image.elf', 'two/image.elf'):
        (placed / name).parent.mkdir(parents=True, exist_ok=True)
        value = store.place(placed / name, fourth, placed / 'images')
    stored = placed / 'images' / (value + '.elf')
    assert value == hashlib.sha256(fourth).hexdigest() and stored.stat().st_nlink == 4, stored.stat().st_nlink
    assert stored.read_bytes() == fourth  # Both the interior hole and trailing zeros matter.
    assert all(os.path.samefile(placed / name, stored) for name in ('one/image.elf', 'one/run/image.elf', 'two/image.elf'))
    assert stored.stat().st_mode & 0o777 == 0o444 and sorted(p.name for p in (placed / 'images').iterdir()) == [stored.name]
    try:
        (placed / 'two/image.elf').write_bytes(b'changed')
        raise AssertionError('a placed image could be written')
    except PermissionError:
        pass
    wrong = placed / 'images' / (hashlib.sha256(b'other').hexdigest() + '.elf')
    wrong.write_bytes(b'not other')
    try:
        store.place(placed / 'three/image.elf', b'other', placed / 'images')
        raise AssertionError('a stored file that does not match its name was linked')
    except store.StoreMismatch:
        assert not (placed / 'three/image.elf').exists()
    passed.append('place writes an image once into the store and links every path to it; a mismatching stored file is refused')

    # inputs: the paths an input has had in an entry, beside files that are no input.
    entry, data = out / 'inputs/entries/one', b'\x05' * 9000
    inputs = ('input-0/models', 'run/input-0/models', 'input-1/a/b.bin', 'input-1.bin', 'run/bundle/input-1.bin', 'template/input-12.bin')
    others = ('run/output.bin', 'run/bundle/segment-0.bin', 'input-record.bin', 'run/readback-1.bin')
    for name in inputs + others:
        (entry / name).parent.mkdir(parents=True, exist_ok=True)
        (entry / name).write_bytes(data)
    assert store.fold_entry(entry, out / 'inputs/images')[0] == len(inputs)
    value = hashlib.sha256(data).hexdigest()
    assert all((entry / name).read_bytes() == data for name in inputs + others)
    assert all(os.path.samefile(entry / name, out / 'inputs/images' / (value + Path(name).suffix)) for name in inputs)
    assert all((entry / name).stat().st_nlink == 1 for name in others)
    passed.append('fold holds the inputs of every entry layout as links to the store and leaves the other files')
    check_compact(out / 'compact')
    passed.append('compact binds the reviewed paths and keeps failed, recent, pinned and unmatched evidence')
    for line in passed:
        print('PASS ' + line)


if __name__ == '__main__':
    main()
