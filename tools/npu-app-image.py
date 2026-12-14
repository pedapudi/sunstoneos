#!/usr/bin/env python3
"""Build the OS image, the data regions and the session of an application that runs compiled NPU graphs.

The OS image links no graph: the application registers each compiled graph at run time (ss_npu_register_graph) from an input
region. This tool makes everything a board run of such an application needs from three inputs, so that a run is reproducible
from the repository and these inputs:

  --app DIR      the application's source directory: the NPU bounds template (npu.json, or --npu), host.py (the result decoder)
                 and its CMake application file. Its repository stays with its owner; the tool only reads it.
  --graphs DIR   artifacts.json (name -> {model, inputs, references} files) and list.json ({"npu_models": [names]}): the compiled
                 graphs in the order the application registers them. They come from the application's own graph pipeline.
  --data PATH    the application's second input, as a file or a directory that holds vectors.region.

It writes, under --out:

  pack/models.region   the compiled graphs, led by an index page (tools/npu-external-pack.py): "NMDL", version, count, then the
                       offset and length of each graph
  pack/vectors.region  a copy of --data
  npu.json             the session's NPU bounds (tools/session.py --npu): the template's, with those derived from the graphs:
                       slots and graphs are the count, graph_bytes the largest graph rounded up to whole pages, and
                       tensor_bytes the largest region the OS layout gives a graph's reads (its inputs) or writes (its memory
                       pool and outputs), from the OS's own decoder and layout (tools/npu_graph_layout.py). The same bound
                       serves a graph sealed at admission and one registered later. in_flight defaults to --queue-depth
  image/               the OS image (cfg.sh and CMake, as the integration gate builds), unless --no-build
  session/             tools/session.py build for that image, unless --no-build: the two files are the session's first two inputs, which
                       the application names by their index (models 0, vectors 1); the host places them from the start of the
                       application window and takes their digests
  decoder-frozen.py    with --freeze-decoder: the decoder bound to this image (see below); the session and the submit line use it
  recipe.txt           the commands, to repeat the build and to submit

The session's result size and devices are options of tools/session.py (--result-bytes, --device); pass them with
--session-args 'ARGS'. The application's own README names the values it needs. A session has no run time: a run that needs
longer than the runner's default limit is submitted with board.py --run-seconds.

An application whose decoder must be bound to the image (its host.py offers --freeze-image ELF --decoder-output FILE, such as
apps/cpu-npu-concurrency: the decode needs the mode and the linked reference) is built with --freeze-decoder 'ARGS', the
arguments that bind it (for example '--mode 1'). The tool then runs host.py --freeze-image after the build, builds the session
from the frozen decoder and puts it on the submit line. It refuses such an application without the option, because the unfrozen
decoder fails at the runner's decode (host-error at restore-rails) after the board has run.

Example:

  tools/npu-app-image.py --app ~/git/mimus-worktrees/npu-encoder-port-1103/sunstoneos/apps/npu-encoder \\
      --graphs work/tE16 --data work/data/enc512/vectors.region --out build/encoder
"""
import argparse
import importlib.util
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
    OS layout. The write region holds the graph's memory pool as well as its outputs: a graph registered after admission must
    fit regions of tensor_bytes (drivers/npu/a733_npu_runtime.c), and a sealed graph's inputs and outputs fit inside them."""
    sys.path.insert(0, str(ROOT / 'tools'))
    import npu_graph_layout
    paths = [Path(artifacts[name]['model']) for name in names]
    layout = npu_graph_layout.regions(paths)
    graph = max(p.stat().st_size for p in paths)
    tensor = max(max(r['read'], r['write']) for r in layout)
    return align(graph), align(tensor)


def pack(args, out):
    """The packed graphs and a copy of the data. The addresses in the packer's maps are those the host gives the session's
    first two inputs (tools/sunstone_abi.py place), so the packer runs once for the sizes and again with the addresses."""
    abi = ABI()
    pack_dir = out / 'pack'
    scratch = out / 'pack-scratch'

    def run(models_address, vectors_address):
        shutil.rmtree(scratch, ignore_errors=True)
        subprocess.run([sys.executable, str(ROOT / 'tools/npu-external-pack.py'), '--artifacts', str(args.graphs / 'artifacts.json'),
                        '--models', str(args.graphs / 'list.json'), '--models-address', hex(models_address),
                        '--vectors-address', hex(vectors_address), '--output', str(scratch)], check=True, capture_output=True)
        return (scratch / 'models.region').stat().st_size

    models_address = abi.WINDOW[0]
    models_bytes = run(models_address, models_address)
    vectors_address = abi.place([models_bytes, args.data.stat().st_size])[1]
    run(models_address, vectors_address)
    pack_dir.mkdir()
    shutil.move(str(scratch / 'models.region'), pack_dir / 'models.region')
    shutil.copy2(args.data, pack_dir / 'vectors.region')
    shutil.rmtree(scratch)
    return pack_dir / 'models.region', pack_dir / 'vectors.region'


def application_name(app):
    """The name the application registers (add_sunstone_application in its cmake/application.cmake), else its directory's."""
    found = re.search(r'add_sunstone_application\(\s*([a-z][a-z0-9-]*)', (app / 'cmake/application.cmake').read_text()
                      if (app / 'cmake/application.cmake').is_file() else '')
    return found.group(1) if found else app.name


def ABI():
    spec = importlib.util.spec_from_file_location('npu_app_image_abi', ROOT / 'tools/sunstone_abi.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_bounds(args, out, count, bounds):
    """The session's NPU bounds: the application's template, with those the graphs imply."""
    npu = json.loads((args.app / args.npu).read_text())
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
    p.add_argument('--npu', default='npu.json', help='the NPU bounds template in --app (tools/session.py --npu)')
    p.add_argument('--define', action='append', default=[], metavar='NAME=VALUE', help='an extra CMake cache entry for the image')
    p.add_argument('--freeze-decoder', metavar='ARGS', help="the arguments that bind the application's decoder to the image (host.py --freeze-image)")
    p.add_argument('--queue-depth', type=int, default=64)
    p.add_argument('--session-args', default='', metavar='ARGS',
                   help="more options for tools/session.py build, such as '--result-bytes 4096 --device gpu'")
    p.add_argument('--cfg', type=Path, default=CACHE / 'bin/cfg.sh', help='the host configuration script (cfg.sh SRC BUILD args...)')
    p.add_argument('--no-build', action='store_true', help='write the data and the NPU bounds only')
    args = p.parse_args()
    args.app, args.graphs, args.out = args.app.resolve(), args.graphs.resolve(), args.out.resolve()
    if args.data.is_dir():
        args.data = args.data / 'vectors.region'
    if not args.data.is_file():
        raise SystemExit('no vectors region at ' + str(args.data))
    artifacts = json.loads((args.graphs / 'artifacts.json').read_text())
    names = json.loads((args.graphs / 'list.json').read_text())['npu_models']
    args.out.mkdir(parents=True, exist_ok=False)
    models, vectors = pack(args, args.out)
    bounds = graph_bounds(artifacts, names)
    write_bounds(args, args.out, len(names), bounds)
    name = application_name(args.app)
    freezable = '--freeze-image' in (args.app / 'host.py').read_text()
    if freezable and not args.freeze_decoder:
        raise SystemExit('the application decoder binds to the image (host.py --freeze-image): pass --freeze-decoder with its arguments, for example "--mode 1"')
    if args.freeze_decoder and not freezable:
        raise SystemExit('--freeze-decoder: the application decoder has no --freeze-image')
    image, session = args.out / 'image', args.out / 'session'
    configure = [str(args.cfg), str(ROOT), str(image),
                 '-DSUNSTONE_A733_OS=ON', '-DSUNSTONE_MIMUS_BOARD_APPLICATION=ON', '-DSUNSTONE_APPLICATION=' + name,
                 '-DSUNSTONE_APPLICATION_%s_ROOT=%s' % (name, args.app),
                 '-DSUNSTONE_MIMUS_WORKERS=2',
                 *('-D' + d for d in args.define)]
    build = ['cmake', '--build', str(image), '--target', 'sunstone-a733-os', '-j4']
    elf = image / 'sunstone-a733-os.elf'
    decoder = args.out / 'decoder-frozen.py' if args.freeze_decoder else args.app / 'host.py'
    freeze = [sys.executable, '-B', str(args.app / 'host.py'), '--freeze-image', str(elf), '--decoder-output', str(decoder),
              *shlex.split(args.freeze_decoder or '')]
    make_session = [sys.executable, '-B', str(ROOT / 'tools/session.py'), 'build', str(elf), '--out', str(session),
                    '--npu', str(args.out / 'npu.json'), '--input', str(models), '--input', str(vectors),
                    '--decoder', str(decoder), *shlex.split(args.session_args)]
    # The returning admission refuses a session without the CPU clock grant (apps/os/admission.c); the grant needs no
    # performance service (--perf is for other images).
    make_session.append('--clock-grant')
    submit = [sys.executable, '-B', str(ROOT / 'tools/board.py'), 'submit', str(elf), '--kind', 'npu', '--port', 'PORT',
              '--template', str(session / 'template'), '--decoder', str(decoder if args.freeze_decoder else session / 'decoder.py'), '--restore-rails',
              '--input', str(models), '--input', str(vectors), '--hypothesis', 'TEXT', '--wait']
    (args.out / 'recipe.txt').write_text('\n'.join(' '.join(c) for c in (configure, build, *([freeze] if args.freeze_decoder else []), make_session, submit)) + '\n')
    print('%d graphs; models region %d bytes, graph_bytes %d, tensor_bytes %d' % (len(names), models.stat().st_size, *bounds))
    if args.no_build:
        return
    subprocess.run(configure, check=True)
    subprocess.run(build, check=True)
    if args.freeze_decoder:
        subprocess.run(freeze, check=True, stdout=subprocess.DEVNULL)
    subprocess.run(make_session, check=True)
    print('image', elf)
    print('submit: see', args.out / 'recipe.txt')


if __name__ == '__main__':
    main()
