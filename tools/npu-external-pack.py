#!/usr/bin/env python3
"""Pack compiled graphs into a graph pack, and their inputs and references into a vectors file.

The OS image links no graph: an application gives its compiled graphs to the NPU at run time from memory it filled, such as
a file of the bench volume (/input/NAME, tools/board.py --input NAME=PATH) that it read. The graph pack starts with an index
(apps/os/npu-graph-index.h): a 16-byte header (magic "NMDL", version, count) and then, for each graph in list order, its
byte offset from the start of the pack and its length (two little-endian u64). The graphs follow, each on a page. An
artifact entry {"copy_of": NAME} is a second registration of the earlier graph NAME: its index entry has length 0 and holds
NAME's position in the list instead of an offset, the pack holds no second copy of the graph, and the index is version 2.
Without copies the index is version 1.

  npu-external-pack.py --artifacts ARTIFACTS.json --models LIST.json --output DIR

It writes DIR/models.region (the pack, which ss_npu_open takes as its pack or the application registers graph by graph) and
DIR/vectors.region (each graph's inputs, then its references, each on a page, in list order).
"""
import argparse
import json
from pathlib import Path

PAGE = 4096
p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('--artifacts', type=Path, required=True)
p.add_argument('--models', type=Path, required=True)
p.add_argument('--output', type=Path, required=True)
a = p.parse_args()
paths = json.loads(a.artifacts.read_text())
names = json.loads(a.models.read_text())['npu_models']
a.output.mkdir(parents=True, exist_ok=False)


def align(n):
    return -(-n // PAGE) * PAGE


index_bytes = align(16 + 16 * len(names))
models, vectors = bytearray(index_bytes), bytearray()
index = []
for i, name in enumerate(names):
    files = paths[name]
    if 'copy_of' in files:
        original = names.index(files['copy_of'])
        assert original < i and 'copy_of' not in paths[names[original]], (name, 'a copy names an earlier graph')
        index.append((original, 0))
        continue
    blob = Path(files['model']).read_bytes()
    models += bytes(align(len(models)) - len(models))
    index.append((len(models), len(blob)))
    models += blob
    for key in ('inputs', 'references'):
        data = b''.join(Path(f).read_bytes() for f in files[key])
        vectors += bytes(align(len(vectors)) - len(vectors))
        vectors += data
version = 2 if any(size == 0 for _, size in index) else 1
models[:16] = b'NMDL' + version.to_bytes(4, 'little') + len(names).to_bytes(8, 'little')
for i, (offset, size) in enumerate(index):
    models[16 + 16 * i:32 + 16 * i] = offset.to_bytes(8, 'little') + size.to_bytes(8, 'little')
models += bytes(align(len(models)) - len(models))
vectors += bytes(align(len(vectors)) - len(vectors))
(a.output / 'models.region').write_bytes(models)
(a.output / 'vectors.region').write_bytes(vectors)
print('%d models (%d copies), %d bytes; vectors %d bytes' % (len(names), sum(size == 0 for _, size in index), len(models), len(vectors)))
