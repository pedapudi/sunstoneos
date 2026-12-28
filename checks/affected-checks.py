#!/usr/bin/env python3
"""Check affected selection across revisions and retention in focused runs."""
import argparse
import json
import importlib.util
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

sys.dont_write_bytecode = True
import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ('checks/affected.py', 'checks/check-index.py', 'checks/harness.py', 'tools/build_graph.py',
                'tools/gate_images.py', 'tools/check_output.py')


def current_inputs():
    """Check dynamically selected native sources against the current checkout."""
    spec = importlib.util.spec_from_file_location('current_check_index', ROOT / 'checks/check-index.py')
    indexer = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(indexer)
    expected = {
        'integration-gate.py': ('tools/check_output.py',),
        'land.py': ('tools/land-protected.txt', 'tools/boot_chain.py', 'tools/check_output.py',
                    'docs/evidence/schema.json', 'tools/fetch-vendor-firmware.py'),
        'clean-worktrees.py': ('tools/clean-generated.py', 'tools/host_evidence.py'),
        'current-tcb-lines.py': ('include/sunstone_current_tcb.h', 'tools/gate_images.py'),
        'owner-static-memory.py': ('drivers/usb/host', 'apps/os/usb-can.c'),
        'ssh.py': ('apps/os/console.c', 'apps/os/volume.h', 'network/ssh/ssh_transport.c',
                   'drivers/storage/fat32_rw.c', 'checks/harness.py'),
        'qemu-clock-api.py': ('checks/qemu-os/clock-api-main.c', 'kernel/scheduler', 'platform/qemu-os',
                              'patches/freertos-smp-c.patch', 'checks/guest_run.py'),
        'cpu-npu-integration.py': ('apps/os/quiesce.h', 'checks/elf_segments.py', 'checks/elf_image.py'),
        'gpu-linked-lifecycle.py': ('drivers/gpu/gpu_queue.c',),
        'os-vdec-sequence.py': ('drivers/video/hevc/parse.c', 'apps/os/video_decode_h264.c',
                                'apps/os/video_decode_sequence.h', 'apps/os/device-owner.c'),
        'os-vdec-fault-return.py': ('apps/os/device-owner.c',),
        'os-g2d-fault-return.py': ('apps/os/device-owner.c',),
        'os-g2d-open-wait.py': ('apps/os/device-owner.c',),
        'irq-general-regs.py': ('tools/gate_images.py', 'cmake/source-revision-write.cmake',
                                'apps/os/platform.c', 'kernel/scheduler', 'include/sunstone_storage.h',
                                'apps/latency/cmake/application.cmake', 'apps/cpu-npu-concurrency/cmake/application.cmake'),
    }
    # The short documentation path must agree with the real index used for mixed edits and retries.
    import land
    scan = 'current-tcb-sources'
    index = indexer.generate(only={*land.DOCUMENT_INPUTS.values(), *expected, scan + '.py'})
    for pattern, check in land.DOCUMENT_INPUTS.items():
        path = pattern.replace('*', 'sample')
        assert land.document_checks([path]) == {check}
        assert index[check]['pure_host'] and not index[check]['gate'], check
        selected = indexer.select(index, [path])
        assert check in selected, (path, check)
        if pattern.endswith('*.jsonl'):  # Scratch repositories supply their own evidence.
            assert {'land.py', 'clean-worktrees.py'}.isdisjoint(selected), selected
    # The source scan covers whole directories. Verify selection on a file within one.
    assert 'owner-static-memory.py' in indexer.select(index, ['drivers/usb/host/ecm.c'])
    assert 'ssh.py' not in indexer.select(index, ['apps/os/camera.c', 'apps/os/quiesce.h',
                                                 'checks/guest_run.py', 'checks/elf_segments.py'])
    linked = {name for name in index if name.startswith(('os-vdec-', 'os-g2d-'))}
    assert linked <= set(indexer.select(index, ['cmake/aarch64-clang.cmake']))
    for name in ('apps/esp-flash/cmake/application.cmake', 'apps/esp-flash/component.cmake'):
        assert linked.isdisjoint(indexer.select(index, [name])), name
    # A host console change cannot change exception instructions or the set of unsaved-FP images.
    console = indexer.select(index, ['tools/usb0_console.py'])
    assert scan + '.py' in console and 'current-tcb-lines.py' not in console, console
    assert 'irq-general-regs.py' not in console
    assert 'vendor-firmware-sources.py' not in indexer.select(index, ['README.md'])
    selections = {}
    for name, paths in expected.items():
        missing = set(paths) - set(index[name]['inputs'])
        assert not missing, (name, sorted(missing))
        for path in paths:
            selected = indexer.select(index, [path])
            assert name in selected, (path, name, selected)
            selections[path] = selected
    return selections


def focused_runs(source, out, env):
    """Exercise retention, child failures, timeout and transfer recovery through the manual CLI."""
    path = source / 'checks/producer.py'
    path.write_text('''import argparse
import json
import os
from pathlib import Path
import time

parser = argparse.ArgumentParser()
parser.add_argument("--output", type=Path, required=True)
output = parser.parse_args().output
output.mkdir()
temporary = Path(os.environ["TMPDIR"])
assert temporary == Path(os.environ["TMP"]) == Path(os.environ["TEMP"])
assert temporary.stat().st_mode & 0o077 == 0
(temporary / "intermediate").write_text("child temp")
(output / "build").mkdir()
(output / "build/fixture.bin").write_bytes(b"\\0fixture")
(output / "nested").mkdir()
(output / "nested/check.log").write_text("nested record")
(output / "report.json").write_text(json.dumps({
    "temporary": str(temporary), "output": str(output), "device": output.stat().st_dev,
}))
print("producer diagnostic", flush=True)
case = os.environ["PRODUCER_CASE"]
if case == "timeout":
    time.sleep(60)
destination = Path(os.environ["PRODUCER_DESTINATION"])
if case == "existing-file":
    (destination / "producer").write_text("publication conflict")
if case == "existing-directory":
    (destination / "producer").mkdir()
if case == "log-symlink":
    target = destination / "untouched.txt"
    target.write_text("unrelated log")
    (destination / "producer.log").symlink_to(target)
if case == "fail":
    with (output / "build/sparse.img").open("wb") as sparse:
        sparse.seek(32 << 20)
        sparse.write(b"end")
raise SystemExit(17 if case == "fail" else 0)
''')
    (source / 'checks/unselected.py').write_text('print("unselected")\n')
    sandbox = out / 'scratch-cache'
    for case in ('pass', 'fail'):
        completed = subprocess.run([sys.executable, '-B', 'checks/check-index.py', '--check', path.name, '--run'],
                                   cwd=source, capture_output=True, text=True,
                                   env={**env, 'SUNSTONE_CACHE': str(sandbox), 'PRODUCER_CASE': case,
                                        'PRODUCER_DESTINATION': str(out)})
        runs = list((sandbox / 'build').glob('check-run-*'))
        if case == 'pass':
            assert completed.returncode == 0 and not runs, completed
        else:
            (failed,) = runs
            assert completed.returncode == 1 and str(failed) in completed.stderr, completed
            assert (failed / 'producer/build/fixture.bin').is_file()
            assert 'producer diagnostic' in (failed / 'producer.log').read_text()
    conflicts = ('existing-file', 'existing-directory', 'log-symlink')
    cases = (('pass', 0, []), ('fail', 17, []), ('timeout', 124, ['--timeout', '2']),
             ('full', 0, ['--keep-full-output']), *((case, 0, []) for case in conflicts))
    retained = {}
    for case, status, flags in cases:
        destination = out / case
        completed = subprocess.run([sys.executable, '-B', 'checks/check-index.py', '--check', path.name, '--run',
                                    '--output', str(destination), *flags], cwd=source, capture_output=True, text=True,
                                   env={**env, 'PRODUCER_CASE': case, 'PRODUCER_DESTINATION': str(destination)})
        assert (completed.returncode != 0) == (status != 0 or case in conflicts), completed
        results = json.loads((destination / 'results.json').read_text())
        assert results['selected'] == list(results['ran']) == [path.name], results
        result = results['ran'][path.name]
        assert result['exit'] == status, result
        recovery = Path(result['recovery']) if case in conflicts else None
        log = ((recovery or destination) / 'producer.log').read_text()
        assert 'producer diagnostic' in log, log
        if case == 'timeout':
            assert 'Declared check deadline expired.' in log, log
        published = destination / path.stem
        artifact = (recovery or destination) / path.stem
        if recovery:
            assert str(recovery) in completed.stderr and result['retention_error'], completed
            assert result['output'] is None, result
            if case == 'existing-file':
                assert published.read_text() == 'publication conflict'
            if case == 'existing-directory':
                assert published.is_dir() and not list(published.iterdir())
            if case == 'log-symlink':
                assert (destination / 'producer.log').is_symlink()
                assert (destination / 'untouched.txt').read_text() == 'unrelated log'
        else:
            assert result['output'] == str(published), result
        report = json.loads((artifact / 'report.json').read_text())
        temporary = Path(report['temporary'])
        assert result['command'][-1] == report['output']
        if case in ('pass', 'existing-file', 'existing-directory'):
            assert (artifact / 'retention.json').is_file() and not (artifact / 'build').exists()
            with tarfile.open(artifact / 'records.tar.gz') as records:
                assert records.extractfile('nested/check.log').read() == b'nested record'
        else:
            assert (artifact / 'build/fixture.bin').read_bytes() == b'\0fixture'
        if case == 'full':
            assert Path(report['output']) == published, report
        if recovery:
            assert (temporary / 'intermediate').read_text() == 'child temp'
            shutil.rmtree(recovery)
        else:
            assert not temporary.exists(), temporary
        retained[case] = {'exit': status, 'device': report['device']}
        if case == 'fail':
            sparse = artifact / 'build/sparse.img'
            with sparse.open('rb') as stream:
                assert stream.read(3) == b'\0\0\0'
                stream.seek(32 << 20)
                assert stream.read() == b'end'
            info = sparse.stat()
            assert info.st_size == (32 << 20) + 3 and info.st_blocks * 512 < info.st_size // 4, info
            retained[case]['sparse_allocated_bytes'] = info.st_blocks * 512
    (source / 'checks/file-record.py').write_text(
        'import argparse\nfrom pathlib import Path\nparser = argparse.ArgumentParser()\n'
        'parser.add_argument("--output", required=True, type=Path)\n'
        'parser.parse_args().output.write_text("single file report")\n')
    destination = out / 'file-record'
    subprocess.run([sys.executable, '-B', 'checks/check-index.py', '--check', 'file-record.py', '--run',
                    '--output', str(destination)], cwd=source, env=env, check=True, capture_output=True)
    result = json.loads((destination / 'results.json').read_text())['ran']['file-record.py']
    assert result['exit'] == 0 and Path(result['output']).read_text() == 'single file report', result
    retained['file-record'] = {'exit': result['exit']}
    return retained


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    current = current_inputs()
    source = out / 'source'
    (source / 'checks').mkdir(parents=True)
    for name in ('affected.py', 'check-index.py', 'harness.py'):
        shutil.copyfile(ROOT / 'checks' / name, source / 'checks' / name)
    (source / 'tools').mkdir()
    for name in ('build_graph.py', 'gate_images.py', 'check_output.py', 'host_evidence.py', 'host_space.py'):
        shutil.copyfile(ROOT / 'tools' / name, source / 'tools' / name)
    env = {**harness.environment(), 'GIT_CONFIG_GLOBAL': '/dev/null', 'GIT_CONFIG_NOSYSTEM': '1'}

    def run(*command):
        result = subprocess.run(command, cwd=source, env=env, capture_output=True, text=True)
        assert result.returncode == 0, result.stdout + result.stderr
        return result.stdout.strip()

    def write(name, text):
        path = source / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def commit(message):
        run('git', 'add', '.')
        run('git', '-c', 'user.name=Check', '-c', 'user.email=check@example.invalid', 'commit', '-qm', message)
        return run('git', 'rev-parse', 'HEAD')

    def select(*args):
        return json.loads(run(sys.executable, '-B', 'checks/affected.py', *args, '--json'))

    run('git', 'init', '-q')
    write('include/device.h', '#define DEVICE 1\n')
    write('drivers/device.c', '#include "device.h"\n')
    write('checks/device.py', '"""Device fixture."""\nCHECK_INPUTS = ("drivers/device.c",)\nprint("fixture")\n')
    write('tools/example.py', 'print("example")\n')
    write('tools/default.py', 'print("default")\n')
    write('checks/image.py', '"""Image fixture."""\nimport argparse\np = argparse.ArgumentParser()\n'
          'p.add_argument("--tool", default="tools/default.py", help="see tools/example.py for usage")\n'
          'p.add_argument("--image", required=True)\nCHECK_INPUTS = ("drivers/device.c",)\np.parse_args()\n')
    base = commit('Base inputs')
    assert not select('--changed', 'tools/example.py')['checks']
    assert [c['check'] for c in select('--changed', 'tools/default.py')['checks']] == ['image.py']
    selected = select('--changed', 'include/device.h')
    assert selected['baseline'] == 'sup'
    assert [c['check'] for c in selected['checks']] == ['device.py', 'image.py']
    assert selected['checks'][0]['status'] == 'runnable'
    assert selected['checks'][1]['status'] == 'pending' and '--image' in selected['checks'][1]['needs']
    # The new graph no longer mentions the old source or header. The base graph
    # must still select the surviving checks when that dependency disappears.
    (source / 'drivers/device.c').rename(source / 'drivers/renamed.c')
    (source / 'include/device.h').rename(source / 'include/retired.h')
    write('drivers/renamed.c', 'int device;\n')
    for name in ('device.py', 'image.py'):
        path = source / 'checks' / name
        path.write_text(path.read_text().replace('drivers/device.c', 'drivers/renamed.c'))
    head = commit('Rename dependencies')
    ranged = select(base + '..' + head)
    assert [c['check'] for c in ranged['checks']] == ['device.py', 'image.py']
    assert {'drivers/device.c', 'drivers/renamed.c', 'include/device.h'} <= set(ranged['changed'])
    comparisons = [[base, ['include/device.h']], [head, ['include/device.h']], [base, ['drivers/renamed.c']]]
    batch = subprocess.run([sys.executable, '-B', 'checks/affected.py', '--comparisons'], cwd=source, env=env,
                           input=json.dumps(comparisons), capture_output=True, text=True, check=True)
    assert json.loads(batch.stdout) == [['device.py', 'image.py'], [], ['device.py', 'image.py']], batch.stdout
    # A removed check is required work, not a passing or silently omitted case.
    (source / 'checks/device.py').rename(out / 'removed-device.py')
    removed = commit('Remove a check')
    result = select(head + '..' + removed)
    assert result['checks'][0]['check'] == 'device.py'
    assert result['checks'][0]['status'] == 'pending'
    assert 'absent' in result['checks'][0]['needs'][0]
    # These scripts declare optional argparse flags that their default runtime
    # nevertheless requires. Classification must not execute them without inputs.
    for name in ('sae-openssl.py',):
        shutil.copyfile(ROOT / 'checks' / name, source / 'checks' / name)
    conditional = select('--changed', 'checks/sae-openssl.py')
    pending = {check['check']: check for check in conditional['checks']}
    assert set(pending) == {'sae-openssl.py'}
    for check in pending.values():
        assert check['status'] == 'pending'
    assert '--openssl' in ' '.join(pending['sae-openssl.py']['needs'])
    assert 'pinned source tree' in ' '.join(pending['sae-openssl.py']['needs'])
    # The real hook fixture inventories its inputs completely. Comments in the
    # shared harness name native headers but do not make them hook inputs.
    hook = (ROOT / 'checks/pre-push-hook.py').read_text()
    legacy = hook.replace('CHECK_INPUTS = (', "CHECK_INPUTS = ('retired-hook-input.txt', ", 1)
    write('checks/pre-push-hook.py', legacy)
    write('retired-hook-input.txt', 'original\n')
    for name in ('sunstone_app.h', 'sunstone_crumb.h'):
        shutil.copyfile(ROOT / 'include' / name, source / 'include' / name)
    legacy_base = commit('Historical declared hook inputs')
    for name in ('sunstone_app.h', 'sunstone_crumb.h'):
        path = source / 'include' / name
        path.write_text(path.read_text() + '\n/* Native-only fixture change. */\n')
    legacy_head = commit('Unrelated native headers')
    write('retired-hook-input.txt', 'changed\n')
    retired_head = commit('Change a historical declared hook input')
    write('checks/pre-push-hook.py', hook)
    hook_native = select('--changed', 'include/sunstone_app.h', 'include/sunstone_crumb.h')
    hook_range = select(legacy_base + '..' + legacy_head)
    for selection in (hook_native, hook_range):
        assert 'pre-push-hook.py' not in {check['check'] for check in selection['checks']}
    retired = select(legacy_head + '..' + retired_head)
    assert 'pre-push-hook.py' in {check['check'] for check in retired['checks']}
    for changed in ('tools/git-hooks/pre-push', 'checks/harness.py', 'checks/pre-push-hook.py', 'tools/host_space.py'):
        selection = select('--changed', changed)
        assert 'pre-push-hook.py' in {check['check'] for check in selection['checks']}
    # Additional declared fixture inputs remain authoritative, and the fixture
    # script itself is always an input even if omitted from its declaration.
    custom = hook.replace("'checks/pre-push-hook.py', ", "'custom-hook-input.txt', ")
    write('checks/pre-push-hook.py', custom)
    for changed in ('custom-hook-input.txt', 'checks/pre-push-hook.py'):
        selection = select('--changed', changed)
        assert 'pre-push-hook.py' in {check['check'] for check in selection['checks']}
    # Native checks retain inferred inputs from each historical endpoint, even
    # when a later checkout removes that dependency and declares no extra inputs.
    write('drivers/retired-input.c', 'original\n')
    write('checks/legacy-consumer.py', 'open("drivers/retired-input.c").read()\n')
    write('checks/legacy-fixture.py', 'print("fixture")\n')
    write('checks/check-index.py', "COMPLETE_INPUTS = {'legacy-fixture.py': ('drivers/retired-input.c',)}\n")
    consumer_base = commit('Historical native consumer and fixture declaration')
    write('drivers/retired-input.c', 'changed\n')
    consumer_head = commit('Change a historical native input')
    write('checks/legacy-consumer.py', 'CHECK_INPUTS = ()\nprint("no current input")\n')
    shutil.copyfile(ROOT / 'checks/check-index.py', source / 'checks/check-index.py')
    consumer = select(consumer_base + '..' + consumer_head)
    assert {'legacy-consumer.py', 'legacy-fixture.py'} <= {check['check'] for check in consumer['checks']}
    # A check whose gate runs build an image covers each CMake file the configure step reads, through include() and
    # add_subdirectory(), under any option. A check that names only a fixture does not.
    write('CMakeLists.txt', 'include(cmake/one.cmake)\nif(OPTION)\n  add_subdirectory(apps/sub)\nendif()\n')
    write('cmake/one.cmake', 'include("${CMAKE_CURRENT_LIST_DIR}/two.cmake")\n')
    write('cmake/two.cmake', 'set(TWO 1)\n')
    write('cmake/unread.cmake', 'set(UNREAD 1)\n')
    write('apps/sub/CMakeLists.txt', 'include("${SUNSTONE_SOURCE_ROOT}/cmake/three.cmake")\n')
    write('cmake/three.cmake', 'set(THREE 1)\n')
    write('checks/os-image.py', '"""Image fixture."""\nGATE_RUNS = [["--build", "{build:sup}", "--output", "{output}"]]\n'
          'print("fixture")\n')
    write('checks/fixture-only.py', '"""Fixture-only fixture."""\nGATE_RUNS = [["--data", "{fixture:graphs}"]]\n'
          'print("fixture")\n')
    cmake_base = commit('Image check and the configure step')
    cmake_selected = {}
    for changed in ('CMakeLists.txt', 'cmake/two.cmake', 'cmake/three.cmake'):
        cmake_selected[changed] = {check['check'] for check in select('--changed', changed)['checks']}
        assert 'os-image.py' in cmake_selected[changed] and 'fixture-only.py' not in cmake_selected[changed], (changed, cmake_selected)
    cmake_selected['cmake/unread.cmake'] = {check['check'] for check in select('--changed', 'cmake/unread.cmake')['checks']}
    assert 'os-image.py' not in cmake_selected['cmake/unread.cmake'], cmake_selected
    write('cmake/two.cmake', 'set(TWO 2)\n')
    cmake_head = commit('Change an included CMake file')
    cmake_range = select(cmake_base + '..' + cmake_head)
    assert [check['check'] for check in cmake_range['checks']] == ['os-image.py'], cmake_range
    # An image recipe is read from the tree being indexed: a revision whose tools/gate_images.py lacks an image that the running
    # checkout has (or lacks a target the recipe now names) contributes no sources for it, and is not asked for the new target.
    recipes = (source / 'tools/gate_images.py').read_text()
    write('tools/gate_images.py', 'IMAGES = {}\n')
    older = commit('An older recipe table without the image')
    write('tools/gate_images.py', recipes)
    commit('Restore the recipe table')
    probe = ('import importlib.util, sys\nspec = importlib.util.spec_from_file_location("ci", "checks/check-index.py")\n'
             'ci = importlib.util.module_from_spec(spec); sys.modules["ci"] = ci; spec.loader.exec_module(ci)\n'
             'old = ci.Tree(sys.argv[1])\nassert ci.tree_recipes(old) == {}, ci.tree_recipes(old)\n'
             'assert ci.image_sources("sup", old) == frozenset()\n'
             'assert ci.tree_recipes(ci.Tree("HEAD")) == ci.gate_images.IMAGES\nprint("recipes")\n')
    assert run(sys.executable, '-B', '-c', probe, older) == 'recipes'
    # Mutation: a branch that deletes or renames a file a document links to selects the link check, and the link check fails.
    shutil.copyfile(ROOT / 'checks/docs-links.py', source / 'checks/docs-links.py')
    write('apps/linked.py', 'print("linked")\n')
    write('apps/other.py', 'print("other")\n')
    write('docs/note.md', '# Note\n\nSee [the tool](../apps/linked.py) and [another](../apps/other.py).\n')
    write('README.md', '[Note](docs/note.md#note)\n')
    write('AGENTS.md', '[Note](docs/note.md#note)\n')
    write('apps/example/README.md', '[Note](../../docs/note.md#note)\n')
    write('tools/README.md', '[Note](../docs/note.md#note)\n')
    write('.agents/skills/example/SKILL.md', '[Note](../../../docs/note.md#note)\n')
    links_base = commit('Documents and project instructions link to files and headings')
    assert run(sys.executable, '-B', 'checks/docs-links.py').endswith('0 broken links')
    (source / 'apps/linked.py').unlink()
    (source / 'apps/other.py').rename(source / 'apps/renamed.py')
    write('docs/note.md', (source / 'docs/note.md').read_text().replace('# Note', '# Renamed'))
    links_head = commit('Delete and rename linked files and change a heading')
    deleted = select(links_base + '..' + links_head)
    assert 'docs-links.py' in {check['check'] for check in deleted['checks']}, deleted
    broken = subprocess.run([sys.executable, '-B', 'checks/docs-links.py'], cwd=source, env=env, capture_output=True, text=True)
    assert broken.returncode != 0 and 'linked.py' in broken.stdout + broken.stderr, broken.stdout + broken.stderr
    for path in ('README.md', 'AGENTS.md', 'apps/example/README.md', 'tools/README.md',
                 '.agents/skills/example/SKILL.md'):
        assert any(line.startswith(path + ':') and '#note: missing heading' in line
                   for line in broken.stdout.splitlines()), broken.stdout
    write('apps/new.py', 'print("new")\n')
    added = commit('Add a file only')
    assert 'docs-links.py' not in {check['check'] for check in select(links_head + '..' + added)['checks']}
    retention = focused_runs(source, out / 'focused-runs', env)
    # Retire two recipes, then ask which checks used their old sources. Both
    # targets share a configure but have different dependencies. A second
    # comparison must use the cached lists after the checkout is gone.
    env['SUNSTONE_CACHE'] = str(out.resolve() / 'model-cache')
    calls = out.resolve() / 'configures'
    write('models/CMakeLists.txt', 'cmake_minimum_required(VERSION 3.18)\nproject(models NONE)\n'
          f'file(APPEND [=[{calls}]=] "${{CMAKE_CURRENT_SOURCE_DIR}}\\n")\n'
          'add_custom_target(left SOURCES left.c)\nadd_custom_target(right SOURCES right.c)\n')
    models = {}
    for side in ('left', 'right'):
        models[side] = {'project': 'models', 'configure': [], 'target': side}
        write(f'models/{side}.c', f'int {side};\n')
        write(f'checks/model-{side}.py', f'GATE_RUNS = [["{{build:{side}}}"]]\n')
    write('tools/gate_images.py', f'IMAGES = {models!r}\ndef project_flags(cache): return []\n')
    previous = commit('Two models in one configuration')
    # A landing list keeps the surviving check's inputs and mode without configuring unrelated models.
    run(sys.executable, '-B', '-c',
        'import sys; sys.path.insert(0, "checks"); import affected as a\n'
        'only = {"image.py", "device.py"}\n'
        'index = a.indexer.generate(only=only)\n'
        'assert set(index) == {"image.py"} and "drivers/renamed.c" in index["image.py"]["inputs"]\n'
        'assert a.plan(changed=["elsewhere"], index=index, only=only)["checks"] == '
        'a.plan(changed=["drivers/renamed.c"], index=index)["checks"]\n')
    assert not calls.exists(), calls.read_text()
    write('tools/gate_images.py', 'IMAGES = {}\ndef project_flags(cache): return []\n')
    for side in models:
        result_set = select('--changed', f'models/{side}.c', '--from', previous)
        assert [check['check'] for check in result_set['checks']] == [f'model-{side}.py'], result_set
    checkout, = calls.read_text().splitlines()
    assert not Path(checkout).exists(), checkout
    (out / 'results.json').write_text(json.dumps({'current_inputs': current,
                                                'cmake_paths': {k: sorted(v) for k, v in cmake_selected.items()},
                                                'cmake_range': cmake_range, 'paths': selected, 'range': ranged, 'removed': result,
                                                'conditional_inputs': conditional, 'hook_native': hook_native,
                                                'hook_legacy_range': hook_range,
                                                'hook_retired_input': retired,
                                                'historical_consumer': consumer, 'focused_runs': retention}, indent=2) + '\n')
    print('PASS: declared, inferred and historical inputs, pending inputs and focused check output retention')


if __name__ == '__main__':
    main()
