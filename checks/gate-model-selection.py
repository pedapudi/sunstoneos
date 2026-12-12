#!/usr/bin/env python3
"""Check that changes to model sources select their gate checks and that missing kit definitions fail the model links.

The latency control, latency cost and CPU reliability models supply their own task creation function because they do
not link apps/os/application.c. Check each changed path separately against one index of the current build graph.
Removing these C definitions leaves that graph unchanged.

Use the gate's successful builds as controls. For each model, recompile its forwarding unit with the definition removed
and relink with that object. Keep the original compiler flags, source path and other link inputs. Require an undefined
symbol diagnostic for the missing function. When run with only --output, build the controls in that directory.
"""
import argparse
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness
import affected

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build_graph
import gate_images

SYMBOL = 'ss_task_create_static_affinity_set'
FORWARDS = {
    'latency-control-busy-model': 'apps/latency/model.c',
    'latency-cost-model': 'apps/latency-cost/model.c',
    'cpu-reliability-model': 'checks/cpu-reliability-model/application.c',
}
GATE_RUNS = [['--output', '{output}',
              '--build', 'latency-control-busy-model', '{build:latency-control-busy-model}',
              '--build', 'latency-cost-model', '{build:latency-cost-model}',
              '--build', 'cpu-reliability-model', '{build:cpu-reliability-model}']]
CHECK_INPUTS = ('checks/affected.py', 'checks/check-index.py', 'tools/build_graph.py', 'tools/gate_images.py')
# path changed -> the checks it must select
SELECTED = {
    'include/sunstone_app.h': {'latency-control-integration.py', 'model-images.py'},
    'include/os_space.h': {'model-images.py'},          # the SMP platform of the CPU reliability model includes it
    'apps/os/application.c': {'model-images.py'},
    'apps/latency/workload.c': {'latency-control-integration.py', 'model-images.py'},
    'apps/latency/model.c': {'latency-control-integration.py', 'model-images.py'},
    'apps/latency/dma-model.c': {'model-images.py'},
    'apps/latency-cost/native.c': {'model-images.py'},
    'checks/cpu-reliability-model/application.c': {'model-images.py'},
}
DEFINITION = re.compile(r'(?:/\*(?:(?!\*/).)*?\*/\n)?void \*%s\(.*?\n\}\n' % SYMBOL, re.S)


def build_control(image, build, env):
    recipe = gate_images.IMAGES[image]
    configure = build_graph.configure_command(ROOT, recipe, build)
    if 'project' not in recipe:
        configure.append('-DCMAKE_EXPORT_COMPILE_COMMANDS=ON')
    with build.with_suffix('.log').open('w') as log:
        subprocess.run(configure, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
        subprocess.run(['cmake', '--build', str(build), '--target', recipe['target'], '-j', '12'],
                       env=env, stdout=log, stderr=subprocess.STDOUT, check=True)


def missing_definition(image, build, output, env):
    """Recompile the forwarding unit and substitute its object in the model's link command."""
    recipe = gate_images.IMAGES[image]
    assert (build / recipe['elf']).is_file(), f'{image}: missing control ELF'
    source = ROOT / FORWARDS[image]
    link_file = build / 'CMakeFiles' / (recipe['target'] + '.dir') / 'link.txt'
    link = shlex.split(link_file.read_text())
    link_paths = {build / word for word in link}
    commands = json.loads((build / 'compile_commands.json').read_text())
    matching = [entry for entry in commands if Path(entry['file']) == source and
                Path(entry['directory']) / entry['output'] in link_paths]
    assert len(matching) == 1, f'{image}: expected one link object compiled from {source}'
    entry, = matching

    stripped, count = DEFINITION.subn('', source.read_text())
    assert count == 1, f'{source}: expected one definition of {SYMBOL}, found {count}'
    output.mkdir()
    mutant = output / source.name
    mutant.write_text(stripped)
    # Clang reads the mutated bytes at the original path, preserving quoted includes and __FILE__.
    overlay = output / 'overlay.json'
    overlay.write_text(json.dumps({'version': 0, 'use-external-names': False, 'roots': [
        {'type': 'file', 'name': str(source), 'external-contents': str(mutant)},
    ]}))
    obj = output / 'mutant.obj'
    compile_command = shlex.split(entry['command'])
    compile_command[compile_command.index('-o') + 1] = str(obj)
    subprocess.run([*compile_command, '-ivfsoverlay', str(overlay)], cwd=entry['directory'], env=env, check=True)

    original = Path(entry['directory']) / entry['output']
    link = [str(obj) if build / word == original else
            '-Wl,-Map,' + str(output / 'mutant.map') if word.startswith('-Wl,-Map,') else word for word in link]
    link[link.index('-o') + 1] = str(output / 'mutant.elf')
    result = subprocess.run(link, cwd=build, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (output / 'link.log').write_text(result.stdout)
    assert result.returncode != 0, f'{image} linked without its kit function'
    assert 'undefined symbol: ' + SYMBOL in result.stdout, f'{image} failed for another reason:\n{result.stdout[-2000:]}'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--build', action='append', nargs=2, metavar=('MODEL', 'DIR'),
                        help='reuse the gate builds by supplying one directory per model')
    args = parser.parse_args()
    builds = {image: Path(directory).resolve() for image, directory in args.build or ()}
    if args.build and (builds.keys() != FORWARDS.keys() or len(args.build) != len(builds)):
        parser.error('supply one --build for each of ' + ', '.join(FORWARDS))
    output = args.output.resolve()
    output.mkdir(parents=True)
    index = affected.indexer.generate()
    runs = {name for name, entry in index.items() if entry['gate'].get('runs')}
    for path, expected in SELECTED.items():
        got = {entry['check'] for entry in affected.plan(changed=[path], index=index)['checks']}
        assert expected <= got, '%s selects %s, not %s' % (path, sorted(got), sorted(expected - got))
        assert expected <= runs, '%s: %s declare no gate runs' % (path, sorted(expected - runs))
    env = affected.indexer.run_environment()
    for image in FORWARDS:
        build = builds.get(image)
        if build is None:
            build = output / ('control-' + image)
            build_control(image, build, env)
        missing_definition(image, build, output / image, env)
    print(f'PASS: {len(SELECTED)} paths select their model checks and '
          f'{len(FORWARDS)} model images fail to link without {SYMBOL}')


if __name__ == '__main__':
    main()
