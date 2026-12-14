#!/usr/bin/env python3
"""Classify every check and run the pure-host checks that cover changed paths.

The index is generated from the checkout on every call and is never stored in
the repository. It is derived from each check's own text: the first docstring line, the
component documents that name the check, required command-line arguments, the
local cache areas it reads, and whether it can reach USB. A check is pure-host
when it is a runnable script that needs no USB access, no cached evidence or
build output, and no required argument other than a new output directory.

  check-index.py --json                  print the index as JSON
  check-index.py --verify                fail when a check cannot be classified or the index is tracked
  check-index.py --changed PATH...       list checks whose text or fixtures name a changed path
  check-index.py --changed PATH... --run --output DIR
                                         also run the selected pure-host checks, one new
                                         output directory per check under DIR

A few checks match the device-access scan by text but open no device; HOST_ONLY lists
them. PROSE_CHECKS marks checks whose failure may be documentation prose alone, and
SERIAL_CHECKS marks pure-host checks that the gate runs one at a time.

Coverage is textual: a check covers a path when the check, or a checks/ file
it names (followed transitively), names that path or one of its parent
directories, or when the path is reached through #include from a named source.
Changed paths are relative to the repository root; a directory selects every
check that covers a path below it.
A check whose GATE_RUNS name an image also covers the CMake files that the
gate's configure step for that image reads (configure_inputs) and, for an image that is not an integrated OS image, the
source files the build graph compiles into it (tools/build_graph.py reads them from CMake's file API and caches them
by the content of those CMake files); the include closure of each source follows as for any other path.
Paths assembled from separate string segments are not found, so an empty
selection is not proof that no check covers a change.
CHECK_INPUTS supplies supplementary literal repository paths. The hook fixture
uses its complete declared inventory plus the hook, harness and fixture itself,
matching the pre-push hook's conditional fixture policy.
GATE_RUNS, GATE_BOARD and GATE_WAIVED are the check's own answer to tools/integration-gate.py (checks/gate-inputs.py):
the argument lists of the runs the gate makes ({output}, {cache}/..., {elf:IMAGE}, {build:IMAGE}, {session:IMAGE},
{bundle:NAME}); a reason the check needs a board; or "category | reason" for a helper module the gate never runs.
"""
import argparse
import ast
import functools
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import build_graph
import gate_images
import harness

ROOT = Path(__file__).resolve().parents[1]
# The index was once a tracked file at this path; --verify refuses its return.
RETIRED_INDEX = 'checks/index.json'
# Checks that the scan does not class pure-host by text, but that run with only a new output
# directory and open no device: the device-access scan matches them by text, or they name the
# directory with an option other than --output or as a positional parameter. Each runs against
# fixtures or models; the value is the option that names its new output directory, or the
# positional parameter's name (output_arguments() puts the directory alone on the command).
HOST_ONLY = {
    'board-runner.py': '--out',           # fake FEL and board under the output directory
    'clean-worktrees.py': '--output',     # fake Git trees, evidence and queues under the output directory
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
    'progress.py': ('test_inventory_and_evidence', 'test_cache_and_changed_format'),
}
# Pure-host checks that run QEMU or time a result. The gate runs them one at a time,
# after the parallel group, so that other checks do not distort their deadlines.
SERIAL_CHECKS = frozenset({'cpu-pmu-smp.py', 'pcie-qemu.py', 'npu-runtime-bounds.py'})
# Top-level ~/.cache/sunstoneos area named by a path literal or by a CACHE/cache variable.
CACHE_AREA = re.compile(r"""(?:\.cache/sunstoneos['"]?\s*/\s*['"]?|\b(?i:cache)\s*/\s*['"])([a-z][a-z0-9-]*)""")
SIBLING = re.compile(r"""with_name\(\s*['"]([\w.-]+\.py)['"]|['"]checks/([\w.-]+\.py)['"]""")
# Device access: pyusb, the board lock and queue, FEL, and the tools that launch or prepare a board.
USB = re.compile(r"""^\s*(?:import|from)\s+usb\b|usb-access|usb_guard|/dev/bus/usb|sunxi-fel|board_lock|board-test-queue|"""
                 r"""tools/(?:run|usb|prepare)-|sunstoneos-a733-""", re.M)
PATH_TOKEN = re.compile(r"""[A-Za-z0-9_.+-]+(?:/[A-Za-z0-9_.+-]+)*""")
INCLUDE = re.compile(r"""^\s*#\s*include\s+"([^"]+)\"""", re.M)
# A gate run that names an image ({elf:X}, {build:X}, {session:X} or {bundle:X}) makes the gate configure the top-level
# project for that image, so the CMake files the configure step reads are inputs of the check.
IMAGE_RUN = re.compile(r"""\{(?:elf|build|session|bundle):""")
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
    'a733-pcie-trace.py': PENDING + 'PCIe controller, PHY, link-training and NVMe latencies and responses are uncited',
    'pcie-qemu.py': PENDING + 'the PCIe, PHY, endpoint and NVMe models it runs are uncited',
    'io-native-ordering.py': PENDING + 'TWI status sequence, reset values and delays and posted-store completion are uncited',
    'memtest-machine.py': PENDING + 'SCTLR_EL1 reset, translation walk, DC ZVA and counter step are uncited',
    'power-write-order.py': PENDING + 'the PMIC bus event latency and status after START, USB reset minimums and initial register values are uncited',
    'provider-clock-reference.py': PENDING + 'bit-level healthy values of the USB2, radio, CE and TWI clock and pin fixtures are uncited',
}
# The hook fixtures run only for their actual process inputs. References inside
# harness helpers do not add fixture inputs; this matches pre-push.fixture_selection.
COMPLETE_INPUTS = {'pre-push-hook.py': ('tools/git-hooks/pre-push', 'checks/harness.py')}


def run_environment():
    """The environment of the integration gate: the cached LLVM toolchain leads PATH."""
    environment = harness.environment()
    cache = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
    environment['PATH'] = str(cache / 'host/usr/lib/llvm-21/bin') + os.pathsep + environment.get('PATH', '')
    environment['SUNSTONEOS_DIR'] = str(ROOT)
    return environment


def checks():
    return sorted(p for p in (ROOT / 'checks').glob('*.py') if p.name not in ('harness.py', 'check-index.py', 'affected.py'))


def mentions():
    """Map each check name to the tracked Markdown documents that name it."""
    names = subprocess.check_output(['git', 'ls-files', '--cached', '--others', '--exclude-standard', 'docs', '*.md'],
                                    cwd=ROOT, text=True).split()
    texts = {name: (ROOT / name).read_text(errors='replace') for name in names
             if name.endswith('.md') and not name.startswith('docs/audit/') and (ROOT / name).is_file()}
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
    tree = ast.parse(text)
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
    tree = ast.parse(text)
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


def generate():
    """Map each check name to its entry; a check that cannot be parsed stops with its name."""
    documents = mentions()
    index = {}
    for path in checks():
        try:
            index[path.name] = entry(path, documents)
            inputs = covered(path)
            index[path.name]['inputs'] = sorted(inputs)
            index[path.name]['input_directories'] = sorted(p for p in inputs if (ROOT / p).is_dir())
        except (SyntaxError, UnicodeDecodeError, ValueError) as error:
            raise SystemExit(f'checks/{path.name}: cannot be classified: {error}')
    return index


class Revision:
    """Read a committed dependency graph without changing the checkout."""
    def __init__(self, revision):
        archive = subprocess.check_output(['git', 'archive', '--format=tar', revision], cwd=ROOT)
        self.files = {}
        self.directories = set()
        with tarfile.open(fileobj=io.BytesIO(archive)) as stream:
            for member in stream:
                path = ROOT / member.name.rstrip('/')
                if member.isdir():
                    self.directories.add(path)
                elif member.isfile():
                    self.files[path] = stream.extractfile(member).read()

    def text(self, path):
        return self.files[path].decode(errors='replace')


@functools.lru_cache(maxsize=None)
def declarations(path, revision=None):
    """Literal supplementary input paths, relative to the repository root."""
    text = revision.text(path) if revision else path.read_text(errors='replace')
    values = ()
    for node in ast.parse(text).body:
        if not isinstance(node, ast.Assign):
            continue
        names = {target.id for target in node.targets if isinstance(target, ast.Name)}
        if 'CHECK_INPUTS' in names:
            values = ast.literal_eval(node.value)
            if not isinstance(values, (list, tuple)) or not all(isinstance(v, str) for v in values):
                raise ValueError('CHECK_INPUTS must be a literal list or tuple of repository paths')
    inputs = set()
    for value in values or ():
        candidate = Path(os.path.normpath(ROOT / value))
        if not candidate.is_relative_to(ROOT):
            raise ValueError('CHECK_INPUTS must stay inside the repository')
        inputs.add(candidate)
    return frozenset(inputs)


@functools.lru_cache(maxsize=None)
def named(path, includes_only, revision=None):
    """Repository files and subdirectories one file names; only #include targets for non-check sources."""
    text = revision.text(path) if revision else path.read_text(errors='replace')
    if path.suffix == '.py' and not includes_only:
        lines = text.split('\n')           # the gate declarations name no repository inputs
        for node in ast.parse(text).body:
            if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id.startswith('GATE_') for t in node.targets):
                lines[node.lineno - 1:node.end_lineno] = [''] * (node.end_lineno - node.lineno + 1)
        text = '\n'.join(lines)
    tokens = set(INCLUDE.findall(text)) if includes_only else set(PATH_TOKEN.findall(text)) | set(INCLUDE.findall(text))
    found = set()
    for token in tokens:
        if '/' not in token and '.' not in token:
            continue
        for base in (ROOT, path.parent, ROOT / 'include'):
            candidate = Path(os.path.normpath(base / token))
            exists = candidate in revision.files or candidate in revision.directories if revision else candidate.exists()
            directory = candidate in revision.directories if revision else candidate.is_dir()
            if candidate.is_relative_to(ROOT) and candidate.parent != ROOT.parent and exists:
                # A top-level directory such as drivers/ or checks/ would select everything under it.
                if not (directory and candidate.parent == ROOT) and candidate != ROOT:
                    found.add(candidate)
                break
    if not includes_only and re.search(r'^import harness$', text, re.M):
        found.add(ROOT / 'checks/harness.py')
    if not includes_only and path.suffix == '.py':
        found.update(declarations(path, revision))
    return frozenset(found)


def builds_image(path, revision=None):
    """Whether one of the check's GATE_RUNS names an image that the gate configures and builds."""
    text = revision.text(path) if revision else path.read_text(errors='replace')
    runs = literals(ast.parse(text), 'GATE_RUNS').get('GATE_RUNS', ())
    return any(IMAGE_RUN.search(argument) for run in runs for argument in run)


IMAGE_NAME = re.compile(r"""\{(?:elf|build|session):([A-Za-z0-9_-]+)\}""")


def run_images(path, revision=None):
    """The gate_images recipes that the check's GATE_RUNS name."""
    text = revision.text(path) if revision else path.read_text(errors='replace')
    runs = literals(ast.parse(text), 'GATE_RUNS').get('GATE_RUNS', ())
    names = {name for run in runs for argument in run for name in IMAGE_NAME.findall(argument)}
    return sorted(name for name in names if name in gate_images.IMAGES)


def recipe_roots(recipe):
    """The CMake files a configure of the recipe starts from, each with the source directory it configures."""
    project = recipe.get('project')
    if project:
        return [(ROOT / project / 'CMakeLists.txt', ROOT / project), (ROOT / 'cmake/aarch64-clang.cmake', ROOT)]
    return [(ROOT / name, ROOT) for name in CONFIGURE_ROOTS]


@functools.lru_cache(maxsize=None)
def image_sources(image, revision=None):
    """The repository paths of the source files that the build graph compiles into one image recipe (none for an OS image)."""
    recipe = gate_images.IMAGES[image]
    roots = tuple(recipe_roots(recipe))
    texts = {path.relative_to(ROOT).as_posix(): (revision.files[path] if revision else path.read_bytes())
             for path in configure_inputs(revision, roots)}
    extract = None
    if revision:
        def extract(directory):
            directory.mkdir(parents=True)
            for member, data in revision.files.items():
                target = directory / member.relative_to(ROOT)
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
            return directory
    try:
        return frozenset(build_graph.image_sources(ROOT, recipe, texts, extract) or ())
    except (OSError, ValueError, subprocess.CalledProcessError, KeyError, StopIteration) as error:
        raise SystemExit('cannot read the build graph of image %s: %s' % (image, getattr(error, 'stderr', None) or error))


@functools.lru_cache(maxsize=None)
def configure_inputs(revision=None, roots=None):
    """The CMake files a configure of the top-level project can read: the configure roots and every file they reach
    through include() and add_subdirectory(), under any option. An argument that still holds an unknown variable after
    the checkout and directory variables are replaced is an application root that a configure option selects
    (-DSUNSTONE_APPLICATION_X_ROOT=): it stands for that path below every in-repository application, apps/*/. An
    external application's files are outside the checkout."""
    files = revision.files if revision else {p for p in ROOT.joinpath('apps').glob('*/**/*') if p.is_file()}
    found = set()
    stack = list(roots) if roots else [(ROOT / name, ROOT) for name in CONFIGURE_ROOTS]
    while stack:
        path, source_dir = stack.pop()
        exists = path in revision.files if revision else path.is_file()
        if path in found or not exists:
            continue
        found.add(path)
        text = revision.text(path) if revision else path.read_text(errors='replace')
        for command, argument in [*CMAKE_READ.findall(text), *(('include', name) for name in CMAKE_SCRIPT.findall(text))]:
            value = argument.replace('${CMAKE_CURRENT_LIST_DIR}', str(path.parent))
            value = value.replace('${CMAKE_CURRENT_SOURCE_DIR}', str(source_dir))
            for name in SOURCE_ROOT_VARIABLES:
                value = value.replace('${' + name + '}', str(ROOT))
            if '${' in value:
                suffix = value.rsplit('}', 1)[1].lstrip('/')
                if command.lower() == 'include' and suffix:
                    stack.extend((f, source_dir) for f in files if f.parent.parent.parent == ROOT / 'apps'
                                 and f.relative_to(ROOT / 'apps').as_posix().split('/', 1)[1] == suffix)
                continue
            if command.lower() == 'include' and '/' not in value and not value.endswith('.cmake'):
                continue                                   # a module from CMake's own path
            target = Path(os.path.normpath(source_dir / value))
            if not target.is_relative_to(ROOT):
                continue
            if command.lower() == 'add_subdirectory':
                stack.append((target / 'CMakeLists.txt', target))
            else:
                stack.append((target, source_dir))
    return frozenset(found)


def covered(path, revision=None):
    """Paths named by a check, followed through the checks/ files it names and their #include closure, plus the
    CMake files of the configure step when the check's gate runs build an image."""
    top = path
    seen, stack = set(), [path]
    if top.suffix == '.py' and (top in revision.files if revision else top.is_file()):
        for image in run_images(top, revision):
            stack.extend(ROOT / name for name in image_sources(image, revision))
    while stack:
        current = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        exists = current in revision.files if revision else current.is_file()
        if exists and current.parent == ROOT / 'checks' and current.suffix == '.py':
            if current.name in COMPLETE_INPUTS:
                seen.update(declarations(current, revision))
                seen.update(ROOT / name for name in COMPLETE_INPUTS[current.name])
                continue
        if exists and current.suffix in ('.py', '.c', '.cc', '.h', '.S', '.inc'):
            stack.extend(named(current, current.parent != ROOT / 'checks', revision))
    if top.suffix == '.py' and (top in revision.files if revision else top.is_file()) and builds_image(top, revision):
        seen.update(configure_inputs(revision))
    return {p.relative_to(ROOT).as_posix() for p in seen}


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


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--json', action='store_true')
    action.add_argument('--verify', action='store_true')
    action.add_argument('--changed', nargs='+', metavar='PATH')
    parser.add_argument('--run', action='store_true', help='run the selected pure-host checks')
    parser.add_argument('--output', type=Path, help='new directory for --run results')
    parser.add_argument('--timeout', type=int, default=900, help='seconds per check')
    args = parser.parse_args()
    index = generate()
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
    chosen = select(index, args.changed)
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
    if args.output is None:
        raise SystemExit('--run requires --output')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    results = {}
    for name in runnable:
        command = [sys.executable, str(ROOT / 'checks' / name)]
        if index[name]['output_option']:
            command += output_arguments(index[name]['output_option'], out / Path(name).stem)
        try:
            result = subprocess.run(command, cwd=ROOT, capture_output=True, env=run_environment(), timeout=args.timeout)
            output, code = result.stdout + result.stderr, result.returncode
        except subprocess.TimeoutExpired as error:
            output, code = (error.stdout or b'') + (error.stderr or b'') + b'\nDeclared check deadline expired.\n', 124
        (out / (Path(name).stem + '.log')).write_bytes(output)
        results[name] = {'command': command, 'exit': code}
        print(f'{"PASS" if code == 0 else "FAIL"} checks/{name}')
    harness.save(out / 'results.json', {'changed': args.changed, 'selected': chosen, 'ran': results})
    if any(r['exit'] for r in results.values()):
        raise SystemExit('one or more selected checks failed; logs are under ' + str(out))


if __name__ == '__main__':
    main()
