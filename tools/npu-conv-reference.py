"""Verify single and dual convolution fixtures inside the pinned SDK."""
import hashlib
import json
from pathlib import Path
import struct
import sys

import numpy as np
import yaml


def verify(directory, dual):
    export = directory / 'export_nbg_unify'
    model = (export / 'network_binary.nb').read_bytes()
    if struct.unpack_from('<4sII', model) != (b'VPMN', 0x20000, 0x1000003b):
        raise ValueError('unexpected NBG version or target')
    table = directory / ('dual.quantize' if dual else 'conv3x3_uint8.quantize')
    params = yaml.safe_load(table.read_text())['quantize_parameters']
    quantization = params['@attach_output' + ('0' if dual else '') + '/out0_0:out0']
    kind = quantization['qtype']
    dtype = {'u8': np.uint8, 'i8': np.int8}[kind]
    if dual:
        weights = [v['quantizer'] for k, v in params.items() if k.endswith(':weight')]
        expected = 'asymmetric_affine' if kind == 'u8' else 'perchannel_symmetric_affine'
        if weights != [expected, expected]:
            raise ValueError('unexpected weight quantization')
    elif kind != 'u8':
        raise ValueError('expected unsigned convolution')
    errors = []
    for i in range(2 if dual else 1):
        suffix = str(i) if dual else ''
        for role, source in [('input', 'input'), ('output', 'expected')]:
            raw = np.load(directory / (source + suffix + '.npy'), allow_pickle=False)
            prefix = ('input' if role == 'input' else 'attach_output') + suffix
            stem = 'iter_0_' + prefix + '_*_out0_' + '_'.join(map(str, raw.shape))
            floating, = (directory / 'float-reference').glob(stem + '.tensor')
            codes, = (directory / 'quantized-reference').glob(stem + '.qnt.tensor')
            pattern = f'input_{i}.dat' if role == 'input' else f'output{i}_*.dat'
            binary, = export.glob(pattern)
            if not np.isfinite(raw).all() or not np.array_equal(np.loadtxt(floating).ravel(), raw.ravel()):
                raise ValueError(f'{role} {i} differs from exact float reference')
            actual = np.fromfile(binary, dtype=dtype)
            if actual.size != raw.size or not np.array_equal(actual, np.loadtxt(codes).ravel()):
                raise ValueError(f'{role} {i} differs from compiler codes')
            if role == 'output':
                q = params[f'@attach_output{suffix}/out0_{i}:out0']
                scale, zero = q['scale'], q['zero_point']
                if (q['qtype'] != kind or not np.isfinite(scale) or scale <= 0 or not isinstance(zero, int)
                        or not np.iinfo(dtype).min <= zero <= np.iinfo(dtype).max):
                    raise ValueError('invalid output quantization')
                error = (actual.astype(np.float64) - zero) * scale - raw.ravel()
                errors.append(float(np.abs(error).max()))
    return dict(result='pass', nbg_sha256=hashlib.sha256(model).hexdigest(), max_float_errors=errors)


if __name__ == '__main__':
    root = Path(sys.argv[1])
    result = verify(root, (root / 'dual.quantize').is_file())
    with Path(sys.argv[2]).open('x') as report:
        json.dump(result, report, indent=2)
    print('PASS exact float values and quantized simulator bytes')
