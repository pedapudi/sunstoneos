#!/usr/bin/env python3
"""Build the OS image and the input files of an application that runs compiled NPU graphs.

The OS image links no graph: the application reads its compiled graphs from the file /input/models of the bench volume
and gives them to the NPU at run time (ss_npu_open with a pack, or ss_npu_register_graph). This tool makes everything a
board run of such an application needs from three inputs, so that a run is reproducible from the repository and these
inputs:

  --app DIR      the application's source directory: host.py (the result decoder), its CMake application file and, when it
                 registers graphs itself, its NPU declaration (npu.json, or --npu). Its repository stays with its owner;
                 the tool only reads it.
  --graphs DIR   artifacts.json (name -> {model, inputs, references} files) and list.json ({"npu_models": [names]}): the compiled
                 graphs in the order the application registers them. They come from the application's own graph pipeline.
  --data PATH    the application's second input file, as a file or a directory that holds vectors.region.

It writes, under --out:

  pack/models.region   the compiled graphs, led by an index page (tools/npu-external-pack.py): "NMDL", version, count, then the
                       offset and length of each graph; the bench run's /input/models
  pack/vectors.region  a copy of --data; the bench run's /input/vectors
  npu.json             the NPU declaration (struct ss_npu_config): the application's, with those derived from the graphs:
                       slots and graphs are the count, graph_bytes the largest graph rounded up to whole pages, and
                       tensor_bytes the largest region the OS layout gives a graph's reads (its inputs) or writes (its memory
                       pool and outputs), from the OS's own decoder and layout (tools/npu_graph_layout.py). in_flight
                       defaults to --queue-depth. The image is built with it (cmake/npu-declaration.cmake,
                       SUNSTONE_NPU_DECLARATION). An application that gives the open the pack sizes its slots from the
                       graphs and does not read it.
  image/               the OS image (cfg.sh and CMake, as the integration gate builds), unless --no-build
  decoder-frozen.py    with --freeze-decoder: the decoder bound to this image (see below); the submit line uses it
  recipe.txt           the commands, to repeat the build and to submit

An application whose decoder must be bound to the image (its host.py offers --freeze-image ELF --decoder-output FILE, such as
apps/cpu-npu-concurrency: the decode needs the mode and the linked reference) is built with --freeze-decoder 'ARGS', the
arguments that bind it (for example '--mode 1'). The tool then runs host.py --freeze-image after the build and puts the frozen
decoder on the submit line. It refuses such an application without the option, because the unfrozen decoder fails at the
runner's decode after the board has run.

Example:

  tools/npu-app-image.py --app ~/git/mimus-worktrees/npu-encoder-port-1103/sunstoneos/apps/npu-encoder \\
      --graphs work/tE16 --data work/data/enc512/vectors.region --out build/encoder
"""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PAGE = 4096
CACHE = Path(os.environ.get('SUNSTONE_CACHE', Path.home() / '.cache/sunstoneos'))


def align(n):
    return -(-n // PAGE) * PAGE


def graph_bounds(artifacts, names):
    """(graph_bytes, tensor_bytes): the largest graph in whole pages, and the largest read or write region of any graph by the
    OS layout. The write region holds the graph's memory pool as well as its outputs: a graph registered after the open must
    fit regions of tensor_bytes (drivers/npu/a733_npu_runtime.c)."""
    sys.path.insert(0, str(ROOT / 'tools'))
    import npu_graph_layout
    paths = [Path(artifacts[name]['model']) for name in names]
    layout = npu_graph_layout.regions(paths)
    graph = max(p.stat().st_size for p in paths)
    tensor = max(max(r['read'], r['write']) for r in layout)
    return align(graph), align(tensor)


def pack(args, out):
    """The packed graphs and, in place of the packer's vectors, a copy of the data."""
    pack_dir = out / 'pack'
    subprocess.run([sys.executable, str(ROOT / 'tools/npu-external-pack.py'), '--artifacts', str(args.graphs / 'artifacts.json'),
                    '--models', str(args.graphs / 'list.json'), '--output', str(pack_dir)], check=True, capture_output=True)
    shutil.copyfile(args.data, pack_dir / 'vectors.region')
    return pack_dir / 'models.region', pack_dir / 'vectors.region'


def application_name(app):
    """The name the application registers (add_sunstone_application in its cmake/application.cmake), else its directory's."""
    found = re.search(r'add_sunstone_application\(\s*([a-z][a-z0-9-]*)', (app / 'cmake/application.cmake').read_text()
                      if (app / 'cmake/application.cmake').is_file() else '')
    return found.group(1) if found else app.name


def write_declaration(args, out, count, bounds):
    """The NPU declaration: the application's own, with those the graphs imply."""
    template = args.app / args.npu
    npu = json.loads(template.read_text()) if template.is_file() else {}
    npu.update(slots=count, graphs=count, graph_bytes=bounds[0], tensor_bytes=bounds[1])
    npu.setdefault('in_flight', args.queue_depth)
    npu.setdefault('links', 0)
    (out / 'npu.json').write_text(json.dumps(npu, indent=2) + '\n')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--app', type=Path, required=True)
    p.add_argument('--graphs', type=Path, required=True)
    p.add_argument('--data', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--npu', default='npu.json', help='the NPU declaration in --app')
    p.add_argument('--define', action='append', default=[], metavar='NAME=VALUE', help='an extra CMake cache entry for the image')
    p.add_argument('--freeze-decoder', metavar='ARGS', help="the arguments that bind the application's decoder to the image (host.py --freeze-image)")
    p.add_argument('--queue-depth', type=int, default=64)
    p.add_argument('--cfg', type=Path, default=CACHE / 'bin/cfg.sh', help='the host configuration script (cfg.sh SRC BUILD args...)')
    p.add_argument('--no-build', action='store_true', help='write the input files and the NPU declaration only')
    args = p.parse_args()
    args.app, args.graphs, args.out = args.app.resolve(), args.graphs.resolve(), args.out.resolve()
    if args.data.is_dir():
        args.data = args.data / 'vectors.region'
    if not args.data.is_file():
        raise SystemExit('no vectors file at ' + str(args.data))
    artifacts = json.loads((args.graphs / 'artifacts.json').read_text())
    names = json.loads((args.graphs / 'list.json').read_text())['npu_models']
    args.out.mkdir(parents=True, exist_ok=False)
    models, vectors = pack(args, args.out)
    bounds = graph_bounds(artifacts, names)
    write_declaration(args, args.out, len(names), bounds)
    name = application_name(args.app)
    freezable = '--freeze-image' in (args.app / 'host.py').read_text()
    if freezable and not args.freeze_decoder:
        raise SystemExit('the application decoder binds to the image (host.py --freeze-image): pass --freeze-decoder with its arguments, for example "--mode 1"')
    if args.freeze_decoder and not freezable:
        raise SystemExit('--freeze-decoder: the application decoder has no --freeze-image')
    image = args.out / 'image'
    configure = [str(args.cfg), str(ROOT), str(image),
                 '-DSUNSTONE_A733_OS=ON', '-DSUNSTONE_MIMUS_BOARD_APPLICATION=ON', '-DSUNSTONE_APPLICATION=' + name,
                 '-DSUNSTONE_APPLICATION_%s_ROOT=%s' % (name, args.app),
                 '-DSUNSTONE_NPU_DECLARATION=%s' % (args.out / 'npu.json'),
                 '-DSUNSTONE_MIMUS_WORKERS=2',
                 *('-D' + d for d in args.define)]
    build = ['cmake', '--build', str(image), '--target', 'sunstone-a733-os', '-j4']
    elf = image / 'sunstone-a733-os.elf'
    decoder = args.out / 'decoder-frozen.py' if args.freeze_decoder else args.app / 'host.py'
    freeze = [sys.executable, '-B', str(args.app / 'host.py'), '--freeze-image', str(elf), '--decoder-output', str(decoder),
              *shlex.split(args.freeze_decoder or '')]
    submit = [sys.executable, '-B', str(ROOT / 'tools/board.py'), 'submit', str(elf), '--kind', 'npu', '--port', 'PORT',
              '--decoder', str(decoder), '--restore-rails', '--input', 'models=%s' % models, '--input', 'vectors=%s' % vectors,
              '--hypothesis', 'TEXT', '--wait']
    (args.out / 'recipe.txt').write_text('\n'.join(' '.join(c) for c in (configure, build, *([freeze] if args.freeze_decoder else []), submit)) + '\n')
    print('%d graphs; models file %d bytes, graph_bytes %d, tensor_bytes %d' % (len(names), models.stat().st_size, *bounds))
    if args.no_build:
        return
    subprocess.run(configure, check=True)
    subprocess.run(build, check=True)
    if args.freeze_decoder:
        subprocess.run(freeze, check=True, stdout=subprocess.DEVNULL)
    print('image', elf)
    print('submit: see', args.out / 'recipe.txt')


if __name__ == '__main__':
    main()
