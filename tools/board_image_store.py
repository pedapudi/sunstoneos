#!/usr/bin/env python3
"""Keep each board-queue image and input once, named by its SHA-256, and let the queue entries hold it as hard links.

A queue entry holds the same image in up to four places: the submitted copy (entries/ID/image.elf), the runner's frozen copy
(run/image.elf), the prepared bundle's copy (run/bundle/image.elf) and a template copy (template/board/image.elf). On
2026-11-13 the queue held 2,711 such copies (17.7 GB) of 678 distinct images (4.2 GB).

An input (input-I/NAME, or input-I.bin in older entries) is held the same way: the submission and the run each wrote it, and
older entries hold it in the bundle and the template too.

The store is QUEUE/images/SHA256 with the file's own suffix, on the same file system as the entries. After an entry's
run has finished, fold_entry() replaces each copy with a hard link to the stored file. Hard links, not a hash that
readers resolve, because every reader (the runner, the decoders, the evidence and timing tools, anyone holding an
evidence path) keeps reading the same path and the same bytes: nothing the runner uploads or admits changes, and no
reader needs a resolver. A copy is replaced only after its SHA-256 and size match the stored file, whose own SHA-256 is
checked against its name first; the replacement is an atomic rename, so a reader sees either the old copy or the link. A
stored file is read-only (mode 0444), so a write through any of its links fails instead of changing another entry. A
stored file whose link count is 1 is referenced by no entry.

Since place() an image is written once, into the store, and every entry path that holds it is a hard link from the start:
the submission (entries/ID/image.elf) and the runner's frozen copy (run/image.elf). The submission writes the store file only
when no entry holds those bytes yet; a run writes nothing. A queued image stays an input that nobody can change: the stored file
is read-only, the claim checks every queued file's SHA-256 again (entry.json frozen), and the run hashes the bytes it uploads.
fold_entry() remains for the entries made before and for copies made where linking failed.

  board_image_store.py fold [--queue DIR] [--apply]     fold every entry that is done (dry run without --apply)
  board_image_store.py compact [--queue DIR] [--keep ID]... [--apply --expect SHA256]
    Review the upload files, then repeat with the printed plan digest. Keep the runner idle during application.
  board_image_store.py verify [--queue DIR]             check every stored file against its name and count its links
"""
import argparse
import errno
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import stat
import sys

HELD = re.compile(r'(.*/)?(image\.(elf|bin)|input-\d+(\.bin|/.+))')     # an entry's image and input copies, by path
STORE = 'images'
TRANSFER = re.compile(r'(?:bundle/(?:segment-\d+|volume)|readback-\d+)\.bin')


def transfer_success(result):
    """Only normal returns with intact evidence can retire transient upload files."""
    failures = ('quarantined', 'first_failure', 'failure_return', 'decoder_failures', 'decode_error',
                'cleanup_failure', 'usb_vbus_cleanup_failure', 'transport_recovered', 'usb_health',
                'usb_unresponsive', 'credential_may_remain', 'card_recovery_flag', 'dram_restored')
    decoded = result.get('decoded')
    return (result.get('outcome') == 'returned' and result.get('normal_return') is True
            and result.get('dram_mode') != 'preserved' and not any(result.get(k) for k in failures)
            and not (isinstance(decoded, dict) and decoded.get('passed') is False))


class StoreMismatch(RuntimeError):
    """A stored file does not hash to its name, or a copy differs from the stored file it would be replaced by."""


def digest(path):
    value = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            value.update(block)
    return value.hexdigest()


def copies(directory):
    """The image and input copies under an entry directory: regular files, not symbolic links."""
    directory = Path(directory)
    return sorted(p for p in directory.rglob('*') if HELD.fullmatch(p.relative_to(directory).as_posix())
                  and p.is_file() and not p.is_symlink())


def place(path, data, store):
    """Hold data at path as a hard link to its stored file, store/SHA256.SUFFIX, writing the stored file only when the store
    lacks it. A stored file that is present is checked against its name and size first; one that does not match raises
    StoreMismatch and nothing is written. Where path cannot be linked to the store (another file system), path gets a copy.
    Returns the SHA-256."""
    path, store = Path(path), Path(store)
    value = hashlib.sha256(data).hexdigest()
    target = store / (value + path.suffix)
    try:
        if target.exists():
            if target.stat().st_size != len(data) or digest(target) != value:
                raise StoreMismatch('the stored %s does not match its name; %s is not written' % (target, path))
        else:
            store.mkdir(parents=True, exist_ok=True)
            temporary = store / ('.%s.%d.new' % (target.name, os.getpid()))
            temporary.write_bytes(data)
            os.chmod(temporary, 0o444)
            os.replace(temporary, target)          # two writers of one image store the same bytes under the same name
        os.link(target, path)
    except OSError as error:
        if error.errno != errno.EXDEV:
            raise
        path.write_bytes(data)
    return value


def fold_file(path, store, verified, apply=True):
    """Hold path as a hard link to its stored file. Returns the bytes on disk that the copy freed (or would free).

    verified caches the SHA-256 of stored files already checked in this pass."""
    path, store = Path(path), Path(store)
    before = path.lstat()
    value = digest(path)
    target = store / (value + path.suffix)
    if not apply and target in verified and not target.exists():
        return before.st_blocks * 512 if verified[target] == value and before.st_nlink == 1 else 0   # a dry run's planned store file
    if not target.exists():
        verified[target] = value
        if apply:
            store.mkdir(parents=True, exist_ok=True)
            try:
                os.link(path, target)              # this copy becomes the stored file: no bytes are copied
            except FileExistsError:                # another fold stored it first: check that file like any other
                verified.pop(target, None)
                return fold_file(path, store, verified, apply)
            os.chmod(target, 0o444)
        return 0
    if os.path.samefile(target, path):
        return 0
    if target not in verified:
        verified[target] = digest(target)
    if verified[target] != value or target.stat().st_size != before.st_size:
        raise StoreMismatch('%s does not match the stored %s; it is left as it is' % (path, target))
    if apply:
        if digest(path) != value or path.lstat().st_ino != before.st_ino:
            raise StoreMismatch('%s changed while it was folded; it is left as it is' % path)
        number = 0
        while True:
            temporary = path.with_name('.%s.store-link-%d-%d' % (path.name, os.getpid(), number))
            try:
                os.link(target, temporary)         # a name left by an interrupted fold is only another link to the stored file
                break
            except FileExistsError:
                number += 1
        os.replace(temporary, path)                # atomic: the copy's blocks go once nothing else names them
    return before.st_blocks * 512 if before.st_nlink == 1 else 0


def fold_entry(directory, store, verified=None, apply=True):
    """Fold every image and input copy of one entry. Returns (copies folded, bytes freed)."""
    verified = {} if verified is None else verified
    folded = freed = 0
    for path in copies(directory):
        saved = fold_file(path, store, verified, apply)
        folded += 1
        freed += saved
    return folded, freed


def active_entries(queue):
    """The ids of the entries that are queued or running: their images are still inputs."""
    try:
        state = json.loads((Path(queue) / 'state.json').read_text())
    except (OSError, ValueError):
        raise SystemExit('cannot read %s; nothing folded' % (Path(queue) / 'state.json'))
    return {job['id'] for job in state.get('jobs', []) if job.get('state') != 'done'}


def finished(directory):
    """Whether an entry's own record says that it is done; an entry submitted while a pass runs is not yet in the state it read."""
    try:
        return json.loads((Path(directory) / 'entry.json').read_text()).get('state') == 'done'
    except (OSError, ValueError):
        return False


def fold_queue(queue, apply=False):
    """Fold every entry that is not active. Returns a summary dict."""
    queue = Path(queue)
    store, active, verified = queue / STORE, active_entries(queue), {}
    summary = {'entries': 0, 'skipped_active': 0, 'copies': 0, 'freed_bytes': 0, 'mismatches': []}
    for directory in sorted(p for p in (queue / 'entries').iterdir() if p.is_dir()):
        if directory.name in active or not finished(directory):
            summary['skipped_active'] += 1
            continue
        summary['entries'] += 1
        for path in copies(directory):
            try:
                summary['freed_bytes'] += fold_file(path, store, verified, apply)
                summary['copies'] += 1
            except StoreMismatch as error:
                summary['mismatches'].append(str(error))
    return summary


def verify_store(queue):
    """Check each stored file against its name. Returns (files, bytes, unreferenced files, mismatching files)."""
    files = size = unreferenced = 0
    bad = []
    for path in sorted((Path(queue) / STORE).glob('*')):
        if path.name.startswith('.'):
            continue
        files += 1
        info = path.stat()
        size += info.st_size
        unreferenced += info.st_nlink == 1
        if digest(path) != path.name.split('.')[0] or stat.S_IMODE(info.st_mode) & 0o222:
            bad.append(path.name)
    return files, size, unreferenced, bad


def protected(queue, keep):
    """An archived run can still be needed by the release rules or to investigate a rejected prediction."""
    state = json.loads((queue / 'state.json').read_text())
    if state['jobs'] or state['pauses']:
        raise SystemExit('compact requires an idle queue with no paused ports')
    ids = set(keep) | {job['id'] for job in state['history']}
    evidence = Path(__file__).resolve().parents[1] / 'docs/evidence'
    if not (evidence / 'schema.json').is_file():
        raise SystemExit('missing repository evidence records')
    for path in evidence.glob('*.jsonl'):
        for line in path.read_text().splitlines():
            record = json.loads(line)
            if record.get('entry_id') and record.get('verdict') != 'passed':
                ids.add(record['entry_id'])
    return ids


def identity(path, *, shared=False):
    s = path.lstat()
    unsafe = s.st_mode & 0o222 if shared else s.st_nlink != 1
    if not stat.S_ISREG(s.st_mode) or s.st_uid != os.getuid() or unsafe:
        raise StoreMismatch(f'unexpected owner, mode or links at {path}')
    return s.st_dev, s.st_ino, s.st_size, s.st_mtime_ns, s.st_ctime_ns, s.st_blocks * 512


def retained_sources(entry, job, verified):
    """Image and input bytes must still be available after their generated copies go."""
    names = {n: v for n, v in job['frozen'].items() if n == 'image.elf' or n.startswith('input-')}
    if names.get('image.elf') != job['image_sha256'] or len(names) != 1 + len(job['options'].get('input') or []):
        return
    stamps = {}
    for name, value in names.items():
        path = entry / name
        if not path.is_relative_to(entry) or path.resolve() != path:
            return
        stamp = identity(path, shared=True)
        if stamp not in verified:
            verified[stamp] = digest(path)
        if verified[stamp] != value:
            return
        stamps[name] = stamp
    return stamps


def historical_transfers(entry, verified):
    """Select generated uploads and readbacks that match a local upload."""
    run = entry / 'run'
    bundle = run / 'bundle'
    if not bundle.is_dir() or bundle.resolve() != bundle or os.path.lexists(run / 'transfers.json'):
        return
    records = (entry / 'entry.json', run / 'result.json')
    if not all(path.is_file() for path in records):
        return
    stamps = [identity(path) for path in records]
    job, result = (json.loads(path.read_text()) for path in records)
    if (job.get('state') != 'done' or job['id'] != entry.name or job['directory'] != str(entry)
            or job['result'] != result or not transfer_success(result) or result.get('dram_mode') != 'development'
            or job['kind'] not in ('cpu-return', 'npu', 'gpu-return')
            or any(job['options'].get(k) for k in ('storage_write', 'keep_transfers', 'preserve_dram'))
            or job['image_sha256'] != result['image_sha256']):
        return
    inputs = retained_sources(entry, job, verified)
    if not inputs:
        return
    # Readbacks from other paths (e.g. DRAM restoration) remain in place. A match must be byte-identical,
    # even if the recorded run succeeded. Inputs and other bundle files are only comparison sources.
    plan, copies = {}, set()
    for path in sorted(bundle.glob('*.bin')):
        if path.is_symlink() or not path.is_file():
            continue
        name = 'bundle/' + path.name
        generated = TRANSFER.fullmatch(name)
        stamp = identity(path) if generated else None
        value = digest(path)
        copies.add(value)
        if generated:
            plan[name] = (stamp, value)
    for path in sorted(run.glob('readback-*.bin')):
        if TRANSFER.fullmatch(path.name):
            stamp = identity(path)
            value = digest(path)
            if value in copies:
                plan[path.name] = (stamp, value)
    if plan:
        return stamps, inputs, plan


def retire_transfers(entry, stamps, inputs, files, remove_file):
    run = entry / 'run'
    if (run / 'bundle').resolve() != run / 'bundle' or stamps != [identity(entry / 'entry.json'), identity(run / 'result.json')]:
        raise StoreMismatch(f'changed queue records at {entry}')
    for name, stamp in inputs.items():
        path = entry / name
        if path.resolve() != path or identity(path, shared=True) != stamp:
            raise StoreMismatch(f'changed frozen input at {path}')
    receipt = {name: {'sha256': value, 'bytes': stamp[2]} for name, (stamp, value) in files.items()}
    # Publish the receipt before unlinking any bytes. A crash can leave extra files, never an unrecorded removal.
    with (run / 'transfers.json').open('x') as output:
        json.dump(receipt, output, sort_keys=True)
        output.flush()
        os.fsync(output.fileno())
    for folder in (run, run / 'bundle'):
        fd = os.open(folder, os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            if folder == run:
                os.fsync(fd)
            for name, (stamp, _) in files.items():
                path = run / name
                if path.parent != folder:
                    continue
                current = os.stat(path.name, dir_fd=fd, follow_symlinks=False)
                if identity(path) != stamp or not os.path.samestat(path.lstat(), current):
                    raise StoreMismatch(f'changed transfer at {path}')
                remove_file(fd, path.name)
        finally:
            os.close(fd)


def compact_queue(queue, keep=(), expect=None):
    """Print a reviewable plan. Apply only an identical selection, while submissions and the runner are idle."""
    queue = Path(queue).absolute()
    entries = queue / 'entries'
    if entries.resolve() != entries or not entries.is_dir():
        raise SystemExit('expected a queue directory without symlinks')
    if set(keep) - set(os.listdir(entries)):
        raise SystemExit('unknown --keep ID')
    ignored = protected(queue, keep)
    plan, verified = {}, {}
    for entry in sorted(entries.iterdir()):
        if entry.name in ignored or not re.fullmatch(r'[0-9]+-[a-f0-9]{8}', entry.name):
            continue
        record = historical_transfers(entry, verified)
        if record:
            plan[entry.name] = record
    fingerprint = hashlib.sha256(json.dumps(plan, sort_keys=True).encode()).hexdigest()
    size = sum(stamp[-1] for _, _, files in plan.values() for stamp, _ in files.values())
    if expect is None:
        for identifier, (_, _, files) in plan.items():
            print(identifier, ' '.join(files))
    else:
        if expect != fingerprint:
            raise SystemExit('compact plan changed. Review a new dry run.')
        remove_file = runpy.run_path(str(Path(__file__).with_name('clean-generated.py')))['remove_file']
        with (queue / 'admission.lock').open('rb') as admission, (queue / 'queue.lock').open('rb') as lock:
            for handle in (admission, lock):
                fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
            if protected(queue, keep).intersection(plan):
                raise SystemExit('queue history changed. Review a new dry run.')
            for identifier, record in plan.items():
                retire_transfers(entries / identifier, *record, remove_file)
    print('%s %d entries, %.3f GiB of transfers, plan %s' %
          ('compacted' if expect else 'would compact', len(plan), size / 2**30, fingerprint))
    return fingerprint


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('mode', choices=('fold', 'verify', 'compact'))
    parser.add_argument('--queue', type=Path, default=Path.home() / '.cache/sunstoneos/board-queue')
    parser.add_argument('--apply', action='store_true')
    parser.add_argument('--keep', action='append', default=[], metavar='ID', help='keep the full entry when compacting')
    parser.add_argument('--expect', metavar='SHA256', help='the reviewed compact plan digest')
    args = parser.parse_args(argv)
    if args.mode == 'compact':
        if args.apply != bool(args.expect):
            parser.error('compact requires --apply and --expect together')
        compact_queue(args.queue, args.keep, args.expect)
        return 0
    if args.keep or args.expect:
        parser.error('--keep and --expect require compact')
    if args.mode == 'verify':
        files, size, unreferenced, bad = verify_store(args.queue)
        print('%d stored files, %.2f GB, %d referenced by no entry, %d that do not match their name or are writable%s'
              % (files, size / 1e9, unreferenced, len(bad), ''.join('\n  ' + name for name in bad)))
        return 1 if bad else 0
    summary = fold_queue(args.queue, args.apply)
    print('%s %d copies in %d entries (%d entries not done skipped); %s %.2f GB; %d mismatches%s'
          % ('folded' if args.apply else 'would fold', summary['copies'], summary['entries'], summary['skipped_active'],
             'freed' if args.apply else 'would free', summary['freed_bytes'] / 1e9, len(summary['mismatches']),
             ''.join('\n  ' + line for line in summary['mismatches'])))
    return 1 if summary['mismatches'] else 0


if __name__ == '__main__':
    sys.exit(main())
