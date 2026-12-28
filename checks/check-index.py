#!/usr/bin/env python3
"""Classify every check and run selected pure-host checks.

The index is generated from the checkout on every call and is never stored in
the repository. It is derived from each check's own text: the first docstring line, the
component documents that name the check, required command-line arguments, the
local cache areas it reads, and whether it can reach USB. A check is pure-host
when it is a runnable script that needs no USB access, no cached evidence or
build output, and no required argument other than a new output path.

  check-index.py --json                  print the index as JSON
  check-index.py --verify                fail when a check cannot be classified or the index is tracked
  check-index.py --changed PATH...       list checks whose text or fixtures name a changed path
  check-index.py --changed PATH... --run [--output DIR]
                                         also run the selected pure-host checks
  check-index.py --check NAME.py --run [--output DIR]
                                         run one named pure-host check
  Omit --output to discard successful runs and keep failures under the printed path.

A few checks match the device-access scan by text but open no device; HOST_ONLY lists
them. PROSE_CHECKS marks checks whose failure may be documentation prose alone, and
SERIAL_CHECKS marks checks that depend on host timing and run under the timing lock.

A check covers the files it uses, as far as its text shows them (covered): the paths that its code names, the checks/
scripts and modules it uses and what their code names, the files that a tool it uses reads, every #include reached from
a source, and a file name looked up in the directories that the code names. A directory itself is an input only of a
script that lists directories. Comments, docstrings and literal argument help select nothing. The rule was compared with the
files that each check of a full gate opened (2026-12-16): what it cannot see is declared in CHECK_INPUTS.
Changed paths are relative to the repository root; a directory selects every check that covers a path below it.
A check whose GATE_RUNS name an image, or that configures a build itself, also covers the CMake files, kernel patches and linker scripts that the gate's
configure step reads (configure_inputs) and, for an image that is not an integrated OS image, the source files the
build graph compiles into it (tools/build_graph.py reads them from CMake's file API and caches them by the content of
those CMake files).
A name that the code puts together from variables is not found, so an empty selection is not proof that no check covers
a change; such a check declares its files in CHECK_INPUTS.
CHECK_INPUTS supplies supplementary literal repository paths; a directory stands for every file below it and the headers
of its sources. For fixtures listed in COMPLETE_INPUTS,
the declared paths and that entry replace inference from synthetic files.
GATE_RUNS, GATE_BOARD and GATE_WAIVED are the check's own answer to tools/integration-gate.py (checks/gate-inputs.py):
the argument lists of the runs the gate makes ({output}, {cache}/..., {elf:IMAGE}, {build:IMAGE},
{bundle:NAME}); a reason the check needs a board; or "category | reason" for a helper module the gate never runs.
"""
import argparse
import ast
import errno
import functools
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import build_graph
import gate_images
import harness
import host_space
from check_output import remove, slim_directory
from host_evidence import copy_evidence

ROOT = Path(__file__).resolve().parents[1]
# The index was once a tracked file at this path; --verify refuses its return.
RETIRED_INDEX = 'checks/index.json'
# Checks that the scan does not class pure-host by text, but that run with only a new output
# directory and open no device: the device-access scan matches them by text, or they name the
# directory with an option other than --output or as a positional parameter. Each runs against
# fixtures or models; the value is the option that names its new output directory, or the
# positional parameter's name (output_arguments() puts the directory alone on the command).
HOST_ONLY = {
    'gate-inputs.py': '--output',        # reads USB check declarations without opening a device
    'integration-gate.py': '--output',   # scratch git repos and stub executables, including the simulated USB checks
    'board-runner.py': '--out',           # fake FEL and board under the output directory
    'usb-disconnect.py': '--output',      # sysfs metadata fixtures; no device is opened
    'usb-access-discover.py': '--output', # fixture sysfs tree; no device is opened
    'board-npu-on-admission.py': '--out',        # offline admission with a model of the runner
    'board-helper-preservation.py': '--out',     # models of the runner's rail helper DRAM save and restore
    'board-usb-power.py': '--out',               # models of the VBUS probe and the port policy
    'cpu-npu-concurrency.py': '--out',           # host producer, arithmetic, observer and receipt cases
    'memtest-plan.py': '--out',                  # plan arithmetic
    'returning-watchdog.py': '--out',            # the watchdog and breadcrumb model
    'accelerator-shared-owner.py': 'output',     # bus timing model
    'cpu-clock-check.py': 'output',              # CPU clock driver against its model
    'cpu-pmu.py': 'output',                      # PMU driver against its model
    'dram-controller.py': 'output',              # controller facts against the pinned sources and a model
    'npu-native-delay.py': 'output',             # delay arithmetic under Unicorn
    'perf-mode.py': 'output',                    # performance-mode tables, engine and owner models
    'register-latency.py': 'output',             # register-latency model
}


def output_arguments(option, directory):
    """The command-line words that give a check its new output directory."""
    return [option, str(directory)] if option.startswith('-') else [str(directory)]
# Checks whose failure can reflect documentation prose alone. The gate reports
# them as WARN unless --strict-docs is given. True covers the whole check; a tuple
# names the test cases that read repository documents, so that a failure in any
# other case still fails the gate.
PROSE_CHECKS = {
    'docs-links.py': True,
}
# Only measured wall time or a short real process deadline needs the host timing lock.
# A hang backstop on an instruction-counted model does not.
# The repeatability check intentionally loads the host with six guests and twelve busy processes.
SERIAL_CHECKS = frozenset({'gpu-conformance.py', 'board-runner.py', 'latency-npu.py', 'qemu-determinism.py'})
# Top-level ~/.cache/sunstoneos area named by a path literal or by a CACHE/cache variable.
CACHE_AREA = re.compile(r"""(?:\.cache/sunstoneos['"]?\s*/\s*['"]?|\b(?i:cache)\s*/\s*['"])([a-z][a-z0-9-]*)""")
SIBLING = re.compile(r"""with_name\(\s*['"]([\w.-]+\.py)['"]|['"]checks/([\w.-]+\.py)['"]""")
# Device access: pyusb, the board lock and queue, FEL, and the tools that launch or prepare a board.
USB = re.compile(r"""^\s*(?:import|from)\s+usb\b|usb-access|usb_guard|/dev/bus/usb|sunxi-fel|board_lock|board-test-queue|"""
                 r"""tools/(?:run|usb|prepare)-|sunstoneos-a733-""", re.M)
PATH_TOKEN = re.compile(r"""[A-Za-z0-9_.+-]+(?:/[A-Za-z0-9_.+-]+)*""")
INCLUDE = re.compile(r"""^\+?\s*#\s*include\s+(["<])([^">]+)[">]""", re.M)
# A gate run that names an image ({elf:X}, {build:X} or {bundle:X}) makes the gate configure the top-level
# project for that image, so the CMake files the configure step reads are inputs of the check.
IMAGE_RUN = re.compile(r"""\{(?:elf|build|bundle):""")
CMAKE_READ = re.compile(r"""^[ \t]*(include|add_subdirectory)[ \t]*\([ \t]*"?([^\s")]+)""", re.M | re.I)
# A script that a configure or a build runs with cmake -P (cmake/source-revision-write.cmake writes into every image): its text decides the
# image like an included file does.
CMAKE_SCRIPT = re.compile(r"""-P[ \t]+"?([^\s")]+\.cmake)""")
# The files a configure starts from: the project and the toolchain file that ~/.cache/sunstoneos/bin/cfg.sh passes.
CONFIGURE_ROOTS = ('CMakeLists.txt', 'cmake/aarch64-clang.cmake')
# Variables that name the checkout in include() and add_subdirectory() arguments.
SOURCE_ROOT_VARIABLES = ('SUNSTONE_SOURCE_ROOT', 'CMAKE_SOURCE_DIR', 'PROJECT_SOURCE_DIR', 'os_root', 'gd_root', 'network_root')
# Cache areas that hold no evidence or build output: toolchains, pinned sources, the host venv.
# gate-results only memoizes verdicts keyed on every input they follow from (checks/result_cache.py), so a missing or empty
# area changes no result.
NEUTRAL_AREAS = {'host', 'sources', 'venv', 'gate-results'}
# Checks the text scan would call pure-host but that cannot run without arguments.
NOT_PURE = {
    'sae-openssl.py': 'the default run needs --openssl, --upstream and --evidence; --verify-source needs a pinned source tree',
}
# Checks whose hardware or vendor-service model has behaviors that cite neither a board measurement nor a
# reference source (docs/validation.md, "Host validation rules"). They keep their files and stay runnable by
# hand, but the gate lists them as pending until the uncited behaviors are replaced by measured ones.
PENDING = 'pending re-qualification against board measurements: '
REQUALIFICATION = {
    'io-native-ordering.py': PENDING + 'TWI status sequence, reset values and delays and posted-store completion are uncited',
    'memtest-machine.py': PENDING + 'SCTLR_EL1 reset, translation walk, DC ZVA and counter step are uncited',
    'power-write-order.py': PENDING + 'the PMIC bus event latency and status after START, USB reset minimums and initial register values are uncited',
    'provider-clock-reference.py': PENDING + 'bit-level healthy values of the USB2, radio, CE and TWI clock and pin fixtures are uncited',
}
# The hook fixtures run only for their actual process inputs. References inside
# harness helpers do not add fixture inputs; this matches pre-push.fixture_selection.
COMPLETE_INPUTS = {
    'pre-push-hook.py': ('tools/git-hooks/pre-push', 'checks/harness.py'),
    # The scratch repositories supply their own evidence and boot logs.
    # Their fixtures list the real inputs alongside the code that reads them.
    'clean-worktrees.py': (),
    'land.py': (),
    # The gate fixture runs the gate and its helpers against a scratch checkout.
    # It reads one real declaration and replaces the selector, builds and checks with stubs.
    'integration-gate.py': ('tools/integration-gate.py', 'tools/build_graph.py', 'tools/gate_images.py',
                            'tools/gate_slots.py', 'tools/gate-slots.json', 'tools/check_output.py', 'tools/land.py',
                            'tools/host_evidence.py', 'tools/host_priority.py', 'tools/host_space.py',
                            'checks/returning-watchdog.py'),
}


def run_environment():
    """The environment of the integration gate: the cached LLVM toolchain leads PATH."""
    environment = harness.environment()
    cache = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
    environment['PATH'] = str(cache / 'host/usr/lib/llvm-21/bin') + os.pathsep + environment.get('PATH', '')
    environment['SUNSTONEOS_DIR'] = str(ROOT)
    return environment


# Two revisions of the repository share nearly every file, so what is read from a text is kept by the text.
parse = functools.lru_cache(maxsize=None)(ast.parse)


def checks():
    return sorted(p for p in (ROOT / 'checks').glob('*.py') if p.name not in ('harness.py', 'check-index.py', 'affected.py'))


def mentions():
    """Map each check name to the tracked Markdown documents that name it."""
    names = subprocess.check_output(['git', 'ls-files', '--cached', '--others', '--exclude-standard', 'docs', '*.md'],
                                    cwd=ROOT, text=True).split()
    texts = {name: (ROOT / name).read_text(errors='replace') for name in names
             if name.endswith('.md') and (ROOT / name).is_file()}
    return lambda check: sorted(name for name, text in texts.items() if check in text)


def arguments(tree):
    """Required options and positional parameters declared through argparse.

    Options declared in a loop such as `for name in ('image', 'output'):
    add_argument('--' + name, ...)` are expanded from the loop's literal values.
    """
    loops = {}
    for node in ast.walk(tree):
        if isinstance(node, ast.For) and isinstance(node.target, ast.Name):
            try:
                values = ast.literal_eval(node.iter)
            except ValueError:
                continue
            if all(isinstance(v, str) for v in values):
                for child in ast.walk(node):
                    loops[id(child)] = (node.target.id, values)
    required = []
    for node in ast.walk(tree):
        if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == 'add_argument'
                and node.args):
            continue
        first = node.args[0]
        keywords = {k.arg: k.value for k in node.keywords}
        flag = isinstance(keywords.get('required'), ast.Constant) and keywords['required'].value is True
        if isinstance(first, ast.Constant) and isinstance(first.value, str):
            optional_positional = isinstance(keywords.get('nargs'), ast.Constant) and keywords['nargs'].value in ('?', '*')
            if flag or (not first.value.startswith('-') and not optional_positional and 'default' not in keywords):
                required.append(first.value)
        elif flag:
            loop = loops.get(id(node))
            if (loop and isinstance(first, ast.BinOp) and isinstance(first.op, ast.Add) and isinstance(first.left, ast.Constant)
                    and isinstance(first.right, ast.Name) and first.right.id == loop[0]):
                required += [first.left.value + value for value in loop[1]]
            else:
                required.append(ast.unparse(first))
    return required


def library(tree, text):
    """A module that only defines helpers for other checks."""
    if "__name__" in text or 'sys.argv' in text:
        return False
    plain = (ast.Import, ast.ImportFrom, ast.FunctionDef, ast.ClassDef, ast.Assign, ast.AnnAssign, ast.Expr)

    def path_setup(node):
        """The calls a module may make at import to find its siblings: sys.path.insert(...), sys.path.append(...) and
        spec.loader.exec_module(module), which loads a sibling by path."""
        call = node.value
        name = ast.unparse(call.func) if isinstance(call, ast.Call) else ''
        return name in ('sys.path.insert', 'sys.path.append') or name.endswith('.loader.exec_module')

    return all(isinstance(node, plain) and not (isinstance(node, ast.Expr) and not isinstance(node.value, ast.Constant)
                                                and not path_setup(node)) for node in tree.body)


def scan(path, seen=()):
    """Arguments, cache areas and USB use, including checks this one executes as source."""
    text = path.read_text()
    tree = parse(text)
    required, areas, usb = arguments(tree), set(CACHE_AREA.findall(text)), bool(USB.search(text))
    if 'exec(compile(' in text:
        for name in sorted({a or b for a, b in SIBLING.findall(text)} - set(seen)):
            if (path.parent / name).is_file():
                more = scan(path.parent / name, (*seen, path.name))
                required += [r for r in more[0] if r not in required]
                areas |= more[1]
                usb |= more[2]
    return required, areas, usb


def literals(tree, prefix):
    """The literal top-level assignments whose names start with prefix: GATE_RUNS, GATE_BOARD and GATE_WAIVED."""
    return {target.id: ast.literal_eval(node.value) for node in tree.body if isinstance(node, ast.Assign)
            for target in node.targets if isinstance(target, ast.Name) and target.id.startswith(prefix)}


def entry(path, documents):
    text = path.read_text()
    tree = parse(text)
    doc = ast.get_docstring(tree) or ''
    required, areas, usb = scan(path)
    if path.name in HOST_ONLY:
        areas, usb = set(), False
    areas = sorted(areas)
    uses_argv = any(isinstance(node, ast.Subscript) and isinstance(node.value, ast.Attribute)
                    and isinstance(node.value.value, ast.Name) and node.value.value.id == 'sys'
                    and node.value.attr == 'argv' for node in ast.walk(tree))
    is_library = library(tree, text)
    pure = (not is_library and not usb and not uses_argv and not set(areas) - NEUTRAL_AREAS
            and set(required) <= {HOST_ONLY.get(path.name, '--output')} and path.name not in NOT_PURE and path.name not in REQUALIFICATION)
    option = HOST_ONLY.get(path.name, '--output')
    gate = {n[5:].lower(): v for n, v in literals(tree, 'GATE_').items()}
    return {'gate': gate, 'summary': doc.splitlines()[0] if doc else '', 'docs': documents(path.name),
            'required_arguments': required + (['sys.argv'] if uses_argv else []), 'cache_areas': areas,
            'usb': usb, 'library': is_library, 'pure_host': pure, 'input_reason': NOT_PURE.get(path.name) or REQUALIFICATION.get(path.name),
            'output_option': option if option in required else None,
            'prose': PROSE_CHECKS.get(path.name), 'serial': path.name in SERIAL_CHECKS}


def generate(*, dependencies=True, only=None):
    """Resolve dependencies only for checks that still need a run after landing compares prior passes."""
    documents = mentions() if dependencies and only is None else lambda name: []
    index = {}
    for path in checks():
        if only is not None and path.name not in only:
            continue
        try:
            index[path.name] = entry(path, documents)
            if not dependencies:
                continue
            inputs = covered('checks/' + path.name)
            index[path.name]['inputs'] = sorted(inputs)
            index[path.name]['input_directories'] = sorted(inputs & checkout().directories)
        except (SyntaxError, UnicodeDecodeError, ValueError) as error:
            raise SystemExit(f'checks/{path.name}: cannot be classified: {error}')
    return index


class Tree:
    """The repository's files, in the checkout or, with a revision, in a commit."""
    def __init__(self, revision=None):
        self.revision = revision
        names = git('ls-tree', '-r', '-z', '--name-only', revision) if revision else \
            git('ls-files', '-z', '--cached', '--others', '--exclude-standard')
        self.names = frozenset(n for n in names.split('\0') if n and (revision or (ROOT / n).is_file()))
        self.directories = frozenset(d.as_posix() for n in self.names for d in Path(n).parents if d.name)
        self.suffixes = {}                              # each path suffix of one or more parts, for an #include found by -I
        for name in sorted(self.names):
            if name.endswith(('.h', '.inc', '.c')):
                parts = name.split('/')
                for at in range(1, len(parts)):
                    self.suffixes.setdefault('/'.join(parts[at:]), []).append(name)
        self.texts, self.reader = {}, None
        self.archive = None
        # A fixture can use different helpers at the two ends of a comparison.
        self.complete_inputs = COMPLETE_INPUTS
        if revision and 'checks/check-index.py' in self.names:
            index = parse(self.text('checks/check-index.py'))
            self.complete_inputs = literals(index, 'COMPLETE_INPUTS').get('COMPLETE_INPUTS', {})

    def graph_source(self):
        """Share one lazy checkout across all cold configurations of a historical tree."""
        if not self.revision:
            return ROOT
        if self.archive is None:
            self.archive = tempfile.TemporaryDirectory(dir=graph_scratch(), prefix='sunstoneos-index-')
            archive = subprocess.run(['git', 'archive', '--format=tar', self.revision], cwd=ROOT, check=True,
                                     capture_output=True)
            subprocess.run(['tar', '-x', '-C', self.archive.name], input=archive.stdout, check=True)
        return Path(self.archive.name)

    def close(self):
        if self.archive:
            self.archive.cleanup()
        if self.reader:
            self.reader.stdin.close()
            self.reader.wait()
            self.reader.stdout.close()
        self.texts.clear()

    def read(self, name):
        if not self.revision:
            return (ROOT / name).read_bytes()
        if self.reader is None:
            self.reader = subprocess.Popen(['git', 'cat-file', '--batch'], cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.reader.stdin.write(('%s:%s\n' % (self.revision, name)).encode())
        self.reader.stdin.flush()
        data = self.reader.stdout.read(int(self.reader.stdout.readline().split()[2]) + 1)
        return data[:-1]

    def text(self, name):
        if name not in self.texts:
            self.texts[name] = self.read(name).decode(errors='replace')
        return self.texts[name]

    def names_in(self, name):
        return code_names(self.text(name))

    def declared(self, name):
        paths = declarations(self.text(name))
        if not self.revision and any('*' in path or '?' in path or '[' in path for path in paths):
            raise ValueError(f'{name}: CHECK_INPUTS requires literal files or directories, not globs')
        return paths


def git(*arguments):
    return subprocess.check_output(['git', *arguments], cwd=ROOT).decode()


@functools.lru_cache(maxsize=None)
def checkout():
    return Tree()


@functools.lru_cache(maxsize=None)
def declarations(text):
    """CHECK_INPUTS of a check: literal supplementary input paths, relative to the repository root."""
    values = literals(parse(text), 'CHECK_INPUTS').get('CHECK_INPUTS', ())
    if not isinstance(values, (list, tuple)) or not all(isinstance(v, str) for v in values):
        raise ValueError('CHECK_INPUTS must be a literal list or tuple of repository paths')
    inputs = {os.path.normpath(v) for v in values}
    if any(v.startswith(('..', '/')) for v in inputs):
        raise ValueError('CHECK_INPUTS must stay inside the repository')
    return frozenset(inputs)


# Calls (and the git command) that read whatever files a directory holds.
LISTING = {'glob', 'rglob', 'iterdir', 'listdir', 'scandir', 'walk', 'copytree', 'ls-files'}


@functools.lru_cache(maxsize=None)
def code_names(text):
    """What the code of a Python file names: the path-like words of its strings, the modules it imports, and whether it
    lists directories and whether it configures a build (with cmake, or the host script or tool that runs it).
    Comments, docstrings and literal argument help are prose. The gate declarations (GATE_*) name no repository inputs."""
    tree = parse(text)
    skipped = {id(child) for node in tree.body if isinstance(node, ast.Assign)
               and any(isinstance(t, ast.Name) and t.id.startswith('GATE_') for t in node.targets) for child in ast.walk(node)}
    for node in ast.walk(tree):
        if isinstance(node, ast.Expr):
            skipped.add(id(node.value))     # a string that is a statement
        elif isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == 'add_argument':
            skipped.update(id(k.value) for k in node.keywords if k.arg == 'help' and isinstance(k.value, ast.Constant))

    def joined(node):
        """The literal tail of a path expression: 'apps/os/x.c' for ROOT / 'apps' / 'os/x.c'."""
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            return node.value
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
            left, right = joined(node.left), joined(node.right)
            return right and (left + '/' + right if left else right)
        return None

    words, modules, lists, configures = set(), set(), False, False
    for node in ast.walk(tree):
        if id(node) in skipped:
            continue
        value = joined(node) if isinstance(node, (ast.Constant, ast.BinOp)) else None
        if value:
            words.update(w for w in PATH_TOKEN.findall(value) if '/' in w or '.' in w)
            words.update(target for _, target in INCLUDE.findall(value))
            lists = lists or value in LISTING
            configures = configures or value in ('cmake', 'bin/cfg.sh', 'tools/configure.py')
        elif isinstance(node, ast.Call):
            lists = lists or getattr(node.func, 'attr', getattr(node.func, 'id', None)) in LISTING
        elif isinstance(node, ast.Import):
            modules.update(alias.name for alias in node.names)
        elif isinstance(node, ast.ImportFrom) and node.module:
            modules.add(node.module)
    return frozenset(words), frozenset(modules), lists, configures


IMAGE_NAME = re.compile(r"""\{(?:elf|build):([A-Za-z0-9_-]+)\}""")
# A kernel patch or a linker script that a CMake file names.
CMAKE_INPUT = re.compile(r"""[\w.${}/-]+\.(?:patch|ld)\b""")


def gate_runs(name, tree):
    return literals(parse(tree.text(name)), 'GATE_RUNS').get('GATE_RUNS', ())


def run_images(name, tree):
    """The gate_images recipes that the check's GATE_RUNS name."""
    names = {image for run in gate_runs(name, tree) for argument in run for image in IMAGE_NAME.findall(argument)}
    return sorted(names.intersection(tree_recipes(tree)))


def recipe_roots(recipe):
    """The CMake files a configure of the recipe starts from, each with the source directory it configures."""
    project = recipe.get('project')
    if project:
        return ((project + '/CMakeLists.txt', project), ('cmake/aarch64-clang.cmake', ''))
    return tuple((name, '') for name in CONFIGURE_ROOTS)


@functools.lru_cache(maxsize=None)
def tree_recipes(tree):
    """The image recipes of the tree's own tools/gate_images.py: a revision's recipes name the targets that revision builds,
    which the running checkout's may not (a branch adds a target to an existing recipe)."""
    if not tree.revision:
        return gate_images.IMAGES
    return literals(parse(tree.text('tools/gate_images.py')), 'IMAGES').get('IMAGES', {}) \
        if 'tools/gate_images.py' in tree.names else {}


@functools.lru_cache(maxsize=None)
def image_sources(image, tree):
    """The repository paths of the source files that the build graph compiles into one image recipe (none for an OS image)."""
    recipe = tree_recipes(tree).get(image)
    if recipe is None:
        return frozenset()          # the tree has no such image, so it builds none of its sources
    texts = {name: tree.read(name) for name in cmake_files(tree, recipe_roots(recipe))}
    try:
        return frozenset(build_graph.image_sources(recipe, texts, tree.graph_source,
                                                   tree_recipes(tree).values(), graph_scratch) or ())
    except (OSError, ValueError, subprocess.CalledProcessError, KeyError, StopIteration) as error:
        raise SystemExit('cannot read the build graph of image %s: %s' % (image, getattr(error, 'stderr', None) or error))


def application_file(recipe):
    """The selected OS application can live under a different directory from its registered name."""
    flags = dict(arg[2:].split('=', 1) for arg in recipe['configure'] if arg.startswith('-D') and '=' in arg)
    name = flags.get('SUNSTONE_APPLICATION', '')
    root = flags.get('SUNSTONE_APPLICATION_' + name + '_ROOT', 'apps/' + name)
    return root.removeprefix('{source}/') + '/cmake/application.cmake'


@functools.lru_cache(maxsize=None)
def cmake_files(tree, roots=tuple((name, '') for name in CONFIGURE_ROOTS), applications=None):
    """The CMake files a configure of the top-level project can read: the configure roots and every file they reach
    through include() and add_subdirectory(), under any option. An argument that still holds an unknown variable after
    the checkout and directory variables are replaced is an application root that a configure option selects
    (-DSUNSTONE_APPLICATION_X_ROOT=): it stands for that path below every in-repository application, apps/*/. An
    external application's files are outside the checkout."""
    found, stack = set(), list(roots)
    while stack:
        name, source_dir = stack.pop()
        if name in found or name not in tree.names:
            continue
        # cmake/a733-os.cmake includes one application's recipe. Follow its own
        # includes, even when it shares a component with another application.
        if (applications is not None and name.startswith('apps/') and name.endswith('/cmake/application.cmake')
                and name not in applications):
            continue
        found.add(name)
        text = tree.text(name)
        for command, argument in [*CMAKE_READ.findall(text), *(('include', script) for script in CMAKE_SCRIPT.findall(text))]:
            value = argument.replace('${CMAKE_CURRENT_LIST_DIR}', os.path.dirname(name) or '.')
            value = value.replace('${CMAKE_CURRENT_SOURCE_DIR}', source_dir or '.')
            checkout_path = value != argument
            for variable in SOURCE_ROOT_VARIABLES:
                value, checkout_path = value.replace('${' + variable + '}', '.'), checkout_path or '${' + variable + '}' in value
            include = command.lower() == 'include'
            if '${' in value:
                suffix = value.rsplit('}', 1)[1].lstrip('/')
                if include and suffix:
                    stack.extend((f, source_dir) for f in tree.names if re.fullmatch(r'apps/[^/]+/' + re.escape(suffix), f))
                continue
            if include and '/' not in value and not value.endswith('.cmake'):
                continue                                   # a module from CMake's own path
            target = os.path.normpath(value if checkout_path else os.path.join(source_dir, value))
            stack.append((target, source_dir) if include else (os.path.join(target, 'CMakeLists.txt'), target))
    return frozenset(found)


@functools.lru_cache(maxsize=None)
def configure_inputs(tree, applications=None):
    """The CMake files of a configure with the patches and linker scripts that they name. A variable in a name
    (patches/lwip-${source}.patch) stands for any text, and a name without a directory is one in patches/."""
    found = cmake_files(tree, applications=applications)
    patterns = set()
    for name in found:
        for word in CMAKE_INPUT.findall(tree.text(name)):
            word = re.sub(r'^\$\{\w+\}/', '', word)
            word = re.escape(word if '/' in word else 'patches/' + word)
            patterns.add(re.sub(r'\\\$\\\{\w+\\\}', '[^/]*', word))
    named = re.compile('|'.join(sorted(patterns)) or '$.')
    return found | {name for name in tree.names if name.endswith(('.patch', '.ld')) and named.fullmatch(name)}


@functools.lru_cache(maxsize=None)
def includes(name, tree):
    """The repository files an #include of a source names: beside it, from the root or in include/. Another quoted name
    is every file whose path ends with it, since a build's -I directories are not known here. Another <name> can be the
    C library's, so it goes to words and counts only in a directory that the check names."""
    found, words = set(), set()
    for quote, target in INCLUDE.findall(tree.text(name)):
        near = (os.path.normpath(os.path.join(base, target)) for base in (os.path.dirname(name), '', 'include'))
        exact = next((path for path in near if path in tree.names), None)
        if exact:
            found.add(exact)
        elif quote == '"':
            found.update(tree.suffixes.get(target, ()))
        else:
            words.add(target)
        if target == 'FreeRTOS.h':                         # the kernel's header, which includes the build's configuration
            words.add('FreeRTOSConfig.h')
    return frozenset(found), frozenset(words)


def covered(name, tree=None):
    """The repository files a check reads, with the directories it lists: what its code and the checks/ modules and
    scripts it uses name (code_names), the sources of the model images its gate runs build, the #include closure of every
    source among them, and the CMake files, patches and linker scripts of the configure step when a gate run builds an
    image. A directory that the code names without listing it is where the names without a directory are looked up."""
    tree = tree or checkout()
    inputs, stack = set(), [name]
    if name in tree.names:
        images = run_images(name, tree)
        for image in images:
            stack.extend(image_sources(image, tree))
        if any(IMAGE_RUN.search(argument) for run in gate_runs(name, tree) for argument in run):
            applications = frozenset(application_file(tree_recipes(tree)[image]) for image in images)
            inputs |= configure_inputs(tree, applications)
    words, places = set(), {'', 'checks'}
    while stack:
        current = stack.pop()
        if current not in inputs:
            inputs.add(current)
            stack.extend(used(current, tree, words, places, inputs))
        if not stack:                                      # every place is known: look the words up in each
            paths = {os.path.normpath(os.path.join(place, word)) for word in words for place in places}
            stack.extend(paths & tree.names - inputs)
    return inputs


def used(name, tree, words, places, inputs):
    """The files that one input of a check leads to. What a checks/ script names goes to words and places, and a
    directory that it lists is an input itself."""
    if name in tree.directories:                           # declared: the sources in it, whose headers are inputs too
        return {path for path in tree.names if path.startswith(name + '/') and path.endswith(('.c', '.S'))}
    if name not in tree.names:
        return ()
    if name.endswith(('.c', '.cc', '.h', '.S', '.inc', '.patch')):
        paths, tokens = includes(name, tree)
        words.update(tokens)
        return paths
    folder, base = os.path.split(name)
    if not name.endswith('.py'):
        return ()
    if folder == 'checks' and base in tree.complete_inputs:
        inputs.update(tree.declared(name), tree.complete_inputs[base])
        return ()
    named, modules, lists, configures = tree.names_in(name)
    # A script finds its neighbours first; checks and tools import from each other. A tool that names a check in a
    # string reports on it or runs it, and is no part of it.
    found = set()
    for script in [module + '.py' for module in modules] + [word for word in named if word.endswith('.py')]:
        homes = [folder, *(home for home in ('checks', 'tools') if home != folder), '']
        paths = [path for path in (os.path.normpath(os.path.join(home, script)) for home in homes) if path in tree.names]
        found.update(paths if folder == 'checks' else
                     [path for path in paths[:1] if script[:-3] in modules or not path.startswith('checks/')])
    if folder != 'checks' or base in ('check-index.py', 'affected.py'):
        # The files a tool reads are the check's inputs, not the checks and documents it mentions. A source without its
        # directory is a name that the tool compares (a compile unit of the debug data).
        files = {os.path.normpath(word if '/' in word else os.path.join(folder, word)) for word in named
                 if '/' in word or not word.endswith(('.c', '.h', '.S'))} & tree.names
        return found | {path for path in files if not path.startswith(('checks/', 'docs/')) and not path.endswith('.py')}
    if configures:
        found |= configure_inputs(tree)
    words |= named
    directories = {os.path.normpath(os.path.join(d, word)) for word in named for d in ('', 'checks')} & tree.directories
    places |= directories
    if lists:
        inputs.update(d for d in directories if '/' in d)  # a top-level directory would select everything below it
    return found | tree.declared(name)


def select(index, changed):
    changed = [Path(os.path.normpath(ROOT / p)).relative_to(ROOT).as_posix() for p in changed]
    chosen = []
    for name in sorted(index):
        names = set(index[name]['inputs'])
        dirs = set(index[name]['input_directories'])
        if any(c in names or any(c.startswith(d + '/') for d in dirs) or any(n.startswith(c + '/') for n in names)
               for c in changed):
            chosen.append(name)
    return chosen


@functools.lru_cache(maxsize=1)
def ram_directory():
    """Find writable tmpfs that can execute check fixtures."""
    for directory in dict.fromkeys((Path('/dev/shm'), Path(tempfile.gettempdir()))):
        try:
            kind = subprocess.check_output(
                ['findmnt', '-n', '-o', 'FSTYPE', '-T', str(directory)], text=True, stderr=subprocess.DEVNULL)
            flags = os.statvfs(directory).f_flag
            available = host_space.volume(directory)
        except (OSError, subprocess.CalledProcessError):
            continue
        if (kind.strip() == 'tmpfs' and not flags & (os.ST_NOEXEC | os.ST_RDONLY)
                and os.access(directory, os.W_OK | os.X_OK)
                and all(free >= floor for free, floor in zip(available, host_space.TMP_MINIMUM))):
            return directory
    return None


def graph_scratch():
    """Keep a cold checkout and one CMake reply in the step's scratch, preserving the host's free-space reserve."""
    ram = ram_directory()
    if ram == Path('/dev/shm'):
        temporary = Path(tempfile.gettempdir())
        return temporary if temporary.is_relative_to(ram) else ram
    return build_graph.GRAPHS


def publish_output(source, destination):
    """Publish a complete output, copying only across filesystems."""
    def rename_output(path):
        if os.path.lexists(destination):
            raise FileExistsError(errno.EEXIST, os.strerror(errno.EEXIST), destination)
        path.rename(destination)

    try:
        rename_output(source)
    except OSError as error:
        if error.errno != errno.EXDEV:
            raise
        with tempfile.TemporaryDirectory(prefix='.output-', dir=destination.parent, ignore_cleanup_errors=True) as staging:
            copy = Path(staging) / destination.name
            copy_evidence(source, copy)
            rename_output(copy)


def execute_check(command, environment, timeout, log):
    with subprocess.Popen(command, cwd=ROOT, env=environment, stdout=log, stderr=subprocess.STDOUT,
                          start_new_session=True) as process:
        try:
            return process.wait(timeout=timeout)
        except (subprocess.TimeoutExpired, KeyboardInterrupt) as error:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()
            if isinstance(error, KeyboardInterrupt):
                raise
            log.write(b'\nDeclared check deadline expired.\n')
            return 124


def run_check(name, option, output, timeout, full_output, ram, disposable):
    """Keep failures even when the caller needs no passing record."""
    stem = Path(name).stem
    try:
        scratch = Path(tempfile.mkdtemp(prefix=f'sunstoneos-check-{stem}-', dir=ram or output()))
    except OSError:
        if ram is None:
            raise
        scratch = Path(tempfile.mkdtemp(prefix=f'sunstoneos-check-{stem}-', dir=output()))
    artifact = (output() if full_output else scratch) / stem
    temporary = scratch / 'tmp'
    temporary.mkdir(mode=0o700)
    environment = dict(run_environment(), TMPDIR=str(temporary), TMP=str(temporary), TEMP=str(temporary))
    command = [sys.executable, str(ROOT / 'checks' / name)]
    if option:
        command += output_arguments(option, artifact)
    scratch_log = scratch / (stem + '.log')
    result = {'command': command, 'output': None}
    try:
        with scratch_log.open('wb') as log:
            try:
                result['exit'] = execute_check(command, environment, timeout, log)
            except OSError as error:
                log.write((str(error) + '\n').encode())
                result['exit'] = 1
        if disposable and result['exit'] == 0:
            remove(scratch)
            return result
        out = output()
        destination = out / stem
        with scratch_log.open('rb') as source, (out / scratch_log.name).open('xb') as log:
            shutil.copyfileobj(source, log)
        if artifact.exists() or artifact.is_symlink():
            if not full_output:
                if result['exit'] == 0 and artifact.is_dir() and not artifact.is_symlink():
                    slim_directory(artifact)
                publish_output(artifact, destination)
            result['output'] = str(destination)
        for path in scratch.iterdir():
            remove(path)
        scratch.rmdir()
    except OSError as error:
        result.setdefault('exit', 1)
        result['retention_error'] = str(error)
        result['recovery'] = str(scratch)
        if full_output and (artifact.exists() or artifact.is_symlink()):
            result['output'] = str(artifact)
        print(f'Could not retain checks/{name} output ({error}). Recover it from {scratch}.', file=sys.stderr)
    except KeyboardInterrupt:
        print(f'Interrupted checks/{name}. Recover its scratch files from {scratch}.', file=sys.stderr)
        raise
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--json', action='store_true')
    action.add_argument('--verify', action='store_true')
    action.add_argument('--changed', nargs='+', metavar='PATH')
    action.add_argument('--check', metavar='NAME.py', help='select one check by filename')
    parser.add_argument('--run', action='store_true', help='run the selected pure-host checks')
    parser.add_argument('--output', type=Path, help='keep passing records too, in a new directory')
    parser.add_argument('--keep-full-output', action='store_true', help='retain all files created in each check output directory')
    parser.add_argument('--timeout', type=int, default=900, help='seconds per check')
    args = parser.parse_args()
    index = generate(dependencies=args.check is None, only={args.check} if args.check else None)
    if args.json:
        print(json.dumps(index, indent=1, sort_keys=True))
        return
    if args.verify:
        problems = [f'{name}: listed in NOT_PURE but absent from checks/' for name in sorted(set(NOT_PURE) - set(index))]
        if subprocess.run(['git', 'ls-files', '--error-unmatch', RETIRED_INDEX], cwd=ROOT,
                          capture_output=True).returncode == 0:
            problems.append(f'{RETIRED_INDEX}: tracked; the index is generated on demand, so remove it with git rm --cached')
        problems += [f'{name}: listed in HOST_ONLY, PROSE_CHECKS or SERIAL_CHECKS but absent from checks/'
                     for name in sorted({*HOST_ONLY, *PROSE_CHECKS, *SERIAL_CHECKS, *REQUALIFICATION} - set(index))]
        problems += [f'{name}: listed in HOST_ONLY but not classified pure-host' for name in sorted(HOST_ONLY)
                     if name in index and not index[name]['pure_host']]
        for problem in problems:
            print(problem)
        if problems:
            raise SystemExit('the check index failed verification')
        print(f'PASS: {len(index)} checks indexed, {sum(e["pure_host"] for e in index.values())} pure-host')
        return
    if args.check is not None and args.check not in index:
        parser.error(f'unknown check {args.check!r}')
    chosen = [args.check] if args.check else select(index, args.changed)
    runnable = [name for name in chosen if index[name]['pure_host']]
    for name in chosen:
        e = index[name]
        needs = 'pure-host' if e['pure_host'] else 'needs ' + ', '.join(
            ['library'] * e['library'] + ['USB'] * e['usb'] + e['required_arguments'] +
            ['cache/' + a for a in e['cache_areas'] if a not in NEUTRAL_AREAS] +
            ([e['input_reason']] if e['input_reason'] else [])) or 'needs inputs'
        print(f'checks/{name}: {needs}')
    if not args.run:
        return
    if args.check and not runnable:
        parser.error(f'checks/{args.check} requires inputs beyond a new output path')
    if args.keep_full_output and args.output is None:
        parser.error('--keep-full-output requires --output')

    out = args.output.resolve() if args.output is not None else None
    if out is not None:
        out.mkdir(parents=True, exist_ok=False)

    def output():
        # A passing run in RAM needs no directory on disk.
        nonlocal out
        if out is None:
            root = harness.CACHE / 'build'
            root.mkdir(parents=True, exist_ok=True)
            out = Path(tempfile.mkdtemp(prefix='check-run-', dir=root))
        return out

    ram = ram_directory()
    results = {}
    for name in runnable:
        result = results[name] = run_check(name, index[name]['output_option'], output, args.timeout, args.keep_full_output,
                                           ram, args.output is None)
        print(f'{"FAIL" if result["exit"] or "retention_error" in result else "PASS"} checks/{name}')
    failed = any(r['exit'] or 'retention_error' in r for r in results.values())
    if args.output is None and not failed:
        if out is not None:
            out.rmdir()
        return
    harness.save(output() / 'results.json', {'changed': args.changed, 'selected': chosen, 'ran': results})
    if failed:
        raise SystemExit('one or more selected checks failed; logs are under ' + str(out))


if __name__ == '__main__':
    main()
