#!/usr/bin/env python3
"""Check the integration gate with fake tools and a scratch Git checkout.

The cases cover selection, failure handling, evidence preservation, the
checkout and build directories that each gate slot owns, and the refusal of a
source with local changes."""
import argparse
import ast
import json
import fcntl
import re
import shutil
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import time
import importlib.util

if not __debug__:
    raise SystemExit('checks require assertions')
ROOT = Path(__file__).resolve().parents[1]
GATE = ROOT / 'tools/integration-gate.py'
OUTPUT = None
_spec = importlib.util.spec_from_file_location('gate_under_test', GATE)
_gate = importlib.util.module_from_spec(_spec)
sys.path.insert(0, str(GATE.parent))
import gate_slots
# The -j of a gate's builds is its share of the usable cores (tools/gate-slots.json), not a constant.
JOBS = str(gate_slots.jobs_per_slot(gate_slots.load_config(), gate_slots.slot_count(gate_slots.load_config())))
# The slot a worker gate takes on an idle host: the first one that landings do not reserve.
WORKER_SLOT = 'slot%d' % gate_slots.reserved_slots(gate_slots.load_config(), gate_slots.slot_count(gate_slots.load_config()))
_spec.loader.exec_module(_gate)
OS_VARIANTS = len(_gate.VARIANTS)


class GateTests(unittest.TestCase):
    def setUp(self):
        self.sandbox = Path(tempfile.mkdtemp(prefix='gate-', dir=OUTPUT))
        # Copy the committed repository, including .git, so cases never share refs or worktrees.
        shutil.copytree(self.fixture, self.sandbox, dirs_exist_ok=True)
        self.source = self.sandbox / 'source'
        self.tree = self.sandbox / 'gate-trees' / WORKER_SLOT
        self.calls = self.sandbox / 'calls.jsonl'
        self.env = dict(os.environ, GATE_TEST_CALLS=str(self.calls), GATE_TEST_TIMES=str(self.sandbox / 'times.jsonl'),
                        PYTHONDONTWRITEBYTECODE='1', SUNSTONE_GATE_PRIORITY='worker', SUNSTONE_HOST_SPACE='off')   # a sandbox in a scratch directory (tools/host_space.py)
        self.env.pop('SUNSTONE_EXTERNAL_APPLICATIONS', None)

    @classmethod
    def setUpClass(cls):
        cls.fixture = OUTPUT / 'fixture'
        # Most tool invocations only log arguments. Skip site packages and load
        # the filesystem helpers only when the fake tool has files to produce.
        stub = '''#!/usr/bin/env -S python3 -S
import json, os, sys, time
program, *args = sys.argv
name = os.path.basename(program)
with open(os.environ['GATE_TEST_CALLS'], 'a') as f:
    f.write(json.dumps([name, *args]) + '\\n')
began = time.time()
if os.environ.get('GATE_TEST_SLEEP') and args and args[0].startswith(('checks/', 'tools/')):
    time.sleep(float(os.environ['GATE_TEST_SLEEP']))
    with open(os.environ['GATE_TEST_TIMES'], 'a') as f:
        f.write(json.dumps([args[0], began, time.time()]) + '\\n')
if os.environ.get('GATE_TEST_BUILD_SLEEP') and args[:1] == ['--build'] and 'help' not in args:
    time.sleep(float(os.environ['GATE_TEST_BUILD_SLEEP']))
    with open(os.environ['GATE_TEST_TIMES'], 'a') as f:
        f.write(json.dumps([args[1], began, time.time()]) + '\\n')
if '--target' in args and 'help' in args:
    print('... all\\n... clean\\n... kernel-check\\n... other-image\\n... ignored.o')
if args[:1] == ['--build'] and os.path.basename(args[1]).startswith(('gate-os-', 'gate-img-')):
    import pathlib
    build = pathlib.Path(args[1])
    (build / 'CMakeFiles').mkdir(parents=True, exist_ok=True)
    for path in ('CMakeCache.txt', 'Makefile', 'CMakeFiles/Makefile.cmake', 'compile_commands.json'):
        (build / path).write_text('configured')
    for target in args[args.index('--target') + 1:args.index('-j')]:
        if target != os.environ.get('GATE_TEST_OMIT'):
            (build / (target + '.elf')).write_text(os.environ.get('GATE_TEST_PRODUCT', 'linked'))
            if target.startswith('sunstone-a733-os'):
                out = build / 'os-image' / ('' if target == 'sunstone-a733-os' else target)
                out.mkdir(parents=True, exist_ok=True)
                for path in ('build-id.txt', 'source-revision.o', 'image.map', 'link-check.json'):
                    (out / path).write_text('linked')
if 'apps/board-bundles-power/build-opp.py' in args:
    import hashlib, pathlib, subprocess
    out = pathlib.Path(args[args.index('--evidence') + 1])
    (out / 'build').mkdir(parents=True, exist_ok=True)
    (out / 'build/probe.elf').write_bytes(b'linked')
    if os.environ.get('GATE_TEST_STOP_AFTER_LINK'):
        sys.exit(1)
    (out / 'probe.bin').write_bytes(b'binary')
    record = {'repository_revision_at_build': subprocess.check_output(['git', 'rev-parse', 'HEAD'], text=True).strip(),
              'bundle': 33, 'execution_variant': 'legacy', 'physical_access': False,
              'elf_sha256': hashlib.sha256(b'linked').hexdigest(), 'binary_sha256': hashlib.sha256(b'binary').hexdigest()}
    provider = out / 'provider-inputs/0/input'
    provider.parent.mkdir(parents=True)
    provider.write_bytes(b'input')
    record['provider_compiler_inputs'] = {'input': {'snapshot': 'provider-inputs/0/input',
                                                   'sha256': hashlib.sha256(b'input').hexdigest()}}
    if os.environ.get('GATE_TEST_WRONG_VARIANT'):
        record['execution_variant'] = 'os-cpu-return-dcdc3-800-v1'
    if os.environ.get('GATE_TEST_CORRUPT_PROVIDER'):
        provider.write_bytes(b'wrong')
    record['platform_build'] = {'provider_closure': record['provider_compiler_inputs']}
    (out / 'input-identities.json').write_text(json.dumps(record))
if os.environ.get('GATE_TEST_TOUCH'):
    import pathlib
    pathlib.Path(os.environ['GATE_TEST_TOUCH']).write_text('written during a step\\n')
if os.environ.get('GATE_TEST_EVIDENCE'):
    import pathlib
    # An outer gate may also put the checkout and all input images under /dev/shm.
    for flag, value in zip(args, args[1:]):
        if flag in ('--output', '--out', '--evidence') and value.startswith('/dev/shm/sunstoneos-gate-'):
            out = pathlib.Path(value)
            (out / 'build').mkdir(parents=True, exist_ok=True)
            (out / 'result.json').write_text('{"passed": true}\\n')
            (out / 'build/CMakeCache.txt').write_text('# a build tree\\n')
            (out / 'image.elf').write_bytes(b'\\x7fELF\\x02\\x01' + bytes(10) + b'\\x02' + bytes(47))   # little-endian, e_type 2: linked
    temporary = pathlib.Path(os.environ['TMPDIR'])  # and a temporary file, where the gate says
    (temporary / 'scratch.s').write_text('assembly\\n')
    with open(os.environ['GATE_TEST_CALLS'], 'a') as f:
        f.write(json.dumps(['TMPDIR', str(temporary)]) + '\\n')
if os.environ.get('GATE_TEST_FAIL') in args or any(x in args for x in os.environ.get('GATE_TEST_FAIL_ALL', '').split(',') if x):
    print(os.environ.get('GATE_TEST_OUTPUT', 'host deadline exceeded'))
    sys.exit(1)
if any(x in args for x in os.environ.get('GATE_TEST_INCONCLUSIVE', '').split(',') if x):
    print('INCONCLUSIVE: the wall-clock bound killed the run in 2 attempts')
    sys.exit(75)
'''
        for relative in ('bin/cfg.sh', 'venv/bin/python', 'host/usr/lib/llvm-21/bin/cmake'):
            path = cls.fixture / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(stub)
            path.chmod(0o755)
        source = cls.fixture / 'source'
        source.mkdir()
        (source / 'CMakeLists.txt').write_text('project(gate-test)\n')
        selector = source / 'checks/affected.py'
        selector.parent.mkdir()
        selector.write_text('''from types import SimpleNamespace
import subprocess
from pathlib import Path
import json, os
indexer = SimpleNamespace(PROSE_CHECKS=json.loads(os.environ.get('GATE_TEST_PROSE', '{}')),
                          SERIAL_CHECKS=set(os.environ.get('GATE_TEST_SERIAL', '').split(',')), generate=lambda only=None: {
    'focused.py': {'pure_host': True, 'required_arguments': ['--output']},
    'shared-helpers.py': {'pure_host': True, 'required_arguments': []},
    'pre-push-hook.py': {'pure_host': True, 'required_arguments': ['--output']},
    'image.py': {'pure_host': False, 'library': False, 'required_arguments': ['--image']},
    **json.loads(os.environ.get('GATE_TEST_DECLARED', '{}'))})
def needs(entry):
    return ['--image']
def plan(value=None, changed=None, index=None, *, only=None):
    if value == 'HEAD^..HEAD':
        changed = subprocess.check_output(['git', 'diff', '--name-only', 'HEAD^', 'HEAD'],
                                          cwd=Path(__file__).resolve().parents[1], text=True).splitlines()
    checks = [{'check': 'focused.py', 'status': 'runnable', 'needs': [], 'output': True},
              {'check': 'shared-helpers.py', 'status': 'runnable', 'needs': [], 'output': False}]
    if changed == ['pending']:
        checks.append({'check': 'image.py', 'status': 'pending', 'needs': ['--image'], 'output': False})
    if changed == ['declared']:
        declared = json.loads(os.environ.get('GATE_TEST_DECLARED', '{}'))
        for name in json.loads(os.environ.get('GATE_TEST_SELECTED', 'null')) or declared:
            entry = declared[name]
            checks.append({'check': name, 'status': 'runnable' if entry['pure_host'] else 'pending',
                           'needs': [] if entry['pure_host'] else ['USB access'], 'output': True,
                           'output_option': entry.get('output_option', '--output')})
    if set(changed or []) & {'tools/git-hooks/pre-push', 'checks/harness.py', 'checks/pre-push-hook.py', 'untracked-hook-input.txt'}:
        checks.append({'check': 'pre-push-hook.py', 'status': 'runnable', 'needs': [], 'output': True})
    if only is not None:
        checks = [check for check in checks if check['check'] in only]
    # The range's end resolves to the checked-out commit when it names HEAD, as checks/affected.py resolves it.
    head = value and (subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=Path(__file__).resolve().parents[1], text=True).strip()
                      if value.endswith('..HEAD') else value.rsplit('.', 1)[1])
    return {'baseline': 'sup', 'revisions': ['base', head] if value else None, 'range': value, 'changed': changed, 'checks': checks}
''')
        (selector.parent / 'pre-push-hook.py').write_text('CHECK_INPUTS = ("untracked-hook-input.txt",)\nprint("fake hook fixture")\n')
        hook = source / 'tools/git-hooks/pre-push'
        hook.parent.mkdir(parents=True)
        hook.write_text('# fake hook\n')
        git = ['git', '-c', 'user.name=gate', '-c', 'user.email=gate@example.invalid']
        for command in (['init', '-q', '--template='], ['add', '.'], ['commit', '-q', '-m', 'Gate test']):
            subprocess.run(git + command, cwd=source, check=True, capture_output=True)

    def checkout(self, name):
        return shutil.copytree(self.fixture / 'source', self.sandbox / name)

    def run_gate(self, *args, label='case', source=None):
        return subprocess.run([sys.executable, '-S', str(GATE), str(source or self.source), label, '--cache', str(self.sandbox),
                               '--min-available-gb', '0', '--max-load', '1e9', *args], env=self.env, capture_output=True, text=True)

    def build(self, kind, slot=WORKER_SLOT):
        """A build directory of a slot: CACHE/build/gate-KIND-SLOT."""
        return self.sandbox / 'build' / ('gate-%s-%s' % (kind, slot))

    def enable_example(self):
        self.example = self.checkout('example')
        port = self.example / 'sunstoneos'
        port.mkdir()
        (port / 'CMakeLists.txt').write_text('add_sunstone_application(example)\n')
        (port / 'gate.json').write_text(json.dumps({'name': 'example', 'checks': {'example-smp': ['smp-example-model', [
            '{application}/sunstoneos/tools/check-example-smp.py', '--image', '{build}/smp-example-model.elf',
            '--qemu', '{qemu}', '--evidence', '{evidence}/example-smp']]}}))
        subprocess.run(['git', 'add', '.'], cwd=self.example, check=True, capture_output=True)
        subprocess.run(['git', '-c', 'user.name=gate', '-c', 'user.email=gate@example.invalid',
                        'commit', '-q', '-m', 'Add application'], cwd=self.example, check=True, capture_output=True)
        self.env['SUNSTONE_EXTERNAL_APPLICATIONS'] = str(self.example)
        return self.example / 'sunstoneos/tools/check-example-smp.py'

    def records(self):
        """The recorded calls, with a step's RAM evidence directory (/dev/shm/sunstoneos-gate-LABEL-XXXXXXXX/STEP/) written as
        the gate's evidence directory on disk that it stands for."""
        def disk(value):
            # When this check runs inside a gate, the whole fake cache already lives
            # under the outer gate's scratch. Only translate the inner gate's paths.
            if value.startswith(str(self.sandbox) + os.sep):
                return value
            return re.sub(r'^/dev/shm/sunstoneos-gate-([^/]+)-[A-Za-z0-9_]{8}/[^/]+/',
                          lambda m: str(self.sandbox / 'build' / ('gate-' + m.group(1)) / 'evidence') + '/', value)
        return ([[disk(value) for value in json.loads(line)] for line in self.calls.read_text().splitlines()]
                if self.calls.exists() else [])

    def test_a_check_writes_its_evidence_in_ram_and_the_disk_keeps_its_records(self):
        self.env['GATE_TEST_EVIDENCE'] = '1'
        result = self.run_gate('--check', 'shared-helpers', '--keep-step-output')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        ran = json.loads(self.calls.read_text().splitlines()[0])
        self.assertTrue(ran[-1].startswith('/dev/shm/sunstoneos-gate-case-'), ran)
        self.assertFalse(Path(ran[-1]).exists())                          # the RAM directory is released with the step
        helpers = self.sandbox / 'build/gate-case/evidence/shared-helpers'
        self.assertEqual(sorted(p.name for p in helpers.iterdir()), ['result.json', 'retention.json'])
        retention = json.loads((helpers / 'retention.json').read_text())
        self.assertIn('image.elf', retention['linked_elf'])
        commands = (self.sandbox / 'build/gate-case/commands.txt').read_text()
        self.assertIn(str(helpers), commands)                            # commands.txt names the disk path
        temporary = json.loads(self.calls.read_text().splitlines()[1])[1]
        self.assertTrue(temporary.startswith('/dev/shm/sunstoneos-gate-case-'), temporary)   # the step's TMPDIR is in RAM
        self.assertFalse(Path(temporary).exists())                        # and is removed with the step
        result = self.run_gate('--check', 'shared-helpers', label='compact')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.sandbox / 'build/gate-compact/evidence/shared-helpers').exists())
        self.env['GATE_TEST_FAIL'] = 'checks/shared-helpers.py'
        result = self.run_gate('--check', 'shared-helpers', label='failing')
        self.assertNotEqual(result.returncode, 0)
        failed = self.sandbox / 'build/gate-failing/evidence/shared-helpers'
        self.assertTrue((failed / 'image.elf').is_file() and (failed / 'build/CMakeCache.txt').is_file())

    def test_audit_stops_workers_on_timeout_or_failed_leader(self):
        # The worker inherits a lock and tells the leader when it is ready.
        worker = """import os, fcntl, sys, time
with open(sys.argv[1], 'w') as handle:
    fcntl.flock(handle, fcntl.LOCK_EX)
    read, write = os.pipe()
    if os.fork() == 0:
        os.write(write, b'x')
    else:
        os.read(read, 1)
        if sys.argv[2] == 'failure':
            sys.exit(1)
    time.sleep(20)
"""
        for mode in ('timeout', 'failure'):
            lock = self.sandbox / mode
            command = [sys.executable, '-c', worker, str(lock), mode]
            if mode == 'timeout':
                with self.assertRaises(subprocess.TimeoutExpired):
                    _gate.run_audit(command, 1)
            else:
                self.assertEqual(_gate.run_audit(command, 5), 1)
            with lock.open() as handle:
                deadline = time.monotonic() + 2
                while True:
                    try:
                        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        break
                    except BlockingIOError:
                        if time.monotonic() > deadline:
                            self.fail('worker survived the audit ' + mode)
                        time.sleep(0.01)

    def test_a_gate_reclaims_the_ram_directory_of_a_killed_gate(self):
        dead = Path(tempfile.mkdtemp(prefix='sunstoneos-gate-killed-', dir='/dev/shm'))
        living = Path(tempfile.mkdtemp(prefix='sunstoneos-gate-living-', dir='/dev/shm'))
        (dead / 'step').mkdir()
        handle = os.open(living, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(handle, fcntl.LOCK_EX)                            # as a running gate holds its own
            result = self.run_gate('--check', 'shared-helpers')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse(dead.exists())
            self.assertTrue(living.is_dir())
        finally:
            os.close(handle)
            shutil.rmtree(living, ignore_errors=True)
            shutil.rmtree(dead, ignore_errors=True)

    def test_no_default_suite(self):
        result = self.run_gate('--reason', 'No selection')
        self.assertEqual(result.returncode, 2)
        self.assertIn('select --target', result.stderr)
        self.assertEqual(self.records(), [])
        self.assertFalse((self.sandbox / 'build/gate-case').exists())

    def test_reason_is_optional_metadata(self):
        result = self.run_gate('--check', 'shared-helpers')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.records(), [['python', 'checks/shared-helpers.py', '--output',
                                         str(self.sandbox / 'build/gate-case/evidence/shared-helpers')]])

    def test_source_check_needs_no_build_and_deduplicates(self):
        result = self.run_gate('--reason', 'PMIC source ownership', '--check', 'pmic-tree', '--check', 'pmic-tree')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.records(), [['python', 'checks/pmic-tree.py']])

    def test_selected_builds_only(self):
        result = self.run_gate('--reason', 'Changed kernel', '--target', 'kernel-check', '--check', 'kernel')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        self.assertEqual([c[0] for c in calls], ['cfg.sh', 'cmake', 'python'])
        self.assertEqual(calls[0][-1], '-DSUNSTONE_EXTERNAL_APPLICATIONS=')
        self.assertIn('-DPython3_EXECUTABLE=' + str(self.sandbox / 'venv/bin/python'), calls[0])
        self.assertEqual(calls[1][calls[1].index('--target') + 1:], ['kernel-check', '-j', JOBS])
        self.assertEqual(calls[2][1], 'tools/check-kernel.py')

    def test_application_check_uses_its_own_build(self):
        checker = self.enable_example()
        result = self.run_gate('--reason', 'Application scheduling', '--check', 'kernel', '--check', 'example-smp')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        self.assertEqual([c[0] for c in calls], ['cfg.sh', 'cmake', 'cfg.sh', 'cmake', 'python', 'python'])
        core, example = self.build('central'), self.build('example')
        python_option = '-DPython3_EXECUTABLE=' + str(self.sandbox / 'venv/bin/python')
        self.assertEqual(calls[0][1:], [str(self.tree), str(core), '-DSUNSTONE_APPLICATION=', python_option,
                                      '-DSUNSTONE_EXTERNAL_APPLICATIONS='])
        self.assertEqual(calls[1][calls[1].index('--target') + 1:], ['kernel-check', '-j', JOBS])
        self.assertEqual(calls[2][1:], [str(self.tree), str(example), python_option,
                                      '-DSUNSTONE_EXTERNAL_APPLICATIONS=' + str(self.example),
                                      '-DSUNSTONE_A733_OS=ON', '-DSUNSTONE_APPLICATION=example'])
        self.assertEqual(calls[3][calls[3].index('--target') + 1:],
                         ['sunstone-a733-os', 'smp-example-model', '-j', JOBS])
        self.assertEqual(calls[4][1], 'tools/check-kernel.py')
        self.assertEqual(calls[5][calls[5].index('--image') + 1], str(example / 'smp-example-model.elf'))
        self.assertEqual(calls[5][1], str(checker))

    def test_multiple_external_applications_keep_separate_builds(self):
        self.enable_example()
        second = self.checkout('second')
        port = second / 'sunstoneos'
        port.mkdir()
        record = json.loads((self.example / 'sunstoneos/gate.json').read_text())
        record = json.loads(json.dumps(record).replace('example', 'second'))
        (port / 'gate.json').write_text(json.dumps(record))
        subprocess.run(['git', 'add', '.'], cwd=second, check=True, capture_output=True)
        subprocess.run(['git', '-c', 'user.name=gate', '-c', 'user.email=gate@example.invalid',
                        'commit', '-q', '-m', 'Add second application'], cwd=second, check=True, capture_output=True)
        self.env['SUNSTONE_EXTERNAL_APPLICATIONS'] = str(second)
        result = self.run_gate('--reason', 'Separate external applications', '--application', str(self.example),
                               '--check', 'example-smp', '--check', 'second-smp')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        configurations = [call for call in calls if call[0] == 'cfg.sh']
        self.assertEqual(len(configurations), 2)
        self.assertNotEqual(configurations[0][2], configurations[1][2])
        for call, name, checkout in zip(configurations, ('example', 'second'), (self.example, second)):
            self.assertIn('-DSUNSTONE_APPLICATION=' + name, call)
            self.assertIn('-DSUNSTONE_EXTERNAL_APPLICATIONS=' + str(checkout), call)
        scripts = [call[1] for call in calls if call[0] == 'python']
        self.assertEqual(scripts, [str(self.example / 'sunstoneos/tools/check-example-smp.py'),
                                  str(second / 'sunstoneos/tools/check-second-smp.py')])

    def test_malformed_application_is_refused_before_any_step(self):
        self.enable_example()
        (self.example / 'sunstoneos/gate.json').write_text('{"name": "../outside"}')
        result = self.run_gate('--reason', 'External manifest admission', '--check', 'kernel')
        self.assertEqual(result.returncode, 2)
        self.assertIn('application names', result.stderr)
        self.assertEqual(self.records(), [])

    def test_application_check_requires_external_checkout(self):
        result = self.run_gate('--reason', 'Application scheduling', '--check', 'example-smp')
        self.assertEqual(result.returncode, 2)
        self.assertIn('external checks require', result.stderr)
        self.assertEqual(self.records(), [])

    def test_os_variant_build_precedes_external_application(self):
        self.enable_example()
        result = self.run_gate('--reason', 'OS and optional application composition',
                               '--variant', 'sup', '--check', 'example-smp')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        configured = [call for call in calls if call[0] == 'cfg.sh']
        self.assertEqual(len(configured), 2)
        self.assertIn('-DSUNSTONE_EXTERNAL_APPLICATIONS=', configured[0])
        self.assertIn('-DSUNSTONE_APPLICATION=', configured[0])
        self.assertIn('-DSUNSTONE_APPLICATION=example', configured[1])

    def test_selected_variant_only(self):
        result = self.run_gate('--reason', 'Supervised image wiring', '--variant', 'sup')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        self.assertEqual(len(calls), 2)
        self.assertIn('-DSUNSTONE_IRQ_FP_UNSAVED=ON', calls[0])
        self.assertIn('-DSUNSTONE_EXTERNAL_APPLICATIONS=', calls[0])
        self.assertIn('-DSUNSTONE_APPLICATION=', calls[0])
        self.assertEqual(calls[0][2], str(self.build('os-sup')))

    def test_incremental_image_still_checks_targets(self):
        (self.source / 'tools/generator.py').write_text('initial')
        self.commit_source('checks/model.c')
        result = self.run_gate('--variant', 'sup')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for label, path, commands in [('fixture', 'checks/pre-push-hook.py', ['cmake']),
                                      ('model', 'checks/model.c', ['cmake']),
                                      ('guidance', 'AGENTS.md', ['cmake']),
                                      ('generator', 'tools/generator.py', ['cfg.sh', 'cmake'])]:
            self.calls.unlink()
            self.commit_source(path, 'new input')
            result = self.run_gate('--variant', 'sup', label=label)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual([call[0] for call in self.records()], commands)
        (self.build('os-sup') / 'compile_commands.json').unlink()
        result = self.run_gate('--variant', 'sup', label='lost-commands')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.records()[-2][0], 'cfg.sh')
        self.assertNotIn('--fresh', self.records()[-2])
        (self.build('os-sup') / 'os-image/source-revision.o').unlink()
        result = self.run_gate('--variant', 'sup', label='lost-stamp')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('--fresh', self.records()[-2])

    def test_failed_rebuild_invalidates_the_previous_tree(self):
        original = self.head(self.source)
        directory = self.build('os-sup')
        product = directory / 'sunstone-a733-os.elf'
        marker = directory / '.gate-tree-key'
        result = self.run_gate('--variant', 'sup')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(marker.is_file())
        self.commit_source('changed.c')
        self.env.update(GATE_TEST_PRODUCT='partial', GATE_TEST_FAIL='sunstone-a733-os')
        result = self.run_gate('--variant', 'sup', label='interrupted')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual(product.read_text(), 'partial')
        self.assertFalse(marker.exists())
        del self.env['GATE_TEST_PRODUCT'], self.env['GATE_TEST_FAIL']
        subprocess.run(['git', 'checkout', '-q', '--detach', original], cwd=self.source, check=True)
        result = self.run_gate('--variant', 'sup', label='original')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(product.read_text(), 'linked')

    def test_external_catalogue_reverified_even_at_same_revision(self):
        self.env['GATE_TEST_DECLARED'] = json.dumps({'fixture.py': {
            'pure_host': True, 'gate': {'runs': [['--image', '{elf:ret-npu-load}']]}}})
        self.full_catalogue()
        for label in ('initial', 'repeat'):
            result = self.run_gate('--changed', 'declared', label=label)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        flag = '-DSUNSTONE_CPU_NPU_ARTIFACTS=' + str(self.sandbox / 'inputs/npu-board/session-artifacts.json')
        self.assertEqual(sum(flag in call for call in self.records() if call[0] == 'cfg.sh'), 2)

    def test_cache_requires_every_model(self):
        self.env['GATE_TEST_DECLARED'] = json.dumps({'models.py': {
            'pure_host': True, 'gate': {'runs': [['--build', '{build:scheduler-control-models}']]}}})
        directory = self.build('img-scheduler-control-models')
        marker = directory / '.gate-tree-key'
        secondary = directory / 'scheduler-lend-qemu.elf'
        result = self.run_gate('--changed', 'declared')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        configure = next(call for call in self.records() if call[0] == 'cfg.sh' and str(directory) in call)
        self.assertIn('-DSUNSTONE_A733_OS=OFF', configure)
        secondary.unlink()
        self.assertTrue(marker.is_file())
        self.env['GATE_TEST_OMIT'] = secondary.stem
        result = self.run_gate('--changed', 'declared', label='missing')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('FAIL img-scheduler-control-models-build', result.stdout)
        self.assertFalse(marker.exists())
        del self.env['GATE_TEST_OMIT']
        result = self.run_gate('--changed', 'declared', label='rebuilt')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(secondary.is_file() and marker.is_file())

    def test_affected_runs_one_baseline_and_deduplicates_core_checks(self):
        result = self.run_gate('--affected', 'HEAD~1..HEAD', '--check', 'shared-helpers', '--fail-fast')   # the fixed order of the steps
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        self.assertEqual(sum(call[0] == 'cfg.sh' for call in calls), 1)
        self.assertIn('-DSUNSTONE_A733_OS=ON', calls[0])
        runs = [call for call in calls if call[0] == 'python']
        self.assertEqual([call[1] for call in runs], ['checks/shared-helpers.py', 'checks/focused.py'])
        self.assertIn('--output', runs[1])
        self.assertTrue((self.sandbox / 'build/gate-case/affected.json').is_file())
        record = json.loads((self.sandbox / 'build/gate-case/gate-record.json').read_text())    # tools/land.py reuses this pass
        self.assertEqual(record['scope'], 'affected')
        self.assertEqual(record['base'], 'base')
        self.assertEqual(record['tree'], subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=self.source, text=True).strip())
        self.assertEqual(sorted(record['checks']), ['focused.py', 'shared-helpers.py'])

    def test_landing_gate_records_its_tree_with_the_given_base(self):
        # A --changed pass records its tree only when the caller names the base (tools/land.py passes the merged main commit).
        base = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=self.source, text=True).strip()
        result = self.run_gate('--changed', 'focused.py', label='plain')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.sandbox / 'build/gate-plain/gate-record.json').exists())
        result = self.run_gate('--changed', 'focused.py', '--record-base', 'HEAD', label='landing')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = json.loads((self.sandbox / 'build/gate-landing/gate-record.json').read_text())
        self.assertEqual(record['base'], base)
        self.assertEqual(record['tree'], subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=self.source, text=True).strip())
        self.assertEqual(sorted(record['checks']), ['focused.py', 'shared-helpers.py'])
        for args in (('--affected', 'HEAD~1..HEAD', '--record-base', 'HEAD'), ('--changed', 'focused.py', '--record-base', 'nonesuch')):
            result = self.run_gate(*args, label='refused')
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn('--record-base', result.stderr)

    def test_records_are_indexed_in_the_cache_and_need_the_range_to_end_at_head(self):
        # A record under any --build-root has a small index entry in CACHE/gate-records (tools/land.py reads it).
        builds = self.sandbox / 'worker-builds'
        result = self.run_gate('--affected', 'base..HEAD', '--build-root', str(builds), label='rooted')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = json.loads((builds / 'gate-rooted/gate-record.json').read_text())
        copies = list((self.sandbox / 'gate-records').glob('gate-rooted-*.json'))
        self.assertEqual(len(copies), 1, copies)
        self.assertIn('focused.py', record['checks'])
        self.assertEqual(json.loads(copies[0].read_text()), {'tree': record['tree'], 'base': record['base'],
                                                          'output': str(builds / 'gate-rooted')})
        # A range that ends at another commit says nothing about the checked-out tree.
        result = self.run_gate('--affected', 'base..other', label='elsewhere')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.sandbox / 'build/gate-elsewhere/gate-record.json').exists())

    def test_only_narrows_a_changed_selection_and_still_records(self):
        # tools/land.py runs the checks whose inputs differ from every recorded tree; none builds the OS baseline alone.
        for only, expected in ((['shared-helpers.py'], ['checks/shared-helpers.py']), ([], [])):
            self.calls.unlink(missing_ok=True)
            label = 'only-%d' % len(only)
            result = self.run_gate('--changed', 'focused.py', '--record-base', 'HEAD', '--only', *only, label=label)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            calls = self.records()
            self.assertEqual([call[1] for call in calls if call[0] == 'python'], expected)
            if only:
                self.assertTrue(any(call[0] == 'cfg.sh' and '-DSUNSTONE_A733_OS=ON' in call for call in calls), calls)
            else:
                self.assertIn('CACHED os-sup:', result.stdout)
            record = json.loads((self.sandbox / 'build' / ('gate-' + label) / 'gate-record.json').read_text())
            self.assertEqual(record['scope'], 'selected')
            self.assertEqual(sorted(record['checks']), only)
        # A check that this tree removed has nothing to run (tools/land.py also selects through the recorded trees' inputs).
        self.calls.unlink(missing_ok=True)
        result = self.run_gate('--changed', 'focused.py', '--record-base', 'HEAD', '--only', 'shared-helpers.py', 'removed.py', label='only-removed')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('not in this tree, nothing to run: removed.py', result.stdout)
        self.assertEqual([call[1] for call in self.records() if call[0] == 'python'], ['checks/shared-helpers.py'])
        self.declared_modes()
        self.calls.unlink()
        result = self.run_gate('--changed', 'declared', '--only', 'host-mode.py', 'removed.py', label='mode')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        run, = [call for call in self.records() if call[0] == 'python']
        self.assertEqual((run[1], run[-2:]), ('checks/host-mode.py', ['--mode', 'extended']))
        result = self.run_gate('--affected', 'base..HEAD', '--only', 'focused.py', label='refused')
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn('--only', result.stderr)

    def test_parallel_checks_start_longest_first_by_earlier_timings(self):
        # The selection lists focused.py before shared-helpers.py. One worker shows the start order: the longest recorded step first.
        for durations, expected in (({'indexed-focused': 1.0, 'indexed-shared-helpers': 9.0}, ['checks/shared-helpers.py', 'checks/focused.py']),
                                    ({'indexed-focused': 9.0, 'indexed-shared-helpers': 1.0}, ['checks/focused.py', 'checks/shared-helpers.py']),
                                    ({'indexed-shared-helpers': 9.0}, ['checks/focused.py', 'checks/shared-helpers.py'])):   # unrecorded first
            earlier = self.sandbox / 'build/gate-earlier/timing.txt'
            earlier.parent.mkdir(parents=True, exist_ok=True)
            earlier.write_text(''.join('%8.1f %s\n' % (seconds, name) for name, seconds in durations.items()))
            self.calls.unlink(missing_ok=True)
            result = self.run_gate('--affected', 'HEAD~1..HEAD', '--jobs', '1', label='order-%d' % len(self.records()))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            runs = [call[1] for call in self.records() if call[0] == 'python']
            self.assertEqual(runs, expected, durations)
            for gate in (self.sandbox / 'build').glob('gate-order-*'):
                for timing in gate.rglob('timing.txt'):
                    timing.write_text('')     # include repeated labels so no earlier case decides the next one

    def test_pending_affected_checks_are_reported_and_incomplete(self):
        result = self.run_gate('--changed', 'pending')
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn('PENDING checks/image.py: --image', result.stdout)
        self.assertIn('INCOMPLETE affected coverage', result.stdout)
        self.assertFalse(any('checks/image.py' in call for call in self.records()))

    def declared_modes(self):
        # Use the actual declaration that exposed the missing image mode.
        tree = ast.parse((ROOT / 'checks/returning-watchdog.py').read_text())
        runs = next(ast.literal_eval(node.value) for node in tree.body if isinstance(node, ast.Assign) and
                    any(isinstance(t, ast.Name) and t.id == 'GATE_RUNS' for t in node.targets))
        self.assertEqual(runs, [['--out', '{output}', '--image', '{elf:ret-gpu}']])
        declared = {
            'returning-watchdog.py': {'pure_host': True, 'output_option': '--out', 'required_arguments': ['--out'],
                                      'gate': {'runs': runs}},
            'host-mode.py': {'pure_host': True, 'required_arguments': ['--output'],
                             'gate': {'runs': [['--output', '{output}', '--mode', 'extended']]}},
            'board-mode.py': {'pure_host': False, 'library': False, 'usb': True, 'required_arguments': [],
                              'gate': {'board': 'requires a connected board'}},
        }
        self.env['GATE_TEST_DECLARED'] = json.dumps(declared)
        return declared

    def test_pure_host_declaration_selects_image_build_and_nonimage_arguments(self):
        self.declared_modes()
        result = self.run_gate('--changed', 'declared')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        run = next(call for call in calls if 'checks/returning-watchdog.py' in call)
        self.assertIn('--image', run)
        self.assertTrue(run[run.index('--image') + 1].endswith('sunstone-a733-os-gpu-lifecycle.elf'))
        build = next(call for call in calls if '--target' in call and 'sunstone-a733-os-gpu-lifecycle' in call)
        self.assertLess(calls.index(build), calls.index(run))
        self.assertEqual(sum('checks/returning-watchdog.py' in call for call in calls), 1)
        host = next(call for call in calls if 'checks/host-mode.py' in call)
        self.assertEqual(host[-2:], ['--mode', 'extended'])
        self.assertEqual(sum('checks/focused.py' in call for call in calls), 1)
        self.assertEqual(sum('checks/shared-helpers.py' in call for call in calls), 1)
        self.assertFalse(any('checks/board-mode.py' in call for call in calls))
        self.assertIn('BOARD checks/board-mode.py', result.stdout)

    def test_bundle_requires_successful_build_and_intact_outputs(self):
        self.env['GATE_TEST_DECLARED'] = json.dumps({'rails.py': {'pure_host': True, 'required_arguments': ['--out'],
            'gate': {'runs': [['{bundle:opp33}', '--out', '{output}']]}}})
        self.env['GATE_TEST_STOP_AFTER_LINK'] = '1'
        failed = self.run_gate('--changed', 'declared', label='interrupted')
        self.assertNotEqual(failed.returncode, 0, failed.stdout)
        def kept(label):
            root = self.sandbox / ('build/gate-' + label) / 'evidence/kept-builds'
            bundle, = root.glob('gate-bundle-opp33-*/out-*')
            return bundle

        partial = kept('interrupted')
        self.assertTrue((partial / 'build/probe.elf').is_file())
        self.assertFalse((partial / 'probe.bin').exists())
        self.assertFalse(any('checks/rails.py' in c for c in self.records()))
        del self.env['GATE_TEST_STOP_AFTER_LINK']
        for failure in ('GATE_TEST_WRONG_VARIANT', 'GATE_TEST_CORRUPT_PROVIDER'):
            self.env[failure] = '1'
            result = self.run_gate('--changed', 'declared', label=failure)
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn('FAIL bundle-opp33-build', result.stdout)
            self.assertNotIn('PASS bundle-opp33-build', result.stdout)
            self.assertTrue((kept(failure) / 'input-identities.json').is_file())
            del self.env[failure]
        self.env['GATE_TEST_FAIL'] = 'checks/rails.py'
        consumer = self.run_gate('--changed', 'declared', label='consumer')
        self.assertIn('FAIL image-rails', consumer.stdout)
        del self.env['GATE_TEST_FAIL']
        recovered = self.run_gate('--changed', 'declared', label='recovered')
        self.assertEqual(recovered.returncode, 0, recovered.stdout + recovered.stderr)
        self.assertFalse(self.build('bundle-opp33').exists())
        self.assertTrue((self.sandbox / 'build/gate-recovered/bundle-opp33-build.json').is_file())
        calls = [json.loads(line) for line in self.calls.read_text().splitlines()]
        paths = [Path(c[c.index('--evidence') + 1]) for c in calls if 'apps/board-bundles-power/build-opp.py' in c]
        self.assertEqual(len(paths), 5)
        self.assertEqual(len(paths), len(set(paths)))
        self.assertTrue(all(not path.exists() for path in paths))
        self.assertEqual((kept('consumer') / 'probe.bin').read_bytes(), b'binary')
        self.assertEqual((kept('consumer') / 'build/probe.elf').read_bytes(), b'linked')
        self.assertFalse((partial / 'probe.bin').exists())

    def test_failed_landing_keeps_only_complete_host_passes(self):
        declared = self.declared_modes()
        declared['mixed.py'] = {'pure_host': True, 'gate': {'runs': [['first'], ['second']]}}
        declared['owner-static-memory.py'] = {'pure_host': True, 'gate': {'runs': [['{build:sup}'], ['host']]}}
        self.env.update(GATE_TEST_DECLARED=json.dumps(declared), GATE_TEST_FAIL='second', GATE_TEST_EVIDENCE='1')
        result = self.run_gate('--changed', 'declared', '--record-base', 'HEAD', '--priority', 'landing', '--keep-going')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        output = self.sandbox / 'build/gate-case'
        self.assertEqual(result.stdout.count('PASS image-owner-static-memory-0'), 1)
        self.assertLess(result.stdout.index('PASS image-owner-static-memory-0'),
                        result.stdout.index('PASS image-owner-static-memory-1'))
        self.assertIn('FAIL image-mixed-1', result.stderr)
        self.assertIn(str(output / 'image-mixed-1.log'), result.stderr)
        self.assertFalse((output / 'gate-record.json').exists())
        self.assertTrue((output / 'image-host-mode.log').is_file())
        self.assertFalse((output / 'evidence/images/host-mode').exists())
        self.assertEqual(json.loads((output / 'host-passes.json').read_text())['checks'],
                         ['focused.py', 'host-mode.py', 'shared-helpers.py'])

    def test_declared_image_failure_blocks_its_pure_host_check(self):
        self.declared_modes()
        self.env['GATE_TEST_FAIL'] = 'sunstone-a733-os-gpu-lifecycle'
        result = self.run_gate('--changed', 'declared', '--keep-going')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertFalse(any('checks/returning-watchdog.py' in call for call in self.records()))
        self.assertIn('SKIP image-returning-watchdog', result.stdout)
        self.assertTrue(any('checks/host-mode.py' in call for call in self.records()))

    def test_full_gate_only_selects_declared_images_for_affected_checks(self):
        declared = self.declared_modes()
        declared['unrelated-native.py'] = {'pure_host': True, 'required_arguments': ['--output'],
                                           'gate': {'runs': [['--output', '{output}', '--image', '{elf:ret-npu-load}']]}}
        self.env['GATE_TEST_DECLARED'] = json.dumps(declared)
        self.env['GATE_TEST_SELECTED'] = json.dumps(['returning-watchdog.py'])
        result = self.run_gate('--full', '--changed', 'declared')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        watchdog = next(call for call in calls if 'checks/returning-watchdog.py' in call)
        self.assertIn('--image', watchdog)
        other = next(call for call in calls if 'checks/unrelated-native.py' in call)
        self.assertNotIn('--image', other)
        self.assertFalse(any('-DSUNSTONE_APPLICATION=npu-load' in call for call in calls))
        self.assertEqual(sum('checks/returning-watchdog.py' in call for call in calls), 1)

    def test_empty_declaration_is_refused_before_default_is_removed(self):
        self.env['GATE_TEST_DECLARED'] = json.dumps({'empty.py': {'pure_host': True, 'gate': {'runs': []}}})
        result = self.run_gate('--changed', 'declared')
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn('empty.py declares no gate runs', result.stderr)
        self.assertEqual(self.records(), [])

    def commit_source(self, name, text='changed\n'):
        path = self.source / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        subprocess.run(['git', 'add', '.'], cwd=self.source, check=True, capture_output=True)
        subprocess.run(['git', '-c', 'user.name=gate', '-c', 'user.email=gate@example.invalid',
                        'commit', '-qm', 'Change ' + name], cwd=self.source, check=True, capture_output=True)

    def test_full_hook_fixture_uses_explicit_changed_inputs(self):
        self.full_catalogue()
        for number, (changed, expected) in enumerate((('drivers/ordinary.c', False),
                                                     ('tools/git-hooks/pre-push', True),
                                                     ('checks/harness.py', True),
                                                     ('checks/pre-push-hook.py', True))):
            with self.subTest(changed=changed):
                before = len(self.records())
                result = self.run_gate('--full', '--changed', changed, label='scope-' + str(number))
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                runs = [call for call in self.records()[before:] if call[0] == 'python']
                self.assertEqual(sum('checks/pre-push-hook.py' in call for call in runs), int(expected))
                self.assertEqual(sum('checks/focused.py' in call for call in runs), 1)
                self.assertEqual(sum('checks/shared-helpers.py' in call for call in runs), 1)
                self.assertEqual(len(runs), 8 + int(expected))

    def test_full_hook_fixture_default_scope_and_explicit_range(self):
        self.full_catalogue()
        # Without a scope of its own a full run takes every tracked file, whatever the latest commit changed.
        for label, changed, expected, explicit in (('root', None, True, False),
                                                  ('driver', 'drivers/ordinary.c', True, False),
                                                  ('driver-range', 'drivers/other.c', False, True),
                                                  ('harness', 'checks/harness.py', True, True)):
            with self.subTest(case=label):
                if changed:
                    self.commit_source(changed)
                before = len(self.records())
                selection = ['--full', *(['--affected', 'HEAD^..HEAD'] if explicit else [])]
                result = self.run_gate(*selection, label=label)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                runs = [call for call in self.records()[before:] if call[0] == 'python']
                self.assertEqual(sum('checks/pre-push-hook.py' in call for call in runs), int(expected))
                self.assertEqual(len(runs), 8 + int(expected))
                scope = json.loads((self.sandbox / 'build' / ('gate-' + label) / 'hook-scope.json').read_text())
                self.assertEqual(scope['selected'], expected)
                if not explicit:
                    self.assertEqual(scope['basis'], 'all tracked files')
                else:
                    self.assertEqual(scope['plan']['range'], 'HEAD^..HEAD')

    def test_external_name_collision_keeps_the_indexed_os_check(self):
        checker = self.enable_example()
        record = self.example / 'sunstoneos/gate.json'
        app = json.loads(record.read_text())
        app['checks']['focused'] = app['checks'].pop('example-smp')
        app['checks']['focused'][1][-1] = '{evidence}/focused'
        record.write_text(json.dumps(app))
        self.full_catalogue()
        for label, selection in (('affected', ['--affected', 'HEAD~1..HEAD', '--check', 'focused']),
                                 ('full', ['--full'])):
            with self.subTest(selection=label):
                before = len(self.records())
                result = self.run_gate(*selection, label=label)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                runs = [call for call in self.records()[before:] if call[0] == 'python']
                self.assertEqual(sum('checks/focused.py' in call for call in runs), 1)
                self.assertEqual(sum(str(checker) in call for call in runs), 1)
                output = self.sandbox / 'build' / ('gate-' + label)
                self.assertTrue((output / 'check-focused.log').is_file())
                self.assertTrue((output / 'indexed-focused.log').is_file())
                indexed = next(call for call in runs if 'checks/focused.py' in call)
                external = next(call for call in runs if str(checker) in call)
                self.assertEqual(indexed[-1], str(output / 'evidence/indexed/focused'))
                self.assertEqual(external[-1], str(output / 'evidence/focused'))

    def worktree(self, name):
        """A second worktree of the source's repository, as a worker's worktrees are."""
        path = self.sandbox / name
        subprocess.run(['git', 'worktree', 'add', '-q', '--detach', str(path)], cwd=self.source, check=True, capture_output=True)
        return path

    def head(self, checkout):
        return subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=checkout, text=True).strip()

    def test_build_directories_follow_the_slot_not_the_checkout(self):
        # Two worktrees gate adjacent commits one after the other: both builds run in the slot's checkout and build directory, so
        # the second rebuilds only what changed. A landing gate takes slot 0, the full suite its own checkout.
        other = self.worktree('other')
        (other / 'drivers').mkdir()
        (other / 'drivers/next.c').write_text('int next;\n')
        subprocess.run(['git', 'add', '.'], cwd=other, check=True, capture_output=True)
        subprocess.run(['git', '-c', 'user.name=gate', '-c', 'user.email=gate@example.invalid', 'commit', '-qm', 'Next'],
                       cwd=other, check=True, capture_output=True)
        for source, label in ((self.source, 'first'), (other, 'second')):
            result = self.run_gate('--reason', 'Kernel build', '--target', 'kernel-check', label=label, source=source)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(self.head(self.tree), self.head(source))
            summary = (self.sandbox / 'build' / ('gate-' + label) / 'summary.txt').read_text()
            self.assertIn('source: %s\ncheckout: %s\n' % (source, self.tree), summary)
            self.assertIn('revision: ' + self.head(source), summary)
        configured = [c[1:3] for c in self.records() if c[0] == 'cfg.sh']
        self.assertEqual(configured, [[str(self.tree), str(self.build('central'))]] * 2)
        self.assertEqual(subprocess.check_output(['git', 'status', '--porcelain'], cwd=self.tree), b'')
        self.full_catalogue()
        for priority, slot in (('landing', 'slot0'), ('full', 'full')):
            self.calls.unlink()
            selection = ['--full'] if priority == 'full' else ['--target', 'kernel-check', '--priority', priority]
            result = self.run_gate('--reason', 'Own slot', *selection, label=priority, source=other)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual([c[1:3] for c in self.records() if c[0] == 'cfg.sh'][0],
                             [str(self.sandbox / 'gate-trees' / slot), str(self.build('central', slot))])

    def test_local_changes_are_refused_before_a_slot_is_taken(self):
        # A gate builds a commit: a modified tracked file or an untracked file is refused, and the gate queues for no slot.
        for name, content in (('CMakeLists.txt', 'project(changed)\n'), ('new.c', '')):
            path = self.source / name
            original = path.read_text() if path.exists() else None
            path.write_text(content)
            result = self.run_gate('--reason', 'Dashboard edit', '--check', 'shared-helpers', label='dirty')
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn('uncommitted or untracked changes', result.stderr)
            self.assertIn(name, result.stderr)
            if original is None:
                path.rename(self.sandbox / name)        # out of the checkout, as the trash would hold it
            else:
                path.write_text(original)
        self.assertEqual(self.records(), [])
        self.assertFalse((self.sandbox / 'gate-queue').exists())
        self.assertFalse((self.sandbox / 'gate-trees').exists())

    def test_a_slot_checkout_with_local_changes_is_refused_and_kept(self):
        self.assertEqual(self.run_gate('--reason', 'First', '--check', 'shared-helpers', label='first').returncode, 0)
        (self.tree / 'left-by-a-step.c').write_text('int left;\n')
        result = self.run_gate('--reason', 'Second', '--check', 'shared-helpers', label='second')
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn('REFUSED: the slot checkout %s has local changes' % self.tree, result.stderr)
        self.assertIn('?? left-by-a-step.c', result.stderr)
        self.assertTrue((self.tree / 'left-by-a-step.c').is_file())
        self.assertEqual(len(self.records()), 1)

    def test_a_slot_checkout_moved_to_the_trash_is_added_again(self):
        self.assertEqual(self.run_gate('--reason', 'First', '--check', 'shared-helpers', label='first').returncode, 0)
        self.tree.rename(self.sandbox / 'trashed-tree')      # still registered with Git
        result = self.run_gate('--reason', 'Second', '--check', 'shared-helpers', label='second')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.head(self.tree), self.head(self.source))

    def test_a_step_that_writes_into_the_slot_checkout_fails_the_gate(self):
        # The fake build writes an untracked file into the checkout it builds.
        self.env['GATE_TEST_TOUCH'] = str(self.tree / 'generated.c')
        result = self.run_gate('--reason', 'Kernel build', '--target', 'kernel-check')
        self.assertEqual([c[0] for c in self.records()], ['cfg.sh', 'cmake'])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('FAIL the slot checkout %s changed or could not be read during the selected steps' % self.tree, summary)
        self.assertNotIn('PASS selected integration checks', summary)

    def test_the_source_may_change_once_the_gate_has_read_its_head(self):
        # The gate builds the commit it read; the worker's checkout is not the one it builds.
        self.env['GATE_TEST_TOUCH'] = str(self.source / 'next-edit.c')
        result = self.run_gate('--reason', 'Kernel build', '--target', 'kernel-check')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((self.source / 'next-edit.c').is_file())

    def test_clean_source_records_its_state(self):
        self.assertEqual(self.run_gate('--reason', 'Dashboard edit', '--check', 'shared-helpers').returncode, 0)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('revision: ' + self.head(self.source), summary)
        self.assertIn('status: clean', summary)

    def test_failure_is_not_retried_and_later_checks_do_not_run(self):
        checker = str(self.enable_example())
        self.env['GATE_TEST_FAIL'] = checker
        result = self.run_gate('--reason', 'Application scheduling', '--check', 'example-smp', '--check', 'shared-helpers', '--fail-fast')
        self.assertEqual(result.returncode, 1)
        runs = [c for c in self.records() if c[0] == 'python']
        self.assertEqual(len(runs), 1)
        self.assertEqual(runs[0][1], checker)
        self.assertIn('host deadline exceeded', (self.sandbox / 'build/gate-case/check-example-smp.log').read_text())

    def test_configure_failure_prevents_checks(self):
        self.env['GATE_TEST_FAIL'] = str(self.tree)
        self.assertEqual(self.run_gate('--reason', 'Kernel build', '--check', 'kernel').returncode, 1)
        self.assertEqual([c[0] for c in self.records()], ['cfg.sh'])

    def test_reused_label_preserves_evidence(self):
        args = ('--reason', 'Dashboard edit', '--check', 'shared-helpers')
        self.assertEqual(self.run_gate(*args).returncode, 0)
        before = (self.sandbox / 'build/gate-case/summary.txt').read_bytes()
        self.assertEqual(self.run_gate(*args).returncode, 0)
        self.assertEqual(len(self.records()), 2)
        children = list((self.sandbox / 'build/gate-case').glob('*/summary.txt'))
        self.assertEqual(len(children), 1)
        self.assertIn('PASS selected integration checks', children[0].read_text())
        self.assertEqual((self.sandbox / 'build/gate-case/summary.txt').read_bytes(), before)

    def test_explicit_full_suite_and_declared_trials(self):
        self.enable_example()
        self.full_catalogue()
        result = self.run_gate('--reason', 'Shared toolchain changed', '--full', '--trials', '2')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        central = next(c for c in calls if c[0] == 'cmake' and 'kernel-check' in c)
        self.assertIn('other-image', central)
        self.assertNotIn('clean', central)
        self.assertNotIn('ignored.o', central)
        self.assertEqual(sum(c[0] == 'cfg.sh' for c in calls), 2 + OS_VARIANTS)  # core, example and every OS variant
        application = next(c for c in calls if c[0] == 'cmake' and 'smp-example-model' in c)
        # The fake lists the same targets in both builds; example builds only its own.
        self.assertEqual(application[application.index('--target') + 1:],
                         ['sunstone-a733-os', 'smp-example-model', '-j', '12'])
        runs = [c for c in calls if c[0] == 'python']
        self.assertEqual(len(runs), 10)
        self.assertEqual(sum('checks/focused.py' in call for call in runs), 1)
        self.assertEqual(sum('checks/shared-helpers.py' in call for call in runs), 1)
        soak = next(c for c in runs if 'tools/check-smp.py' in c)
        self.assertEqual(soak[soak.index('--trials') + 1], '2')

    def test_full_without_example_builds_only_os(self):
        self.full_catalogue()
        result = self.run_gate('--reason', 'Independent OS milestone', '--full')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.records()
        self.assertFalse(any('smp-example-model' in call for call in calls))
        self.assertEqual(sum(c[0] == 'cfg.sh' for c in calls), 1 + OS_VARIANTS)  # core and every OS variant
        self.assertTrue(all('-DSUNSTONE_EXTERNAL_APPLICATIONS=' in c for c in calls if c[0] == 'cfg.sh'))

    def test_external_change_during_steps_fails(self):
        self.enable_example()
        self.env['GATE_TEST_TOUCH'] = str(self.example / 'changed.cc')
        result = self.run_gate('--reason', 'External application changed', '--check', 'example-smp')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('FAIL external example changed', result.stdout)

    def test_build_root_places_the_output_and_the_slot_keeps_its_builds(self):
        # A task's --build-root holds its gate's output; the builds stay the slot's, so a new root starts no build from empty.
        directory = self.sandbox / 'task-builds'
        result = self.run_gate('--reason', 'Isolated build', '--target', 'kernel-check',
                               '--build-root', str(directory))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((directory / 'gate-case/summary.txt').is_file())
        self.assertEqual(self.records()[0][2], str(self.build('central')))


    def full_catalogue(self):
        catalogue = self.sandbox / 'inputs/npu-board/session-artifacts.json'
        catalogue.parent.mkdir(parents=True, exist_ok=True)
        catalogue.write_text('{}\n')

    def intervals(self):
        path = self.sandbox / 'times.jsonl'
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []

    @staticmethod
    def overlap(a, b):
        return a[1] < b[2] and b[1] < a[2]

    def test_full_gate_keeps_going_and_reports_every_failure(self):
        self.full_catalogue()
        self.env['GATE_TEST_FAIL_ALL'] = 'checks/pmic-tree.py,checks/check-index.py'
        result = self.run_gate('--reason', 'Two failures', '--full')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('mode: keep-going', summary)
        self.assertIn('FAIL check-pmic-tree', summary)
        self.assertIn('FAIL check-check-index', summary)
        self.assertIn('PASS check-power-domains-tree', summary)
        self.assertIn('PASS indexed-focused', summary)
        self.assertIn('steps:', summary)
        self.assertIn('FAIL selected integration checks: check-check-index, check-pmic-tree', summary)
        self.assertNotIn('PASS selected', summary)
        self.assertNotIn('Stopped at first failure', summary)
        self.assertTrue((self.sandbox / 'build/gate-case/timing.txt').is_file())

    def test_a_worker_gate_refuses_jobs_above_its_slot_share(self):
        sys.path.insert(0, str(ROOT / 'tools'))
        import gate_slots
        config = gate_slots.load_config()
        share = gate_slots.jobs_per_slot(config, gate_slots.slot_count(config))
        above = share + 1
        refused = self.run_gate('--reason', 'Too many jobs', '--affected', 'HEAD~1..HEAD', '--priority', 'worker', '--jobs', str(above),
                                label='jobs-above')
        self.assertEqual(refused.returncode, 2, refused.stdout + refused.stderr)
        self.assertIn('--jobs %d is above the share of a worker gate, %d' % (above, share), refused.stderr)
        self.assertFalse((self.sandbox / 'gate-queue').exists() and any((self.sandbox / 'gate-queue').iterdir()),
                         'the refused gate queued for a slot')
        # at the share, a landing gate above it, and the full suite keep their own rules
        accepted = self.run_gate('--reason', 'At the share', '--affected', 'HEAD~1..HEAD', '--priority', 'worker', '--jobs', str(share),
                                 label='jobs-at-share')
        self.assertNotIn('is above the share', accepted.stderr)
        landing = self.run_gate('--reason', 'Landing', '--affected', 'HEAD~1..HEAD', '--priority', 'landing', '--jobs', str(above),
                                label='jobs-landing')
        self.assertNotIn('is above the share', landing.stderr)
        full = self.run_gate('--reason', 'Full', '--full', '--priority', 'worker', '--jobs', str(above), label='jobs-full')
        self.assertNotIn('is above the share', full.stderr)

    def test_a_host_stopped_check_is_inconclusive_not_failed_and_the_gate_does_not_pass(self):
        self.full_catalogue()
        self.env['GATE_TEST_INCONCLUSIVE'] = 'checks/pmic-tree.py'
        result = self.run_gate('--reason', 'One inconclusive', '--full')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('INCONCLUSIVE check-pmic-tree', summary)
        self.assertNotIn('FAIL check-pmic-tree', summary)
        self.assertIn('INCONCLUSIVE selected integration checks: check-pmic-tree; run them again', summary)
        self.assertIn('1 inconclusive', summary)
        self.assertNotIn('PASS selected', summary)
        self.assertNotIn('FAIL selected', summary)
        # a real failure beside it is still reported as one
        self.env['GATE_TEST_FAIL_ALL'] = 'checks/check-index.py'
        result = self.run_gate('--reason', 'One inconclusive, one failure', '--full', label='case-two')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        summary = (self.sandbox / 'build/gate-case-two/summary.txt').read_text()
        self.assertIn('FAIL selected integration checks: check-check-index', summary)
        self.assertIn('INCONCLUSIVE check-pmic-tree', summary)

    def test_fail_fast_stops_at_the_first_failure_in_order(self):
        self.full_catalogue()
        self.env['GATE_TEST_FAIL_ALL'] = 'checks/pmic-tree.py,checks/check-index.py'
        result = self.run_gate('--reason', 'Stop early', '--full', '--fail-fast')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('mode: fail-fast', summary)
        self.assertIn('FAIL check-check-index', summary)
        self.assertIn('Stopped at first failure', summary)
        self.assertNotIn('check-pmic-tree', summary)
        self.assertNotIn('indexed-focused', summary)

    def test_targeted_selection_can_keep_going(self):
        self.env['GATE_TEST_FAIL_ALL'] = 'checks/pmic-tree.py'
        result = self.run_gate('--check', 'pmic-tree', '--check', 'power-domains-tree', '--keep-going')
        self.assertEqual(result.returncode, 1)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('FAIL check-pmic-tree', summary)
        self.assertIn('PASS check-power-domains-tree', summary)

    def test_failing_step_keeps_its_build_directory_from_the_next_gate(self):
        central = self.build('central')
        central.mkdir(parents=True)
        (central / 'product.elf').write_text('first gate\n')
        (central / 'alias').symlink_to('product.elf')
        with (central / 'sparse.img').open('wb') as image:
            image.seek((8 << 20) - 1)
            image.write(b'x')
        self.env['TAR_OPTIONS'] = '--exclude=product.elf'
        self.env['GATE_TEST_FAIL'] = 'kernel-check'
        result = self.run_gate('--keep-step-output', '--reason', 'Central build fails', '--target', 'kernel-check', '--check', 'kernel')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        kept_root = self.sandbox / 'build/gate-case/evidence/kept-builds'
        kept = kept_root / central.name
        record = json.loads((kept_root / 'kept.json').read_text())
        archive = kept_root / record['central-build']['archive']
        self.assertFalse(kept.exists())
        self.assertLess(archive.stat().st_size, 1 << 20)
        self.assertEqual(record['central-build']['kept'], {str(central): str(kept)})
        self.assertIn(str(kept), record['central-build']['rerun'])
        self.assertNotIn(str(central), record['central-build']['rerun'])
        # The next gate in the slot builds into the same directory; the first gate's copy does not change.
        (central / 'product.elf').write_text('second gate\n')
        self.env.pop('GATE_TEST_FAIL')
        result = self.run_gate('--reason', 'Central build passes', '--target', 'kernel-check', '--check', 'kernel', label='second')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        subprocess.run(['tar', '-xf', archive], cwd=kept_root, check=True)
        self.assertTrue((kept / 'alias').is_symlink())
        self.assertEqual((kept / 'alias').read_text(), 'first gate\n')
        self.assertEqual((kept / 'sparse.img').stat().st_size, 8 << 20)
        self.assertLess((kept / 'sparse.img').stat().st_blocks * 512, 1 << 20)
        with (kept / 'sparse.img').open('rb') as image:
            image.seek(-1, os.SEEK_END)
            self.assertEqual(image.read(), b'x')
        self.assertEqual((kept / 'product.elf').read_text(), 'first gate\n')
        self.assertFalse((self.sandbox / 'build/gate-second/evidence/kept-builds').exists())

    def test_broad_selection_keeps_failure_details_without_copying_the_slot(self):
        self.declared_modes()
        self.env.update(GATE_TEST_FAIL='checks/returning-watchdog.py', GATE_TEST_EVIDENCE='1')
        for label, options in [('regular', []), ('diagnosis', ['--keep-step-output'])]:
            result = self.run_gate('--changed', 'declared', *options, label=label)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            evidence = self.sandbox / ('build/gate-' + label) / 'evidence'
            self.assertTrue((evidence / 'images/returning-watchdog/result.json').is_file())
            self.assertEqual((evidence / 'kept-builds/kept.json').exists(), bool(options))
            self.assertEqual((evidence / 'images/host-mode/result.json').exists(), bool(options))

    def test_archive_failure_preserves_inputs_unpacked(self):
        central = self.build('central')
        central.mkdir(parents=True)
        (central / 'product.elf').write_bytes(b'failed build')
        broken = self.sandbox / 'tar'
        broken.write_text('#!/bin/sh\nexit 1\n')
        broken.chmod(0o755)
        self.env.update(PATH=str(self.sandbox) + os.pathsep + self.env['PATH'], GATE_TEST_FAIL='kernel-check')
        result = self.run_gate('--keep-step-output', '--target', 'kernel-check')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        root = self.sandbox / 'build/gate-case/evidence/kept-builds'
        self.assertFalse(list(root.glob('builds.tar.*')))
        self.assertNotIn('archive', json.loads((root / 'kept.json').read_text())['central-build'])
        self.assertEqual((root / central.name / 'product.elf').read_bytes(), b'failed build')

    def test_failing_gate_nested_in_its_label_directory_keeps_nothing_of_itself(self):
        # A second gate of a label runs in a directory inside the first gate's. A failing step's output path lies under the
        # label directory, which holds this gate's own output: copying it would copy the gate into itself without end.
        first = self.run_gate('--reason', 'First gate', '--full', label='nested')
        self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
        self.env['GATE_TEST_FAIL_ALL'] = 'checks/focused.py'
        result = self.run_gate('--reason', 'Second gate fails', '--full', label='nested')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        runs = [p for p in (self.sandbox / 'build/gate-nested').iterdir() if (p / 'summary.txt').is_file()]
        self.assertEqual(len(runs), 1, runs)
        self.assertIn('FAIL indexed-focused', (runs[0] / 'summary.txt').read_text())
        self.assertFalse((runs[0] / 'evidence/kept-builds').exists())

    def test_failed_build_skips_only_the_checks_that_need_it(self):
        self.full_catalogue()
        self.env['GATE_TEST_FAIL'] = 'kernel-check'
        result = self.run_gate('--reason', 'Central build fails', '--full')
        self.assertEqual(result.returncode, 1)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('FAIL central-build', summary)
        self.assertIn('SKIP check-kernel: central-build did not pass', summary)
        self.assertIn('SKIP check-soak8: central-build did not pass', summary)
        self.assertIn('PASS check-pmic-tree', summary)
        self.assertIn('PASS os-sup-build', summary)
        self.assertFalse(any('tools/check-kernel.py' in call for call in self.records()))

    def test_checks_run_in_parallel_and_qemu_checks_run_alone(self):
        self.full_catalogue()
        self.env['GATE_TEST_SLEEP'] = '0.2'
        self.env['DEBUGINFOD_URLS'] = 'inherited'
        self.env['GATE_TEST_DECLARED'] = json.dumps({'scheduler-control-linked.py': {
            'pure_host': True, 'gate': {'runs': [['--perturb', '--output', '{output}']]}}})
        result = self.run_gate('--reason', 'Parallel', '--full', '--jobs', '4', '--changed', 'declared')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        spans = self.intervals()
        first = min(spans, key=lambda s: s[1])
        self.assertEqual(first[0], 'checks/scheduler-control-linked.py')
        self.assertEqual(next(call for call in self.records() if first[0] in call)[-2:], ['--jobs', '4'])
        self.assertFalse(any(self.overlap(first, s) for s in spans if s is not first))
        serial = [s for s in spans if s[0] in ('tools/check-kernel.py', 'tools/check-smp.py')]
        others = [s for s in spans if s not in serial]
        self.assertEqual(len(serial), 2)
        self.assertTrue(any(self.overlap(a, b) for a in others for b in others if a is not b))
        self.assertFalse(any(self.overlap(a, b) for a in serial for b in spans if a is not b))
        environment = (self.sandbox / 'build/gate-case/environment.txt').read_text()
        self.assertIn('PATH=' + str(self.sandbox / 'host/usr/lib/llvm-21/bin'), environment)
        self.assertIn('DEBUGINFOD_URLS=\n', environment)

    def test_boot_and_scheduler_share_the_first_batch_even_on_link_failure(self):
        self.env['GATE_TEST_SLEEP'] = '0.2'
        self.env['GATE_TEST_FAIL'] = 'checks/qemu-os-boot.py'
        self.env['GATE_TEST_DECLARED'] = json.dumps({
            'scheduler-control-linked.py': {'pure_host': True, 'gate': {'runs': [['--perturb', '--output', '{output}']]}},
            'qemu-os-boot.py': {'pure_host': True, 'gate': {'runs': [['--output', '{output}']]}},
            'qemu-clock-api.py': {'pure_host': True, 'gate': {'runs': [['--output', '{output}']]}},
            'mesa-locks.py': {'pure_host': True, 'gate': {'runs': [['--output', '{output}']]}},
        })
        result = self.run_gate('--changed', 'declared', '--jobs', '4')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        boot, scheduler = sorted(self.intervals(), key=lambda s: s[1])[:2]
        self.assertEqual({boot[0], scheduler[0]}, {'checks/qemu-os-boot.py', 'checks/scheduler-control-linked.py'})
        self.assertTrue(self.overlap(boot, scheduler))
        for script in (boot[0], scheduler[0]):
            self.assertEqual(next(call for call in self.records() if script in call)[-2:], ['--jobs', '2'])
        for script in ('checks/qemu-clock-api.py', 'checks/mesa-locks.py'):
            jobs = next(call for call in self.records() if script in call)[-2:]
            self.assertEqual(jobs[0], '--jobs')
            self.assertTrue(1 <= int(jobs[1]) <= 4)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('FAIL image-qemu-os-boot', summary)
        self.assertIn('PASS image-scheduler-control-linked', summary)
        self.assertIn('PASS indexed-focused', summary)

    def test_images_build_side_by_side_with_their_share_of_the_cores(self):
        self.full_catalogue()
        self.env['GATE_TEST_BUILD_SLEEP'] = '0.4'
        # The gate has one OS variant, so a check that names two recipe images supplies the builds that run side by side.
        self.env['GATE_TEST_DECLARED'] = json.dumps({'two-images.py': {
            'pure_host': True, 'required_arguments': ['--output'],
            'gate': {'runs': [['--output', '{output}', '--image', '{elf:ret-gpu}', '--image', '{elf:ret-npu-load}']]}}})
        result = self.run_gate('--reason', 'Parallel builds', '--full', '--changed', 'declared')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        count, jobs, _ = gate_slots.image_builds(gate_slots.load_config(), 12)    # a full gate builds with -j 12
        self.assertGreater(count, 1)
        built = ('/gate-os-', '/gate-img-')
        builds = [c for c in self.records() if c[0] == 'cmake' and c[1:2] == ['--build'] and any(b in c[2] for b in built)]
        self.assertGreaterEqual(len(builds), 2)
        self.assertTrue(all(c[c.index('-j') + 1] == str(jobs) for c in builds), builds)
        spans = [s for s in self.intervals() if any(b in s[0] for b in built)]
        self.assertEqual(len(spans), len(builds))
        self.assertTrue(any(self.overlap(a, b) for a in spans for b in spans if a is not b))
        events = sorted([(span[1], 1) for span in spans] + [(span[2], -1) for span in spans])
        running = [sum(step for _, step in events[:index + 1]) for index in range(len(events))]
        self.assertLessEqual(max(running), count, 'more builds at once than measured')

    def test_single_worker_never_overlaps_and_index_names_serial_checks(self):
        self.full_catalogue()
        self.env['GATE_TEST_SLEEP'] = '0.2'
        self.env['GATE_TEST_SERIAL'] = 'focused.py'
        result = self.run_gate('--reason', 'Serial', '--full', '--jobs', '1')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        spans = self.intervals()
        self.assertFalse(any(self.overlap(a, b) for a in spans for b in spans if a is not b))
        self.env['GATE_TEST_SERIAL'] = 'focused.py'
        result = self.run_gate('--reason', 'Serial index', '--full', '--jobs', '4', label='second')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        spans = [s for s in self.intervals()][len(spans):]
        focused = [s for s in spans if s[0] == 'checks/focused.py']
        self.assertEqual(len(focused), 1)
        self.assertFalse(any(self.overlap(focused[0], s) for s in spans if s is not focused[0]))

    def test_memory_guard_starts_no_check_while_memory_is_low(self):
        self.full_catalogue()
        # Exercise refusal at the deadline without sleeping once per blocked step.
        result = self.run_gate('--reason', 'Low memory', '--full', '--min-available-gb', '1000000', '--memory-wait', '0')
        self.assertEqual(result.returncode, 1)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('WAIT ', summary)
        self.assertIn('not started; MemAvailable stayed below 1e+06 GiB', summary)
        self.assertFalse(any(call[0] == 'python' for call in self.records()))
        self.assertFalse(any('gate-os-' in arg or 'gate-img-' in arg for c in self.records() for arg in c))

    def test_load_guard_holds_only_wall_time_steps(self):
        self.full_catalogue()
        self.env['GATE_TEST_SERIAL'] = 'focused.py'
        result = self.run_gate('--reason', 'Busy host', '--full', '--max-load', '0', '--memory-wait', '0')
        self.assertEqual(result.returncode, 1)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('1-minute load average', summary)
        self.assertIn('not started; the host stayed busy', summary)
        ran = [call for call in self.records() if call[0] == 'python']
        self.assertFalse(any('checks/focused.py' in call for call in ran), 'a wall-time step ran on a busy host')
        self.assertTrue(ran, 'the load guard held steps that do not measure wall time')

    def test_prose_checks_warn_unless_documentation_is_strict(self):
        self.env['GATE_TEST_PROSE'] = json.dumps({'focused.py': True})
        self.env['GATE_TEST_FAIL'] = 'checks/focused.py'
        warned = self.run_gate('--changed', 'anything')
        self.assertEqual(warned.returncode, 0, warned.stdout + warned.stderr)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('WARN indexed-focused', summary)
        self.assertIn('PASS selected', summary)
        strict = self.run_gate('--changed', 'anything', '--strict-docs', label='strict')
        self.assertEqual(strict.returncode, 1)
        self.assertIn('FAIL indexed-focused', (self.sandbox / 'build/gate-strict/summary.txt').read_text())

    def test_partly_prose_check_warns_only_for_its_prose_cases(self):
        self.env['GATE_TEST_PROSE'] = json.dumps({'focused.py': ['test_records']})
        self.env['GATE_TEST_FAIL'] = 'checks/focused.py'
        self.env['GATE_TEST_OUTPUT'] = 'FAIL: test_records (__main__.Check)'
        self.assertEqual(self.run_gate('--changed', 'anything').returncode, 0)
        self.env['GATE_TEST_OUTPUT'] = 'FAIL: test_records (__main__.Check)\nERROR: test_parser (__main__.Check)'
        code = self.run_gate('--changed', 'anything', label='code')
        self.assertEqual(code.returncode, 1)
        self.env['GATE_TEST_OUTPUT'] = 'Traceback: import failed'
        self.assertEqual(self.run_gate('--changed', 'anything', label='crash').returncode, 1)

    def test_prose_failure_does_not_stop_a_fail_fast_gate(self):
        self.env['GATE_TEST_PROSE'] = json.dumps({'focused.py': True})
        self.env['GATE_TEST_FAIL'] = 'checks/focused.py'
        result = self.run_gate('--changed', 'anything', '--fail-fast')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        summary = (self.sandbox / 'build/gate-case/summary.txt').read_text()
        self.assertIn('WARN indexed-focused', summary)
        self.assertIn('PASS indexed-shared-helpers', summary)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    options, remaining = parser.parse_known_args()
    OUTPUT = options.output.resolve()
    OUTPUT.mkdir(parents=True, exist_ok=False)
    unittest.main(argv=['integration-gate.py', *remaining])
