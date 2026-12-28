#!/usr/bin/env python3
"""Embed the authenticated input and reference tensors of every graph in a model list."""
import argparse
import hashlib
import importlib.util
import json
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def projection(cache, entry):
    """Prepare source parameters independently of the compiled reference graph."""
    refs = json.loads((ROOT / 'tools/npu-conformance-references.json').read_text())
    files = refs['models'][entry['name']]['reference']['files']

    def read(name, fmt):
        raw = (cache / files[name]['path']).read_bytes()
        if hashlib.sha256(raw).hexdigest() != files[name]['sha256']:
            raise ValueError(name + ': projection data differs from the pinned source')
        return struct.unpack('<' + fmt, raw)

    def scale(key):
        return struct.unpack('<f', struct.pack('<I', entry[key][0]['scale_bits']))[0]

    def f32(x):
        return struct.unpack('<f', struct.pack('<f', x))[0]

    xs, ys = scale('inputs'), scale('outputs')
    weights = read('w.i8', '30976b')
    ws = read('ws.f32', '176f')
    # Each rounding step occurs in binary32, as in the ONNX importer.
    bias = [round(f32(b / f32(xs * w))) for b, w in zip(read('bias.f32', '176f'), ws)]
    return (f'{{8,176,176,{xs.hex()}f,{ys.hex()}f,'
            '(const int8_t[]){' + ','.join(map(str, weights)) + '},'
            '(const int32_t[]){' + ','.join(map(str, bias)) + '},'
            '(const float[]){' + ','.join(w.hex() + 'f' for w in ws) + '}}')


def layernorm(width):
    """Replay tools/npu-graph-variants.py and verify the two ONNX initializers."""
    import numpy as np
    # Draws skipped in tools/npu-fixtures.json and SHA-256 of the original
    # fragment.onnx beta followed by gamma, both little-endian float32.
    skip, digest = {
        64: (3168, '497bd63318624849d80f7502ee9950c60172a9de6f1eba3d33d57717ca08a3fa'),
        176: (0, '48eb71b1f98727e1b79d44ceb84f60ce3bbe0718de77a05902e1efb1241ef5f7'),
    }[width]
    rng = np.random.default_rng(7)
    rng.standard_normal(skip)
    gamma = 1 + 0.1 * rng.standard_normal(width)
    beta = 0.1 * rng.standard_normal(width)
    values = np.concatenate((beta, gamma)).astype('<f4')
    if hashlib.sha256(values.tobytes()).hexdigest() != digest:
        raise ValueError(f'ln{width}: parameters differ from the pinned source')
    return '{' + ','.join(float(x).hex() + 'f' for x in values) + '}'


p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--artifacts', type=Path, required=True)
p.add_argument('--models', type=Path, required=True)
p.add_argument('--output', type=Path, required=True)
p.add_argument('--runtime-models', type=Path, help='a model list whose graphs the application registers at run time')
p.add_argument('--compile-cache', type=Path, help='source parameters for the on-board compiler check')
a = p.parse_args()
spec = importlib.util.spec_from_file_location('graph_catalogue', ROOT / 'tools/npu-catalogue.py')
catalogue = importlib.util.module_from_spec(spec)
spec.loader.exec_module(catalogue)
# The OS image links no graph: an empty list of linked models is the normal case, and every graph is a run-time one.
entries = catalogue.application_models([a.models]) if json.loads(a.models.read_text()).get('npu_models') else []
artifacts = json.loads(a.artifacts.read_text())
text = '#include "vectors.h"\n'
rows = []
for number, entry in enumerate(entries):
    files = artifacts[entry['name']]
    blobs = {}
    for kind, paths, tensors in (('input', files['inputs'], entry['inputs']), ('reference', files['references'], entry['outputs'])):
        if len(paths) != len(tensors):
            raise ValueError(entry['name'] + ': vector tensor count differs')
        data = b''
        for path, tensor in zip(paths, tensors):
            raw = Path(path).read_bytes()
            expected = tensor['reference']
            if len(raw) != expected['bytes'] or hashlib.sha256(raw).hexdigest() != expected['sha256']:
                raise ValueError(entry['name'] + ': vector differs from its authenticated catalogue data')
            data += raw
        if not 0 < len(data) <= 1024 * 1024:
            raise ValueError(entry['name'] + ': vector size outside the SDK window')
        blobs[kind] = data
        text += f'static const uint8_t {kind}_{number}[{len(data)}]={{' + ','.join(map(str, data)) + '};\n'
    rows.append(f'{{{json.dumps(entry["name"])},input_{number},sizeof(input_{number}),reference_{number},sizeof(reference_{number})}}')
text += 'const struct npu_graph_vector npu_graph_vectors[]={' + ','.join(rows) + '};\n'
text += f'const unsigned npu_graph_count={len(entries)}u;\n'
# Graphs for run-time registration: the model bytes are embedded too (the OS image links no entry for them).
runtime_rows = []
model_numbers = {}
parameters = '{0}'
runtime_names = set()
if a.runtime_models:
    for number, entry in enumerate(catalogue.application_models([a.runtime_models])):
        runtime_names.add(entry['name'])
        files = artifacts[entry['name']]
        if a.compile_cache and entry['name'] == 'linear-i16-per-row':
            parameters = projection(a.compile_cache, entry)
        model = Path(files['model']).read_bytes()
        if len(model) != entry['model']['bytes'] or hashlib.sha256(model).hexdigest() != entry['model']['sha256']:
            raise ValueError(entry['name'] + ': model differs from its catalogue data')
        # Aliased slots register the same immutable graph separately.
        model_number = model_numbers.setdefault(entry['model']['sha256'], number)
        if model_number == number:
            text += f'static const uint8_t runtime_model_{number}[{len(model)}]={{' + ','.join(map(str, model)) + '};\n'
        data = {}
        for kind, paths, tensors in (('input', files['inputs'], entry['inputs']), ('reference', files['references'], entry['outputs'])):
            if len(paths) != len(tensors):
                raise ValueError(entry['name'] + ': vector tensor count differs')
            data[kind] = b''
            for path, tensor in zip(paths, tensors):
                raw = Path(path).read_bytes()
                if len(raw) != tensor['reference']['bytes'] or hashlib.sha256(raw).hexdigest() != tensor['reference']['sha256']:
                    raise ValueError(entry['name'] + ': vector differs from its authenticated catalogue data')
                data[kind] += raw
            text += f'static const uint8_t runtime_{kind}_{number}[{len(data[kind])}]={{' + ','.join(map(str, data[kind])) + '};\n'
        runtime_rows.append('{{%s,runtime_input_%d,sizeof(runtime_input_%d),runtime_reference_%d,sizeof(runtime_reference_%d)},runtime_model_%d,sizeof(runtime_model_%d)}' % (
            json.dumps(entry['name']), number, number, number, number, model_number, model_number))
text += 'const struct npu_graph_runtime npu_graph_runtime[]={' + (','.join(runtime_rows) or '{{0}}') + '};\n'
text += f'const unsigned npu_graph_runtime_count={len(runtime_rows)}u;\n'
if a.compile_cache:
    text += '#include "linear.h"\nconst struct npu_linear npu_graph_projection = ' + parameters + ';\n'
    for width in (64, 176):
        values = layernorm(width) if f'graph-ln{width}' in runtime_names else '{0}'
        text += f'const float npu_graph_ln{width}[] = {values};\n'
a.output.write_text(text)
