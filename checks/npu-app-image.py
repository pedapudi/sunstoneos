#!/usr/bin/env python3
"""tools/npu-app-image.py packs graphs and writes the input files and NPU declaration of an NPU application.

The tool is run with --no-build on a synthetic application with compiled graphs: graph-add and graph-relu of the test graphs
and shufflenet-v2-published, the graph the CPU/NPU diagnostic registers. The check reads the models region back through its
index, compares every graph with its source, and requires the data to be copied whole and the NPU declaration
(npu.json) to be those the graphs imply: the count, the largest graph in whole pages, and tensor_bytes the largest read or write region of the OS
layout. For shufflenet that is its write region, the 1,093,632-byte memory pool and the 4,096-byte output (1,097,728 bytes),
which is also what apps/cpu-npu-concurrency/npu.json states; graph-add and graph-relu alone give 16,384 (graph-add's
two inputs). The image is configured with that declaration and the bench run names both files as inputs. A changed
graph or data file must change its packed file.
"""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ('drivers/npu',
                'tools/npu-app-image.py', 'tools/npu-external-pack.py', 'tools/npu_graph_layout.py', 'tools/npu_graph_layout.c',
                'drivers/npu/nbg_model.c', 'drivers/npu/nbg_assembly.c', 'apps/cpu-npu-concurrency/npu.json')
GATE_RUNS = [['--output', '{output}', '--graphs', '{fixture:npu-graphs}', '--catalogue', '{cache}/inputs/npu-board/session-artifacts.json']]
PAGE = 4096
CACHE = Path.home() / '.cache/sunstoneos'

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--output', type=Path, required=True)
p.add_argument('--graphs', type=Path, default=CACHE / 'build/npu-graph-variants', help='the test graphs (artifacts.json)')
p.add_argument('--catalogue', type=Path, default=CACHE / 'inputs/npu-board/session-artifacts.json',
               help='the artifacts of shufflenet-v2-published')
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=True)


def tool(app, graphs, data, out, *extra, check=True):
    return subprocess.run([sys.executable, str(ROOT / 'tools/npu-app-image.py'), '--app', str(app), '--graphs', str(graphs), '--data', str(data),
                           '--out', str(out), '--no-build', *extra], check=check, capture_output=True, text=True)


app, graphs = a.output / 'app', a.output / 'graphs'
app.mkdir()
graphs.mkdir()
(app / 'host.py').write_text('# decoder\n')
(app / 'npu.json').write_text(json.dumps({'slots': 1, 'in_flight': 8, 'graphs': 1, 'links': 0}))
tests = json.loads((a.graphs / 'artifacts.json').read_text())
sources = [tests['graph-add'], tests['graph-relu'], json.loads(a.catalogue.read_text())['shufflenet-v2-published']]
artifacts, names = {}, []
for i, source in enumerate(sources):
    name = 'g%d' % i
    names.append(name)
    model = graphs / (name + '.nb')
    model.write_bytes(Path(source['model']).read_bytes())
    artifacts[name] = {'model': str(model), 'inputs': source['inputs'], 'references': source['references']}
(graphs / 'artifacts.json').write_text(json.dumps(artifacts))
(graphs / 'list.json').write_text(json.dumps({'npu_models': names}))
sizes = [Path(artifacts[n]['model']).stat().st_size for n in names]
data = a.output / 'vectors.region'
data.write_bytes(bytes(range(256)) * 64)

out = a.output / 'out'
tool(app, graphs, data, out)
models = (out / 'pack/models.region').read_bytes()
magic, version, count = struct.unpack_from('<4sIQ', models)
assert (magic, version, count) == (b'NMDL', 1, 3), (magic, version, count)
for i, graph in enumerate(sizes):
    offset, length = struct.unpack_from('<QQ', models, 16 + 16 * i)
    assert offset % PAGE == 0 and length == graph and models[offset:offset + length] == Path(artifacts[names[i]]['model']).read_bytes(), i
assert (out / 'pack/vectors.region').read_bytes() == data.read_bytes() and not (out / 'manifest.json').exists()
npu = json.loads((out / 'npu.json').read_text())
assert (npu['slots'], npu['graphs'], npu['in_flight'], npu['links']) == (3, 3, 8, 0), npu
assert sizes[2] == 964224 and npu['graph_bytes'] == 966656 and npu['tensor_bytes'] == 1097728, npu
diagnostic = json.loads((ROOT / 'apps/cpu-npu-concurrency/npu.json').read_text())
assert diagnostic['tensor_bytes'] == npu['tensor_bytes'] and diagnostic['graph_bytes'] >= npu['graph_bytes'], diagnostic
# Without shufflenet the largest region is graph-add's two inputs, 16,384 bytes in whole pages.
(graphs / 'list.json').write_text(json.dumps({'npu_models': names[:2]}))
tool(app, graphs, data, a.output / 'small')
small = json.loads((a.output / 'small/npu.json').read_text())
assert (small['graphs'], small['tensor_bytes']) == (2, 16384), small
(graphs / 'list.json').write_text(json.dumps({'npu_models': names}))
recipe = (out / 'recipe.txt').read_text().splitlines()
assert len(recipe) == 3, recipe
assert '-DSUNSTONE_APPLICATION_app_NPU_DECLARATION=%s' % (out.resolve() / 'npu.json') in recipe[0], recipe[0]
assert ('--input models=%s' % (out.resolve() / 'pack/models.region') in recipe[2] and
        '--input vectors=%s' % (out.resolve() / 'pack/vectors.region') in recipe[2]), recipe[2]

# a changed graph or data file changes its packed file
relu = (graphs / 'g1.nb').read_bytes()
(graphs / 'g1.nb').write_bytes(Path(tests['graph-sub']['model']).read_bytes())
tool(app, graphs, data, a.output / 'out2')
assert (a.output / 'out2/pack/models.region').read_bytes() != models
(graphs / 'g1.nb').write_bytes(relu)
data.write_bytes(bytes(reversed(data.read_bytes())))
tool(app, graphs, data, a.output / 'out3')
assert (a.output / 'out3/pack/vectors.region').read_bytes() == data.read_bytes() != (out / 'pack/vectors.region').read_bytes()
assert (a.output / 'out3/pack/models.region').read_bytes() == models

# an application whose decoder binds to the image: the recipe freezes it and submits the frozen decoder; the unfrozen form is refused
(app / 'host.py').write_text('# decoder\n# host.py --freeze-image ELF --decoder-output FILE --mode N\n')
unfrozen = tool(app, graphs, data, a.output / 'unfrozen', check=False)
assert unfrozen.returncode != 0 and '--freeze-decoder' in unfrozen.stderr, unfrozen
tool(app, graphs, data, a.output / 'frozen', '--freeze-decoder', '--mode 1')
lines = (a.output / 'frozen/recipe.txt').read_text().splitlines()
assert len(lines) == 4, lines
frozen = str(a.output.resolve() / 'frozen/decoder-frozen.py')
assert '--freeze-image' in lines[2] and '--mode 1' in lines[2] and '--decoder-output ' + frozen in lines[2], lines[2]
assert '--decoder ' + frozen in lines[3], lines[3]
(app / 'host.py').write_text('# decoder\n')
print('PASS NPU application image tool: index, data, declaration, recipe and sensitivity to the graphs and the data')
# A duplicate can have different test inputs and its own later alias.
# Only the queue format can share the immutable graph storage.
artifacts['same'] = dict(artifacts['g0'], inputs=artifacts['g1']['inputs'])
artifacts['alias'] = {'copy_of': 'same'}
(graphs / 'artifacts.json').write_text(json.dumps(artifacts))
for version, order in ((1, ['g0', 'same']), (2, ['g0', 'same', 'alias'])):
    dest = a.output / f'sharing-{version}'
    (graphs / 'list.json').write_text(json.dumps({'npu_models': order}))
    subprocess.run([sys.executable, str(ROOT / 'tools/npu-external-pack.py'),
                    '--artifacts', str(graphs / 'artifacts.json'), '--models', str(graphs / 'list.json'),
                    '--output', str(dest)], check=True)
    packed = (dest / 'models.region').read_bytes()
    assert struct.unpack_from('<4sIQ', packed) == (b'NMDL', version, len(order))
    assert len(packed) == PAGE * (4 - version)  # graph-add fits one page
    assert struct.unpack_from('<QQ', packed, 32) == ((2 * PAGE, sizes[0]) if version == 1 else (0, 0))
    if version == 2:
        assert struct.unpack_from('<QQ', packed, 48) == (0, 0)
        assert (dest / 'vectors.region').read_bytes() == (a.output / 'sharing-1/vectors.region').read_bytes()
