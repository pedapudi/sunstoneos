#!/usr/bin/env python3
"""Check the safety rules of tools/clean-generated.py in a scratch home directory.

The tool deletes generated files only under the build cache, the trash directory and session scratch directories, and only with --apply.
It runs here with HOME set to a scratch directory that holds a miniature cache, and the check requires:
  dry run     without --apply nothing is deleted, and the report says what would be;
  allowed     an old, unreferenced build directory is deleted with --apply, by `build`, `path` and `stale-builds`, and `trash` preserves external Git worktree pointers;
  recent      a path changed within 6 hours is refused unless --recent is given;
  referenced  a build directory that an evidence record or a queue database names is refused, by name and by `stale-builds`, as are the
              pinned builds (sunxi-a733, a733-ddr, qemu-virt);
  protected   evidence, sources, host, checkpoints, inputs, venv and bin are refused, as are queue databases and tokens;
  roots       a path outside the allowed roots, an allowed root itself, and a symbolic link out of the build directory are refused.
  evidence    `evidence DAYS` deletes an old evidence directory that no committed file and no kept directory names, and keeps one that a
              committed file names and one that only a kept directory's record names (a restore set names its captures);
  slim        a gate keeps the records of each passing step (subdirectories packed in records.tar.gz, records over 1 MiB gzip-compressed,
              the hashes of linked executables in retention.json) and removes its build products; a failing or skipped step keeps
              everything; a second slim removes nothing.
Usage: clean-generated.py --output DIR
"""
import argparse
import fcntl
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import gate_slots

TOOL = ROOT / 'tools/clean-generated.py'
CHECK_INPUTS = ['tools/clean-generated.py', 'tools/gate_images.py', 'tools/gate_slots.py', 'tools/gate-slots.json']
GATE_RUNS = [['--output', '{output}']]
OLD = time.time() - 30 * 86400


def make(path, old=True, size=1000):
    path.mkdir(parents=True, exist_ok=True)
    (path / 'file.bin').write_bytes(bytes(size))
    if old:
        for p in [path / 'file.bin', path]:
            os.utime(p, (OLD, OLD))
    return path


def run(home, *arguments, **env):
    done = subprocess.run([sys.executable, '-B', str(TOOL), *arguments], env=dict(os.environ, HOME=str(home), **env),
                          capture_output=True, text=True)
    return done.returncode, done.stdout + done.stderr


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output
    home = out / 'home'
    store = home / '.cache/sunstoneos'
    build = store / 'build'
    passed = []
    # dry run and allowed deletions
    make(build / 'old-a')
    make(build / 'old-b')
    make(build / 'old-c')
    make(build / 'old-d')
    code, text = run(home, 'build', 'old-a')
    assert 'would delete' in text and 'dry run' in text and (build / 'old-a').exists(), text
    code, text = run(home, 'build', 'missing', '--apply')
    assert code == 0 and 'Deleted 0 items' in text, text
    passed.append('dry run deletes nothing and absent items do not count as deletions')
    code, text = run(home, 'build', 'old-a', '--apply')
    assert not (build / 'old-a').exists() and 'delete' in text, text
    code, text = run(home, 'path', str(build / 'old-b' / 'file.bin'), '--apply')
    assert not (build / 'old-b/file.bin').exists(), text
    code, text = run(home, 'stale-builds', '7', '--apply')
    assert not (build / 'old-c').exists() and not (build / 'old-d').exists(), text
    make(store / 'trash/x')
    make(store / 'trash/y')
    code, text = run(home, 'trash', '--apply')
    assert not list((store / 'trash').iterdir()), text
    passed.append('build, path, stale-builds and trash delete old unreferenced files with --apply')
    for name, target in [('linked', home / 'git/project.git/worktrees/a'), ('fixture', 'metadata/worktrees/a')]:
        marker = make(store / 'trash' / name / 'checkout') / '.git'
        marker.write_text('gitdir: ' + str(target) + '\n')
    alias = make(store / 'trash/broken') / '.git'
    alias.symlink_to('missing')
    code, text = run(home, 'trash', '--apply', '--recent')
    assert alias.is_symlink() and 'symbolic link' in text, text
    assert code == 0 and 'external Git worktree' in text and (store / 'trash/linked/checkout/.git').exists(), text
    assert not (store / 'trash/fixture').exists(), text
    child = store / 'trash/linked/checkout/file.bin'
    code, text = run(home, 'path', str(child), '--apply', '--recent')
    assert code == 0 and child.exists() and 'external Git worktree' in text, text
    passed.append('trash keeps external worktree links and retires self-contained fixtures')
    # A sparse file has two names in one target and a third in another.
    first = make(store / 'trash/first', size=1 << 20)
    sparse = first / 'file.bin'
    with sparse.open('r+b') as stream:
        stream.truncate(1 << 30)
    os.link(sparse, first / 'copy')
    second = store / 'trash/second'
    os.link(sparse, second)
    outside = make(home / 'outside', size=1 << 20)
    (first / 'alias').symlink_to(outside / 'file.bin')
    mib = sparse.stat().st_blocks * 512 / 2**20
    for flags in ([], ['--apply']):
        code, text = run(home, 'path', str(first), str(second), '--recent', *flags)
        assert code == 0 and f'{first} ({mib:.0f} MiB)' in text and f'{second} (0 MiB)' in text, text
        assert 'estimated footprint' in text and (outside / 'file.bin').exists(), text
    passed.append('cleanup counts allocated blocks once across hard links and ignores symbolic links')
    # recent
    current = make(build / 'fresh', old=False)
    os.utime(current, (OLD, OLD))  # Writing to an existing file need not change its parent's mtime.
    code, text = run(home, 'build', 'fresh', '--apply')
    assert (build / 'fresh').exists() and 'changed within the last 6 hours' in text, text
    code, text = run(home, 'build', 'fresh', '--apply', '--recent')
    assert not (build / 'fresh').exists(), text
    passed.append('a recent path is refused unless --recent')
    code, text = run(home, 'worktrees', '--recent')
    assert code == 2 and '--recent requires explicit worktree names' in text, text
    passed.append('bulk cleanup always protects recent worktrees')
    # stale-builds holds the same rule: days small enough to reach a build in use select it, and the 6 hours still protect it
    make(build / 'fresh-stale', old=False)
    code, text = run(home, 'stale-builds', '0', '--apply')
    assert (build / 'fresh-stale').exists() and 'changed within the last 6 hours' in text, text
    code, text = run(home, 'stale-builds', '0', '--apply', '--recent')
    assert not (build / 'fresh-stale').exists(), text
    passed.append('stale-builds refuses a recent build unless --recent')
    # referenced by evidence, by a queue database, and pinned
    make(build / 'cited')
    make(build / 'queued')
    for name in ('gate-os-sup-slot0', 'gate-img-a-full'):
        make(build / name)
    for name, receipt in (('gate-passed', 'gate-record.json'), ('gate-failed', 'summary.txt')):
        saved = make(build / name)
        (saved / 'file.bin').rename(saved / receipt)
        os.utime(saved, (OLD, OLD))
    repeated = build / 'gate-repeated'
    child = make(repeated / '20261221T000000.000000Z-abcdefgh')
    (child / 'file.bin').rename(child / 'gate-record.json')
    for directory in (child, repeated):
        os.utime(directory, (OLD, OLD))
    for pinned in ('sunxi-a733', 'a733-ddr', 'qemu-virt'):
        make(build / pinned)
    (store / 'evidence/run1').mkdir(parents=True)
    (store / 'evidence/run1/result.json').write_text(json.dumps({'image': str(build / 'cited/image.elf')}))
    for ext in ('md', 'jsonl'):
        source = make(build / ('_from+' + ext))
        quoted = f'`{source}`'
        (store / ('evidence/run1/input.' + ext)).write_text(json.dumps(quoted) if ext == 'jsonl' else quoted)
    marker = make(build / 'linked/checkout') / '.git'
    marker.write_text('gitdir: ' + str(home / 'repo/.git/worktrees/linked') + '\n')
    os.utime(marker, (OLD, OLD))
    for parent in (marker.parent, marker.parent.parent):
        os.utime(parent, (OLD, OLD))
    # An empty database cannot answer a build reference query. Trash
    # cleanup must not depend on this unrelated database being available.
    connection = sqlite3.connect(store / 'queue.sqlite3')
    disposable = make(store / 'trash/disposable')
    code, text = run(home, 'path', str(disposable), '--apply')
    assert code == 0 and not disposable.exists(), text
    connection.execute('CREATE TABLE tests (submission TEXT, review TEXT)')
    connection.execute('INSERT INTO tests VALUES (?, ?)', (str(build / 'queued/session.bin'), None))
    connection.commit()
    connection.close()
    disposable = make(store / 'trash/mixed')
    code, text = run(home, 'path', str(disposable), str(build / 'queued'), '--apply')
    assert code == 0 and not disposable.exists() and (build / 'queued').exists() and 'is referenced' in text, text
    for name in ('cited', 'queued', 'sunxi-a733', 'a733-ddr', 'qemu-virt'):
        code, text = run(home, 'build', name, '--apply')
        assert (build / name).exists() and 'is referenced' in text, (name, text)
    slots = gate_slots.SlotQueue(store)
    retired = make(build / f'gate-old-slot{slots.slots}')
    busy = make(build / f'gate-busy-slot{slots.slots + 1}')
    code, text = run(home, 'build', retired.name)
    assert code == 0 and 'would delete' in text and not slots.slot_path(slots.slots).exists(), text
    with slots.slot_path(slots.slots + 1).open('a+') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        code, text = run(home, 'path', str(busy / 'file.bin'), str(build / 'gate-os-sup-slot0'),
                         str(build / 'gate-img-a-full'), '--recent', '--apply')
        assert code == 0 and 'Deleted 0 items' in text and (busy / 'file.bin').exists(), text
        code, text = run(home, 'stale-builds', '7', '--apply')
        assert code == 0 and not retired.exists() and busy.exists(), text
    passed.append('retired slots become disposable only when idle, including through explicit paths')

    assert all((build / n).exists() for n in ('cited', 'queued', 'sunxi-a733', 'a733-ddr', 'qemu-virt')), text
    assert marker.exists() and 'external Git worktree' in text, text
    assert (build / '_from+md').exists() and (build / '_from+jsonl').exists(), text
    code, text = run(home, 'path', str(marker.parent / 'file.bin'), '--apply', '--recent')
    assert (marker.parent / 'file.bin').exists() and 'external Git worktree' in text, text
    assert all((build / n).exists() for n in ('gate-os-sup-slot0', 'gate-img-a-full', 'gate-passed')), text
    assert (child / 'gate-record.json').is_file(), text
    assert (build / 'gate-failed/summary.txt').is_file(), text
    passed.append('stale-builds keeps reusable builds and both passing and failing records')
    passed.append('builds that evidence or a queue database names, and the pinned builds, are refused')
    # Use a private main so a recipe change can pass its own pre-merge gate.
    repo = home / 'gate'
    (repo / 'tools').mkdir(parents=True)
    recipes = 'tools/gate_images.py'
    (repo / recipes).write_bytes((ROOT / recipes).read_bytes())
    for command in (['init', '-q', '-b', 'main'], ['add', recipes],
                    ['-c', 'user.name=test', '-c', 'user.email=test@localhost', 'commit', '-qm', 'recipes']):
        subprocess.run(['git', '-C', repo, *command], check=True)

    def retire(*args):
        return run(home, 'retired-images', *args, GIT_DIR=str(repo / '.git'))

    def image(recipe, slot, key='a' * 16):
        path = make(build / f'gate-img-{recipe}-{slot}')
        (path / '.gate-tree-key').write_text(key)
        (path / 'CMakeCache.txt').write_text(
            f'CMAKE_CACHEFILE_DIR:INTERNAL={path}\nCMAKE_HOME_DIRECTORY:INTERNAL={store}/gate-trees/{slot}/checks/model\n')
        for item in [path, *path.iterdir()]:
            os.utime(item, (OLD, OLD))
        return path

    import gate_images
    current = image(next(iter(gate_images.IMAGES)), 'slot0')
    obsolete = image('removed', 'slot0')
    full = image('removed', 'full', '1' * 40 + ' ' + 'b' * 64)
    unknown = image('bad-key', 'slot0', 'not a gate image')
    history = image('history', 'slot0')
    (history / '20261221T000000.000000Z-abcdefgh').mkdir()
    cited = image('cited', 'slot0')
    (store / 'evidence/run1/image.json').write_text(json.dumps({'image': str(cited / 'test.elf')}))
    code, text = retire()
    assert code == 0 and 'Would delete 2 items' in text and obsolete.exists() and full.exists(), text
    with (store / 'gate-full.lock').open('a+') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        code, text = retire('--apply', '--recent')
        assert code == 0 and not obsolete.exists() and full.exists(), text
    code, text = retire('--apply', '--recent')
    assert code == 0 and not full.exists() and all(p.exists() for p in (current, unknown, history, cited)), text
    passed.append('retire whole idle image builds only after their recipes disappear, preserving run evidence')

    # Use a miniature repository so that pruning a historical log from the real
    # documentation doesn't invalidate the fixture.
    import importlib.util
    spec = importlib.util.spec_from_file_location('clean_generated', TOOL)
    cleaner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(cleaner)
    docs = home / 'repo/docs/evidence'
    docs.mkdir(parents=True)
    (docs / 'usb.jsonl').write_text(json.dumps({'log': str(build / 'capture-run/h/result.txt')}))
    assert 'capture-run' in cleaner.declared_inputs(home / 'repo')
    passed.append('a board record protects its raw log directory')
    # protected areas
    for area in ('evidence', 'sources', 'host', 'checkpoints', 'inputs', 'venv', 'bin'):
        target = make(store / area / 'keep')
        code, text = run(home, 'path', str(target), '--apply')
        assert target.exists() and ('protected' in text or 'not inside an allowed root' in text), (area, text)
    for name in ('queue.sqlite3', 'a.token'):
        (build / name).write_bytes(b'x')
        os.utime(build / name, (OLD, OLD))
        code, text = run(home, 'path', str(build / name), '--apply')
        assert (build / name).exists() and 'queue database or token' in text, (name, text)
    passed.append('evidence, sources, host, checkpoints, inputs, venv, bin, queue databases and tokens are refused')
    # roots
    elsewhere = make(home / 'documents')
    code, text = run(home, 'path', str(elsewhere), '--apply')
    assert elsewhere.exists() and 'not inside an allowed root' in text, text
    code, text = run(home, 'path', str(build), '--apply')
    assert build.exists() and 'not inside an allowed root' in text, text
    link = build / 'link'
    link.symlink_to(elsewhere)
    code, text = run(home, 'path', str(link), '--apply')
    assert elsewhere.exists() and 'not inside an allowed root' in text, text
    passed.append('a path outside the roots, a root itself and a link out of the build directory are refused')
    # stale-builds applies the same refusals to what it finds in the build directory
    os.utime(link, (OLD, OLD), follow_symlinks=False)
    code, text = run(home, 'stale-builds', '7', '--apply')
    assert all(p.exists() for p in (build / 'queue.sqlite3', build / 'a.token', link, elsewhere)), text
    assert 'queue database or token' in text and 'not inside an allowed root' in text, text
    passed.append('stale-builds refuses queue databases and tokens and a link out of the build directory')
    # Both locations are allowed roots. A link between them still cannot
    # authorize deletion of its target, even for an explicitly named file.
    live = make(build / 'live-target')
    alias = store / 'trash/old-alias'
    alias.symlink_to(live)
    for arguments in (('trash',), ('path', str(alias / 'file.bin'))):
        code, text = run(home, *arguments, '--recent', '--apply')
        assert code == 0 and 'Refused' in text and alias.is_symlink() and (live / 'file.bin').exists(), text
    passed.append('trash and explicit paths preserve a build reached through a symlink')
    evidence(home, store, passed)
    slim(home, build, passed)
    # a build directory that a check names as a default input is protected, derived from the checks' sources
    declared = {'npu-graph-variants': 'checks/os-npu-graphs.py'}
    assert 'build/npu-graph-variants' in (ROOT / 'tools/gate_images.py').read_text()   # the gate's fixture names it too
    for name, source in declared.items():
        assert "build/" + name in (ROOT / source).read_text(), (name, source)
        make(build / name)
        code, text = run(home, 'build', name, '--apply')
        assert (build / name).exists() and 'is referenced' in text, (name, text)
    code, text = run(home, 'stale-builds', '7', '--apply')
    assert all((build / name).exists() for name in declared), text
    passed.append('a build directory that a check or tools/gate_images.py names as a default input is never deleted')
    # stale-builds carries on past a read-only fixture directory instead of stopping with PermissionError
    fixture = make(build / 'old-readonly/case-24/bundle/build')
    fixture.chmod(0o500)
    for item in (fixture.parent, fixture.parent.parent, build / 'old-readonly'):
        os.utime(item, (OLD, OLD))
    fixture.parent.chmod(0o500)
    make(build / 'old-after')
    code, text = run(home, 'stale-builds', '7', '--apply')
    assert code == 0 and not (build / 'old-readonly').exists() and not (build / 'old-after').exists(), text
    passed.append('stale-builds removes a tree with read-only directories and carries on')
    for line in passed:
        print('PASS ' + line)


def elf(kind):
    """The 64-byte header of a little-endian AArch64 ELF file of type kind (1 an object file, 2 an executable), padded."""
    return b'\x7fELF\x02\x01\x01' + bytes(9) + kind.to_bytes(2, 'little') + (183).to_bytes(2, 'little') + bytes(44) + bytes(4000)


def evidence(home, store, passed):
    root = store / 'evidence'
    # 'clean-generated.py' stands for a directory that a committed file names: the tool's own file name occurs in the repository.
    # The names are built here so that this file does not itself name them.
    record, loose = 'capture' + '-from-record', 'capture' + '-loose'
    for name in ('clean-generated.py', record, loose):
        make(root / name)
    (root / 'clean-generated.py/set.json').write_text(json.dumps({'captures': [str(root / record / 'p0')]}))
    for name in ('clean-generated.py', record, loose):
        os.utime(root / name / 'set.json' if name == 'clean-generated.py' else root / name, (OLD, OLD))
    code, text = run(home, 'evidence', '7')
    assert 'would delete' in text and loose in text and record not in text and (root / loose).exists(), text
    code, text = run(home, 'evidence', '7', '--apply')
    assert not (root / loose).exists(), text
    assert (root / 'clean-generated.py').exists() and (root / record).exists(), text
    passed.append('evidence mode deletes only old directories that nothing committed and no kept record names')


def slim(home, build, passed):
    """A gate keeps the records of its passing steps and removes their build products; a failing step keeps everything."""
    import gzip
    import hashlib
    import tarfile

    def gate(name, summary):
        directory = build / name
        files = {'summary.txt': summary.encode(), 'commands.txt': b'x\n', 'gate-record.json': b'{}\n', 'timing.txt': b'1 x\n',
                 'disk-peak.json': b'{}\n', 'image-a.log': b'log\n', 'image-b.log': b'log\n',
                 'evidence/sessions/a.bin': bytes(64)}                     # written by a session step: no step names it, so it stays
        for step in ('images/a', 'images/b', 'indexed/c'):
            files.update({
                'evidence/%s/result.json' % step: b'{"passed": true}\n',
                'evidence/%s/manifest.json' % step: (b'{"pad": "' + b'x' * (2 << 20) + b'"}\n'),   # a record over 1 MiB
                'evidence/%s/case/run.log' % step: b'case passed\n',
                'evidence/%s/case/input.bin' % step: bytes(100),
                'evidence/%s/exe/model' % step: elf(2),                    # a linked executable
                'evidence/%s/caller.o' % step: elf(1),
                'evidence/%s/generated.c' % step: b'int x;\n',
                'evidence/%s/tree/CMakeCache.txt' % step: b'cache\n',
                'evidence/%s/tree/linked.elf' % step: elf(2),
                'evidence/%s/fixture/.git/HEAD' % step: b'ref\n',
                'evidence/%s/build/object.o' % step: elf(1),
                'evidence/%s/huge.json' % step: b'{' + b' ' * (9 << 20) + b'}',
            })
        for relative, content in files.items():
            (directory / relative).parent.mkdir(parents=True, exist_ok=True)
            (directory / relative).write_bytes(content)
        readonly = directory / 'evidence/images/a/bundle/build'
        readonly.mkdir(parents=True)
        (readonly / 'x').write_bytes(bytes(10))
        readonly.chmod(0o500)                       # a read-only fixture directory, as a check leaves it
        readonly.parent.chmod(0o500)
        for root, dirs, names in os.walk(directory):
            for item in [root, *[os.path.join(root, f) for f in names]]:
                os.utime(item, (OLD, OLD))
        return directory

    steps = 'PASS img-a-build\nPASS image-a\nFAIL image-b\nWARN indexed-c (documentation prose)\n'
    current = gate('gate-land-demo-1103-1103-100000', steps + 'PASS indexed-os-image-sources\nPASS check-images\n')
    repeat = current / '20261221T000000.000000Z-abcdefgh'
    repeat.mkdir()
    for step in ('a', 'b'):
        make(repeat / 'evidence/images' / step)
    # QEMU's configuration has several consumers, including ones that might have failed.
    verdict = 'PASS selected integration checks; unselected behavior is not revalidated\n'

    def configuration(directory, summary=None):
        shared = directory / 'evidence/indexed/os-image-sources'
        tree = make(shared / 'build')
        (tree / 'CMakeFiles').mkdir()
        (tree / 'CMakeCache.txt').touch()
        (shared / 'configure.log').write_text('keep')
        if summary is not None:
            (directory / 'summary.txt').write_text(summary)
            os.utime(directory / 'summary.txt', (OLD, OLD))
        for path in [*tree.iterdir(), tree]:
            os.utime(path, (OLD, OLD))
        return tree

    inconclusive = configuration(repeat, 'PASS image-a\nINCONCLUSIVE image-b\nPASS image-b\n' + verdict)
    failed_shared = configuration(current)
    clean = configuration(build / 'gate-complete', verdict + 'retention: freed 2 MiB\n')
    linked = configuration(build / 'gate-linked', verdict)
    (build / 'gate-linked/.git').write_text('gitdir: ' + str(linked / 'CMakeFiles') + '\n')
    partial = configuration(build / 'gate-partial', verdict + 'RUN still-open\n')
    fresh = configuration(build / 'gate-fresh', verdict)
    (build / 'gate-fresh/summary.txt').touch()
    kept = configuration(build / 'gate-kept', verdict)
    (build / 'gate-kept/evidence/kept-builds').mkdir()
    code, text = run(home, 'slim-gates')
    assert code == 0 and clean.is_dir() and 'dry run' in text, text
    code, text = run(home, 'slim-gates', '--apply')
    assert code == 0 and 'Freed' in text, text
    assert not clean.exists() and (clean.parent / 'configure.log').read_text() == 'keep'
    assert all(path.is_dir() for path in (inconclusive, failed_shared, linked, partial, fresh, kept))
    passed.append('shared QEMU builds require a completed pass and no linked checkout')
    assert (repeat / 'evidence/images/a/retention.json').is_file(), text
    assert not (repeat / 'evidence/images/a/file.bin').exists(), text
    assert (repeat / 'evidence/images/b/file.bin').is_file(), text
    for step in ('images/a', 'indexed/c'):
        kept = current / 'evidence' / step
        assert (kept / 'result.json').read_bytes() == b'{"passed": true}\n', step
        for gone in ('exe', 'caller.o', 'generated.c', 'tree', 'fixture', 'build', 'case', 'huge.json', 'manifest.json'):
            assert not (kept / gone).exists(), '%s/%s stayed' % (step, gone)
        assert gzip.decompress((kept / 'manifest.json.gz').read_bytes()) == b'{"pad": "' + b'x' * (2 << 20) + b'"}\n'
        with tarfile.open(kept / 'records.tar.gz') as archive:
            assert sorted(archive.getnames()) == ['case/run.log'], archive.getnames()
            assert archive.extractfile('case/run.log').read() == b'case passed\n'
        record = json.loads((kept / 'retention.json').read_text())
        assert sorted(record['linked_elf']) == ['exe/model', 'tree/linked.elf'], record
        assert record['linked_elf']['exe/model']['sha256'] == hashlib.sha256(elf(2)).hexdigest(), record
    assert not (current / 'evidence/images/a/bundle').exists(), 'the read-only fixture stayed'
    failed = current / 'evidence/images/b'
    for kept in ('exe/model', 'caller.o', 'generated.c', 'tree/linked.elf', 'case/input.bin', 'huge.json', 'manifest.json'):
        assert (failed / kept).exists(), 'the failing step lost ' + kept
    assert not (failed / 'retention.json').exists()
    for kept in ('summary.txt', 'commands.txt', 'gate-record.json', 'timing.txt', 'disk-peak.json', 'image-a.log', 'evidence/sessions/a.bin'):
        assert (current / kept).exists(), kept
    passed.append('slim-gates keeps the records of the passing steps of a failed gate, packs their subdirectories, records the '
                  'hashes of their linked executables and removes their build products; the failing step keeps everything')
    code, text = run(home, 'slim-gates', '--apply')
    assert code == 0 and 'Freed 0.0 GiB' in text and (current / 'evidence/images/a/records.tar.gz').is_file(), text
    passed.append('a second slim removes nothing and keeps the archives it wrote')

    for item in build.glob('gate-*'):
        for root, dirs, files in os.walk(item):
            for name in dirs:
                os.chmod(os.path.join(root, name), 0o700)


if __name__ == '__main__':
    main()
