#!/usr/bin/env python3
"""Prepare resident aliases for a queue image.

SUNSTONE_NPU_MODEL_DB selects the resulting database at build time. By default each name points
to the same reviewed artifact. --long-join repeats the ReLU operation inside each graph so that
joining two linked slots requires a second command fetch. Both slots use the original vectors."""
import argparse
import copy
import hashlib
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--graph')
p.add_argument('--count', type=int)
p.add_argument('--long-join', action='store_true', help='repeat the activation within each of two graph-relu slots')
p.add_argument('--artifacts', type=Path, required=True, help='the artifact paths of the reviewed graphs')
p.add_argument('--output', type=Path, required=True, help='a directory for models.json, artifacts.json and list.json')
a = p.parse_args()
if a.graph is None:
    a.graph = 'graph-relu' if a.long_join else 'graph-add'
if a.count is None:
    a.count = 2 if a.long_join else 31
if a.long_join and (a.graph != 'graph-relu' or a.count != 2):
    p.error('--long-join needs --graph graph-relu and two slots')
if not 1 <= a.count <= 31:
    p.error('the command mask allows 1 to 31 slots')
database = json.loads((ROOT / 'tools/npu-fixtures.json').read_text())
entry = next(m for m in database['models'] if m['name'] == a.graph)
artifacts = json.loads(a.artifacts.read_text())
a.output.mkdir(parents=True, exist_ok=True)
if a.long_join:
    sys.path.insert(0, str(ROOT / 'tools'))
    import nbg_fixture
    import npu_graph_layout
    data = Path(artifacts[a.graph]['model']).read_bytes()
    if hashlib.sha256(data).hexdigest() != entry['model']['sha256']:
        p.error('the activation differs from the reviewed graph')
    model = a.output.resolve() / 'long-relu.nb'
    data = nbg_fixture.long_relu(data)
    model.write_bytes(data)
    entry['model'] = {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
    artifacts[a.graph]['model'] = str(model)
    layout, = npu_graph_layout.regions([model])
    # The sequence removes 32 bytes of completion from the first part.
    size = layout['command']
    if not size <= 524280 < 2 * size - 32:
        p.error('the pair must cross a fetch with each graph fitting one fetch')
    declaration = json.loads(Path(__file__).with_name('npu-joined.json').read_text())
    declaration.update(slots=2, graphs=2, graph_bytes=len(data), tensor_bytes=max(layout['read'], layout['write']))
    (a.output / 'npu.json').write_text(json.dumps(declaration, indent=2) + '\n')
    print('Each part has', size, 'command bytes')
names = ['%s-%02d' % (a.graph, i) for i in range(a.count)]
database['models'] = [dict(copy.deepcopy(entry), name=n) for n in names]
(a.output / 'models.json').write_text(json.dumps(database, indent=1) + '\n')
(a.output / 'artifacts.json').write_text(json.dumps({n: artifacts[a.graph] for n in names}, indent=1) + '\n')
(a.output / 'list.json').write_text(json.dumps({'npu_models': names}, indent=1) + '\n')
print(len(names), 'names for', a.graph)
