#!/usr/bin/env python3
"""Prepare resident aliases for a queue image.

SUNSTONE_NPU_MODEL_DB selects the resulting database at build time. By default each name points
to the same reviewed artifact. --long-join repeats each operation so that joining the two slots
requires a second command fetch. Choose graph-relu for two ReLUs or graph-swish for Swish followed by multiply."""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--graph')
p.add_argument('--count', type=int)
p.add_argument('--long-join', action='store_true', help='prepare a pair spanning two command fetches')
p.add_argument('--artifacts', type=Path, required=True, help='the artifact paths of the reviewed graphs')
p.add_argument('--output', type=Path, required=True, help='a directory for models.json, artifacts.json and list.json')
a = p.parse_args()
if a.graph is None:
    a.graph = 'graph-relu' if a.long_join else 'graph-add'
if a.count is None:
    a.count = 2 if a.long_join else 31
if a.long_join and (a.graph not in ('graph-relu', 'graph-swish') or a.count != 2):
    p.error('--long-join needs graph-relu or graph-swish and two slots')
if not 1 <= a.count <= 31:
    p.error('the command mask allows 1 to 31 slots')
database = json.loads((ROOT / 'tools/npu-fixtures.json').read_text())
entries = {m['name']: m for m in database['models']}
artifacts = json.loads(a.artifacts.read_text())
a.output.mkdir(parents=True, exist_ok=True)
graphs = [a.graph] * a.count


def digest(data):
    return {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}


if a.long_join:
    sys.path.insert(0, str(ROOT / 'tools'))
    import nbg_fixture
    import npu_graph_layout
    if a.graph == 'graph-swish':
        graphs[1] = 'graph-mul'
        # Swish writes Q13. Multiplying by -2 in Q12 and storing in Q12
        # negates the signed codes without rounding or saturation.
        source = entries[a.graph]['outputs'][0]
        mul = entries['graph-mul']
        tensors = [source, *mul['inputs'], *mul['outputs']]
        if [t['fixed_position'] for t in tensors] != [13, 13, 12, 12] or any(
                (t['format'], t['quantization'], t['dimensions']) != (5, 1, source['dimensions']) for t in tensors):
            p.error('the pair needs aligned signed 16-bit fixed-point tensors')
        files = artifacts['graph-mul']
        reference, = artifacts[a.graph]['references']
        raw = Path(reference).read_bytes()
        if digest(raw) != source['reference']:
            p.error('the Swish reference differs from the reviewed vector')
        codes = struct.unpack('<%dh' % (len(raw) // 2), raw)
        if not -32768 < min(codes) < 0 < max(codes):
            p.error('the Swish codes must include both signs and permit exact negation')
        files['inputs'][0] = reference
        mul['inputs'][0]['reference'] = source['reference']
        factor = struct.pack('<h', -2 << 12) * len(codes)
        product = struct.pack('<%dh' % len(codes), *(-x for x in codes))
        for name, data, paths, tensors, index in (
                ('factor', factor, files['inputs'], mul['inputs'], 1),
                ('product', product, files['references'], mul['outputs'], 0)):
            path = a.output.resolve() / (name + '.bin')
            path.write_bytes(data)
            paths[index] = str(path)
            tensors[index]['reference'] = digest(data)

    for graph in dict.fromkeys(graphs):
        data = Path(artifacts[graph]['model']).read_bytes()
        if digest(data) != entries[graph]['model']:
            p.error(graph + ' differs from the reviewed graph')
        model = a.output.resolve() / ('long-' + graph.removeprefix('graph-') + '.nb')
        data = nbg_fixture.long_graph(data, entries[graph])
        model.write_bytes(data)
        entries[graph]['model'] = digest(data)
        artifacts[graph]['model'] = str(model)
    layouts = npu_graph_layout.regions([artifacts[g]['model'] for g in graphs])
    # The sequence removes 32 bytes of completion from the first part.
    sizes = [layout['command'] for layout in layouts]
    if not max(sizes) <= 524280 < sum(sizes) - 32:
        p.error('the pair must cross a fetch with each graph fitting one fetch')
    declaration = json.loads(Path(__file__).with_name('npu-joined.json').read_text())
    declaration.update(slots=2, graphs=2, graph_bytes=max(entries[g]['model']['bytes'] for g in graphs),
                       tensor_bytes=max(max(layout['read'], layout['write']) for layout in layouts))
    (a.output / 'npu.json').write_text(json.dumps(declaration, indent=2) + '\n')
    print('Command bytes per part:', *sizes)
slots = {'%s-%02d' % (graph, i): graph for i, graph in enumerate(graphs)}
database['models'] = [dict(entries[g], name=n) for n, g in slots.items()]
(a.output / 'models.json').write_text(json.dumps(database, indent=1) + '\n')
(a.output / 'artifacts.json').write_text(json.dumps({n: artifacts[g] for n, g in slots.items()}, indent=1) + '\n')
(a.output / 'list.json').write_text(json.dumps({'npu_models': list(slots)}, indent=1) + '\n')
print(len(slots), 'slots for', *dict.fromkeys(graphs))
