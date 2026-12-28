"""The source files an image recipe of tools/gate_images.py compiles, read from CMake's own build graph.

checks/check-index.py uses this to cover the sources of the model images that a check builds, so that a change to a file
a model links selects the check without a hand-kept list. The graph comes from the CMake file API: the recipe is configured
once with the same host script the gate uses (~/.cache/sunstoneos/bin/cfg.sh) and the code model's target sources and
dependencies are read back. The result is cached by the content of every CMake file the configure can read, the recipe's
flags and targets, so a change to a source file never repeats the configure and a change to a CMake file does.

Images whose target is an integrated OS image (sunstone-a733-os*) are not expanded: every affected gate builds the supervised OS
baseline, and the OS sources would otherwise select every check that names an OS image for any driver change.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gate_images

CACHE = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))
GRAPHS = CACHE / 'index-graph'
OS_TARGET_PREFIX = 'sunstone-a733-os'
SOURCE_SUFFIXES = ('.c', '.cc', '.cpp', '.S', '.s')


def os_option(recipe):
    enabled = any(name.startswith(OS_TARGET_PREFIX) for name in targets_of(recipe))
    return '-DSUNSTONE_A733_OS=' + ('ON' if enabled else 'OFF')


def key(cmake_texts, recipe):
    digest = hashlib.sha256()
    for name in sorted(cmake_texts):
        digest.update(name.encode() + b'\0' + cmake_texts[name] + b'\0')
    if 'project' in recipe:
        digest.update(json.dumps([recipe['project'], bool(recipe.get('board_project'))]).encode())
    else:
        digest.update(os_option(recipe).encode())
    digest.update(json.dumps([recipe['configure'], recipe['target']], sort_keys=True).encode())
    return digest.hexdigest()[:24]


def read_graph(build):
    """Index the reply once. Only open the target files reached from a requested model."""
    reply = build / '.cmake/api/v1/reply'
    index = json.loads(next(reply.glob('index-*.json')).read_text())
    model = next(r for r in index['objects'] if r['kind'] == 'codemodel')
    code_model = json.loads((reply / model['jsonFile']).read_text())
    project_root = Path(code_model['paths']['source'])     # a standalone project's source paths are relative to it
    configuration = code_model['configurations'][0]
    return (project_root, {t['id']: reply / t['jsonFile'] for t in configuration['targets']},
            {t['name']: t['id'] for t in configuration['targets']})


def target_sources(graph, source, targets):
    """The repository-relative source paths of the targets and every target they depend on."""
    project_root, by_id, by_name = graph
    missing = [t for t in targets if t not in by_name]
    if missing:
        raise ValueError('target not in the build graph: ' + ', '.join(missing))
    seen, stack, paths = set(), [by_name[t] for t in targets], set()
    while stack:
        current = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        target = json.loads(by_id[current].read_text())
        if target['name'].startswith(OS_TARGET_PREFIX):
            return None
        for entry in target.get('sources', ()):
            path = Path(os.path.normpath(project_root / entry['path']))
            if path.is_relative_to(source) and path.suffix in SOURCE_SUFFIXES:
                paths.add(path.relative_to(source).as_posix())
        stack.extend(d['id'] for d in target.get('dependencies', ()))
    return sorted(paths)


def configure_command(source, recipe, build, cache=CACHE):
    """Configure a standalone model with CMake and a standalone board image with the pinned board dependencies."""
    python = cache / 'venv/bin/python'
    flags = [value.replace('{source}', str(source)).replace('{cache}', str(cache)) for value in recipe['configure']]
    flags.insert(0, '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON')
    if recipe.get('board_project'):
        return [str(python), '-B', str(source / 'tools/configure.py'), str(source / recipe['project']), str(build),
                '-DCMAKE_TOOLCHAIN_FILE=' + str(source / 'cmake/aarch64-clang.cmake'), *flags]
    if 'project' in recipe:
        extra = [value.replace('{source}', str(source)) for value in gate_images.project_flags(cache)]
        return ['cmake', '-S', str(source / recipe['project']), '-B', str(build), *extra, *flags]
    return [str(cache / 'bin/cfg.sh'), str(source), str(build), '-DPython3_EXECUTABLE=' + str(python),
            '-DSUNSTONE_EXTERNAL_APPLICATIONS=', os_option(recipe), *flags]


def configure(source, recipe, build):
    query = build / '.cmake/api/v1/query'
    query.mkdir(parents=True, exist_ok=True)
    (query / 'codemodel-v2').write_text('')
    environment = dict(os.environ, PATH=str(CACHE / 'host/usr/lib/llvm-21/bin') + os.pathsep + os.environ.get('PATH', ''))
    subprocess.run(configure_command(source, recipe, build), check=True, capture_output=True, text=True, env=environment)


def targets_of(recipe):
    return [recipe['target']] if isinstance(recipe['target'], str) else recipe['target']


def image_sources(recipe, cmake_texts, source, recipes, scratch):
    """Resolve the source tree only on a miss. Share a configure across matching recipes from that tree."""
    targets = targets_of(recipe)
    if all(t.startswith(OS_TARGET_PREFIX) for t in targets):
        return None
    cached = GRAPHS / (key(cmake_texts, recipe) + '.json')
    if cached.is_file():
        return json.loads(cached.read_text())['sources']
    GRAPHS.mkdir(parents=True, exist_ok=True)
    tree = source()
    with tempfile.TemporaryDirectory(dir=scratch(), prefix='sunstoneos-graph-') as work:
        build = Path(work) / 'build'
        configure(tree, recipe, build)
        graph = read_graph(build)
        _, _, by_name = graph
        paths = target_sources(graph, tree, targets)
        command = configure_command(tree, recipe, build)
        for peer in recipes:
            if peer.get('project') != recipe.get('project') or configure_command(tree, peer, build) != command:
                continue
            output = GRAPHS / (key(cmake_texts, peer) + '.json')
            if output.exists():
                continue
            # A historical table may include an unused target absent from this configuration.
            if output == cached:
                sources = paths
            elif all(t in by_name for t in targets_of(peer)):
                sources = target_sources(graph, tree, targets_of(peer))
            else:
                continue
            if sources is not None:
                temporary = output.with_suffix('.tmp%d' % os.getpid())
                temporary.write_text(json.dumps({'sources': sources}, indent=1))
                temporary.replace(output)
        return paths
