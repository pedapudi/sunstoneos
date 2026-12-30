#!/usr/bin/env python3
"""Compare source-built graphs and raw outputs with existing independent references."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import nbg_fixture
sys.path.insert(0, str(ROOT / 'tools/npu'))
from graph_pack import sections_of

CHECK_INPUTS = ('tools/npu', 'tools/nbg_fixture.py', 'tools/npu-fixtures.json', 'tools/npu-models.json',
                'apps/os/npu-graph-index.c', 'apps/os/npu-graph-index.h',
                'drivers/npu/nbg_model.c', 'drivers/npu/nbg_checksum.c', 'include/nbg_crc.h', 'drivers/npu/nbg_relocation.c',
                'drivers/storage/storage_digest.c', 'include/a733_storage_digest.h',
                'drivers/npu/nbg_assembly.c', 'drivers/npu/nbg_command.h', 'include/nbg_model.h',
                'include/nbg_assembly.h', 'include/nbg_matmul.h', 'include/nbg_pointwise.h', 'include/nbg_image.h', 'include/nbg_checksum.h', 'include/nbg_relocation.h',
                'apps/npu-graphs/compile.c', 'apps/npu-graphs/models-compile.json')
GATE_RUNS = [['--output', '{output}', '--graphs', '{fixture:npu-graphs}']]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', required=True, type=Path)
parser.add_argument('--graphs', required=True, type=Path)
args = parser.parse_args()
work = args.output.resolve()
subprocess.run(['make', '-s', '-C', str(ROOT / 'tools/npu'), 'BUILD=' + str(work)], check=True)
graph = work / 'test.nb'


def run(*command, data=b'', reject=False):
    r = subprocess.run([work / 'npucc', *map(str, command)], input=data, capture_output=True)
    assert r.returncode == int(reject), (command, r.stderr)
    if reject:
        assert not r.stdout, command
    return r.stdout


def norm_params(cols, skip=0):
    # Same drawing order as npu-graph-variants.py. The compiler takes beta first.
    rng = np.random.default_rng(7)
    rng.standard_normal(skip)
    gamma = 1 + 0.1 * rng.standard_normal(cols)
    beta = 0.1 * rng.standard_normal(cols)
    return np.concatenate((beta, gamma)).astype('<f4').tobytes()


fixtures = json.loads((ROOT / 'tools/npu-fixtures.json').read_text())
for case in fixtures['graphs']:
    name, kind = case['name'], case['kind']
    folder = args.graphs / name
    params = b''
    if kind == 'mm':
        command = ['matmul', case['batch'], case['rows'], case['inner'], case['cols'], 13, 12, 10]
    elif kind == 'gather':
        # Gather, Pad and Resize use the defaults in tools/npu-shader-variants.py.
        command = [kind, 32, 64, 4]
        params = struct.pack('<4i', 3, 1, 7, 5)
    elif kind in ('pad', 'resize'):
        command = [kind, 8, 8, 4]
    else:
        if kind == 'chain':
            op = (case.get('first', 'Mul') + '-' + case.get('second', 'Add')).lower()
            if case.get('swap'):
                op += '-rhs'
        else:
            op = case.get('op', kind).lower()
            op = {'sm': 'softmax', 'ln': 'layernorm'}.get(op, op)
        if op in ('exp', 'sin'):
            op += '-reference'
        command = [op, case['rows'], case['width']]
        if op in ('relu', 'glu'):
            command.append(13 if name in ('relu', 'glu') else 12)
        if kind == 'ln':
            command.extend((13, 13))
            params = norm_params(case['width'], case.get('skip', 0))
    nb = run('compile', *command, data=params)
    assert nb == (folder / 'export_nbg_unify/network_binary.nb').read_bytes(), name
    graph.write_bytes(nb)
    inputs = b''.join(p.read_bytes() for p in sorted(folder.glob('input*.bin')))
    assert run('emulate', graph, data=inputs) == (folder / 'reference0.bin').read_bytes(), name
    if name == 'sm64':
        # Reduction order changes the rounding of the second probability.
        row = [-17/65536, -15/65536] + [0]*30 + [-9.015625]*12 + [-16]*20
        result = run('emulate', graph, data=struct.pack('<64e', *row)*16)
        assert struct.unpack('<1024H', result)[1::64] == (0x2800,)*16

# Both ports keep their shape. Test ties in both directions, saturation
# and the SP's signed zero when a small negative result is flushed.
graph.write_bytes(run('compile', 'convert', 2, 1, 1, 4, 'f16', 'q12'))
half = struct.pack('<8e', -9, -1.5/4096, -0.0, 0.5/4096, 1.5/4096, 2.5/4096, 1, 9)
for cmd in [('emulate',), ('emulate-binary', 8)]:
    assert run(*cmd, graph, data=half) == struct.pack('<8h', -32768, -2, 0, 0, 2, 2, 4096, 32767)
graph.write_bytes(run('compile', 'convert', 6, 'q16', 'f16'))
fixed = struct.pack('<6h', -1, 1, 4, 2049, 2051, 32767)
assert run('emulate', graph, data=fixed) == struct.pack('<6e', -0., 0., 4/65536, 2048/65536, 2052/65536, .5)
clamped = run('compile', 'relu', 6, 'q16', 'f16')
graph.write_bytes(clamped)
assert run('emulate', graph, data=fixed) == struct.pack('<6e', 0., 0., 4/65536, 2048/65536, 2052/65536, .5)
graph.write_bytes(nbg_fixture.rewrite(clamped, lambda s: struct.pack_into('<f', s[nbg_fixture.NN], 30*4, -1)))
run('emulate', graph, data=fixed, reject=True)
run('compile', 'convert', 1, 'f16', 'q113', reject=True)

# Compare signed activation knots at -1, 0 and +1 across two scales.
x = np.arange(-1, 2, dtype=np.float64)
sig = 1 / (1 + np.exp(-x))
for op, y in [('sigmoid', sig), ('swish', x * sig), ('tanh', np.tanh(x))]:
    graph.write_bytes(run('compile', op, 3, 'q11', 'q13'))
    actual = run('emulate', graph, data=(2048 * x).astype('<i2').tobytes())
    assert actual == np.rint(8192 * y).astype('<i2').tobytes()
run('compile', 'swish', 3, 'q11', 'q16', reject=True)

# Share a rounded product across two branches. A product just below
# the smallest normal rounds up at the midpoint. Overflow keeps its sign.
x = np.array([2**-14, 2**-14, 65504, -1 - 2**-10, -1.125, 2**-15, -0., .75, 0], dtype='<f2')
y = np.array([1-2**-11, 1-2**-10, -2., 1-2**-11, 2.25, 4., -1., -3.25, 7], dtype='<f2')
graph.write_bytes(run('compile', 'expression', 2, 1, len(x),
                      'mul', 0, 1, 'sub', 2, 0, 'max', 2, 3))
assert b'operations=2 pool=0' in run('inspect', graph)  # INIT and one shader.
expected = struct.pack('<9e', 2**-14, 0., -65504, 2**-10, -1.40625, 0., 0., -2.4375, 0.)
assert run('emulate', graph, data=x.tobytes() + y.tobytes()) == expected
run('compile', 'expression', 2, 1, 8, 'add', 0, 2, reject=True)

# Keep binary32 intermediates across a comparison and selection.
# A733 compares and multiplies subnormal inputs as signed zeros.
x = np.array([2**-149, -2**-149, 1 + 2**-23, -2**30, 1.25], dtype='<f4')
y = np.array([1., 1., 1., 2., -2.], dtype='<f4')
graph.write_bytes(run('compile', 'expression-f32', 2, 1, len(x), 'mul', 0, 1,
                      'gt', 2, 1, 'sign', 2, 'where', 3, 2, 4))
assert run('emulate', graph, data=x.tobytes() + y.tobytes()) == struct.pack('<5f', 0., 0., 1 + 2**-23, -1., -1.)
run('compile', 'expression-f32', 2, 1, 8, 'add', 0, 1, 'where', 2, 0, 1, reject=True)
run('compile', 'expression-f32', 1, 1, 2**30, 'neg', 0, reject=True)

# One image holds a column, another a row. Each output reads both
# directly, including the final unaligned lane.
c = np.arange(5, dtype='<f4')[:, None]
r = np.arange(7, dtype='<f4')
graph.write_bytes(run('compile', 'expression-f32', 2, 2, 5, 7, 'read', 2, 5, 1, 1, 7, 'sub', 0, 1))
assert run('emulate', graph, data=c.tobytes() + r.tobytes()) == (c - r).tobytes()
run('compile', 'expression-f32', 1, 3, 5, 7, 2, 'read', 3, 5, 1, 2, 'neg', 0, reject=True)

# The unused last sum overflows, but both exclusive outputs are finite.
graph.write_bytes(run('compile', 'cumsum', 'f32', 0, 0, 1, 2))
x = np.array([3e38, 3e38], '<f4')
assert run('emulate', graph, data=x.tobytes()) == np.array([0, x[0]], '<f4').tobytes()

# 7/3 differs from a rounded reciprocal times 7. The other lanes
# cover signed zero, a tiny divisor and ties at the subnormal boundary.
x = np.array([7, -0., 2**-149, 2**-149, 3*2**-149, 2**-125-2**-149], '<f4')
y = np.array([3, 1, 2**-149, 2, 2, 2], '<f4')
graph.write_bytes(run('compile', 'expression-f32', 2, 1, len(x), 'div-rn', 1, 0))
assert run('emulate', graph, data=y.tobytes()+x.tobytes()) == (x/y).tobytes()
run('emulate', graph, data=bytes(y.nbytes)+x.tobytes(), reject=True)

# Floor remainder follows the divisor except for exact zeros. A rounded
# quotient loses both the low bits of large ratios and tiny remainders.
x = np.array([-5.5, 5.5, -4., 4., 2**-148, np.finfo('f4').max], '<f4')
y = np.array([2., -2., 2., -2., 3*2**-149, 3.], '<f4')
for op, expected in (('mod', [0.5, -0.5, -0., 0., 2**-148, 0.]),
                     ('floor-mod', [0.5, -0.5, 0., -0., 2**-148, 0.]),
                     ('fmod', [-1.5, 1.5, -0., 0., 2**-148, 0.])):
    graph.write_bytes(run('compile', 'expression-f32', 2, 1, len(x), op, 0, 1))
    assert run('emulate', graph, data=x.tobytes()+y.tobytes()) == np.array(expected, '<f4').tobytes()

# At the predecessor of one, rounding LOG2 to nearest before
# multiplying by ln(2) would make this result one ulp more negative.
graph.write_bytes(run('compile', 'expression-f32', 1, 1, 1, 'log', 0))
assert run('emulate', graph, data=struct.pack('<f', 1-2**-24)) == struct.pack('<f', -2**-24)

# The mask tail starts after 65,536 bytes, while each input advances
# by four times as many bytes. The last comparison is true.
mask = run('compile', 'expression-f32-bool', 2, 1, 65537, 'lt', 0, 1)
graph.write_bytes(mask)
x = np.arange(65537, dtype='<f4')
y = x + np.where(x % 2 == 0, 1, -1).astype('<f4')
x[0], y[1] = np.nan, np.nan
assert run('emulate', graph, data=x.tobytes() + y.tobytes()) == (x < y).tobytes()
# The first dispatch starts at byte 40. Its output image begins at
# byte 124. A binary32 store would overrun the one-byte output.
graph.write_bytes(nbg_fixture.rewrite(mask, lambda s: struct.pack_into(
    '<I', s[nbg_fixture.STATES], 40+124+12, 0x44405032)))
run('inspect', graph, reject=True)
run('compile', 'expression-f32-bool', 2, 1, 8, 'add', 0, 1, reject=True)

# Arg reductions compare subnormals exactly and treat both zeros as equal.
x = np.array([[0, -0., 0], [0, 2**-149, 0], [-3, -2, -2]], '<f4')
nb = run('compile', 'reduce-f32', 'argmax-last', *x.shape, 'to', 3)
graph.write_bytes(nb)
run('inspect', graph)
assert run('emulate', graph, data=x.tobytes()) == struct.pack('<3q', 2, 1, 2)
# The output descriptor must cover both words of every 64-bit integer.
wide = run('compile', 'cast', 'i64', 'u64', 3)
graph.write_bytes(wide)
assert b'output[0] format=11 bytes=24' in run('inspect', graph)
for model in (nb, wide):
    for at, value in ((8, 0x10001), (28, 2)):
        graph.write_bytes(nbg_fixture.rewrite(model, lambda s: struct.pack_into(
            '<I', s[nbg_fixture.STATES], 40+76+at, value)))
        run('inspect', graph, reject=True)
run('compile', 'reduce-f32', 'argmin', 2**29, 'to', 2**29, reject=True)

# The scalar emulator can miss wrapped hardware coordinates.
def dispatch(nb):
    state = sections_of(nb)[nbg_fixture.STATES]
    dims = struct.unpack_from('<6I', state, state.index(struct.pack('<I', 0x08060250))+4)
    return tuple((g+1)*(l+1) for g, l in zip(dims[:3], dims[3:]))


# A prime count requires padding while both descriptors span the entire port.
x = np.arange(65537, dtype='<u8') * (2**32+1)
short = x.astype('<i2')
for cmd, source, expected in [(('cast', 'u64', 'i64', len(x)), x, x),
                              (('cast', 'i16', 'i64', len(x)), short, short.astype('<i8')),
                              (('expression-u64', 1, 1, len(x), 'add', 0, 0), x, x+x)]:
    nb = run('compile', *cmd)
    width, height, depth = dispatch(nb)
    assert max(width, height) <= 65536 and depth == 1 and width*height >= len(x)
    graph.write_bytes(nb)
    assert run('emulate', graph, data=source.tobytes()) == expected.tobytes()

# The unsigned low sum carries into a signed high word. The mask selects
# both words even when its register becomes the destination.
x = np.array([2**32-1, -2**32, -1, 2**63-1, -2**63], '<i8')
y = np.array([1, -2**32+1, 1, 1, 0], '<i8')
graph.write_bytes(run('compile', 'expression-i64', 2, 1, len(x), 'add', 0, 1,
                      'lt', 2, 0, 'where', 3, 0, 2))
assert run('emulate', graph, data=x.tobytes() + y.tobytes()) == np.maximum(x, x+y).tobytes()
graph.write_bytes(run('compile', 'expression-i64', 2, 1, len(x), 'mul', 0, 1))
assert run('emulate', graph, data=x.tobytes() + y.tobytes()) == (x*y).tobytes()
assert run('emulate-binary', 5000, graph, data=x.tobytes() + y.tobytes()) == (x*y).tobytes()
run('emulate-binary', 1, graph, data=x.tobytes() + y.tobytes(), reject=True)
for fmt, values in (('i64', x), ('u64', x.view('<u8'))):
    counts = np.array([0, 31, 32, 63, 64], dtype=values.dtype)
    graph.write_bytes(run('compile', 'expression-' + fmt, 2, 1, len(x), 'shr', 0, 1))
    assert run('emulate', graph, data=values.tobytes() + counts.tobytes()) == (values >> counts).tobytes()

# Exercise both rounding rules across a word boundary and above 2^53.
x = np.array([-2**63, 2**53+1, -11, 11, -12], '<i8')
y = np.array([2**32+1, 3, 3, -3, -3], '<i8')
for op, expected in (('div', np.array([-(2**63 // (2**32+1)), (2**53+1)//3, -3, -3, 4], '<i8')),
                     ('mod', x % y), ('fmod', np.fmod(x, y))):
    graph.write_bytes(run('compile', 'expression-i64', 2, 1, len(x), op, 0, 1))
    assert run('emulate', graph, data=x.tobytes() + y.tobytes()) == expected.tobytes()
    run('emulate', graph, data=x.tobytes() + bytes(y.nbytes), reject=True)

# The destination reuses the register holding the shift count. Negative
# or oversized counts sign-fill, and the next node sees a wrapped sum.
x = np.resize(np.array([-32768, -3, 7, 32767, -1, 0], '<i2'), 65537)
y = np.resize(np.array([-1, 16, 1, 0, 4, 32767], '<i2'), len(x))
graph.write_bytes(run('compile', 'expression-i16', 2, 1, len(x), 'shr', 1, 0,
                      'add', 2, 1, 'gt', 3, 1))
assert run('emulate', graph, data=x.tobytes() + y.tobytes()) == (((y >> x) + y) > y).tobytes()
graph.write_bytes(run('compile', 'expression-bool', 1, 1, 4, 'not', 0))
assert run('emulate', graph, data=b'\0\1\2\xff') == b'\1\0\0\0'

# A narrow signed load must extend before floating conversion. A narrow
# store retains the low bits after truncation toward zero at word width.
x = np.array([-32768, -2049, -1, 0, 32767], '<i2')
graph.write_bytes(run('compile', 'cast', 'i16', 'f16', len(x)))
assert run('emulate', graph, data=x.tobytes()) == x.astype('<f2').tobytes()
graph.write_bytes(run('compile', 'cast', 'f32', 'u8', 5))
assert run('emulate', graph, data=struct.pack('<5f', -1.5, -0., 1.75, 257., np.nan)) == bytes([255, 0, 1, 1, 0])
graph.write_bytes(run('compile', 'cast', 'f32', 'i32', 4))
assert run('emulate-binary', 1024, graph, data=struct.pack('<4f', np.nan, np.inf, -np.inf, 2**31)) == (
    struct.pack('<4i', 0, 2**31-1, -2**31, 2**31-1))
graph.write_bytes(run('compile', 'expression-u32', 2, 1, 3, 'shl', 0, 1, 'abs', 2))
assert run('emulate-binary', 1024, graph, data=struct.pack('<6I', 2**31+1, 3, 4, 0, 31, 32)) == (
    struct.pack('<3I', 2**31+1, 2**31, 0))

# Affine metadata lets byte ports link to quantized operators. Cast still
# converts raw codes, so the float side needs no scale or zero point.
graph.write_bytes(run('compile', 'cast', 'u8', 'f32', 1, 3, 'affine', 0.25, 255))
assert run('inspect', graph).count(b'scale=0.25 zero=255') == 1
assert run('emulate', graph, data=b'\0\1\xff') == struct.pack('<3f', 0, 1, 255)
graph.write_bytes(run('compile', 'cast', 'f32', 'i8', 3, 'affine', 0.5, -128))
assert run('inspect', graph).count(b'scale=0.5 zero=-128') == 1
assert run('emulate', graph, data=struct.pack('<3f', -128, 0, 127)) == b'\x80\0\x7f'

both = run('compile', 'cast', 'i8', 'u8', 3, 'affine', 0.5, 7)
graph.write_bytes(both)
assert run('inspect', graph).count(b'scale=0.5 zero=7') == 2
assert run('emulate', graph, data=b'\x80\0\x7f') == b'\x80\0\x7f'
graph.write_bytes(nbg_fixture.rewrite(both, lambda s: struct.pack_into('<i', s[nbg_fixture.OUTPUT], 44, 8)))
run('emulate', graph, data=bytes(3), reject=True)
for src, dst, scale, zero in (('bool', 'f32', 1, 0), ('i8', 'u8', 1, -1), ('u8', 'f32', 0, 0), ('f32', 'i8', 1, 128)):
    run('compile', 'cast', src, dst, 1, 'affine', scale, zero, reject=True)

# Halfway in both directions, negative zero and a NaN with no high payload.
graph.write_bytes(run('compile', 'cast', 'f32', 'bf16', 4))
bits = struct.pack('<4I', 0x3f808000, 0x3f818000, 0x80000000, 0x7f800001)
assert run('emulate', graph, data=bits) == struct.pack('<4H', 0x3f80, 0x3f82, 0x8000, 0x7fc0)
run('compile', 'cast', 'i32', 'bf16', 1, reject=True)
run('compile', 'bitcast', 'i32', 'bf16', 1, reject=True)

# Reject a byte image or fixed-point metadata on an unsigned halfword.
wide = run('compile', 'cast', 'i8', 'u16', 3)
graph.write_bytes(wide)
assert run('emulate', graph, data=b'\x80\0\x7f') == struct.pack('<3H', 65408, 0, 127)
for section, at, value in ((nbg_fixture.STATES, 40+76+12, 0x444041f0), (nbg_fixture.OUTPUT, 36, 1)):
    graph.write_bytes(nbg_fixture.rewrite(wide, lambda s: struct.pack_into('<I', s[section], at, value)))
    run('inspect', graph, reject=True)

# A signed accumulator needs twice the output width. Both the port and
# the descriptor must agree on the store, even if both type fields change.
acc = run('compile', 'conv-acc', 16, 4, 1, 1, 1, 128, 1, 0, 1, 0, 1, 0, 1, data=b'\1' + bytes(4))
graph.write_bytes(acc)
assert run('emulate', graph, data=bytes([127])*64) == bytes([255])*128
for word, bits in ((1, 8), (15, 1 << 20)):
    def short_store(s):
        struct.pack_into('<I', s[nbg_fixture.OUTPUT], 28, 2)
        d = s[nbg_fixture.NN]
        struct.pack_into('<I', d, word*4, struct.unpack_from('<I', d, word*4)[0] | bits)
    graph.write_bytes(nbg_fixture.rewrite(acc, short_store))
    run('inspect', graph, reject=True)

# The SDK simulator allowed an integer descriptor that did not write
# the result on silicon. Keep the word store when widening narrow data.
widen = run('compile', 'cast', 'bool', 'i32', 3)
graph.write_bytes(widen)
assert run('emulate', graph, data=b'\0\1\1') == struct.pack('<3i', 0, 1, 1)
graph.write_bytes(nbg_fixture.rewrite(widen, lambda s: struct.pack_into(
    '<I', s[nbg_fixture.STATES], 40+76+12, 0x444040b2)))
run('inspect', graph, reject=True)
run('normalize', graph, reject=True)  # Descriptor and instruction disagree.


def signed_store(s):
    # Set the signed store flag and type on the final instruction.
    offset, length = struct.unpack_from('<II', s[25])  # Program table
    code, at = s[19], offset + length - 16
    a, b, c, d = struct.unpack_from('<4I', code, at)
    struct.pack_into('<4I', code, at, a | 1 << 11, b, c | 1 << 30, d)


graph.write_bytes(nbg_fixture.rewrite(graph.read_bytes(), signed_store))
assert run('normalize', graph) == widen

# All finite half codes in unsigned order, including both zeros. The SDK
# ran 62 batches of 1024 per op. The emulator can handle them in one call.
codes = np.arange(65536, dtype='<u2')
finite = codes[(codes & 0x7c00) != 0x7c00].tobytes()
for op, digest in (
    ('sin-reference', '99d1e46db1c21f352729bf1a992a02ca99f6df84173d7e06c37c3449fd877ccf'),
    ('sin', 'c6bb55f1b500da188eb756d946c741daf59b04ae2c922230e4e7e0b724c32f34'),
    ('exp-reference', '3f78a66fcd8352b337b314db2ea4681ad57a8f7265e86050df363b8d7050ac48'),
    ('exp', '19cc3a7a03e3a6f8d901c3719673f6bb97e3b46281bb15c40b1eb152f62fb0f4'),
    ('floor', '4ddd58e3d408c9c1fa3a4e56041992f931a070572e26438310813b35f70231ce'),
):
    graph.write_bytes(run('compile', op, 62, 1024))
    assert hashlib.sha256(run('emulate', graph, data=finite)).hexdigest() == digest, op
    # Board 3-1, 62 jobs of 1024 values. Only Sin selects device arithmetic.
    expected = '55d2ea18fea42da2814d45558a0085084b385c390036a2555fd7fae7683fdd8d' if op == 'sin-reference' else digest
    assert hashlib.sha256(run('emulate', '--device-sin', graph, data=finite)).hexdigest() == expected, op

# Pinned SDK graphs for two packed rows and for an odd row pitch.
for command, digest in (
    (('floor', 256, 256), 'c53275943f3b72a988076b6ab81941e54309d52411d59a2eec6f14936e911002'),
    (('sin-reference', 257, 263), 'a8871b7961943a92f5927d418b13691ebf317f631e3f0543f126571209b20418'),
):
    assert hashlib.sha256(run('compile', *command)).hexdigest() == digest

# The prime count needs a second dispatch. The SDK simulator ran this
# native graph with a single half remaining at byte offset 131072.
graph.write_bytes(run('compile', 'floor', 65537))
assert hashlib.sha256(graph.read_bytes()).hexdigest() == '7381dc1175c2772af5793c240a48f58be12a5bf42b5f59ac435354fea54950fe'
x = ((np.arange(65537) * 123 % 2047 - 1023) / 8).astype('<f2')
assert run('emulate', graph, data=x.tobytes()) == np.floor(x).tobytes()
run('compile', 'exp', 65536, 32768, reject=True)  # Byte count exceeds the directory field.

# Resize one axis up and the other down. The last group writes one pixel.
nb = run('compile', 'resize', 13, 9, 3, 17, 6)
assert hashlib.sha256(nb).hexdigest() == 'a819d294b6f92e9a56c0ac7f700d5350f296866baec7b4f2e145ccc3ce06e485'
graph.write_bytes(nb)
pixels = np.arange(3 * 9 * 13, dtype='<u2').reshape(3, 9, 13)
expected = pixels[:, np.arange(6) * 9 // 6, :][:, :, np.arange(17) * 13 // 17]
assert run('emulate', graph, data=pixels.tobytes()) == expected.tobytes()
run('compile', 'resize', 13, 9, 3, 65536, 6, reject=True)
graph.write_bytes(run('compile', 'resize', 4, 2, 1, 2, 4))
pixels = np.arange(8, dtype='<f2').reshape(2, 4)
assert run('emulate', graph, data=pixels.tobytes()) == pixels.repeat(2, axis=0)[:, ::2].tobytes()
# A doubled halfword row uses both halves of a swizzle and a clipped final store.
graph.write_bytes(run('compile', 'resize', 5, 2, 1))
pixels = np.arange(10, dtype='<u2').reshape(2, 5)
assert run('emulate-binary', 5000, graph, data=pixels.tobytes()) == pixels.repeat(2, 0).repeat(2, 1).tobytes()
# The last output group of a 3-to-5 resize samples beyond the input group.
graph.write_bytes(run('compile', 'resize-i8', 3, 3, 1, 5, 5, 1, 0))
pixels = np.arange(9, dtype='i1').reshape(3, 3)
index = np.arange(5) * 3 // 5
assert run('emulate-binary', 1000, graph, data=pixels.tobytes()) == pixels[np.ix_(index, index)].tobytes()
# Half-pixel samples at -0.5 and 0.5 round away from zero.
graph.write_bytes(run('compile', 'bilinear-i8', 2, 1, 1, 4, 2, 1, 0))
assert run('emulate', graph, data=b'\xff\x01') == b'\xff\xff\x01\x01' * 2
assert run('emulate-binary', 5000, graph, data=b'\xff\x01') == b'\xff\xff\x01\x01' * 2

# Pooling rounds raw codes away at half ties. Check the SP boundary
# and a larger plane with a partial final DP16 load.
graph.write_bytes(run('compile', 'avgpool-i8', 128, 128, 6, .25, -122))
planes = (126 + (np.arange(16384) < np.arange(8191, 8194)[:, None])).astype('i1')
data = planes.tobytes() + (-planes).tobytes()
expected = struct.pack('<6b', 126, 127, 127, -126, -127, -127)
assert run('emulate', graph, data=data) == expected
assert run('emulate-binary', len(data), graph, data=data) == expected
area = 258*515
extra = np.arange(area) < (area//2 + np.arange(-1, 2)[:, None])
for kind, base, zero in [('i8', -128, -122), ('u8', 254, 249)]:
    graph.write_bytes(run('compile', 'avgpool-'+kind, 515, 258, 3, .25, zero))
    planes = (base + extra).astype('u1')
    expected = [base, base + (base > 0), base + 1]
    assert run('emulate', graph, data=planes.tobytes()) == bytes(x & 255 for x in expected)
    run('compile', 'avgpool-'+kind, 4096, 4096, 1, 1, 0, reject=True)  # Overflows the reference sum.

# The first product rounds ties up, then division rounds ties away
# from zero. One low multiplier bit changes the result for -1.
def dot_row(w, multiplier, shift, bias):
    return w.ljust((len(w)+15) & ~15, b'\0') + struct.pack('<4i', multiplier, shift, bias, 0)

table = b''.join(dot_row(b'\1', q, e, 0) for q, e in [(2**30, -1), (2**30+1, -1), (2**30, 1)])
graph.write_bytes(run('compile', 'dot-i8', 5, 1, 1, 3, 3, 1, 0, 1, -3, data=table))
pixels = struct.pack('<5b', -9, -1, 1, 5, 17) * 3
expected = [-5, -3, -2, -1, 2, -6, -4, -2, -1, 2, -12, -4, -2, 2, 14]
assert run('emulate', graph, data=pixels) == struct.pack('<15b', *expected)
assert run('emulate-binary', 20000, graph, data=pixels) == struct.pack('<15b', *expected)

# A signed layer without positive shifts can use its precomputed half
# divisors. Include an unshifted filter and the largest right shift.
table = b''.join(dot_row(b'\1', 2**30, s, 3) for s in (0, -1, -2, -31))
graph.write_bytes(run('compile', 'dot-i8', 5, 1, 1, 4, 1, 1, 0, 1, 0, data=table))
for cmd in [('emulate',), ('emulate-binary', 20000)]:
    assert run(*cmd, graph, data=pixels[:5]) == struct.pack(
        '<20b', -3, 1, 2, 4, 10, -2, 1, 1, 2, 5, -1, 0, 1, 1, 3, 0, 0, 0, 0, 0)

# Three signed rows in four-byte slots. Right and bottom padding use
# the input zero point even in a partial four-point store.
pixels = np.arange(24, dtype='i1').reshape(4, 6) - 19
kernel = np.array([[2, -1, 1], [0, 1, 3], [1, -2, 1]], 'i1')
table = dot_row(np.pad(kernel, ((0, 1), (0, 1))).tobytes(), 2**30, 1, 7*int(kernel.sum()))
dw3 = ('compile', 'depthwise-i8', 6, 4, 1, 3, 2, 2, 0, 0, 1, -7, 1, 3)
graph.write_bytes(run(*dw3, data=table))
window = np.lib.stride_tricks.sliding_window_view(np.pad(pixels + 7, ((0, 1), (0, 1))), (3, 3))[::2, ::2]
expected = (window*kernel).sum(axis=(-2, -1)) + 3
assert run('emulate', graph, data=pixels.tobytes()) == expected.astype('i1').tobytes()
graph.write_bytes(run(*dw3[:-1], 131, 'out-u8', data=table))
assert run('emulate-binary', 10000, graph, data=pixels.tobytes()) == (expected+128).astype('u1').tobytes()
run(*dw3, data=table[:3]+b'\1'+table[4:], reject=True)

# Two adjacent rows share one DP16. Distinct taps expose a wrong
# byte selection and both strides end in a partial output vector.
pixels = (np.arange(45, dtype='i1').reshape(5, 9) % 13) - 9
kernel = np.arange(25, dtype='i1').reshape(5, 5) % 4 - 1
table = dot_row(np.pad(kernel, ((0, 1), (0, 3))).tobytes(), 2**30, 1, 5*int(kernel.sum()))
window = np.lib.stride_tricks.sliding_window_view(np.pad(pixels + 5, 2), (5, 5))
pixels = np.pad(pixels, 2, constant_values=-5)
for stride in (1, 2):
    expected = (window[::stride, ::stride].astype('i4')*kernel).sum(axis=(-2, -1)) - 3
    dw5 = ('compile', 'depthwise5-i8', 13, 9, 1, *expected.shape[::-1], stride, 0, 0, 1, -5, 1, -3)
    graph.write_bytes(run(*dw5, data=table))
    for cmd in [('emulate',), ('emulate-binary', 20000)]:
        assert run(*cmd, graph, data=pixels.tobytes()) == expected.clip(-128, 127).astype('i1').tobytes()
run(*dw5, data=table[:5]+b'\1'+table[6:], reject=True)

# Cancellation after a sum above the precision of binary32. A clipped
# intermediate, or a missing partial block, cannot recover the answer.
pixels = bytes([128])*1025
dot = ('compile', 'dot-i8', 1, 1, 1025, 1, 1, 1, 0, 1, 0)
graph.write_bytes(run(*dot, data=dot_row(pixels, 2**30, 0, 1-1025*128**2)))
assert run('emulate', graph, data=pixels) == b'\1'
run(*dot, data=dot_row(pixels, 2**30, 7, 0), reject=True)

# Gather a matrix of signed indices from each batch. The final vector is partial.
indices = np.array([[-7, -1], [1, 1], [3, -7]], dtype='<i4')
nb = run('compile', 'gather-axis', 1, 3, 2, 7, 13, 3, 2, data=indices.tobytes())
assert hashlib.sha256(nb).hexdigest() == 'ec7c34b524bbab31466c3d13f794f610c5d224d61824863de75d55e4cc4d7174'
graph.write_bytes(nb)
rows = np.arange(2 * 7 * 13, dtype='<u2').reshape(2, 7, 13)
assert run('emulate', graph, data=rows.tobytes()) == rows[:, indices].tobytes()

# At 65536 input rows the table still selects the same rows in both
# batches. Its height is the index count, independent of the batch.
rows = np.arange(2 * 32768 * 3, dtype='<u2').reshape(2, 32768, 3)
graph.write_bytes(run('compile', 'gather-axis', 1, 3, *rows.shape, *indices.shape, data=indices.tobytes()))
assert run('emulate', graph, data=rows.tobytes()) == rows[:, indices].tobytes()
run('compile', 'gather-axis', 1, 3, *rows.shape, 1, data=struct.pack('<i', 32768), reject=True)

# One lookup table feeds an entire detector feature map. Preserve the
# index rank, split the tall dispatch and zero invalid runtime lookups.
table = np.arange(256, dtype='<i4') + 1
indices = np.resize(np.array([-256, -1, 0, 255, 256], '<i4'), (1, 85, 52, 52))
graph.write_bytes(run('compile', 'gather-i32', 'i32', 0, 1, len(table), *indices.shape))
assert 'rank=4 sizes=52,52,85,1,' in run('inspect', graph).decode().split('output[0]')[1]
_, height, depth = dispatch(graph.read_bytes())
assert max(height, depth) <= 65536 and height * depth == indices.size
expected = np.where(indices == 256, 0, table[indices % 256])
assert run('emulate', graph, data=table.tobytes() + indices.tobytes()) == expected.tobytes()
run('compile', 'gather-i64', 'i32', 0, 1, 1, 2**29, reject=True)  # index byte overflow
run('compile', 'gather-i32', 'i64', 0, 1, 1, 2**29, reject=True)  # output byte overflow

# The high word of a signed index shares its register with the column.
rows = np.arange(30, dtype='<f4').reshape(6, 5)
graph.write_bytes(run('compile', 'gather-i64', 'f32', 0, 2, *rows.shape, 2))
data = rows.tobytes() + np.array([3, -1], '<i8').tobytes()
assert run('emulate-binary', 5000, graph, data=data) == rows[[3, -1]].tobytes()

# Gathering binary64 moves both halves, including signed zero and NaN payloads.
words = np.array([0x8000000000000000, 0x7ff8000000000003, 0x3ff0000000000001], '<u8')
idx = np.array([1, -1, 0], '<i4')
graph.write_bytes(run('compile', 'gather-i32', 'f64', 0, 1, len(words), len(idx)))
assert run('emulate', graph, data=words.tobytes() + idx.tobytes()) == words[idx].tobytes()
run('compile', 'gather-nd', 'f64', 'f64', 0, 2, 3, 2, 1, 1, reject=True)

# Both the image and its transposed grid have more rows than a 16-bit
# image height. A bad first component must clear all three channels.
pixels = np.arange(240 * 320 * 3, dtype='<f4').reshape(240, 320, 3)
grid = np.indices((320, 240), dtype='<i8')[::-1].transpose(1, 2, 0)
grid[-1, -1] = [2**32, -1]
graph.write_bytes(run('compile', 'gather-nd', 'f32', 'i64', 0, 3, *pixels.shape, *grid.shape))
# This grid needs all 76,800 rows, split over y and z.
_, height, depth = dispatch(graph.read_bytes())
assert max(height, depth) <= 65536 and height*depth == grid.shape[0]*grid.shape[1]
expected = pixels.transpose(1, 0, 2).copy()
expected[-1, -1] = 0
assert run('emulate', graph, data=pixels.tobytes() + grid.tobytes()) == expected.tobytes()

# Unequal, unaligned batch slices require independent input and output offsets.
# Independent FP32 accumulation, including a partially filled column group,
# an embedded table with leading singleton axes and a nontrivial row stride.
a = (np.arange(30, dtype='<f4') - 13).reshape(2, 3, 5) / 16
b = (np.arange(35, dtype='<f4') - 17).reshape(5, 7) / 32
graph.write_bytes(run('compile', 'linear-f32', 2, 3, 5, 'x', 1, 1, 5, 7, data=b.tobytes()))
assert run('emulate', graph, data=a.tobytes()) == (a @ b).tobytes()
run('compile', 'linear-f32', 2, 3, 5, 'x', 5, 7, data=b.tobytes()[:-4], reject=True)

# Four packed weights per read. Each lane needs its own bias and store.
w = np.arange(120, dtype='<f4').reshape(6, 20) / 32
graph.write_bytes(run('compile', 'linear-bias-f32', *a.shape, 'x', 5, 20, data=w.tobytes()))
assert run('emulate-binary', 10000, graph, data=a.tobytes()) == (a @ w[:-1] + w[-1]).tobytes()

# Grouped image filters share their coefficients across batches. Each
# output reads only its own channel, including on the padded left edge.
x = np.arange(24, dtype='<f4').reshape(2, 2, 2, 3)
w = np.array([[1, 2], [-1, 3]], '<f4')
bias = np.array([1, -2], '<f4')
graph.write_bytes(run('compile', 'spatial-f32', 'filter-bias', 2, 2, 2, 3, 2, 2, 3,
                      1, 2, 1, 1, 1, 1, 0, 1, 2, data=w.tobytes() + bias.tobytes()))
left = np.pad(x[..., :-1], [(0, 0)] * 3 + [(1, 0)])
y = left*w[:, 0, None, None] + x*w[:, 1, None, None] + bias[:, None, None]
assert run('emulate', graph, data=x.tobytes()) == y.tobytes()
# Two dilated taps straddle the single input without selecting it.
run('compile', 'spatial-f32', 'avg', 1, 1, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1, 2, 0, 1, 1, reject=True)

# Two groups with two output channels each. Fold adjacent rows so a
# four-pixel vector never crosses a channel or batch boundary.
x = np.arange(96, dtype='<f4').reshape(2, 4, 2, 6)
w = np.arange(8, dtype='<f4').reshape(2, 2, 2)
graph.write_bytes(run('compile', 'spatial-f32', 'filter', 2, 4, 2, 6, 4, 2, 6,
                      1, 1, 1, 1, 1, 1, 0, 0, 2, data=w.tobytes()))
assert run('emulate', graph, data=x.tobytes()) == (w @ x.reshape(2, 2, 2, 12)).tobytes()
w = np.arange(16, dtype='<f4').reshape(2, 4, 2)
bias = np.arange(8, dtype='<f4').reshape(2, 4, 1)
graph.write_bytes(run('compile', 'spatial-f32', 'filter-bias', 2, 4, 2, 6, 8, 2, 6,
                      1, 1, 1, 1, 1, 1, 0, 0, 2, data=w.tobytes() + bias.tobytes()))
assert run('emulate-binary', 10000, graph, data=x.tobytes()) == (w @ x.reshape(2, 2, 2, 12) + bias).tobytes()
graph.write_bytes(run('compile', 'slice', 'f32', 1, 3, 2, -2, *x.shape))
assert run('emulate', graph, data=x.tobytes()) == x[:, 3::-2].tobytes()
run('compile', 'slice', 'f32', 1, 3, 3, -2, *x.shape, reject=True)
run('compile', 'matmul-f32', 3, 5, 'x', 4, 7, reject=True)

nb = run('compile', 'matmul', 2, 5, 7, 11, 13, 13, 12)
assert hashlib.sha256(nb).hexdigest() == '9f3ce3caeb9bb0c52c560f672b3d0a4ad2f63ba253425d9ccddd59b682292bd5'
graph.write_bytes(nb)
a = (np.arange(70, dtype='<i2') - 30).reshape(2, 5, 7) * 71
b = (np.arange(154, dtype='<i2') - 80).reshape(2, 7, 11) * 39
y = np.rint((a.astype('i8') @ b) / 2**14).astype('<i2')
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == y.tobytes()
# Different tensor scales can describe the same integer operation.
graph.write_bytes(run('compile', 'matmul', 2, 5, 7, 11, 21, -3, 4))
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == y.tobytes()
graph.write_bytes(run('compile', 'matmul', 2, 5, 7, 11, 63, 63, 0))
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == bytes(y.nbytes)
run('compile', 'matmul', 2, 5, 7, 11, 2**31 - 1, 2**31 - 1, -2, reject=True)
# A standalone product must take both operands from its graph inputs.
graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into(
    '<I', s[nbg_fixture.PATCH], 2 * 28 + 8, 2)))
run('inspect', graph, reject=True)
# A valid first graph must not hide a truncated or refused second graph.
prefix = struct.pack('<I', len(nb))
frame = prefix + nb
for tail in (prefix[:2], frame[:-1], prefix + graph.read_bytes()):
    result = subprocess.run([work / 'npucc', 'inspect'], input=frame + tail, capture_output=True)
    assert result.returncode == 1
graph.write_bytes(run('compile', 'matmul-relu', 2, 5, 7, 11, 13, 13, 12))
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == np.maximum(y, 0).tobytes()
run('compile', 'matmul', 8, 16384, 11, 13, 13, 12, reject=True)

# Each operand repeats on a different axis. The pinned compiler advances
# both matrices. Check semantics independently, then reject even an
# in-bounds offset when the left operand must be reused.
a = a[:, None]
b = b[None, :]
graph.write_bytes(run('compile', 'matmul', 2, 1, 5, 7, 'x', 1, 2, 7, 11, 13, 13, 12))
y = np.rint((a.astype('i8') @ b) / 2**14).astype('<i2')
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == y.tobytes()
graph.write_bytes(nbg_fixture.rewrite(graph.read_bytes(), lambda s: struct.pack_into(
    '<I', s[nbg_fixture.PATCH], 6 * 28 + 16, 5 * 7 * 2)))
run('inspect', graph, reject=True)
run('compile', 'matmul', 2, 5, 7, 'x', 3, 7, 11, 13, 13, 12, reject=True)


def reject_shifted_output(delta):
    # The shifted write starts inside the tensor but ends in allocation padding.
    def shift(sections):
        patches = sections[nbg_fixture.PATCH]
        offset, = struct.unpack_from('<I', patches, -28 + 16)
        struct.pack_into('<I', patches, -28 + 16, offset + amount)
    nb = graph.read_bytes()
    for amount in (0, delta):
        graph.write_bytes(nbg_fixture.rewrite(nb, shift))
        run('inspect', graph, reject=bool(amount))


# A UINT8 residual adds both centered products before rounding. A pair
# of half-integers checks ties, and nonzero zeros exercise both offsets.
a = np.array([7, 8, 10, 13, 255, 1], 'u1')
b = np.array([5, 5, 5, 4, 255, 0], 'u1')
nb = run('compile', 'add-u8', 3, 1, 2, .5, 7, 1.5, 5, 1, 73)
graph.write_bytes(nb)
expect = np.rint((a.astype(int) - 7) * .5 + (b.astype(int) - 5) * 1.5) + 73
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == expect.clip(0, 255).astype('u1').tobytes()
reject_shifted_output(1)
# A correction of 16400 becomes 16384 in the immediate. Otherwise the
# two zero points [0, 128] would produce code 16 instead of zero.
run('compile', 'add-u8', 1, 1, 1, 1, 0, 128.125, 128, 1, 0, reject=True)
# The upper half of word 36 extends the second input's plane pitch.
graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into(
    '<I', s[nbg_fixture.NN], 36 * 4, struct.unpack_from('<I', s[nbg_fixture.NN], 36 * 4)[0] | 1 << 16)))
run('inspect', graph, reject=True)


# The first pair cancels near -0.5. Truncating both products and
# borrowing the second product's sticky bit puts it just above -0.5.
# The second retains 4.5 plus a sticky bit, rounding to 5.
graph.write_bytes(run('compile', 'add-u8', 4, 1, 1, 2 + 2**-15, 1, 1.5 + 2**-16, 0, 1, 10))
assert run('emulate', graph, data=bytes([0, 1, 1, 2, 1, 3, 0, 1])) == bytes([10, 15, 10, 14])


# A negative skip zero needs a positive fractional correction. Exercise
# both signed limits and an output zero near the top of the code range.
a = np.array([-30, -29, -128, 127, -127], 'i1')
b = np.array([-33, -33, -128, 127, 35], 'i1')
graph.write_bytes(run('compile', 'add-i8', 5, 1, 1, .5, -30, 1.5, -33, 1, 117))
expect = np.rint((a.astype(int) + 30) * .5 + (b.astype(int) + 33) * 1.5) + 117
for cmd in [('emulate',), ('emulate-binary', a.size)]:
    assert run(*cmd, graph, data=a.tobytes() + b.tobytes()) == expect.clip(-128, 127).astype('i1').tobytes()
reject_shifted_output(1)
graph.write_bytes(run('compile', 'add-i8', 3, 1, 1, 2**26, 0, 2**26, 0, 1, 0))
assert run('emulate', graph, data=bytes([127, 127, 126, 130, 129, 129])) == bytes([127, 0, 128])


# Subtract a matrix from a row. The stream processor loads V11 once
# and negates the matrix in the second pass, even with two lane groups.
a = np.arange(24, dtype='<f2')
b = np.arange(384, dtype='<f2').reshape(2, 8, 24)
graph.write_bytes(run('compile', 'sub', 24, 'x', 2, 8, 24, 'q0'))
assert b' operations=3 ' in run('inspect', graph)
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == (a - b).astype('<i2').tobytes()
reject_shifted_output(2)

# Collapse the two inner dimensions into one row. X must return to zero
# on the scalar side even when a row spans multiple 32-code groups.
a = (np.arange(3 * 5 * 4 * 11) % 49 - 24).reshape(3, 5, 4, 11)
b = np.arange(15).reshape(3, 5, 1, 1) - 7
for op, x, z, dtype, scales, values in [
        ('mul', a, b, '<i2', ('q2', 'q1', 'q2'), np.rint(a * b / 2)),
        ('sub', b, a, '<f2', ('q0',), b - a)]:
    graph.write_bytes(run('compile', op, *x.shape, 'x', *z.shape, *scales))
    assert b' operations=2 ' in run('inspect', graph)
    data = x.astype(dtype).tobytes() + z.astype(dtype).tobytes()
    assert run('emulate', graph, data=data) == values.astype('<i2').tobytes()
    assert run('emulate-binary', 50000, graph, data=data) == values.astype('<i2').tobytes()

# Adjacent crossed axes fit one shader dispatch per outer sample.
a = np.arange(96, dtype='<f2').reshape(2, 1, 3, 16)
b = np.arange(64, dtype='<f2').reshape(1, 4, 1, 16)
graph.write_bytes(run('compile', 'sub', *a.shape, 'x', *b.shape, 'q0'))
assert b' operations=3 ' in run('inspect', graph)  # INIT and two launches
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == (a - b).astype('<i2').tobytes()

# Separated broadcast axes use the slice path. A repeated port or the
# wrong slice would read another row even inside a buffer.
a = np.arange(14, dtype='<f2').reshape(2, 1, 1, 7)
b = np.arange(21, dtype='<f2').reshape(1, 1, 3, 7)
nb = run('compile', 'sub', *a.shape, 'x', *b.shape, 'q0')
graph.write_bytes(nb)
run('inspect', graph)
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == (a - b).astype('<i2').tobytes()
for offset, value in ((2 * 28 + 12, 0), (6 * 28 + 16, 0)):
    graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into(
        '<I', s[nbg_fixture.PATCH], offset, value)))
    run('inspect', graph, reject=True)
run('compile', 'mul', 2, 7, 'x', 3, 7, reject=True)
nb = run('compile', 'sub', *a.shape, 'x', *b.shape, 'f16')
graph.write_bytes(nb)
run('inspect', graph)
assert run('emulate', graph, data=a.tobytes() + b.tobytes()) == (a - b).astype('<f2').tobytes()
# The other output type bit cannot select fixed point on a half port.
graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into(
    '<I', s[nbg_fixture.NN], 15*4, 0x30200000)))
run('inspect', graph, reject=True)

# A rank-four result retains its axes when linked into another stage.
nb = run('compile', 'softmax', 2, 3, 4, 32)
def check_ports(sections):
    for port in (nbg_fixture.INPUT, nbg_fixture.OUTPUT):
        assert struct.unpack_from('<7I', sections[port]) == (4, 32, 4, 3, 2, 1, 1)
nbg_fixture.rewrite(nb, check_ports)
graph.write_bytes(nb)
assert run('emulate', graph, data=bytes(1536)) == struct.pack('<e', 1/32) * 768

# Both the reduction and the parameter loads end in a partial tile.
nb = run('compile', 'layernorm', 65, 129, 12, 12, data=norm_params(129))
assert hashlib.sha256(nb).hexdigest() == 'c563505803b7ed80e0a89be7a5627261c952e8779703ee617801f7caf0234397'

# Scratch for all rows would exceed SRAM. A final partial strip must
# reuse the same normalization parameters as the first full strip.
params = norm_params(176)
sample = np.random.default_rng(92).integers(-8192, 8192, (513, 176), '<i2')
sample[-1] = sample[0]
graph.write_bytes(run('compile', 'layernorm', 513, 176, 13, 14, data=params))
actual = run('emulate', graph, data=sample.tobytes())
assert actual[:352] == actual[-352:] and actual[:352] != actual[352:704]

# GLU can read both halves directly. At B=0 sigmoid is 1/2. Converting
# A from Q13 to Q12 divides the stored codes by another two.
sample = np.zeros((513, 514), '<i2')
sample[:, :257] = 4 * np.arange(513)[:, None]
graph.write_bytes(run('compile', 'glu', 513, 514, 13, 12))
assert run('emulate', graph, data=sample.tobytes()) == (sample[:, :257] // 4).tobytes()

# Pinned Pad with multiple tiles and unequal kernel counts across the eight cores.
nb = run('compile', 'pad', 24, 24, 11, 11)
assert hashlib.sha256(nb).hexdigest() == 'e3f3b67981c64c0f2ae5703475d2edad731c1692d1f1fcde7d3bff16c4a5f776'
graph.write_bytes(nb)
image = np.arange(11*24*24, dtype='<i2').reshape(11, 24, 24) - 3000
assert run('emulate', graph, data=image.tobytes()) == np.pad(image, ((0,0),(1,1),(1,1))).tobytes()
# Asymmetric border with one zero leading edge and Q13 fill -1.
nb = run('compile', 'pad', 17, 9, 3, 13, 0, 4, 2, 0, -8192)
assert hashlib.sha256(nb).hexdigest() == 'e5abab43c37166dfdb6a49d3f7af696769a7252217eb85ab40eedf225a091c7f'
graph.write_bytes(run('compile', 'pad', 17, 9, 3, 13, -3, 14, 5, -10, -12345))
image = np.arange(3*9*17, dtype='<i2').reshape(3, 9, 17)
expected = np.pad(image[:, 3:, :-10], ((0,0),(0,5),(14,0)), constant_values=-12345)
assert run('emulate', graph, data=image.tobytes()) == expected.tobytes()
run('compile', 'pad', 17, 9, 3, 13, 17, 0, 0, 0, reject=True)
run('compile', 'pad', 17, 9, 3, 13, 1, 1, 1, 1, 32768, reject=True)
run('compile', 'pad', 8190, 1, 1, reject=True)
# Multi-line core streams with the image too large for the remaining SRAM.
nb = run('compile', 'pad', 28, 28, 1024, 11)
assert hashlib.sha256(nb).hexdigest() == 'fe868628ad3f4080dcd1a2c6b21be958c9ddaafd6d74a79aec533a06996fbc9a'
run('compile', 'pad', 1, 1, 8 * 255 + 1, reject=True)

# SDK 3x3 MaxPool shares its upper opcode with MatMul. A unary matrix
# descriptor still needs the missing operand and must fail admission.
nb = run('compile', 'maxpool', 11, 7, 5, 3, 2)
assert hashlib.sha256(nb).hexdigest() == 'd253d17eb6f09bb45e6e51792e8eeee138025614905e352d93e9674ff4c7b530'
graph.write_bytes(nb)
image = np.arange(-385, 0, dtype='<f2').reshape(5, 7, 11)
assert run('emulate', graph, data=image.tobytes()) == image[:, 2::2, 2::2].tobytes()
graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into('<I', s[nbg_fixture.NN], 0, 0xa0100046)))
run('inspect', graph, reject=True)
run('compile', 'maxpool', 11, 7, 5, 4, 2, reject=True)

# All windows on the right and bottom edges use SAME_UPPER padding.
# Neither the logical input nor the output may borrow its allocation tail.
image = np.random.default_rng(29).integers(0, 256, (5, 9, 129), 'u1')
for op, dtype, zero in [('maxpool-u8', 'u1', 0), ('maxpool-i8', 'i1', -37)]:
    nb = run('compile', op, 129, 9, 5, 2, 1, 1, 1, zero)
    graph.write_bytes(nb)
    padded = np.pad(image.view(dtype), ((0, 0), (0, 1), (0, 1)), constant_values=np.iinfo(dtype).min)
    windows = np.lib.stride_tricks.sliding_window_view(padded, (2, 2), axis=(1, 2))
    for cmd in [('emulate',), ('emulate-binary', 4 * image.size)]:
        assert run(*cmd, graph, data=image.tobytes()) == windows.max((3, 4)).tobytes()
    for patch in (2, 3):
        graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into(
            '<I', s[nbg_fixture.PATCH], patch*28+16, 1)))
        run('inspect', graph, reject=True)

# Non-dyadic global average. The pinned depthwise kernel stores 84/4096
# per tap. Q13 to Q16 therefore rounds the weighted sum after nine bits.
nb = run('compile', 'avgpool', 7, 7, 16, 7, 7, 1, 13, 16)
assert hashlib.sha256(nb).hexdigest() == 'd81ebb23e36b31db54da149e358274ae88301232754523106fc19dfea1abaf27'
graph.write_bytes(nb)
image = np.arange(-392, 392, dtype='<i2').reshape(16, 7, 7) * 13
expected = np.rint(image.sum((1, 2)) * 84 / 512).clip(-32768, 32767).astype('<i2')
assert run('emulate', graph, data=image.tobytes()) == expected.tobytes()
run('compile', 'avgpool', 7, 7, 1, 2, 2, 2, 13, 16, reject=True)

# Pinned compiler, ONNX Concat(axis=1) on [1,2,8,16] and [1,3,8,16].
# A copy must preserve every payload bit, including non-numeric half codes.
nb = run('compile', 'concat', 16, 8, 2, 3)
assert hashlib.sha256(nb).hexdigest() == '77feef987549192a8a1e7220207341c015030dd79101a9f6d58e15625a5871fd'
graph.write_bytes(nb)
planes = (np.arange(640, dtype='<u2') * 127).tobytes()
assert run('emulate', graph, data=planes) == planes
run('compile', 'concat', 16, 8, 0, 3, reject=True)
run('compile', 'concat', 16, 8, 1, 4294967295, reject=True)

# The last axis interleaves three inputs at each outer index.
nb = run('compile', 'concat-axis', 2, 3, 2, 3, 5, 2, 3, 7, 2, 3, 2)
assert hashlib.sha256(nb).hexdigest() == 'df9b281e7f595f163d6783b2a5d400230fc5863d3656ffbc32d5c40e155b228d'
graph.write_bytes(nb)
xs = [np.arange(6 * w, dtype='<u2').reshape(2, 3, w) for w in (5, 7, 2)]
assert run('emulate', graph, data=b''.join(x.tobytes() for x in xs)) == np.concatenate(xs, 2).tobytes()
reject_shifted_output(2)
graph.write_bytes(run('compile', 'concat-q', -1, 2, 3, 2, 3, 5, 2, 3, 7, 2, 3, 2))
reject_shifted_output(2)
run('compile', 'concat-axis', 2, 3, 2, 3, 5, 2, 4, 7, reject=True)

# Expand doubles two cells into the rest of each row. Moving the last
# destination back one cell would overwrite part of the source.
nb = run('compile', 'expand', 'i32', 2, 8, 1, 8, 4)
graph.write_bytes(nb)
column = np.arange(8, dtype='<i4')
assert run('emulate-binary', 8, graph, data=column.tobytes()) == column.repeat(4).tobytes()
run('emulate-binary', 7, graph, data=column.tobytes(), reject=True)
reject_shifted_output(-4)

# A full NT plane and a trailing byte, with no input section.
literal = np.arange(65529, dtype='u1').tobytes()
nb = run('compile', 'constant', 'u8', len(literal), data=literal)
assert nbg_fixture.INPUT not in sections_of(nb)
graph.write_bytes(nb)
assert run('emulate', graph) == literal
# Each transfer is a separate dispatch with one cell.
assert run('emulate-binary', 1, graph) == literal
run('emulate', graph, data=b'x', reject=True)
run('compile', 'constant', 'u8', len(literal), data=literal[:-1], reject=True)


def overlap_tail(sections):
    # Both source and destination remain in bounds. The last byte is unwritten.
    for patch in (-2, -1):
        struct.pack_into('<I', sections[nbg_fixture.PATCH], 28*patch+16, len(literal)-2)


graph.write_bytes(nbg_fixture.rewrite(nb, overlap_tail))
run('inspect', graph, reject=True)
run('emulate', graph, reject=True)

# Plane strides are wider than row strides. Check the two fields
# without allocating a half-gigabyte activation for one border row.
nb = run('compile', 'windows-u8', 8192, 32768, 2, 8192, 32769, 1, 1, 1, 1, 0, 1, 1, 0, 0)
desc = struct.unpack_from('<48I', sections_of(nb)[7])
assert desc[4] == 1  # Larger strides require distinct plane addresses.
assert (desc[8] >> 16 | desc[12] >> 12 << 16) == 8192*32769
assert (desc[17] & 65535 | (desc[12] & 4095) << 16) == 8192

# A generated UINT8 convolution and tensor. Check both against published hashes
# without requiring a private session directory or a compiler container.
fixture = next(m for m in fixtures['models'] if m['name'] == 'conv8')
weights = bytes([0, 63, 127, 191, 254] * 11)[:54]
bias = struct.pack('<ii', 8128, -16256)
nb = run('compile', 'conv', 8, 8, 3, 2, 4/255, 127, .5/255, 127, 5.171875/255, 108, data=weights+bias)
assert hashlib.sha256(nb).hexdigest() == fixture['model']['sha256']
graph.write_bytes(nb)
xs, = struct.unpack('<f', struct.pack('<I', fixture['inputs'][0]['scale_bits']))
samples = bytes(127 + round(((7*i) % 33 - 16) / 8 / xs) for i in range(192))
assert hashlib.sha256(samples).hexdigest() == fixture['inputs'][0]['reference']['sha256']
output = run('emulate', graph, data=samples)
assert hashlib.sha256(output).hexdigest() == fixture['outputs'][0]['reference']['sha256']
assert run('emulate-binary', 1944, graph, data=samples) == output
run('emulate-binary', 1943, graph, data=samples, reject=True)

# Two filters use two and one consecutive INT16 planes respectively.
# Exercise the odd tail, exact unit scale and rejection of overlapping spans.
args_q = ('compile', 'requant-i8', 9, 1, 2, 1, 0)
def qrow(span):
    return struct.pack('<4i', 1 << 30, 1, 0, span)
graph.write_bytes(run(*args_q, data=qrow(2) + qrow((2 << 16) | 1)))
samples_q = struct.pack('<27h', *range(-14, 13))
assert run('emulate-binary', 100000, graph, data=samples_q) == struct.pack(
    '<18b', *range(-19, -2, 2), *range(4, 13))
run(*args_q, data=qrow(2) + qrow((1 << 16) | 1), reject=True)

# Two banks of eight INT16 planes. Each bank needs a shorter input tile
# to fit its refills alongside the result. Never split a two-plane filter.
nb = run('compile', 'conv-requant-u8', 162, 162, 1, 16, 1, 128, 1, 128, 1, 0, 1, 0, 1, 8, 1, 128,
         data=bytes([129, 130, 127, 127] * 4) + struct.pack('<4i', 0, 0, 1, 0) * 4
         + b''.join(qrow(i << 16 | 2) for i in range(0, 16, 2)))
assert len(sections_of(nb)[7]) == 2 * 192
graph.write_bytes(nb)
x_tile = bytes(range(120, 132)) * (162 * 162 // 12)
y_tile = (bytes(128 + 3*(v-128) for v in x_tile) + bytes(129 - 2*(v-128) for v in x_tile)) * 4
assert run('emulate-binary', 10000000, graph, data=x_tile) == y_tile
assert run('emulate', graph, data=x_tile) == y_tile

# The second branch ends in a zero weight. Count that literal at the
# end of its core's stream before allocating prefix codes.
dual = next(m for m in fixtures['models'] if m['name'] == 'dual-u8')
other = bytes([0, 42, 85, 127, 169, 212, 255] * 3)[:18] + struct.pack('<ii', -3096, 9289)
pair = run('compile', 'dual-u8', 8, 8, 3, 2, 4/255, 127, .5/255, 127, 5.171875/255, 108,
           6, 6, 1, 2, 3.5/255, 127, .75/255, 127, 2.375/255, 99, data=weights+bias+other)
assert hashlib.sha256(pair).hexdigest() == dual['model']['sha256']
run('compile', 'conv', 3, 3, 1, 1, '0x1p-126', 0, '0x1.8p-24', 0, '0x1p-126', 0,
    data=bytes(9) + struct.pack('<i', 33554432), reject=True)
run('compile', 'conv', 3, 3, 1, 1, 1, 0, 1, 0, 1, 0, data=bytes([127])*9 + struct.pack('<i', 2**31-1), reject=True)

# A depthwise input larger than SRAM needs a refill window for every
# channel. Vary the active tap to distinguish halo and pitch mistakes.
image = np.random.default_rng(29).integers(0, 256, (8, 257, 257), 'u1')
params = np.eye(8, 9, dtype='u1').tobytes() + bytes(32)
graph.write_bytes(run('compile', 'conv', 257, 257, 8, 8, 1, 0, 1, 0, 1, 0, 3, 1, 2, 8, data=params))
padded = np.pad(image, ((0, 0), (1, 1), (1, 1)))
expected = np.stack([padded[i, i//3:i//3+257:2, i%3:i%3+257:2] for i in range(8)])
assert run('emulate', graph, data=image.tobytes()) == expected.tobytes()
# In contrast the linked subsampler must retain its entire 512×512×2 result.
run('compile', 'subsample2', 1024, 1024, 1, 2, 1, 0, 1, 0, 1, 0,
    512, 512, 2, 1, 1, 0, 1, 0, 1, 0, data=bytes(48), reject=True)
# The encoded weight is (code - zero) modulo 256. Both endpoints
# are valid offsets even though neither fits in a signed byte.
for weight, zero, pixel in [(255, 0, 2), (0, 255, 0)]:
    graph.write_bytes(run('compile', 'conv', 3, 3, 1, 1, 1, 1, 1, zero, 9, 0,
                          data=bytes([weight])*9 + bytes(4)))
    assert run('emulate', graph, data=bytes([pixel])*9) == b'\xff'
graph.write_bytes(nb[:-1] + bytes([nb[-1] ^ 1]))
run('emulate', graph, data=samples, reject=True)

# Same fixture, per-channel symmetric INT8 weights and affine activations.
signed = bytes([129, 192, 0, 64, 127] * 11)[:54] + struct.pack('<2i2f', 8096, -16192, 0.25/127, 0.25/127)
nb = run('compile', 'conv-i8', 8, 8, 3, 2, 4/255, -1, 0.02028186246752739, -20, data=signed)
assert hashlib.sha256(nb).hexdigest() == '4696cd51979477ce1c0c17dcdb40290a4973deaaa1c92e2958d5ae44525984e9'
graph.write_bytes(nb)
output = run('emulate', graph, data=bytes(x ^ 128 for x in samples))
assert hashlib.sha256(output).hexdigest() == 'dcc52ce899cfb0b708d6816b15cf8a83db796e78559b2a2b74196fe3f9a4081e'

# Mode 9 does not produce 32-bit accumulators on A733 silicon.
def clipped(s):
    d = memoryview(s[nbg_fixture.NN]).cast('I')
    d[1] = d[1] & ~48 | 16
    d[15] &= ~(1 << 21)
    d[20] |= 1 << 26

graph.write_bytes(nbg_fixture.rewrite(nb, clipped))
run('inspect', graph, reject=True)

# Eight cores split 2051 filters into groups of 256 and 257. The last
# padded tap is a literal zero even when the high count byte is nonzero.
channels = np.arange(2051)
gains = (channels % 64).astype('i1')
offsets = (10 - channels % 23).astype('<i4')
scales = np.where(channels % 2, .25, .5).astype('<f4')
graph.write_bytes(run('compile', 'conv-i8', 1, 1, 10, len(channels), 1, -1, 1, 0, 1, 0, 1,
                      data=gains.repeat(10).tobytes() + offsets.tobytes() + scales.tobytes()))
expected = np.rint((offsets + 2 * gains) * scales).astype('i1')
assert run('emulate', graph, data=b'\x01' + b'\xff' * 9) == expected.tobytes()

# Padded stride two with a partial second group of output kernels.
image = np.arange(5*7*9).reshape(5, 7, 9) % 13 - 6
filters = np.arange(37*5*5*5).reshape(37, 5, 5, 5) % 7 - 3
params = (filters + 123).astype('u1').tobytes() + bytes(37*4)
conv_args = ('compile', 'conv', 9, 7, 5, 37, 1, 101, 1, 123, 8, 130, 5)
graph.write_bytes(run(*conv_args, 2, 2, data=params))
windows = np.lib.stride_tricks.sliding_window_view(np.pad(image, ((0, 0), (2, 2), (2, 2))),
                                                  (5, 5), axis=(1, 2))
sums = np.einsum('ihwrs,oirs->ohw', windows[:, ::2, ::2], filters)
expected = (np.rint(sums / 8) + 130).clip(0, 255).astype('u1')
assert run('emulate', graph, data=(image + 101).astype('u1').tobytes()) == expected.tobytes()
run(*conv_args, 3, 2, data=params, reject=True)
run(*conv_args, 2, 3, data=params, reject=True)

# Max pooling consumes four results per window and discards the
# incomplete bottom and right edges.
graph.write_bytes(run(*conv_args, 2, 1, 1, 'maxpool', data=params))
sums = np.einsum('ihwrs,oirs->ohw', windows[:, :6, :8], filters)
peaks = sums.reshape(37, 3, 2, 4, 2).max(axis=(2, 4))
expected = (np.rint(peaks / 8) + 130).clip(0, 255).astype('u1')
assert run('emulate', graph, data=(image + 101).astype('u1').tobytes()) == expected.tobytes()
run(*conv_args, 2, 2, 1, 'maxpool', data=params, reject=True)

# Depthwise scalar gains use the center tap of a spatial filter.
# The final core stripe is short. Each channel has its own gain and bias.
image = np.arange(13*6, dtype='u1').reshape(13, 6)
gains = np.arange(13) - 6
params = (gains + 121).astype('u1').tobytes() + gains.astype('<i4').tobytes()
conv_args = ('compile', 'conv', 3, 2, 13, 13, 1, 37, 1, 121, 2, 128, 1, 0, 1)
graph.write_bytes(run(*conv_args, 13, data=params))
expected = np.rint((image.astype(int) - 36) * gains[:, None] / 2) + 128
assert run('emulate', graph, data=image.tobytes()) == expected.astype('u1').tobytes()
run(*conv_args, 2, data=params, reject=True)

# The FP32 low bits distinguish a pure shift from a binary16 round trip.
models = json.loads((ROOT / 'tools/npu-models.json').read_text())['models']
shift = next(m for m in models if m['name'] == 'relative-shift128')
nb = run('compile', 'relative-shift', 4, 128)
assert hashlib.sha256(nb).hexdigest() == shift['model']['sha256']
graph.write_bytes(nb)
assert run('inspect', graph).count(b'format=0') == 2
x = ((np.arange(4*128*255) * 37 % 251 - 125) / 16 + 2**-15).astype('<f4').tobytes()
assert hashlib.sha256(x).hexdigest() == shift['input']['sha256']
assert hashlib.sha256(run('emulate', graph, data=x)).hexdigest() == shift['reference']['sha256']
reject_shifted_output(4)
graph.write_bytes(run('compile', 'relative-shift', 3, 64))
x = np.arange(3*64*127, dtype='<f4').reshape(3, 64, 127)
y = np.pad(x, ((0,0), (0,0), (1,0))).reshape(3,128,64)[:,1:].reshape(x.shape)[:,:,:64]
assert run('emulate', graph, data=x.tobytes()) == y.tobytes()
run('compile', 'relative-shift', 4, 164, reject=True)

# The two-stage fixture starts with the same image and weight pattern.
# Use binary32 for the second stage's half-step ties.
ws = np.float32(.75/255)
second = np.rint((np.arange(36, dtype='f4') % 7 - 3) / 8 / ws) + 127
params = weights[:18] + bias + second.clip(0, 255).astype('u1').tobytes() + struct.pack('<ii', 3941, -1970)
nb = run('compile', 'subsample2', 8, 8, 1, 2, xs, 127, .5/255, 127, 1.375/255, 0,
         4, 4, 2, 2, 1.375/255, 0, ws, 127, .576171875/255, 0, data=params)
assert hashlib.sha256(nb).hexdigest() == '6110a0d5a6146cd31473c217060ec2ae875025f25a39fa993476c5912d6a8544'
graph.write_bytes(nb)
assert run('emulate', graph, data=samples[:64]) == bytes([0, 255, 57, 0, 35, 0, 0, 96])

# The final shader workgroup has fewer than 32 elements.
graph.write_bytes(run('compile', 'reciprocal', 2, 5, 7, 'f16'))
x = np.arange(1, 71, dtype='<f2')
assert run('emulate', graph, data=x.tobytes()) == (1 / x).tobytes()
assert run('emulate-binary', 50000, graph, data=x.tobytes()) == (1 / x).tobytes()

# Two complete rows and one value. Both constants stay at offset zero
# in the second dispatch. The pinned simulator ran this native graph.
graph.write_bytes(run('compile', 'reciprocal', 65537, 'f16'))
assert hashlib.sha256(graph.read_bytes()).hexdigest() == '431691b5b8a48acc092bafebcdc0765bf8bc19e7e47305a6651ca604cf5df38b'
x = ((np.arange(65537) * 123 % 2047 - 1023) / 8).astype('<f2')
x[-1] = -4
with np.errstate(divide='ignore'):
    assert run('emulate', graph, data=x.tobytes()) == (1 / x).tobytes()

# The reciprocal shader saturates at zero and rounds a binary32 quotient.
graph.write_bytes(run('compile', 'reciprocal', 1, 32, 10))
x = (0, 1024, -1024, 2048, 16380, -16380, 8191, -8191)
y = (32767, 32767, -32768, 16384, 2049, -2049, 4096, -4096)
assert run('emulate', graph, data=struct.pack('<8h', *x)*4) == struct.pack('<8h', *y)*4

# The A733 can round 2^23/819 down at the half-code boundary. Set the
# previous mass to 819 everywhere with no new value contribution. Compare
# the whole shader encoding independently of the functional emulator.
fmt = [15, 10, 11, 8, 9, 8, 8, 8, 9, 11, 11, 10, 8, 8, 15, 4, 8, 8, 15, 3, 3]
reference = run('compile', '--reference-layout', 'attention-rounded', *fmt)
assert hashlib.sha256(reference).hexdigest() == 'fdea24da2e3a8968ee2e32cab83518af6f7786e0b5a66811799f7a1e70c22f93'
nb = run('compile', 'attention-rounded', *fmt)
assert len(nb) < len(reference)
# Both differences must read the same SRAM vector that supplies output 0.
# A zero row stride on an external second operand times out on the A733.
sections = sections_of(nb)
patches = list(struct.iter_unpack('<7I', sections[10]))
reads = []
for kind, _, _, _, start, count, _, _ in struct.iter_unpack('<8I', sections[4]):
    ports = {p[1]: p[2:5] for p in patches[start:start+count] if p[0] == 1}
    if ports.get(28) == (2, 0, 0):
        assert kind == 8 and ports[24][0] == 8
        maximum = ports[24]
    if 136 in ports:
        reads.append(ports[136])
assert reads.count(maximum) == 2
graph.write_bytes(nb)
context = struct.pack('<h', -2000) * (256 * 44)
mass = struct.pack('<h', 819) * 256
raw = bytes(45056*2 + 67232 + 256 + 46080) + context + bytes(512) + mass
assert run('emulate', graph, data=raw) == bytes(512) + mass + struct.pack('<h', -2001) * (256 * 44)
fmt[5] = fmt[7] = 9  # Larger midpoints need more than 24 significant bits.
run('compile', 'attention-rounded', *fmt, reject=True)

# Zero filters leave only the half-precision residual, converted to Q10.
params = bytes(44 + 176*(31*2 + 4 + 176 + 4)) + struct.pack('<f', 1)*176
graph.write_bytes(run('compile', 'temporal', 8, 8, 15, 13, 9, 10, data=params))
raw = bytes(2*176*158) + struct.pack('<e', 1)*176*128
assert run('emulate', graph, data=raw) == struct.pack('<h', 1024)*176*128

# Compressible projections still need room for the normalization workspace.
params = bytes(2*176*4) + b''.join(bytes(n*(176+4)) + struct.pack('<f', 0.5)*n for n in (176, 352))
for bad in (params[:-1], params + b'\0'):
    run('compile', 'context', 10, 10, 10, 10, 10, 10, data=bad, reject=True)
graph.write_bytes(run('compile', 'context', 10, 10, 10, 10, 10, 10, data=params))
raw = bytes(2*128*176) + struct.pack('<e', 1)*128*176
assert run('emulate', graph, data=raw) == struct.pack('<h', 1024)*128*176 + bytes(2*128*176)

# The reference entry changes layout on both sides of Swish. The native
# entry keeps the expanded plane in place and folds all five projections.
def projection(inputs, outputs):
    return (np.eye(outputs, inputs, dtype=np.int8).tobytes() + bytes(outputs * 4)
            + struct.pack('<f', .5) * outputs)


params = norm_params(176) * 2 + projection(176, 704) + projection(704, 176)
params += b''.join(projection(176, n) for n in (352, 180, 176))
raw = np.arange(-11264, 11264, dtype='<i2').tobytes()
outputs = []
for flags in ((), ('--reference-layout',)):
    nb = run('compile', *flags, 'entry', *([10] * 10), data=params)
    graph.write_bytes(nb)
    outputs.append(run('emulate', graph, data=raw))
    # The physical descriptor counts are distinct even for the same arithmetic.
    nn = sections_of(nb)[nbg_fixture.NN]
    assert len(nn) == (48 if flags else 32) * 192
    width, = struct.unpack_from('<I', nn, 11 * 192 + 4)
    assert (width >> 6 & 8191, width >> 19) == ((128, 1) if flags else (64, 2))
assert outputs[0] == outputs[1] and any(outputs[0][45056:])

# A signed permutation with varying channel gains distinguishes the two
# transpose directions, per-output bias, scale and row order.
cols = range(176)
weights = bytes(255 if k == (5 * o + 7) % 176 else 0 for o in cols for k in cols)
params = weights + struct.pack('<176i', *(2 * i for i in cols)) + struct.pack('<176f', *((1 + i % 2) / 2 for i in cols))
graph.write_bytes(run('compile', 'linear', 8, 176, 176, 1, 1, data=params))
assert run('inspect', graph).count(b'bytes=2816 scale=1 zero=0') == 2
sample = list(range(-1408, 1408, 2))
expected = [(o - sample[r * 176 + (5 * o + 7) % 176] // 2) * (1 + o % 2) for r in range(8) for o in cols]
assert run('emulate', graph, data=struct.pack('<1408h', *sample)) == struct.pack('<1408h', *expected)
run('compile', 'linear', 8, 176, 176, 1, 1, data=params[:-1], reject=True)

# Compare load and store tiling with the pinned simulator. Only the
# eight-row cases also share the SDK's choice of scratch window sizes.
for rows, k, n, binary, result in [
    (7, 2304, 11, None, '7a43f1069981c85932dd44ced9101d595dfbe6aef5fbbc544814a35f7a9fa22e'),
    (128, 176, 180, None, '536b794b999e76647f89c817fe010e4dca9d41b25c09707fc4b4af49e42b8af9'),
    (257, 129, 193, None, '8ea19d159f421b5803110c62672a61f9d402d69a5918ce180d1d15ae3b5d4c28'),
    (8, 96, 2048, 'e8e17ab2026dde0604bc501020b940779366cfb31b4ef968d1e1d284be4ff2cf',
     '58ed638b55a0bf99945eb2c58c3fbaff317d15d6c5862cfe68b3991b50c8b2a5'),
    (8, 512, 512, 'b4e503b6b918a928741302ca13fe60c544800b9391f6e92298a505afca1d44de',
     '42fdfa3471536e69f3df84c0ea4316584ff07500e9bee7f426a00fbf963236cc'),
]:
    rng = np.random.default_rng(192)
    weights = rng.integers(-127, 128, (n, k), dtype=np.int8)
    bias = rng.integers(-1024, 1024, n, dtype='<i4')
    sample = rng.integers(-512, 512, (rows, k), dtype='<i2')
    params = weights.tobytes() + bias.tobytes() + struct.pack('<f', 1/64) * n
    nb = run('compile', 'linear', rows, k, n, 1, 1, data=params)
    if binary:
        assert hashlib.sha256(nb).hexdigest() == binary
    graph.write_bytes(nb)
    raw = run('emulate', graph, data=sample.tobytes())
    assert hashlib.sha256(raw).hexdigest() == result

# The banks share an input and write disjoint channels. A short final
# strip must reuse the first strip's coefficients and kernel grouping.
for rows, n in ((8, 1024), (77, 513)):
    w = rng.integers(-127, 128, (n, 512), dtype=np.int8)
    b = rng.integers(-1024, 1024, n, dtype='<i4')
    scales = np.ldexp(np.ones(n, dtype='<f4'), np.arange(n) % 3 - 8)
    x = rng.integers(-512, 512, (rows, 512), dtype='<i2')
    params = w.tobytes() + b.tobytes() + scales.tobytes()
    nb = run('compile', 'linear', rows, 512, n, 1, 1, data=params)
    graph.write_bytes(nb)
    expected = np.rint(((x.astype('i8') @ w.T) + b) * scales).clip(-32768, 32767)
    assert run('emulate', graph, data=x.tobytes()) == expected.astype('<i2').tobytes()

# The first channel of a bank must obey the same rounding rule as any
# other channel. Rounding the product before division would give 2.0.
params = b'\x01' + bytes(4) + struct.pack('<f', 2-3/8192)
graph.write_bytes(run('compile', 'linear', 1, 1, 1, 1+1/4096, 1+1/16384, data=params))
assert run('emulate', graph, data=struct.pack('<h', 7)) == struct.pack('<h', 14)

# A 2032-term dot product can round up even when the final shift is 58.
params = b'\x80' * (2032 * 16) + struct.pack('<i', 2**31 - 1) * 16 + struct.pack('<f', 0xF / 2**38) * 16
graph.write_bytes(run('compile', 'linear', 8, 2032, 16, 1, 1, data=params))
assert run('emulate', graph, data=struct.pack('<h', -32768) * (2032 * 8)) == struct.pack('<h', 1) * 128

# Reuse LeNet's first logit vector with a smaller scale so all ten
# probabilities are normal and nonzero. Compare each bit with the SDK.
graph.write_bytes(run('compile', 'softmax-u8', 1, 10, 1/32, 104))
raw = run('emulate', graph, data=bytes([239, 43, 124, 48, 36, 129, 128, 72, 122, 122]))
assert hashlib.sha256(raw).hexdigest() == 'f04f81168ed0df83e40df9e23e81c103103ce3166b8634d8ffb666e18e6a50f8'
run('compile', 'softmax-u8', 10, 0, 104, reject=True)

# With odds of 65 to 2, the leading probability rounds to 248.
# Sixteen reciprocal knots per octave round it up to 249.
graph.write_bytes(run('compile', 'softmax-i8', 1, 2, np.log(65/2), 0, 'i8'))
assert run('emulate', graph, data=bytes([1, 0])) == struct.pack('bb', 248-128, 8-128)

# LiteRT integer Softmax. The first row saturates, the second exercises
# the reciprocal and per-lane rounding across a non-power-of-two width.
graph.write_bytes(run('compile', 'softmax-i8', 2, 7, .125, -13, 'i8', 'q31'))
x = bytes([128, 129, 127, 0, 1, 7, 9, 127, 126, 125, 124, 123, 122, 121])
assert run('emulate', graph, data=x) == bytes([128,128,127,128,128,128,128,180,174,168,163,159,156,152])

# LiteRT INT16 probabilities. Check unequal logits as well as saturation
# and a tie, since the scrambled keyword model always emits tied logits.
graph.write_bytes(run('compile', 'softmax-i8', 4, 2, .06996273249387741, 2, 'i16', 'q31'))
x = struct.pack('8b', -128, 127, 0, 0, 50, 49, -9, 3)
expected = struct.pack('<8h', -32768, 32767, 0, 0, 1146, -1146, -13000, 13000)
assert run('emulate', graph, data=x) == expected
assert run('emulate-binary', 1000000, graph, data=x) == expected

# Multiple softmax blocks on a non-power-of-two row. SDK simulator output.
graph.write_bytes(run('compile', 'softmax', 128, 176))
sample = np.random.default_rng(7).standard_normal((128, 176)).astype('<f4').astype('<f2')
raw = run('emulate', graph, data=sample.tobytes())
assert hashlib.sha256(raw).hexdigest() == '1588058662bf6f02a24620460d1f59cfa73d70bf716d0efe7617d2122ee4645f'

# Independent rows need only one block of intermediate results on chip.
# Move the winning codes across both the row and the block boundary.
graph.write_bytes(run('compile', 'softmax-u8', 103, 2048, .125, 121, 'u8'))
sample = np.zeros((103, 2048), dtype='u1')
expected = np.zeros_like(sample)
for row in range(len(sample)):
    winners = 1 << (row % 4)
    columns = (row * 67 + np.arange(winners)) % 2048
    sample[row, columns] = 255
    expected[row, columns] = min(255, 256 // winners)
assert run('emulate', graph, data=sample.tobytes()) == expected.tobytes()
assert run('emulate-binary', 5000000, graph, data=sample.tobytes()) == expected.tobytes()

# Odd RGB image. Independent integer convolution, with both strides rounded up.
params = b''.join(bytes(128 + 7*i%11 - 5 for i in range(9*c*k)) + bytes(k*4) for c,k in [(3,4), (4,7)])
graph.write_bytes(run('compile', 'subsample2', 37, 29, 3, 4, 1, 121, .0625, 128, 1, 0,
                      19, 15, 4, 7, 1, 0, .0625, 128, 1, 0, data=params))
raw = run('emulate', graph, data=bytes(i*31%251 for i in range(37*29*3)))
assert hashlib.sha256(raw).hexdigest() == 'eb70448dc622c4704ea314cb1b5c4c33a2ed4ef927bf7ac16c2734e84534810a'

# A cropped 3x3 center tap followed by a padded 5x5 center tap. Compare a
# direct SRAM edge with an external plane copy and a gap in the producer.
def center(width, k, pad, src, dst):
    taps = bytearray(k*k + 4)
    taps[k*k//2] = 1
    sections = sections_of(run('compile', 'conv', width, width, 1, 1, 1, 0, 1, 0, 1, 0,
                               k, pad, 1, data=taps))
    return struct.pack('<7I', src, dst, len(sections[24]), 0, 0, 0, 0) + sections[7] + sections[24]


ring = 0xffffffff
pair = struct.pack('<3IffIIII', 2, 2, 1, 1, 1, 4, 0, 0, 0)
start = pair + center(7, 3, 0, 0, ring)
graph.write_bytes(run('compile', 'vision', data=start + center(5, 5, 2, ring, 0)))
pixels = np.arange(49, dtype='u1').reshape(7, 7)
assert run('emulate', graph, data=pixels.tobytes()) == pixels[1:-1, 1:-1].tobytes()
run('compile', 'vision', data=start + center(6, 5, 2, ring, 0), reject=True)
# Changing placement must never erase a source operation. A ReLU flag
# on a linked convolution is outside the standalone descriptor contract.
flagged = bytearray(start)
flagged[len(pair) + 28 + 2*4 + 3] |= 1
run('compile', 'vision', data=flagged + center(5, 5, 2, ring, 0), reject=True)

# Two unequal residual bands. The primary input advances by one band
# per channel, the skip and output by a full plane. Exercise both paths
# with a small tensor independent of the device cache capacity.
from vision import Layer, Vision
identity = sections_of(run('compile', 'conv', 9, 7, 2, 2, 1, 0, 1, 0, 1, 0,
                           1, 0, 1, data=bytes([1, 0, 0, 1]) + bytes(8)))
skip = sections_of(run('compile', 'add-u8', 9, 7, 2, 1, 0, 1, 0, 1, 0))
bands = Vision()
bands._bands([Layer(identity)] * 2, 4, 0, 0, True, True, skip)
nb = bands.compile(work / 'npucc', 0x3f800000, 0x3f800000, 4)
graph.write_bytes(nb)
codes = bytes(range(126))
assert run('emulate', graph, data=codes) == bytes(2*x for x in codes)


def skip_first_row(sections):
    # Both ports move together. Each band is still locally in bounds.
    for patch in (14, 16):
        struct.pack_into('<I', sections[nbg_fixture.PATCH], patch*28+16, 9)

graph.write_bytes(nbg_fixture.rewrite(nb, skip_first_row))
run('inspect', graph, reject=True)
graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into(
    '<I', s[nbg_fixture.NN], 2*192 + 32*4, 36 << 16 | 9)))
run('inspect', graph, reject=True)

# A skip on port A and a projected band on B. Swapping them would change
# the rounding of B's correction. The projected input uses compact planes.
def signed_filter(scale, zero, matrix):
    data = np.array(matrix, 'i1').tobytes() + struct.pack('<3i3f', 0, 0, 0, *[scale * 2]*3)
    return Layer(sections_of(run('compile', 'conv-i8', 8, 8, 3, 3, .5, 0, scale, zero, 1, 0, 1, data=data)))


scale = 263 / 512
layers = [signed_filter(.5, 0, np.eye(3)), signed_filter(scale, -65, [[0,0,0], [1,0,0], [0,1,0]])]
skip = sections_of(run('compile', 'add-i8', 8, 8, 3, .5, 0, scale, -65, 1, 127))
bands = Vision()
bands._bands(layers, 5, 0, 0, True, True, skip, secondary=True)
signed = bands.compile(work / 'npucc', 0x3f000000, 0x3f800000, 4)
graph.write_bytes(signed)
x = np.arange(-64, 128).reshape(3, 64)
z = np.clip(np.vstack([np.zeros(64), x[:2]]) - 65, -128, 127)
y = np.rint(.5*x + scale*z + 33.375) + 127
assert run('emulate', graph, data=x.astype('i1').tobytes()) == y.clip(-128, 127).astype('i1').tobytes()


def move_secondary(sections):
    patches = sections[nbg_fixture.PATCH]
    start = struct.unpack_from('<I', patches, 16*28+16)[0]
    struct.pack_into('<I', patches, 16*28+16, start+1)


graph.write_bytes(nbg_fixture.rewrite(signed, move_secondary))
run('inspect', graph, reject=True)

from sequence import _combine, _lower, _ports

# Only a private, exact rebias can disappear into the output store.
flip = bytes(i ^ 128 for i in range(256))
lookup = ['compile', 'lookup', 'i8', '1', '3', 'u8', '1', '131', '3', '2', '1']
for readers, lut_bytes in ((1, flip), (2, flip), (1, bytes(range(256)))):
    stages = [(list(map(str, dw3)), b''), (lookup, lut_bytes)]
    ops, ports, _ = _combine(None, stages, [['x', 't'], ['t', 'y']], dict(t=readers))
    if readers == 1 and lut_bytes == flip:
        assert ports == [['x', 'y']] and ops[0][0][-2:] == ['131', 'out-u8']
    else:
        assert ops == stages

# A cancelling lookup pair may feed several consumers, including a
# public output that must still have its own producer.
reverse = [*lookup[:2], *lookup[5:8], *lookup[2:5], *lookup[8:]]
pair = [(lookup, flip), (reverse, flip)]
names = [['x', 'a'], ['a', 'b']]
for public in (set(), {'b'}):
    ops, ports, _ = _combine(None, pair + [(lookup, flip)], names + [['b', 'y']],
                             dict(x=1, a=1, b=1 + len(public)), public)
    assert ports == ([['x', 'b'], ['b', 'y']] if public else [['x', 'y']])

# Both inputs of a residual add must switch representation together.
add = 'compile add-i8-q31 3 2 1 1 3 1 3 1 3'.split()
pool = 'compile maxpool-u8 3 2 1 2 1 0 1 131'.split()
chain = [(list(map(str, dw3)), b''), (add, None), (lookup, flip), (pool, None)]
edges = [['x', 'a'], ['a', 'a', 'b'], ['b', 'c'], ['c', 'y']]
for public in ({'y'}, {'a', 'y'}):
    ops, ports, _ = _combine(None, chain, edges, dict(a=2 + ('a' in public), b=1, c=1, y=1), public)
    assert ops[1][0][1] == ('add-i8-q31' if 'a' in public else 'add-u8-q31')
    assert ports[-1] == ['c' if 'a' in public else 'b', 'y']

# A long flat vector dispatches as planes. No folded dimension may leak
# into the physical link, including unused size fields.
lut = run('compile', 'lookup', 'i8', 1, 0, 'i8', 1, 0, 65536, data=bytes(range(256)))
graph.write_bytes(lut)
assert run('emulate-binary', 65536, graph, data=bytes(range(256))*256) == bytes(range(256))*256
run('emulate-binary', 65535, graph, data=bytes(65536), reject=True)
# A valid checksum does not make a different lookup instruction equivalent.
graph.write_bytes(nbg_fixture.rewrite(lut, lambda s: struct.pack_into(
    '<I', s[nbg_fixture.NN], 22 * 4, 0)))
run('emulate-binary', 65536, graph, data=bytes(65536), reject=True)
mul = run('compile', 'mul-i8-q31', 'shape', 65536, 1, 0, 1, 0, 1, 0)
ports = _ports(work / 'npucc', [lut, mul], [['x', 't'], ['t', 'b', 'y']])
assert ports['y']['rank'] == '1' and ports['y']['sizes'] == '65536,1,1,1,1,1'
graph.write_bytes(mul)
assert run('emulate', graph, data=bytes(range(256))*256 + b'\1'*65536) == bytes(range(256))*256

# Appending real-zero channels to a private projection can store them
# in the same pass. Preserve nonzero UINT8 weight origins and separate
# signed scales. A live unpadded result or a different fill blocks it.
for signed in (False, True):
    suffix = '-i8' if signed else '-u8'
    zero = -7 if signed else 97
    cmd = ['compile', 'conv-i8' if signed else 'conv', '8', '4', '2', '2', '1', '0']
    if not signed:
        cmd.extend(['1', '123'])
    cmd.extend(['1', str(zero), '1', '0', '1'])
    weights = bytes([1, 0, 0, 1] if signed else [124, 123, 123, 124]) + struct.pack('<ii', 2, 4)
    if signed:
        weights += struct.pack('<ff', 1, .5)
    pad = ['compile', 'channels' + suffix, '8', '4', '2', '1', '2', '1', str(zero), str(zero)]
    stages = [(cmd, weights), (pad, None)]
    ports = [['x', 'z'], ['z', 'y']]

    def folded(uses):
        return _combine(work / 'npucc', stages, ports, dict(z=uses))[2]

    assert not folded(2)
    graph.write_bytes(folded(1)[0])
    expected = np.full((5, 32), zero)
    expected[1] += np.arange(32) + 2
    expected[2] += np.rint((np.arange(32, 64) + 4) * (.5 if signed else 1)).astype(int)
    assert run('emulate', graph, data=bytes(range(64))) == expected.astype('u1').tobytes()
    pad[-1] = str(zero + 1)
    assert not folded(1)
    pad[-1] = str(zero)

    # Feed the projection through the padded skip. Perturb both borders
    # at that link so only the skip itself should carry the perturbation.
    reader = [*cmd[:7], str(zero), *cmd[8:]]
    project = [*reader[:5], '5', *reader[6:]]
    identity = weights[:4]
    unit = struct.pack('<f', 1) if signed else b''
    border = bytes([0 if signed else 123])
    add = ['compile', 'add' + suffix, '8', '4', '5', *(['1', str(zero)] * 3)]
    path = [(reader, identity + bytes(8) + unit*2),
            (project, border*2 + identity + border*4 + bytes(20) + unit*5)]
    branch = [stages[0], *path, stages[1], (add, None)]
    names = [['x', 'z'], ['z', 'a'], ['a', 'b'], ['z', 'y'], ['y', 'b', 'out']]
    models, bindings, _ = _lower(work / 'npucc', branch, names, dict(z=2, a=1, b=1, y=1, out=1), True, {}, {})
    assert bindings == [['x', 'y'], ['y', 'out']]
    graph.write_bytes(models[1])
    changed = expected.copy()
    changed[[0, 3, 4]] += 1
    out = run('emulate', graph, data=changed.astype('u1').tobytes())
    assert out == (changed + expected - zero).astype('u1').tobytes()

# Keep the skip alive across two filters. The first exchanges channels,
# so a stale skip or reading the projection twice changes the sum.
identity = ['compile', 'conv-i8', '8', '6', '2', '2', '1', '-3', '1', '-3', '1', '0', '1']
unit = identity, struct.pack('<4b2i2f', 1, 0, 0, 1, 0, 0, 1, 1)
add = ['compile', 'add-i8', '8', '6', '2', *(['1', '-3'] * 3)]
exchange = identity, struct.pack('<4b2i2f', 0, 1, 1, 0, 0, 0, 1, 1)
branch = [unit, exchange, unit, (add, None), unit]
names = [['x', 'a'], ['a', 'b'], ['b', 'c'], ['a', 'c', 'sum'], ['sum', 'y']]
for uses in (3, 2):
    models, bindings, _ = _lower(work / 'npucc', branch, names,
                                 dict(a=uses, b=1, c=1, sum=1, y=1), True, {}, {})
    if uses == 3:
        assert bindings[0] == ['x', 'a']
    else:
        assert bindings == [['x', 'y']]
graph.write_bytes(models[0])
data = bytes(range(96))
assert run('emulate', graph, data=data) == bytes(min(127, 2*x+48+3) for x in range(48)) * 2


def cold_skip(sections):
    # Move the secondary ring and its end together into unwritten SRAM.
    patches = sections[nbg_fixture.PATCH]
    for i, patch in enumerate(struct.iter_unpack('<7I', patches)):
        if patch[1] in (136, 140):
            struct.pack_into('<I', patches, 28*i + 16, 256*1024 + (patch[1]-136)*64)


graph.write_bytes(nbg_fixture.rewrite(models[0], cold_skip))
run('emulate', graph, data=data, reject=True)


# The private sum is x + real zero. Preserve every signed code through
# an asymmetric channel pad, including both extremes and the zero code.
small = [*identity[:2], '8', '16', *identity[4:]]
copy = small, unit[1]
zeros = small, bytes(12) + struct.pack('<2f', 1, 1)
plus = [*add[:3], '16', *add[4:]]
pad = ['compile', 'channels-i8', '8', '16', '2', '1', '2', '1', '-3', '-3']
filters = np.eye(5, dtype='i1').tobytes() + bytes(20) + struct.pack('<5f', *([1]*5))
drain = [*small[:4], '5', '5', *small[6:]], filters
path = [copy, zeros, (plus, None), (pad, None), drain]
names = [['x', 'a'], ['a', 'b'], ['a', 'b', 'sum'], ['sum', 'pad'], ['pad', 'y']]
models, bindings, _ = _lower(work / 'npucc', path, names, dict(a=2, b=1, sum=1, pad=1, y=1), True, {}, {})
assert bindings == [['x', 'y']]
graph.write_bytes(models[0])
data = bytes(range(256))
border = bytes([253])*128
assert run('emulate', graph, data=data) == border + data + border*2


# Each bank reads both channels but writes just one of them.
def point(outputs, matrix):
    return sections_of(run('compile', 'conv', 16, 16, 2, outputs, 1, 0, 1, 0, 1, 0,
                           1, 0, 1, data=bytes(matrix) + bytes(outputs*4)))


outer = Layer(point(2, [1, 0, 0, 1]))
swap = Layer(point(2, [0, 1, 1, 0]))
swap.groups = [point(1, [0, 1]), point(1, [1, 0])]
grouped = Vision()
grouped._bands([outer, swap, outer], 0, 0, 0, True, True)
swapped = grouped.compile(work / 'npucc', 0x3f800000, 0x3f800000, 4)
graph.write_bytes(swapped)
plane = bytes(range(256))
assert run('emulate', graph, data=plane + plane[::-1]) == plane[::-1] + plane


def overlap(sections, first, second):
    patches = sections[nbg_fixture.PATCH]
    start = struct.unpack_from('<I', patches, first*28 + 16)[0]
    struct.pack_into('<I', patches, second*28 + 16, start)


graph.write_bytes(nbg_fixture.rewrite(swapped, lambda s: overlap(s, 1+5+2, 1+5+6+2)))
run('emulate', graph, data=plane + plane[::-1], reject=True)

# Three disjoint strips form one image. The next filter reads both planes.
depth = Layer(sections_of(run('compile', 'conv', 16, 16, 2, 2, 1, 0, 1, 0, 1, 0,
                              3, 1, 1, 2, data=(bytes(4)+b'\1'+bytes(4))*2+bytes(8))))
stack = Vision()
stack._bands([outer, depth], 6, 0, ring, True, False, ends=[6, 12, 16])
stack._bands([outer, outer], 0, ring, 0, False, True)
stored = stack.compile(work / 'npucc', 0x3f800000, 0x3f800000, 4)
graph.write_bytes(stored)
assert run('emulate', graph, data=plane + plane[::-1]) == plane + plane[::-1]
graph.write_bytes(nbg_fixture.rewrite(stored, lambda s: overlap(s, 1+5+2, 1+5+6+5+2)))
run('emulate', graph, data=plane + plane[::-1], reject=True)

# The second band still needs two rows of the 7x7 top padding. Only
# the first and last maxima see a padded edge. Assemble both planes
# with their full pitch before the pointwise consumer reads them.
taps = np.zeros((2, 2, 7, 7), dtype='u1')
taps[0, 0, 3, 3] = taps[1, 1, 3, 3] = 1
wide = Layer(sections_of(run('compile', 'conv', 17, 17, 2, 2, 1, 0, 1, 0, 1, 0,
                            7, 3, 1, data=taps.tobytes() + bytes(8))))
maximum = Layer(sections_of(run('compile', 'maxpool-u8', 17, 17, 2, 3, 2, 1, 1, 0)))
tail = Layer(sections_of(run('compile', 'conv', 9, 9, 2, 2, 1, 0, 1, 0, 1, 0,
                            1, 0, 1, data=bytes([1, 0, 0, 1]) + bytes(8))))
stack = Vision()
stack._bands([wide, maximum], 4, 0, ring, True, False, ends=[1, 5, 9])
stack._bands([tail], 0, ring, 0, False, True)
graph.write_bytes(stack.compile(work / 'npucc', 0x3f800000, 0x3f800000, 4))
image = np.random.default_rng(31).integers(0, 256, (2, 17, 17), 'u1')
windows = np.lib.stride_tricks.sliding_window_view(np.pad(image, ((0, 0), (1, 1), (1, 1))),
                                                  (3, 3), axis=(1, 2))
assert run('emulate', graph, data=image.tobytes()) == windows[:, ::2, ::2].max(axis=(-2, -1)).tobytes()

start = struct.pack('<3IffIIII', 3, 2, 0, 1, 1, 4, 0, 0, 0) + center(7, 3, 0, 0, 0)
# The CLI must size its external pool independently of the embedded workspace.
far = (1 << 22) + 32
last = center(5, 5, 2, far, 0)
for count, pitch in ((5, 5), (4, 5), (1, 1 << 28)):
    copy = struct.pack('<7I', 0, far, 0xffffffff, count, 5, 5, pitch)
    result = run('compile', 'vision', data=start + copy + last, reject=count != 5)
    if result:
        graph.write_bytes(result)
        assert run('emulate', graph, data=pixels.tobytes()) == pixels[1:-1, 1:-1].tobytes()

# Distinguish binary32 intermediate rounding, half subnormal flushing and
# operand order. All are observable on the pinned simulator.
for op, a, b, expected in [('mul', 16385, 4097, 8194), ('add', 0x4000, 0x0801, 8192),
                           ('add', 0x0800, 0x03ff, 0), ('sub', 0x3800, 0x3c00, -2048)]:
    graph.write_bytes(run('compile', op, 3, 17))
    raw = struct.pack('<H', a)*51 + struct.pack('<H', b)*51
    for cmd in [('emulate',), ('emulate-binary', 51)]:
        assert run(*cmd, graph, data=raw) == struct.pack('<h', expected)*51
run('emulate', graph, data=raw[:-1], reject=True)
run('emulate', graph, data=raw + b'x', reject=True)
run('emulate', graph, data=b'\x00\x7c' + raw[2:], reject=True)
run('compile', 'mul-add', 1024, 256, reject=True)  # No room for the intermediate after SRAM setup.
# An odd plane needs a padded SRAM ring and unpadded external strides.
# Hash from the pinned compiler for the same topology and fixed-point positions.
assert hashlib.sha256(run('compile', 'mul-add-rhs', 17, 173)).hexdigest() == (
    '9231814c8103c3937fff1285997872212a98bda005a035ea7efe0b02fcefd2a4')
# The Q3 product rounds half codes to even and saturates before Add.
# Its scale doubles for Q4, while the half input scales by sixteen.
raw = struct.pack('<5h5h5e', 1, 3, -3, 32767, -32768, 1, 1, 1, 4, 4, 0, 1/16, -1/16, -4096, 4096)
for op in ('mul-add', 'mul-add-rhs'):
    nb = run('compile', op, 1, 5, 'q1', 'q3', 'f16', 'q3', 'q4')
    graph.write_bytes(nb)
    for cmd in [('emulate',), ('emulate-binary', 5)]:
        assert run(*cmd, graph, data=raw) == struct.pack('<5h', 0, 5, -5, -2, 0)
# A valid checksum cannot make a mismatched consumer scale canonical.
graph.write_bytes(nbg_fixture.rewrite(nb, lambda s: struct.pack_into('<I', s[nbg_fixture.NN], (48+23)*4, 1 << 25)))
run('emulate', graph, data=raw, reject=True)
run('compile', 'mul-add', 1, 5, 'q1', 'q3', 'f16', 'q3', 'q-124', reject=True)
run('compile', 'relu', 8192, 1, 12, reject=True)
run('compile', 'relu', 1, 1, 2147483648, reject=True)
# A batch is one logical operation with several launches. Compare the
# relocation and program slot on the second sample against SDK exports.
for op, extra, digest in (
    ('relu', [14], '85c22131beec958374ed4aab77079e1f415a044819de56df814e9033244ac079'),
    ('add', [], '6d5379bfd4c2b537239219f3f59b32e9ec0f27e1fdc9fd6b3569dcea9a6c8cc9'),
):
    graph.write_bytes(run('compile', op, 2, 3, 8, 16, *extra))
    assert hashlib.sha256(graph.read_bytes()).hexdigest() == digest
    x = np.arange(-384, 384, dtype='<i2')
    if op == 'relu':
        assert run('emulate', graph, data=x.tobytes()) == np.maximum(x, 0).tobytes()
    else:
        assert run('emulate', graph, data=(x / 4096).astype('<f2').tobytes() + bytes(x.nbytes)) == x.tobytes()
# An aligned total of 1792 bytes hides the 56-byte channel stride.
# Silicon pads each plane if word 19 incorrectly advertises alignment.
data = bytes((9+4)*16) + bytes([127])*(9*16*32) + bytes(4*32)
nb = run('compile', 'subsample2', 32, 28, 1, 16, 1, 0, .25, 0, 1, 0,
         16, 14, 16, 32, 1, 0, .25, 0, 1, 0, data=data)
sections = dict(struct.unpack_from('<II', nb, i)
                for i in range(60, 60 + 44 * struct.unpack_from('<I', nb, 56)[0], 44))
first, second = (struct.unpack_from('<48I', nb, sections[7] + i*192) for i in range(2))
assert not second[19] & (1 << 27)
# Both stages need room for the larger second bank and three trailing cache lines.
bank = struct.unpack_from('<I', nb, sections[23] + 12)[0]
assert first[11:13] == second[11:13] and second[12] - second[11] >= bank + 3*64
run('emulate', args.graphs / 'sm32/export_nbg_unify/network_binary.nb', data=bytes(5632), reject=True)
print('Matched native NBG graphs, reference outputs and arithmetic boundaries. Invalid inputs refused.')

# ONNX is optional for the native toolkit.
try:
    from onnx import TensorProto as T, helper, numpy_helper
except ModuleNotFoundError:
    pass
else:
    from tempfile import TemporaryDirectory
    from import_onnx import compile_args
    from sequence import compile_sequence, emulate

    def network(node, x, u, y):
        def value(name, shape):
            return helper.make_tensor_value_info(name, 1, shape)
        g = helper.make_graph([node], 'test', [value('x', x), value('u', u)], [value('y', y)])
        return helper.make_model(g, opset_imports=[helper.make_opsetid('', 17)])

    with TemporaryDirectory(dir=work) as tmp:
        d = Path(tmp)
        from onnx.reference import ReferenceEvaluator
        from import_onnx import bind_inputs, checked_graph
        node, info = helper.make_node, helper.make_tensor_value_info

        # LabelEncoder v2 compares IEEE bit patterns. The Python
        # evaluator's dictionary equates signed zeros and misses NaNs.
        label = node('LabelEncoder', ['x'], ['y'], domain='ai.onnx.ml',
                     keys_floats=[-0., 0., float('nan')], values_int64s=[1, 2, 3])
        g = helper.make_graph([label], 'labels', [info('x', T.FLOAT, [4])], [info('y', T.INT64, [4])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('ai.onnx.ml', 2)])
        compile_sequence(model, None, work / 'npucc', d / 'labels')
        bits = struct.pack('<4I', 0x80000000, 0, 0x7fc00000, 0x7fc00001)
        assert emulate(d / 'labels', work / 'npucc', dict(x=bits))['y'] == struct.pack('<4q', 1, 2, 3, -1)

        # Missing values take the configured edge even for !=. Summing two
        # large FP16 weights must not overflow before averaging.
        tree = node('TreeEnsemble', ['x'], ['y'], domain='ai.onnx.ml', tree_roots=[0, 1],
                    nodes_featureids=[0, 0], nodes_modes=helper.make_tensor('', T.UINT8, [2], [5, 5]),
                    nodes_splits=helper.make_tensor('', T.FLOAT16, [2], [0., 0.]),
                    nodes_trueleafs=[1, 1], nodes_falseleafs=[1, 1],
                    nodes_truenodeids=[0, 2], nodes_falsenodeids=[1, 3],
                    leaf_weights=helper.make_tensor('', T.FLOAT16, [4], [60000., 2., 60000., 4.]),
                    leaf_targetids=[0] * 4, n_targets=1, aggregate_function=0)
        g = helper.make_graph([tree], 'trees', [info('x', T.FLOAT16, [2, 1])], [info('y', T.FLOAT16, [2, 1])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('ai.onnx.ml', 5)])
        compile_sequence(model, None, work / 'npucc', d / 'trees')
        xs = struct.pack('<2e', float('nan'), 1.)
        assert emulate(d / 'trees', work / 'npucc', dict(x=xs))['y'] == struct.pack('<2e', 3., 60000.)

        # Both adjacent and skipped token pairs contribute. Two different
        # pairs share one bin and weights follow the output indices.
        tf = node('TfIdfVectorizer', ['x'], ['y'], mode='TFIDF', min_gram_length=2,
                  max_gram_length=2, max_skip_count=1, ngram_counts=[0, 0],
                  pool_int64s=[1, 1, 1, 2, 2, 1], ngram_indexes=[1, 0, 0], weights=[.5, 3.])
        g = helper.make_graph([tf], 'pairs', [info('x', T.INT32, [3])], [info('y', T.FLOAT, [2])])
        compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'pairs')
        tokens = struct.pack('<3i', 1, 2, 1)
        assert emulate(d / 'pairs', work / 'npucc', dict(x=tokens))['y'] == struct.pack('<2f', 1., 3.)

        # A missing optional input has no buffer or graph name.
        has = node('OptionalHasElement', [''], ['y'])
        g = helper.make_graph([has], 'absent', [], [info('y', T.BOOL, [])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        compile_sequence(model, None, work / 'npucc', d / 'absent')
        assert emulate(d / 'absent', work / 'npucc', {})['y'] == bytes([0])

        # Only inference makes Dropout independent of a live ratio.
        x = np.array([0x8000, 0x7e16, 0x3c00, 0], '<u2').view('<f2')
        inputs = [info('x', T.FLOAT16, x.shape), info('ratio', T.FLOAT, []), info('train', T.BOOL, [])]
        outputs = [info('y', T.FLOAT16, x.shape), info('mask', T.BOOL, x.shape)]
        drop = node('Dropout', ['x', 'ratio', 'train'], ['y', 'mask'])
        model = helper.make_model(helper.make_graph([drop], 'drop', inputs, outputs),
                                  opset_imports=[helper.make_opsetid('', 13)])
        path = d / 'drop'
        with np.testing.assert_raises_regex(ValueError, 'training_mode'):
            compile_sequence(model, None, work / 'npucc', path)
        fixed = bind_inputs(model, dict(train=np.array(False)))
        compile_sequence(fixed, None, work / 'npucc', path, fuse=True)
        got = emulate(path, work / 'npucc', dict(x=x))
        assert got == dict(y=x.tobytes(), mask=np.ones(x.shape, bool).tobytes())

        # The first NT tile ends inside the tensor. Preserve every bit,
        # including NaN payloads, through two different 16-bit port types.
        from onnx import defs
        if defs.has('BitCast'):
            x = np.arange(1 << 16, dtype='<u2').view('<f2')
            nodes = [node('BitCast', ['x'], ['b'], to=T.BFLOAT16),
                     node('BitCast', ['b'], ['y'], to=T.INT16)]
            outputs = [info('b', T.BFLOAT16, x.shape), info('y', T.INT16, x.shape)]
            g = helper.make_graph(nodes, 'bits', [info('x', T.FLOAT16, x.shape)], outputs)
            model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 26)])
            path = d / 'bits'
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
            ports = json.loads((path / 'plan.json').read_text())['output_formats']
            assert [ports[y]['format'] for y in ('b', 'y')] == ['7', '5']
            assert emulate(path, work / 'npucc', dict(x=x)) == dict(b=x.tobytes(), y=x.tobytes())

            # The halfway value and its neighbor coincide if the converter
            # rounds through binary64 before converting to binary32.
            edge = 2**62 + 2**38
            x = np.array([-2**63, -1, 0, edge, edge+1], '<i8')
            g = helper.make_graph([node('Cast', ['x'], ['y'], to=T.FLOAT)], 'wide cast',
                                  [info('x', T.INT64, x.shape)], [info('y', T.FLOAT, x.shape)])
            path = d / 'integer-float'
            compile_sequence(helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)]),
                             None, work / 'npucc', path, fuse=True)
            assert emulate(path, work / 'npucc', dict(x=x), steps=100000)['y'] == x.astype('<f4').tobytes()

            # Binary32 would round these endpoints out of the signed 4-bit range.
            x = np.array([-9., np.nextafter(-9., 0.), -0., np.nextafter(8., 0.), 8., np.nan], '<f8')
            g = helper.make_graph([node('Cast', ['x'], ['y'], to=T.INT4)], 'narrow int',
                                  [info('x', T.DOUBLE, x.shape)], [info('y', T.INT4, x.shape)])
            path = d / 'double-int4'
            compile_sequence(helper.make_model(g, opset_imports=[helper.make_opsetid('', 24)]),
                             None, work / 'npucc', path, fuse=True)
            assert emulate(path, work / 'npucc', dict(x=x), steps=200000)['y'] == bytes([0, 8, 0, 7, 0, 0])

        # Preserve the high word across integer casts. Divisors and
        # comparisons straddle the sign bit, and prefix sums can wrap.
        x = np.array([2**63-1, -1, -2**63, 2**32+2, -3, 2**31], '<i8')
        y = np.array([2**63+1, 2, 2**63+1, 2**32, 2**32, 1], '<u8')
        nodes = [node('Cast', ['x'], ['u'], to=T.UINT64),
                 node('Div', ['u', 'y'], ['q']), node('Mod', ['u', 'y'], ['r']),
                 node('Greater', ['u', 'y'], ['gt']), node('Where', ['gt', 'q', 'r'], ['v']),
                 node('CumSum', ['v', 'axis'], ['sum']), node('Cast', ['sum'], ['z'], to=T.INT64)]
        g = helper.make_graph(nodes, 'unsigned', [info('x', T.INT64, x.shape)],
                              [info('z', T.INT64, x.shape), info('y', T.UINT64, y.shape)],
                              [numpy_helper.from_array(y, 'y'), helper.make_tensor('axis', T.INT64, [], [0])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'unsigned'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        u = x.view('<u8')
        z = np.where(u > y, u // y, u % y).cumsum()
        assert emulate(path, work / 'npucc', dict(x=x)) == {'z': z.tobytes(), 'y': y.tobytes()}

        # Both branches capture x and reuse the same local name. The live
        # graph must agree with either compile-time specialization.
        x = np.array([-10, 10], '<f4')

        def branch(op):
            return helper.make_graph([node(op, ['x'], ['local'])], op, [], [info('local', 1, x.shape)])

        choose = node('If', ['flag'], ['y'], then_branch=branch('HardSigmoid'), else_branch=branch('Neg'))
        nodes = [node('Size', ['x'], ['n']), node('Equal', ['n', 'count'], ['flag']), choose]
        inputs = [info('x', 1, x.shape), info('count', 7, [])]
        g = helper.make_graph(nodes, 'choose', inputs, [info('y', 1, x.shape)])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        dynamic = d / 'dynamic'
        compile_sequence(model, None, work / 'npucc', dynamic, fuse=True)
        for count in (2, 3):
            path = d / str(count)
            fixed = bind_inputs(model, {'count': np.array(count, '<i8')})
            compile_sequence(fixed, None, work / 'npucc', path, fuse=True)
            expected, = ReferenceEvaluator(fixed).run(None, dict(x=x))
            assert emulate(path, work / 'npucc', dict(x=x))['y'] == expected.tobytes()
            assert emulate(dynamic, work / 'npucc', dict(x=x, count=np.array(count, '<i8')))['y'] == expected.tobytes()

        # A reverse recurrence skips the padded suffix before touching state.
        step = node('RNN', ['x', 'W', 'R', '', 'n'], ['y', 'end'], hidden_size=1,
                    activations=['Relu'], direction='reverse')
        params = [helper.make_tensor(k, 1, [1, 1, 1], [v]) for k, v in (('W', 1.), ('R', .5))]
        inputs = [info('x', 1, [2, 2, 1]), info('n', 6, [2])]
        outputs = [info('y', 1, [2, 1, 2, 1]), info('end', 1, [1, 2, 1])]
        m = helper.make_model(helper.make_graph([step], 'reverse', inputs, outputs, params))
        path = d / 'reverse-rnn'
        compile_sequence(m, None, work / 'npucc', path, fuse=True)
        data = np.array([1, 2, 3, 9], '<f4').reshape(2, 2, 1)
        got = emulate(path, work / 'npucc', dict(x=data, n=np.array([2, 1], '<i4')))
        assert got == dict(y=np.array([2.5, 2, 3, 0], '<f4').tobytes(), end=np.array([2.5, 2], '<f4').tobytes())

        # Read one axis backwards, accumulate in body order, then reverse
        # the output axis. A later node can reuse the body's local name.
        seq = np.arange(6, dtype='<f4').reshape(2, 3)
        state = info('state', 1, [2])
        total, item = info('total', 1, [2]), info('item', 1, [2])
        body = helper.make_graph([node('Add', ['state', 'item'], ['total']),
                                  node('Identity', ['total'], ['sample'])],
                                 'sum', [state, item], [total, info('sample', 1, [2])])
        scan = node('Scan', ['x', 'seq'], ['last', 'ys'], body=body, num_scan_inputs=1,
                    scan_input_axes=[-1], scan_input_directions=[1],
                    scan_output_axes=[1], scan_output_directions=[1])
        inputs = [info('x', 1, [2]), info('seq', 1, seq.shape)]
        g = helper.make_graph([scan, node('Neg', ['ys'], ['total'])], 'scan', inputs,
                              [info('last', 1, [2]), info('total', 1, seq.shape)])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'scan'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        sums = x[:, None] + seq[:, ::-1].cumsum(axis=1)
        assert emulate(path, work / 'npucc', dict(x=x, seq=seq)) == {
            'last': sums[:, -1].tobytes(), 'total': (-sums[:, ::-1]).tobytes()}

        # Loop captures seq. Refuse a live count or continuation condition.
        body = helper.make_graph([node('Identity', ['cond'], ['again']),
                                  node('Gather', ['seq', 'i'], ['item'], axis=1),
                                  node('Add', ['state', 'item'], ['total'])],
                                 'fold', [info('i', 7, []), info('cond', 9, []), state],
                                 [info('again', 9, []), total])
        loop = node('Loop', ['n', 'start', 'x'], ['last'], body=body)
        g = helper.make_graph([loop], 'loop', inputs + [info('n', 7, []), info('start', 9, [])],
                              [info('last', 1, [2])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'loop'
        with np.testing.assert_raises_regex(ValueError, 'fixed trip count'):
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
        counted = bind_inputs(model, dict(n=np.array(2, '<i8')))
        with np.testing.assert_raises_regex(ValueError, 'static boolean'):
            compile_sequence(counted, None, work / 'npucc', path, fuse=True)
        fixed = bind_inputs(counted, dict(start=np.array(True)))
        compile_sequence(fixed, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x, seq=seq))['last'] == (x + seq[:, :2].sum(axis=1)).tobytes()

        # An empty axes vector carries no runtime information. The same
        # vector selects every axis or none according to the node attribute.
        x = np.array([[2, -3, 4], [5, -2, 1]], '<f4')
        inputs = [info('x', 1, x.shape), info('axes', 7, [0])]
        nodes = [node('ReduceProd', ['x', 'axes'], ['p'], keepdims=0),
                 node('ReduceSum', ['x', 'axes'], ['copy'], noop_with_empty_axes=1)]
        g = helper.make_graph(nodes, 'empty_axes', inputs, [info('p', 1, []), info('copy', 1, x.shape)])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'empty_axes'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x)) == dict(p=x.prod().tobytes(), copy=x.tobytes())

        # Reduce a non-final axis, keeping the first of two equal minima.
        x = np.array([[0, -1, -2], [-1, -1, -3], [-1, 0, -4]], '<f2')
        g = helper.make_graph([node('ArgMin', ['x'], ['y'], axis=-2, keepdims=0)],
                              'indices', [info('x', 10, x.shape)], [info('y', 7, [3])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'indices'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == x.argmin(axis=0).astype('<i8').tobytes()

        # Scan a strided axis in reverse, carrying between the two words of each sum.
        x = np.arange(30, dtype='<i8').reshape(2, 3, 5) * 0x7fffffff
        op = node('CumSum', ['x', 'axis'], ['y'], reverse=1, exclusive=1)
        g = helper.make_graph([op], 'prefix', [info('x', 7, x.shape)], [info('y', 7, x.shape)],
                              [numpy_helper.from_array(np.array(-2, '<i4'), 'axis')])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'prefix'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        expected, = ReferenceEvaluator(model).run(None, dict(x=x))
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == expected.tobytes()

        # A repeated input needs a copy. Its name must not collide with a later transpose.
        x = np.arange(16, dtype='<f4').reshape(2, 2, 2, 2) - 5
        tr, qt = [3, 2, 1, 0], [3, 1, 0, 2]
        g = helper.make_graph([node('Abs', ['x'], ['a']), node('Neg', ['x'], ['b']),
                               node('Transpose', ['x'], ['u'], perm=tr),
                               node('Transpose', ['x'], ['v'], perm=tr),
                               node('Concat', ['u', 'v'], ['s'], axis=0),
                               node('Transpose', ['x'], ['q'], perm=qt)],
                              'sharing', [info('x', 1, x.shape)],
                              [info('a', 1, x.shape), info('b', 1, x.shape),
                               info('s', 1, [4, 2, 2, 2]), info('q', 1, x.shape)])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 13)])
        path = d / 'shared-read'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        out = emulate(path, work / 'npucc', dict(x=x))
        assert out['s'] == x.transpose(tr).tobytes()*2 and out['q'] == x.transpose(qt).tobytes()

        # The index exceeds one image row. A tie still selects the first maximum.
        x = np.arange(65537, dtype='<f4')
        x[1] = x[-1]
        g = helper.make_graph([node('Hardmax', ['x'], ['y'])], 'wide-index',
                              [info('x', T.FLOAT, x.shape)], [info('y', T.FLOAT, x.shape)])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 13)])
        path = d / 'wide-index'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        expected = np.zeros_like(x)
        expected[1] = 1
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == expected.tobytes()

        if defs.has('LogCumSumExp'):
            # NaN affects only its own prefix and takes precedence over positive infinity.
            x = np.array([[-np.inf, 0, 0], [0, np.inf, np.nan]], '<f4')
            g = helper.make_graph([node('LogCumSumExp', ['x'], ['y'], axis=-1)], 'log-prefix',
                                  [info('x', T.FLOAT, x.shape)], [info('y', T.FLOAT, x.shape)])
            model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 29)])
            path = d / 'log-prefix'
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
            got = np.frombuffer(emulate(path, work / 'npucc', dict(x=x))['y'], '<f4')
            np.testing.assert_allclose(got, [-np.inf, 0, np.log(2), 0, np.inf, np.nan], rtol=1e-6)

        # Contract a nonadjacent triple diagonal against a constant diagonal.
        x = np.arange(108, dtype='<f4').reshape(2, 3, 2, 3, 3)
        w = np.arange(48, dtype='<f4').reshape(3, 4, 4)
        equation = '...ijii,ikk->...jk'
        expected = np.einsum(equation, x, w)
        g = helper.make_graph([node('Einsum', ['x', 'w'], ['y'], equation=equation)],
                              'diagonal', [info('x', 1, x.shape)], [info('y', 1, expected.shape)],
                              [numpy_helper.from_array(w, 'w')])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'diagonal'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == expected.tobytes()

        # Q31 rounds the high product first. With gain 1/4 the products
        # for -1 and 1 round to 0 and 1 before the final right shift.
        from quantize import requantize_i32
        x = np.array([-1024, -3, -2, -1, 0, 1, 2, 3, 1024], '<i4')
        # For Mean, centered sums of ±2 distinguish division of the
        # fixed multiplier by three from rounding a gain of 1/6.
        for gain, divisor, expected in [
                (.25, 1, [-128, -6, -6, -5, -5, -4, -4, -4, 127]),
                (1.6, 1, [-128, -10, -8, -7, -5, -3, -2, 0, 127]),
                (.5, 3, [-128, -6, -6, -5, -5, -5, -4, -4, 127])]:
            nodes, params = [], {}
            limits = (np.int8(-128), np.int8(127)) if gain == .25 else None
            requantize_i32(nodes, params, 'x', 'y', gain, -5, np.int8, divisor=divisor, limits=limits)
            g = helper.make_graph(nodes, 'scale', [info('x', 6, x.shape)], [info('y', 3, x.shape)],
                                  [numpy_helper.from_array(v, k) for k, v in params.items()])
            path = d / f'scale-{gain}'
            compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
            assert emulate(path, work / 'npucc', dict(x=x))['y'] == np.array(expected, 'i1').tobytes()

        # The first dot product is 2^24 + 1. Both it and 3 * float32(1/6)
        # would round to a false tie if scaled in binary32. The fourth
        # column has a real tie and the fifth saturates after the offset.
        a = np.full((2, 4097), [[64], [5]], 'u1')
        a[:, -1] = [1, 2]
        b = np.tile(np.array([64, -64, 0, 0, 0], 'i1'), (4097, 1))
        b[-1] = [1, -1, 1, -1, 127]
        sa = np.array([2**-25, 1], 'f')
        params = dict(za=np.array([0, 5], 'u1'), b=b, zb=np.zeros(5, 'i1'), sb=np.array([1, 1, 1/6, .5, 1], 'f'),
                      sy=np.float32(1), zy=np.int8(3))
        nodes = [node('MatMulInteger', ['a', 'b', 'za', 'zb'], ['total']),
                 node('QLinearMatMul', ['a', 'sa', 'za', 'b', 'sb', 'zb', 'sy', 'zy'], ['q'])]
        g = helper.make_graph(nodes, 'integer', [info('a', 2, a.shape), info('sa', 1, sa.shape)],
                              [info('total', 6, [2, 5]), info('q', 3, [2, 5])],
                              [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()])
        path = d / 'integer-products'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
        out = emulate(path, work / 'npucc', dict(a=a, sa=sa))
        total = (a.astype('i4') - params['za'][:, None]) @ b.astype('i4')
        assert out['total'] == total.tobytes()
        assert out['q'] == np.array([[4, 2, 3, 3, 3], [0, 6, 2, 5, -128]], 'i1').tobytes()

        # Padding contributes centered zero. The first biased sum is
        # 2^24 + 1, one count above a tie at the first channel's scale.
        inputs = dict(x=np.array([[[4, 5]]], 'u1'), sx=np.float32(1), zx=np.uint8(3),
                      w=np.array([[[2, 2]], [[-1, 3]]], 'i1'), sw=np.array([2**-25, .5], 'f'),
                      zw=np.array([1, 1], 'i1'), sy=np.float32(1), zy=np.int8(3),
                      b=np.array([2**24, -1], 'i4'))
        nodes = [node('ConvInteger', ['x', 'w', 'zx', 'zw'], ['total'], pads=[1, 0]),
                 node('QLinearConv', list(inputs), ['q'], pads=[1, 0])]
        ports = [info(k, helper.np_dtype_to_tensor_dtype(v.dtype), v.shape) for k, v in inputs.items()]
        g = helper.make_graph(nodes, 'live filters', ports, [info('total', 6, [1, 2, 2]), info('q', 3, [1, 2, 2])])
        path = d / 'integer-convolution'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
        out = emulate(path, work / 'npucc', inputs)
        assert out['total'] == np.array([1, 3, 2, 2], 'i4').tobytes()
        assert out['q'] == np.array([4, 4, 3, 3], 'i1').tobytes()

        # Odd frames distinguish the inverse length from the even default.
        # Check the intermediate spectrum so opposite sign errors cannot cancel.
        x = np.arange(-23, 23, dtype='<f4').reshape(2, 23, 1) / 8
        frames = np.lib.stride_tricks.sliding_window_view(x[..., 0], 15, axis=1)[:, ::4]
        windowed = frames * np.hanning(16)[:-1]
        spectrum = np.fft.rfft(windowed)
        nodes = [node('HannWindow', ['length'], ['w']), node('STFT', ['x', 'step', 'w'], ['z']),
                 node('DFT', ['z', 'length'], ['y'], onesided=1, inverse=1)]
        outputs = [info('z', 1, [2, 3, 8, 2]), info('y', 1, [2, 3, 15, 1])]
        params = [helper.make_tensor(k, 7, [], [v]) for k, v in [('length', 15), ('step', 4)]]
        g = helper.make_graph(nodes, 'spectral', [info('x', 1, x.shape)], outputs, params)
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 20)])
        path = d / 'spectral'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        result = emulate(path, work / 'npucc', dict(x=x))
        np.testing.assert_allclose(np.frombuffer(result['z'], '<c8'), spectrum.ravel(), atol=3e-6)
        np.testing.assert_allclose(np.frombuffer(result['y'], '<f4'), windowed.ravel(), atol=1e-6)

        # Seeding the sum with the bias would lose it to cancellation.
        # Publishing the product must retain its unbiased value.
        x = np.array([[[1e10, -1e10]], [[2, 3]]], '<f4')
        w = np.ones((2, 3), '<f4')
        b = np.array([1, -2, 3], '<f4')
        nodes = [node('MatMul', ['x', 'w'], ['m']), node('Add', ['b', 'm'], ['y'])]
        params = [numpy_helper.from_array(v, name) for v, name in [(w, 'w'), (b, 'b')]]
        for outputs in (['y'], ['y', 'm']):
            g = helper.make_graph(nodes, 'bias', [info('x', 1, x.shape)],
                                  [info(y, 1, [2, 1, 3]) for y in outputs], params)
            model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
            path = d / ''.join(outputs)
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
            assert json.loads((path / 'npu.json').read_text())['slots'] == len(outputs)
            expect = {'y': x @ w + b, 'm': x @ w}
            assert emulate(path, work / 'npucc', dict(x=x)) == {y: expect[y].tobytes() for y in outputs}

        # Both branches must see the unrounded product. One exposes NHWC
        # while pooling reads the same image in NCHW. The matrices reuse
        # different batch axes, so neither input needs a tiled copy.
        x = np.arange(-15, 15, dtype='<f4').reshape(2, 1, 3, 5)
        w = np.arange(-30, 30, dtype='<f4').reshape(3, 5, 4) / 8
        nodes = [node('MatMul', ['x', 'w'], ['m']),
                 node('Transpose', ['m'], ['image'], perm=[0, 2, 3, 1]),
                 node('Transpose', ['image'], ['planes'], perm=[0, 3, 1, 2]),
                 node('MaxPool', ['planes'], ['pooled'], kernel_shape=[2, 2], pads=[1, 0, 0, 1])]
        outputs = [info('image', 1, [2, 3, 4, 3]), info('pooled', 1, [2, 3, 3, 4])]
        layout = helper.make_graph(nodes, 'layouts', [info('x', 1, x.shape)], outputs,
                                   [numpy_helper.from_array(w, 'w')])
        model = helper.make_model(layout, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'layouts'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        expected = ReferenceEvaluator(model).run(None, dict(x=x))
        assert emulate(path, work / 'npucc', dict(x=x)) == {
            v.name: a.tobytes() for v, a in zip(outputs, expected, strict=True)}

        # Overlapping dilated columns, an odd crop and pad on reversed
        # spatial axes and an even response window across channels.
        x = np.arange(-216, 216, dtype='<f4').reshape(2, 18, 12) / 100
        nodes = [node('Col2Im', ['x', 'image', 'block'], ['fold'], pads=[0, 1, 1, 0],
                      strides=[1, 2], dilations=[2, 1]),
                 node('CenterCropPad', ['fold', 'size'], ['center'], axes=[-1, -2]),
                 node('LRN', ['center'], ['y'], size=4, alpha=1.7, bias=1.2)]
        params = [numpy_helper.from_array(np.array(dims, '<i8'), name)
                  for name, dims in [('image', [5, 6]), ('block', [2, 3]), ('size', [9, 2])]]
        g = helper.make_graph(nodes, 'fold', [info('x', 1, x.shape)], [info('y', 1, [2, 3, 2, 9])], params)
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'fold'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        expected, = ReferenceEvaluator(model).run(None, dict(x=x))
        got = np.frombuffer(emulate(path, work / 'npucc', dict(x=x))['y'], '<f4').reshape(expected.shape)
        np.testing.assert_allclose(got, expected, rtol=1e-5, atol=1e-6)

        # A strided reduction reads the original tensor directly. Disjoint
        # axes still need a permutation, shared by both reductions.
        x = np.arange(24, dtype='<f4').reshape(2, 3, 4)
        for axes, reads in (((1,), 2), ((0, 2), 1)):
            nodes = [node('Reduce' + op, ['x', 'axes'], [op], keepdims=0) for op in ('Min', 'Max')]
            outputs = [info(op, 1, x.min(axes).shape) for op in ('Min', 'Max')]
            g = helper.make_graph(nodes, 'shared', [info('x', 1, x.shape)], outputs,
                                  [helper.make_tensor('axes', 7, [len(axes)], axes)])
            path = d / f'shared-rows-{reads}'
            compile_sequence(helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)]),
                             None, work / 'npucc', path, fuse=True)
            plan = json.loads((path / 'plan.json').read_text())
            assert len(plan['inputs']['x']) == reads and len(plan['edges']) == (0 if reads == 2 else 2)
            assert emulate(path, work / 'npucc', dict(x=x)) == dict(Min=x.min(axes).tobytes(), Max=x.max(axes).tobytes())

        # Sum a nontrailing axis, preserving units beyond FP32 and wrapping at 32 bits.
        x = np.array([[2**24, 2**31-1], [1, 1], [-2**24, 0]], '<i4')
        op = node('ReduceSum', ['x', 'axes'], ['y'], keepdims=0)
        g = helper.make_graph([op], 'intsum', [info('x', T.INT32, x.shape)], [info('y', T.INT32, [2])],
                              [helper.make_tensor('axes', T.INT64, [1], [-2])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'intsum'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == struct.pack('<2i', 1, -2**31)

        # A fixed output fixes the reduced middle axis despite the repeated
        # extent. Dropping the axis makes the two reductions ambiguous.
        values = np.arange(12, dtype='<f4').reshape(3, 2, 2)
        inputs = [info('x', 1, values.shape), info('axes', 7, [1])]
        def reduction(keep, dims):
            op = node('ReduceSum', ['x', 'axes'], ['y'], keepdims=keep)
            g = helper.make_graph([op], 'axes', inputs, [info('y', 1, dims)])
            return helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])

        path = d / 'known-axis'
        compile_sequence(reduction(1, [3, 1, 2]), None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=values))['y'] == values.sum(axis=1).tobytes()
        ambiguous = reduction(0, [3, 2])
        path = d / 'live-axis'
        compile_sequence(ambiguous, None, work / 'npucc', path, fuse=True)
        for axis in (1, -1):
            feeds = dict(x=values, axes=np.array([axis], '<i8'))
            assert emulate(path, work / 'npucc', feeds)['y'] == values.sum(axis=axis).tobytes()
        fixed = bind_inputs(ambiguous, dict(axes=np.array([-1], '<i8')))
        path = d / 'bound-axis'
        compile_sequence(fixed, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=values))['y'] == values.sum(axis=2).tobytes()

        # Only the split lengths are fixed. The mask is both public and a
        # Where input, and Gather must read a new signed index on each run.
        columns = np.array([1, 3], '<i8')
        inputs = [info('x', 1, ['rows_in', 4]), info('indices', 7, ['n']), info('lengths', 7, [2])]
        outputs = [info('mask', 9, ['n', 1]), info('p', 10, ['n', 3]), info('mean', 1, [])]
        nodes = [node('Gather', ['x', 'indices'], ['rows']),
                 node('Split', ['rows', 'lengths'], ['left', 'right'], axis=1),
                 node('Constant', [], ['offset'], value_float=0.5),
                 node('Greater', ['left', 'offset'], ['mask']),
                 node('Where', ['mask', 'right', 'offset'], ['selected']),
                 node('Cast', ['selected'], ['p'], to=10),
                 node('ReduceMean', ['selected'], ['mean'], keepdims=0)]
        model = helper.make_model(helper.make_graph(nodes, 'typed', inputs, outputs),
                                  opset_imports=[helper.make_opsetid('', 18)])
        with np.testing.assert_raises(ValueError):
            bind_inputs(model, {'lengths': columns.astype('<i4')})
        path = d / 'typed'
        with np.testing.assert_raises(ValueError):
            bind_inputs(model, {}, shapes={'x': (2, 3)})
        fixed = bind_inputs(model, {'lengths': columns}, shapes={'x': (2, 4), 'indices': (2,)})
        assert fixed.graph.output[0].type.tensor_type.shape.dim[0].dim_value == 2
        compile_sequence(fixed, None, work / 'npucc', path, fuse=True)
        x = np.arange(8, dtype='<f4').reshape(2, 4)
        for indices in ([-1, 0], [0, 1]):
            feeds = dict(x=x, indices=np.array(indices, '<i8'))
            expected = ReferenceEvaluator(model).run(None, dict(feeds, lengths=columns))
            assert emulate(path, work / 'npucc', feeds) == {
                v.name: a.tobytes() for v, a in zip(outputs, expected, strict=True)}

        # A first step can concatenate an empty cache without a device port.
        args = [info('past', 1, [1, 'n']), info('next', 1, [1, 3])]
        concat = node('Concat', ['past', 'next'], ['y'], axis=-1)
        graph = helper.make_graph([concat], 'empty-cache', args, [info('y', 1, [1, 'out'])])
        model = helper.make_model(graph, opset_imports=[helper.make_opsetid('', 18)])
        with np.testing.assert_raises(ValueError):
            bind_inputs(model, {}, shapes={'past': (1, -1)})
        fixed = bind_inputs(model, {}, shapes={'past': (1, 0)})
        compile_sequence(fixed, None, work / 'npucc', d / 'empty-cache', fuse=True)
        live = np.array([[1, -2, 3]], '<f4')
        assert emulate(d / 'empty-cache', work / 'npucc', {'next': live}) == {'y': live.tobytes()}

        # An empty result needs a name and shape but no NPU slot.
        from onnx.shape_inference import InferenceError
        from bindings import header as model_header
        x = info('x', T.FLOAT, [0, 3])
        y = info('y', T.FLOAT, [0, 3])
        model = helper.make_model(helper.make_graph([node('Neg', ['x'], ['y'])], 'empty', [x], [y]))
        path = d / 'no-transfer'
        compile_sequence(model, None, work / 'npucc', path)
        assert emulate(path, work / 'npucc', {}) == {'y': b''}
        assert 'NPU_MODEL_SLOTS = 0' in model_header(path) and not (path / 'models.region').exists()
        with np.testing.assert_raises_regex(ValueError, 'overridable'):
            g = helper.make_graph([node('Pad', ['x', 'pads'], ['y'])], 'defaults',
                                  [info('x', 1, [3]), info('pads', 7, [2])], [info('y', 1, [0])],
                                  [helper.make_tensor('pads', 7, [2], [-1, -2])])
            compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'empty-defaults')
        model.graph.input[0].type.tensor_type.shape.dim[0].dim_value = 2
        with np.testing.assert_raises(InferenceError):
            compile_sequence(model, None, work / 'npucc', d / 'wrong-empty')

        # Removing an empty interval must leave its neighbours at the same offsets.
        split = node('Split', ['x', 'sizes'], ['a', 'b', 'c'])
        g = helper.make_graph([split], 'intervals', [info('x', T.FLOAT, [5]), info('sizes', T.INT64, [3])],
                              [info(k, T.FLOAT, [n]) for k, n in zip('abc', (2, 0, 3))])
        path = d / 'empty-split'
        compile_sequence(helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)]), None, work / 'npucc', path)
        data = np.arange(5, dtype='<f4').tobytes()
        assert emulate(path, work / 'npucc', {'x': data}) == dict(a=data[:8], b=b'', c=data[8:])
        with np.testing.assert_raises_regex(ValueError, 'outside the compiled plan'):
            emulate(path, work / 'npucc', dict(x=data, sizes=np.array([1, 1, 3], '<i8')))

        a = np.arange(48, dtype='<f4').reshape(2, 3, 2, 1, 1, 2, 2)
        i = np.full((2, 1, 2, 1, 1, 2, 2), -1, '<i8')
        op = node('GatherElements', ['a', 'i'], ['b'], axis=1)
        graph = helper.make_graph([op], 'rank', [info('a', 1, a.shape), info('i', 7, i.shape)],
                                  [info('b', 1, i.shape)])
        path = d / 'packed-index'
        compile_sequence(helper.make_model(graph), None, work / 'npucc', path)
        fmt = json.loads((path / 'plan.json').read_text())['output_formats']['b']
        assert fmt['onnx_shape'] == list(i.shape)
        assert emulate(path, work / 'npucc', dict(a=a, i=i))['b'] == a[:, -1:].tobytes()

        # Preserve subnormal order, signed zeros and the selected NaN payload.
        a = np.array([-0., -5e-324, np.inf, -np.inf, np.nan], '<f8')
        b = np.array([0., 0., np.inf, 1., -np.nan], '<f8')
        b.view('<u8')[-1] |= np.uint64(17)
        ops = [node('Less', ['a', 'b'], ['lt']), node('Neg', ['a'], ['neg']),
               node('Where', ['lt', 'neg', 'b'], ['y'])]
        graph = helper.make_graph(ops, 'wide', [info(k, 11, a.shape) for k in ('a', 'b')],
                                  [info('y', 11, a.shape)])
        model = helper.make_model(graph, opset_imports=[helper.make_opsetid('', 18)])
        compile_sequence(model, None, work / 'npucc', d / 'wide-select', fuse=True)
        assert emulate(d / 'wide-select', work / 'npucc', dict(a=a, b=b)) == {
            'y': np.where(a < b, -a, b).tobytes()}

        # Round once at the normal/subnormal boundary and on halfway sums.
        a = np.array([1., 1. + 2**-52, -0., np.finfo('d').tiny, 5e-324], '<f8')
        b = np.array([2**-53, 2**-53, 1., 2., 1.5], '<f8')
        expected = dict(Add=a+b, Sub=a-b, Mul=a*b, Div=a/b)
        ops = [node(k, ['a', 'b'], [k]) for k in expected]
        graph = helper.make_graph(ops, 'arithmetic', [info(k, T.DOUBLE, a.shape) for k in ('a', 'b')],
                                  [info(k, T.DOUBLE, a.shape) for k in expected])
        model = helper.make_model(graph, opset_imports=[helper.make_opsetid('', 26)])
        compile_sequence(model, None, work / 'npucc', d / 'double-ops', fuse=True)
        assert emulate(d / 'double-ops', work / 'npucc', dict(a=a, b=b), steps=500000) == {
            k: v.tobytes() for k, v in expected.items()}

        # A rounded quotient loses the low bits when the exponents are far apart.
        a = np.array([-5., 6., -0., np.finfo('d').max, 3.], '<f8')
        b = np.array([2., -3., 1., 3*5e-324, -np.inf], '<f8')
        ops = [node('Mod', ['a', 'b'], ['r'], fmod=1), node('Mod', ['a', 'b'], ['s'])]
        graph = helper.make_graph(ops, 'remainder', [info(k, 11, a.shape) for k in 'ab'],
                                  [info(k, 11, a.shape) for k in 'rs'])
        if defs.onnx_opset_version() >= 28:
            model = helper.make_model(graph, opset_imports=[helper.make_opsetid('', 28)])
            compile_sequence(model, None, work / 'npucc', d / 'mod64', fuse=True)
            assert emulate(d / 'mod64', work / 'npucc', dict(a=a, b=b), steps=500000) == {
                'r': np.fmod(a, b).tobytes(), 's': np.remainder(a, b).tobytes()}

        # A second register batch must resume after the previous tie.
        # Keep indices public while the gather uses them to read both words.
        x = np.array([2**40+1, -2**40, 3, 2**40, 0, -1, 3, 3, 3, 3, 3, 3], '<i8')
        x = np.stack([x, x[::-1]], axis=1)
        inputs = [info('x', 7, x.shape), info('k', 7, [1])]
        outputs = [info(v, 7, [10, 2]) for v in ('values', 'indices')]
        op = node('TopK', ['x', 'k'], ['values', 'indices'], axis=-2, largest=0)
        model = helper.make_model(helper.make_graph([op], 'topk', inputs, outputs),
                                  opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'topk'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        plan = json.loads((path / 'plan.json').read_text())
        assert plan['edges'] == [[0, 0, 1, 1]] and set(plan['inputs']) == {'x'}
        idx = np.argsort(x, axis=0, kind='stable')[:10]
        assert emulate(path, work / 'npucc', dict(x=x)) == dict(
            values=np.take_along_axis(x, idx, 0).tobytes(), indices=idx.astype('<i8').tobytes())

        # Integer extrema must preserve adjacent values beyond FP32 precision
        # and select the first tied index, even before TopK accepted integers.
        x = np.array([[2**40, 2**40+1, 2**40+1], [-4, -5, -6]], dtype='<i8')
        nodes = [node('ArgMax', ['x'], ['idx'], axis=1, keepdims=0),
                 node('ReduceMin', ['x'], ['lo'], axes=[1], keepdims=0)]
        g = helper.make_graph(nodes, 'extrema', [info('x', 7, [2, 3])],
                              [info(k, 7, [2]) for k in ('idx', 'lo')])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 10)])
        path = d / 'extrema'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x)) == dict(
            idx=x.argmax(1).astype('<i8').tobytes(), lo=x.min(1).tobytes())

        # The counts stay fixed while both positions and sampled values change.
        nodes = [node('Range', ['start', 'limit', 'step'], ['items']),
                 node('NonZero', ['mask'], ['coords']),
                 node('Reshape', ['mask', 'length'], ['flat']),
                 node('Compress', ['items', 'flat'], ['kept'])]
        inputs = [info(k, 6, []) for k in ('start', 'limit', 'step')] + [info('mask', 9, [3, 4])]
        outputs = [info('coords', 7, [2, 3]), info('kept', 6, [3])]
        params = [numpy_helper.from_array(np.array([12], '<i8'), 'length')]
        g = helper.make_graph(nodes, 'selection', inputs, outputs, params, value_info=[info('items', 6, [12])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'selection'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        for step, pos in ((2, [0, 2, 11]), (-3, [3, 4, 7])):
            mask = np.isin(np.arange(12).reshape(3, 4), pos)
            feeds = dict(start=np.int32(5), step=np.int32(step), mask=mask)
            got = emulate(path, work / 'npucc', feeds)
            items = np.arange(5, 5 + 12 * step, step, dtype='<i4')
            assert got == dict(coords=np.array(np.nonzero(mask), '<i8').tobytes(), kept=items[pos].tobytes())
        for bad in (dict(mask=~mask), dict(mask=np.zeros_like(mask)), dict(step=np.int32(0))):
            with np.testing.assert_raises_regex(ValueError, 'nonzero count'):
                emulate(path, work / 'npucc', feeds | bad)

        model.graph.output[0].type.tensor_type.shape.dim[1].dim_param = 'count'
        model.graph.output[1].type.tensor_type.shape.dim[0].dim_param = 'count'
        variable = d / 'unknown-count'
        compile_sequence(model, None, work / 'npucc', variable, fuse=True)
        assert 'npu_model_rows' in model_header(variable)
        for live in (mask, ~mask, np.zeros_like(mask), np.ones_like(mask)):
            got = emulate(variable, work / 'npucc', feeds | dict(mask=live), steps=5000000)
            assert got == emulate(variable, work / 'npucc', feeds | dict(mask=live))
            assert got == dict(coords=np.array(np.nonzero(live), '<i8').tobytes(),
                               kept=items[live.ravel()].tobytes())

        # Equal live endpoints only prove an empty slice for positive
        # steps. A reverse start and end can have different lower bounds.
        from sequence import _empty_outputs
        g = helper.make_graph([node('Slice', ['x', 'i', 'i', '', 'step'], ['y'])], 'bounds',
                              [info('x', 1, [4]), info('i', 7, [1]), info('step', 7, [1])],
                              [info('y', 1, [0])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        assert not _empty_outputs(model)[1]
        positive = bind_inputs(model, dict(step=np.array([1], '<i8')))
        assert _empty_outputs(positive)[1]['y']['shape'] == [0]

        # A static container can carry a tensor with a live selection count.
        body = helper.make_graph([node('Neg', ['a'], ['b'])], 'negate',
                                 [info('a', 1, ['n', 2])], [info('b', 1, ['n', 2])])
        nodes = [node('Compress', ['x', 'mask'], ['picked'], axis=0),
                 node('SequenceConstruct', ['picked'], ['seq']),
                 node('SequenceMap', ['seq'], ['mapped'], body=body),
                 node('SequenceAt', ['mapped', 'pos'], ['v']),
                 node('Optional', ['v'], ['opt']),
                 node('OptionalGetElement', ['opt'], ['values']),
                 node('Transpose', ['values'], ['cols']),
                 # The first axis is fixed. The second may be empty.
                 node('Slice', ['cols', 'axis', 'live_axis', 'axis'], ['first']),
                 node('Concat', ['cols', 'first'], ['stacked'], axis=0),
                 node('Pad', ['stacked', 'pads'], ['padded']),
                 node('Cast', ['padded'], ['codes'], to=6),
                 node('ReduceMax', ['cols', 'axis'], ['peak'], keepdims=0),
                 node('ReduceSum', ['cols', 'live_axis'], ['total'], keepdims=0)]
        g = helper.make_graph(nodes, 'selected', [info('x', 1, [3, 2]), info('mask', 9, [3])],
                              [info('codes', 6, [4, 'n']), info('peak', 1, ['n']), info('total', 1, [2])],
                              [helper.make_tensor('pos', 7, [], [-1]), helper.make_tensor('axis', 7, [1], [0]),
                               helper.make_tensor('pads', 7, [4], [1, 0, 0, 0]),
                               helper.make_tensor('live_axis', 7, [1], [1])])
        path = d / 'selected'
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        x = np.array([[3, 7], [-4, 8], [5, 9]], '<f4')
        for live in (x[:, 0] > 0, x[:, 0] > 5):
            got = emulate(path, work / 'npucc', dict(x=x, mask=live), steps=5000000)
            cols = -x[live].T
            codes = np.vstack((np.zeros_like(cols[:1]), cols, cols[:1]))
            assert got == dict(codes=codes.astype('<i4').tobytes(),
                               total=(-x[live].T).sum(axis=1).tobytes(),
                               peak=(-x[live]).max(axis=1).tobytes())

        # Unique values and counts share a dynamic length. The inverse
        # maps every original column, including repeats, back to its group.
        g = helper.make_graph([node('Unique', ['x'], ['y', '', 'inv', 'counts'], axis=1, sorted=0)],
                              'columns', [info('x', 1, [2, 3])],
                              [info('y', 1, [2, 'n']), info('inv', 7, [3]), info('counts', 7, ['n'])])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'unique'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        x = np.array([[3, 1, 3], [4, 2, 4]], '<f4')
        assert emulate(path, work / 'npucc', dict(x=x), steps=5000000) == dict(
            y=x[:, :2].tobytes(), inv=np.array([0, 1, 0], '<i8').tobytes(),
            counts=np.array([2, 1], '<i8').tobytes())

        # Crop the trailing dimension for per-cell indexing. Check that
        # each batch reads its own tuples and rejects a bad high word.
        inputs = [info('x', 1, [2, 3, 4]), info('i', 6, [2, 4, 3]), info('j', 7, [2, 2, 2])]
        outputs = [info('a', 1, [2, 4, 3]), info('b', 1, [2, 2])]
        nodes = [node('GatherElements', ['x', 'i'], ['a'], axis=-2),
                 node('GatherND', ['a', 'j'], ['b'], batch_dims=1)]
        model = helper.make_model(helper.make_graph(nodes, 'index', inputs, outputs),
                                  opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'index'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        x = np.arange(1, 25, dtype='<f4').reshape(2, 3, 4)
        i = np.arange(24, dtype='<i4').reshape(2, 4, 3) % 5 - 3
        j = np.array([[[1, -1], [0, 3]], [[-1, 0], [2**32 + 1, 0]]], '<i8')
        a = np.take_along_axis(x[:, :, :3], i, axis=1)
        b = np.array([[a[0, 1, -1], 0], [a[1, -1, 0], 0]], '<f4')
        assert emulate(path, work / 'npucc', dict(x=x, i=i, j=j)) == dict(a=a.tobytes(), b=b.tobytes())

        # Fixed extents determine depth and repeats. Lengths and the diagonal
        # still vary. Reverse whole two-element frames in time-major order.
        indices = np.array([[-1, 3], [0, 1], [2, -4], [2**32, -3]], '<i8')
        inputs = [info('indices', 7, [4, 2]), info('depth', 1, []), info('pair', 1, [2]),
                  info('lengths', 7, [3]), info('k', 7, []), info('repeats', 7, [3])]
        nodes = [node('OneHot', ['indices', 'depth', 'pair'], ['hot'], axis=-2),
                 node('ReverseSequence', ['hot', 'lengths'], ['rev']),
                 node('Trilu', ['rev', 'k'], ['tri'], upper=0),
                 node('Tile', ['tri', 'repeats'], ['y'])]
        frames = helper.make_graph(nodes, 'frames', inputs, [info('y', 1, [4, 6, 4])],
                                  value_info=[info(k, 1, [4, 3, 2]) for k in ('hot', 'tri')])
        path = d / 'frames'
        compile_sequence(helper.make_model(frames, opset_imports=[helper.make_opsetid('', 18)]),
                         None, work / 'npucc', path, fuse=True)
        pair = np.array([-2, 7], '<f4')
        classes = np.where(indices < 0, indices + 3, indices)
        for lengths, k in [([4, 0, 2], 1), ([1, 3, 4], -1)]:
            feeds = dict(indices=indices, pair=pair, lengths=np.array(lengths, '<i8'), k=np.array(k, '<i8'))
            hot = np.where(classes[:, None] == np.arange(3)[:, None], pair[1], pair[0])
            for j, size in enumerate(lengths):
                hot[:size, j] = hot[:size, j][::-1]
            expected = np.tile(np.tril(hot, k), [1, 2, 2])
            assert emulate(path, work / 'npucc', feeds)['y'] == expected.tobytes()

        # The first two tuples update the same slice via opposite index signs.
        # ScatterElements covers only part of each non-indexed dimension.
        x = np.arange(36, dtype='<f4').reshape(3, 4, 3)
        j = np.array([[1, -1], [1, 3], [-3, 1]], '<i8')
        u = np.arange(9, dtype='<f4').reshape(3, 3) + 2
        i = np.arange(20, dtype='<i4').reshape(2, 5, 2) % 4 - 2
        w = np.arange(i.size, dtype='<f4').reshape(i.shape) - 10
        nodes = [node('ScatterND', ['x', 'j', 'u'], ['a'], reduction='add'),
                 node('ScatterElements', ['a', 'i', 'w'], ['y'], axis=-2, reduction='min')]
        inputs = [info('x', 1, x.shape), info('j', 7, j.shape), info('u', 1, u.shape), info('i', 6, i.shape)]
        model = helper.make_model(helper.make_graph(nodes, 'scatter', inputs, [info('y', 1, x.shape)],
                                  [numpy_helper.from_array(w, 'w')]), opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'scatter'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        for invalid in (False, True):
            if invalid:
                j[0, 0] += 2**32
                u += 3
                i[0, 0, 0] = -5
            y = x.copy()
            valid = j[:, 0] < x.shape[0]
            np.add.at(y, tuple(j[valid].T), u[valid])
            b, _, c = np.indices(i.shape)
            valid = i >= -4
            np.minimum.at(y, (b[valid], i[valid], c[valid]), w[valid])
            assert emulate(path, work / 'npucc', dict(x=x, j=j, u=u, i=i)) == dict(y=y.tobytes())

        # Softmax moves a non-final axis to packed rows. The first row is
        # entirely masked, the second has two equal finite minima.
        x = np.array([[-np.inf, -np.finfo('f4').max], [-np.inf, -np.finfo('f4').max],
                      [-np.inf, -np.inf]], 'f4')
        model = helper.make_model(helper.make_graph([node('Softmax', ['x'], ['y'], axis=0)], 'rows',
                                  [info('x', 1, x.shape)], [info('y', 1, x.shape)]),
                                  opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'softmax'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == np.array([[0,.5],[0,.5],[0,0]], 'f4').tobytes()

        # The midpoint 2049 must round to half before Softmax and Equal.
        # A live additive mask must survive the same boundary as -inf.
        x = np.full((2, 3), 2048, '<f2')
        bias = np.array([0, 1, -np.inf], '<f2')
        nodes = [node('Add', ['x', 'bias'], ['scores']), node('Softmax', ['scores'], ['y']),
                 node('Equal', ['scores', 'x'], ['same'])]
        inputs = [info('x', 10, x.shape), info('bias', 10, bias.shape)]
        outputs = [info('y', 10, x.shape), info('same', 9, x.shape)]
        model = helper.make_model(helper.make_graph(nodes, 'mask', inputs, outputs),
                                  opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'half-mask'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        feeds = dict(x=x, bias=bias)
        y, same = ReferenceEvaluator(model).run(None, feeds)
        assert emulate(path, work / 'npucc', feeds) == dict(y=y.tobytes(), same=same.tobytes())

        # Softmax rounds Sub, Exp and ReduceSum independently. Accumulate
        # before rounding the sum. Sequential BF16 stops adding ones at 256.
        for kind in (T.FLOAT16, T.BFLOAT16):
            dtype = helper.tensor_dtype_to_np_dtype(kind)
            x = np.zeros((3, 512), dtype)
            x[1:, :] = -np.inf
            x[1, :5] = [0, -1, -2, -3, -16]
            x[2, :3] = [.75, .125, -.1]
            model = helper.make_model(helper.make_graph([node('Softmax', ['x'], ['y'])], 'narrow',
                                      [info('x', kind, x.shape)], [info('y', kind, x.shape)]),
                                      opset_imports=[helper.make_opsetid('', 18)])
            path = d / f'softmax-{kind}'
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
            exp = np.exp(x - x.max(-1, keepdims=True))
            total = exp.sum(-1, dtype='f4', keepdims=True).astype(dtype)
            assert emulate(path, work / 'npucc', dict(x=x.tobytes()))['y'] == (exp / total).tobytes()

        # Probabilities near one expose rounding the denominator too early.
        x = np.array([0, -18, -18], dtype='<f4')
        model = helper.make_model(helper.make_graph([node('LogSoftmax', ['x'], ['y'])], 'logp',
                                  [info('x', 1, [3])], [info('y', 1, [3])]),
                                  opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'logp'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        actual = np.frombuffer(emulate(path, work / 'npucc', dict(x=x))['y'], '<f4')
        np.testing.assert_allclose(actual, x - np.log1p(2*np.exp(-18.0)), rtol=1e-5, atol=0)

        # Check distances to poles and keep large arguments in range.
        angles = np.array([-0., -np.pi/2, np.pi, 2**24, 1e20, np.finfo('f4').max], 'f4')
        for op, fn, x in (
            ('Sin', np.sin, angles), ('Cos', np.cos, angles), ('Tan', np.tan, angles),
            ('Acosh', np.arccosh, np.array([1, 1+2**-23, 2, 4096, np.finfo('f4').max], 'f4')),
            ('Atanh', np.arctanh, np.array([-1, -1+2**-24, -0., 2**-26, .75, 1-2**-24, 1], 'f4')),
        ):
            model = helper.make_model(helper.make_graph([node(op, ['x'], ['y'])], op,
                                      [info('x', 1, x.shape)], [info('y', 1, x.shape)]),
                                      opset_imports=[helper.make_opsetid('', 9)])
            path = d / op
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
            actual = np.frombuffer(emulate(path, work / 'npucc', dict(x=x))['y'], 'f4')
            with np.errstate(divide='ignore'):
                expected = fn(x.astype('f8'))
            np.testing.assert_allclose(actual, expected, rtol=1e-6, atol=0)
            np.testing.assert_array_equal(np.signbit(actual), np.signbit(expected))

        # Both 1+x and exp(x) can round to one. Carry tiny values and
        # signed zero through the inverse pair and broadcast odd and even powers.
        from onnx import defs
        if defs.has('Expm1'):
            # The pole maps to -inf, while values below it produce a NaN.
            # Carry both through a second function before classifying them.
            x = np.array([-np.inf, -2, -1, -0., np.inf, np.nan], '<f4')
            nodes = [node('Log1p', ['x'], ['l']), node('Expm1', ['l'], ['v']),
                     node('IsInf', ['l'], ['pole'], detect_positive=0), node('IsNaN', ['v'], ['bad'])]
            outputs = [info('v', 1, x.shape), info('pole', 9, x.shape), info('bad', 9, x.shape)]
            model = helper.make_model(helper.make_graph(nodes, 'special', [info('x', 1, x.shape)], outputs),
                                      opset_imports=[helper.make_opsetid('', 29)])
            path = d / 'special'
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
            out = emulate(path, work / 'npucc', dict(x=x))
            assert out['pole'] == (x == -1).tobytes()
            assert out['bad'] == ((x < -1) | np.isnan(x)).tobytes()
            assert out['v'][8:20] == np.array([-1, -0., np.inf], '<f4').tobytes()

            x = np.array([-.875, -.125, -2**-26, -0., 0., 2**-26, .125, 2.], '<f4')[:, None]
            e = np.arange(4, dtype='<f4')
            nodes = [node('Log1p', ['x'], ['l']), node('Expm1', ['l'], ['v']), node('Pow', ['v', 'e'], ['y'])]
            inputs = [info('x', 1, x.shape), info('e', 1, e.shape)]
            y = np.power(x, e)
            model = helper.make_model(helper.make_graph(nodes, 'power', inputs, [info('y', 1, y.shape)]),
                                      opset_imports=[helper.make_opsetid('', 29)])
            path = d / 'power'
            compile_sequence(model, None, work / 'npucc', path, fuse=True)
            actual = np.frombuffer(emulate(path, work / 'npucc', dict(x=x, e=e))['y'], '<f4').reshape(y.shape)
            np.testing.assert_allclose(actual, y, rtol=1e-5, atol=0)
            np.testing.assert_array_equal(np.signbit(actual), np.signbit(y))

        # A long exponent row shares one promoted coefficient across
        # the sign, parity and zero tests. Odd powers must preserve -0.
        x = np.array([-2, -0., 0., 1.5], '<f2')[:, None]
        e = np.tile(np.arange(4, dtype='<f2'), 128)
        y = np.power(x, e)
        model = helper.make_model(helper.make_graph([node('Pow', ['x', 'e'], ['y'])], 'power-row',
                                  [info('x', 10, x.shape)], [info('y', 10, y.shape)],
                                  [numpy_helper.from_array(e, 'e')]), opset_imports=[helper.make_opsetid('', 18)])
        path = d / 'power-row'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == y.tobytes()

        # Keep channel values independent when reducing one axis and
        # enlarging another. Sizes follow the supplied axis order.
        x = np.arange(42, dtype='<f4').reshape(3, 2, 7)
        sizes = np.array([3, 5], dtype='<i8')
        nodes = [node('Resize', ['x', '', '', 'sizes'], [mode], axes=[-1, 0], mode=mode,
                      antialias=int(mode != 'nearest')) for mode in ('nearest', 'linear', 'cubic')]
        outputs = [info(n.output[0], 1, [5, 2, 3]) for n in nodes]
        model = helper.make_model(helper.make_graph(nodes, 'resize', [info('x', 1, x.shape)], outputs,
                                  [numpy_helper.from_array(sizes, 'sizes')]),
                                  opset_imports=[helper.make_opsetid('', 19)])
        path = d / 'resize-axes'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        actual = emulate(path, work / 'npucc', dict(x=x))
        for v, ref in zip(outputs, ReferenceEvaluator(model).run(None, dict(x=x)), strict=True):
            np.testing.assert_allclose(np.frombuffer(actual[v.name], '<f4'), ref.ravel(), rtol=1e-5, atol=2e-6)

        # The two binary32 values around 9/10 yield the same seven
        # positions, but output 4 falls on opposite sides of a nearest tie.
        x = np.arange(8, dtype='<f4')
        nodes = [node('Resize', ['x', '', 'scale'], [mode], mode=mode) for mode in ('nearest', 'linear')]
        g = helper.make_graph(nodes, 'live-scales', [info('x', 1, x.shape), info('scale', 1, [1])],
                              [info(n.output[0], 1, [7]) for n in nodes])
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 19)])
        path = d / 'live-resize'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        for scale, pixel in ((np.float32(.9), 5), (np.nextafter(np.float32(.9), np.float32(1)), 4)):
            feeds = dict(x=x, scale=np.array([scale], '<f4'))
            got = emulate(path, work / 'npucc', feeds)
            nearest, linear = ReferenceEvaluator(model).run(None, feeds)
            assert got['nearest'] == nearest.tobytes() and nearest[4] == pixel
            np.testing.assert_allclose(np.frombuffer(got['linear'], '<f4'), linear, atol=1e-6)

        # The same output can admit two different sampling grids. For
        # 4 x 6 -> 3 x 5, both 3/4 and 5/6 round to the declared size.
        x = np.arange(24, dtype='<f4').reshape(1, 1, 4, 6)
        inputs = [info('x', 1, x.shape), info('sizes', 7, [2])]
        op = node('Resize', ['x', '', '', 'sizes'], ['y'], axes=[2, 3], keep_aspect_ratio_policy='not_larger')
        for width in (4, 5):
            g = helper.make_graph([op], 'aspect', inputs, [info('y', 1, [1, 1, 3, width])])
            model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 19)])
            path = d / f'aspect-{width}'
            if width == 5:
                with np.testing.assert_raises_regex(ValueError, 'Resize needs constant vectors'):
                    compile_sequence(model, None, work / 'npucc', path, fuse=True)
            else:
                compile_sequence(model, None, work / 'npucc', path, fuse=True)
                ref, = ReferenceEvaluator(model).run(None, dict(x=x, sizes=np.array([7, 4], '<i8')))
                assert emulate(path, work / 'npucc', dict(x=x))['y'] == ref.tobytes()

        # Share each live coordinate across channels, retaining the batch
        # index. Include half-pixel ties and repeated reflections.
        x = np.arange(48, dtype='<f4').reshape(2, 2, 3, 4)
        grid = np.array([[[[-1, 1], [0, 0], [5.5, -2.5]]],
                         [[[1.125, -.75], [.5, 0], [-.5, .25]]]], '<f4')
        inputs = [info('x', 1, x.shape), info('grid', 1, grid.shape)]
        nodes = [node('GridSample', ['x', 'grid'], [mode], mode=mode, padding_mode=padding)
                 for mode, padding in [('nearest', 'zeros'), ('linear', 'reflection'), ('cubic', 'border')]]
        outputs = [info(n.output[0], 1, [2, 2, 1, 3]) for n in nodes]
        model = helper.make_model(helper.make_graph(nodes, 'sample', inputs, outputs),
                                  opset_imports=[helper.make_opsetid('', 20)])
        path = d / 'sample'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        feeds = dict(x=x, grid=grid)
        actual = emulate(path, work / 'npucc', feeds)
        for v, ref in zip(outputs, ReferenceEvaluator(model).run(None, feeds), strict=True):
            np.testing.assert_allclose(np.frombuffer(actual[v.name], '<f4'), ref.ravel(), rtol=1e-5, atol=2e-6)

        fixed = bind_inputs(model, dict(grid=grid))
        path = d / 'fixed-grid'
        compile_sequence(fixed, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x)) == actual

        # A folded output can still supply a static argument. Directly
        # returning an input must also produce an ordinary queue output.
        nodes = [node('Shape', ['x'], ['dims']), node('Constant', [], ['i'], value_int=-1),
                 node('Gather', ['dims', 'i'], ['width'])]
        outputs = [info('x', 1, x.shape), info('dims', 7, [4]), info('width', 7, []), info('i', 7, [])]
        g = helper.make_graph(nodes, 'metadata', [info('x', 1, x.shape)], outputs)
        path = d / 'metadata'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x)) == dict(
            x=x.tobytes(), dims=np.array(x.shape, '<i8').tobytes(), width=np.int64(x.shape[-1]).tobytes(),
            i=np.int64(-1).tobytes())
        assert len(json.loads((path / 'plan.json').read_text())['inputs']['x']) == 1

        # Shape needs no image binding. A constant Gather table never
        # consumes an additional binding of the live indices.
        nodes = [node('Shape', ['x'], ['dims']), node('Gather', ['table', 'idx'], ['y'])]
        table = x[0, 0]
        idx = np.array([2, 0], '<i8')
        inputs = [info('x', 1, x.shape), info('idx', 7, idx.shape)]
        outputs = [info('dims', 7, [4]), info('y', 1, [2, 4])]
        g = helper.make_graph(nodes, 'table', inputs, outputs, [numpy_helper.from_array(table, 'table')])
        path = d / 'fixed-table'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
        plan = json.loads((path / 'plan.json').read_text())
        assert list(plan['inputs']) == ['idx'] and len(plan['inputs']['idx']) == 1
        assert emulate(path, work / 'npucc', dict(idx=idx)) == dict(
            dims=np.array(x.shape, '<i8').tobytes(), y=table[idx].tobytes())

        g = helper.make_graph([node('Constant', [], ['y'], value_int=17)], 'literal', [], [info('y', 7, [])])
        path = d / 'literal'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path)
        assert not json.loads((path / 'plan.json').read_text())['inputs']
        assert emulate(path, work / 'npucc', {}) == dict(y=np.int64(17).tobytes())

        # The exported shape expression reads only metadata. Keep both byte
        # views visible, including the singleton axis on the first output.
        x = np.arange(-12, 12, dtype='i1').reshape(1, 2, 3, 4)
        nodes = [node('Shape', ['x'], ['dims']), node('Size', ['x'], ['size']),
                 node('Constant', [], ['zero'], value_ints=[0]),
                 node('Constant', [], ['one'], value_ints=[1]),
                 node('Constant', [], ['last'], value_int=-1),
                 node('Slice', ['dims', 'zero', 'one'], ['batch']),
                 node('Gather', ['dims', 'last'], ['cols']),
                 node('Div', ['size', 'cols'], ['rows']),
                 # Exporters build axes with scalar fills and expand them.
                 node('ConstantOfShape', ['one'], ['seed'], value=helper.make_tensor('', 7, [1], [0])),
                 node('Expand', ['seed', 'batch'], ['axes']),
                 node('Unsqueeze', ['rows', 'axes'], ['r']),
                 node('Unsqueeze', ['cols', 'zero'], ['c']),
                 node('Concat', ['batch', 'r', 'c'], ['target'], axis=0),
                 node('Reshape', ['x', 'target'], ['view']),
                 node('Squeeze', ['view', 'axes'], ['y'])]
        outputs = [info('view', 3, [1, 6, 4]), info('y', 3, [6, 4])]
        model = helper.make_model(helper.make_graph(nodes, 'shape', [info('x', 3, x.shape)], outputs))
        annotation = model.graph.quantization_annotation.add(tensor_name='x')
        for key, data in [('SCALE_TENSOR', np.float32(.25)), ('ZERO_POINT_TENSOR', np.int8(-2))]:
            annotation.quant_parameter_tensor_names.add(key=key, value=key)
            model.graph.initializer.append(numpy_helper.from_array(np.asarray(data), key))
        expected = ReferenceEvaluator(model).run(None, dict(x=x))
        path = d / 'shape'
        compile_sequence(model, None, work / 'npucc', path)
        assert emulate(path, work / 'npucc', dict(x=x.tobytes())) == dict(
            view=expected[0].tobytes(), y=expected[1].tobytes())
        ports = json.loads((path / 'plan.json').read_text())['output_formats']
        assert [ports[k]['rank'] for k in ('view', 'y')] == ['3', '2']
        assert all(float(v['scale']) == .25 and int(v['zero']) == -2 for v in ports.values())
        # An overridable initializer changes the view at runtime.
        model.graph.input.append(info('last', 7, []))
        model.graph.initializer.append(helper.make_tensor('last', 7, [], [-1]))
        del model.graph.node[4]
        with np.testing.assert_raises_regex(ValueError, 'overridable'):
            checked_graph(model, infer=True)

        # Generate a broadcast coefficient table once. Runtime samples
        # still reach the device and the reference rounds each float32 step.
        x = np.arange(1, 7, dtype='<f4').reshape(2, 3)
        params = [numpy_helper.from_array(np.array([[.25], [1.5]], '<f4'), 'base'),
                  numpy_helper.from_array(np.array([.5, 2, 3], '<f4'), 'power')]
        nodes = [node('Pow', ['base', 'power'], ['phase']), node('Cos', ['phase'], ['gain']),
                 node('Mul', ['x', 'gain'], ['y'])]
        g = helper.make_graph(nodes, 'gain', [info('x', 1, x.shape)], [info('y', 1, x.shape)], params)
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18)])
        expected, = ReferenceEvaluator(model).run(None, dict(x=x))
        assert [n.op_type for n in checked_graph(model, infer=True).node] == ['Mul']
        path = d / 'gain'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x)) == dict(y=expected.tobytes())

        # Reading one dimension needs no image allocation. A wrapped
        # int32 would silently select row zero in this Gather.
        nodes = [node('Shape', ['x'], ['cols'], start=1),
                 node('Cast', ['cols'], ['index'], to=6),
                 node('Gather', ['x', 'index'], ['y'])]
        wide_graph = helper.make_graph(nodes, 'wide', [info('x', 1, [1, 2**32])], [info('y', 1, [1, 2**32])])
        with np.testing.assert_raises_regex(ValueError, 'invalid Cast'):
            checked_graph(helper.make_model(wide_graph), infer=True)

        # Both x samples multiply the entire two-row u. The peak is 10000.
        mul = network(helper.make_node('Mul', ['x', 'u'], ['y']), [1, 1], [2, 1], [2, 1])
        np.savez(d / 'rows.npz', x=np.array([[1], [100]], 'f'), u=np.array([[100], [1]], 'f'))
        compile_sequence(mul, None, work / 'npucc', d / 'mul', d / 'rows.npz')
        plan = json.loads((d / 'mul/plan.json').read_text())
        assert int(plan['output_formats']['y']['fraction']) == 1

        # Keep each observable rounding boundary as the residual crosses
        # from fixed-point scores to half probabilities and back.
        x = np.array([[1, -1, 2, 0]], 'f')
        eye = np.eye(4, dtype='f')
        np.savez(d / 'residual.npz', x=x, w=eye, v=eye)
        info, node = helper.make_tensor_value_info, helper.make_node
        nodes = [node('MatMul', ['x', 'w'], ['a']), node('Softmax', ['a'], ['p']),
                 node('MatMul', ['p', 'v'], ['z']), node('Add', ['a', 'z'], ['r'])]
        args = [info(k, 1, a.shape) for k, a in zip('xwv', (x, eye, eye))]
        outputs = [info(k, 1, x.shape) for k in 'apzr']
        model = helper.make_model(helper.make_graph(nodes, 'residual', args, outputs))
        path = d / 'residual'
        compile_sequence(model, None, work / 'npucc', path, d / 'residual.npz', fuse=True)
        w = (eye * 16384).astype('<i2').tobytes()
        scores = (x * 8192).astype('<i2').tobytes()
        out = emulate(path, work / 'npucc', dict(x=scores, w=w, v=w))
        assert out['a'] == scores
        p = np.frombuffer(out['p'], '<f2').astype('f').reshape(x.shape)
        np.testing.assert_allclose(p, np.exp(x)/np.exp(x).sum(), atol=.00025)
        assert out['z'] == np.rint(p * 32768).astype('<i2').tobytes()
        assert out['r'] == np.rint((x + p) * 8192).astype('<i2').tobytes()

        # An odd weight count leaves a padding nibble. The last scale block
        # covers just one row. Only the projection has a runtime operand.
        if hasattr(T, 'INT4'):
            x = np.array([[1, 2, -2, 1, 1]], 'f')
            w = np.arange(-7, 8).reshape(5, 3)
            scales = np.array([[.5, .25, 1], [2, 1, .5], [1, 2, 1]], 'f')
            dtype = helper.tensor_dtype_to_np_dtype(T.INT4)
            params = [numpy_helper.from_array(w.astype(dtype), 'w'), numpy_helper.from_array(scales, 's'),
                      numpy_helper.from_array(np.ones(scales.shape, dtype), 'z')]
            nodes = [node('DequantizeLinear', ['w', 's', 'z'], ['a'], axis=0, block_size=2),
                     node('MatMul', ['x', 'a'], ['y'])]
            g = helper.make_graph(nodes, 'weights', [info('x', 1, x.shape)], [info('y', 1, [1, 3])], params)
            compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'weights', fuse=True)
            out = emulate(d / 'weights', work / 'npucc', dict(x=x))
            assert out['y'] == (x @ ((w.astype('f') - 1) * scales[[0, 0, 1, 1, 2]])).tobytes()

        if defs.has('BitCast') and hasattr(T, 'FLOAT8E8M0'):
            # The same live input tests the E8M0 range before rounding,
            # upward ties and a separate saturating IEEE conversion.
            x = np.array([0, 2.**-128, 2.**-127, 3, 2.**127, np.inf], '<f4')
            nodes = [node('Cast', ['x'], ['q'], to=T.FLOAT8E8M0, round_mode='nearest', saturate=0),
                     node('Cast', ['x'], ['v'], to=T.FLOAT8E5M2)]
            outs = [info('q', T.FLOAT8E8M0, x.shape), info('v', T.FLOAT8E5M2, x.shape)]
            g = helper.make_graph(nodes, 'codes', [info('x', T.FLOAT, x.shape)], outs)
            compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'codes', fuse=True)
            out = emulate(d / 'codes', work / 'npucc', dict(x=x))
            assert out['q'] == bytes([255, 255, 0, 129, 254, 255])
            assert out['v'] == bytes([0, 0, 0, 0x42, 0x7b, 0x7b])

        if defs.has('TensorScatter'):
            # Reduce the full signed position modulo the cache length before indexing.
            args = [info('x', T.INT32, [1, 5]), info('u', T.INT32, [1, 2]), info('pos', T.INT64, [1])]
            scatter = node('TensorScatter', ['x', 'u', 'pos'], ['y'], axis=1, mode='circular')
            g = helper.make_graph([scatter], 'cache', args, [info('y', T.INT32, [1, 5])])
            compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'circular', fuse=True)
            feeds = dict(x=np.arange(5, dtype='<i4').reshape(1, 5), u=np.array([[6, 7]], '<i4'),
                         pos=np.array([2**62], '<i8'))
            out = emulate(d / 'circular', work / 'npucc', feeds)
            assert out['y'] == np.array([7, 1, 2, 3, 6], '<i4').tobytes()

        if defs.has('Pack') and defs.has('Unpack'):
            # Two complete three-bit codes and two bits of the third
            # occupy the first byte. The output extent fixes count.
            x = np.array([7, 2, 5], 'u1')
            nodes = [node('Pack', ['x'], ['q'], bits=3), node('Unpack', ['q', 'count'], ['y'], bits=3)]
            args = [info('x', T.UINT8, [3]), info('count', T.INT64, [])]
            outs = [info('q', T.UINT8, [2]), info('y', T.UINT8, [3])]
            g = helper.make_graph(nodes, 'packed', args, outs)
            compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'packed', fuse=True)
            out = emulate(d / 'packed', work / 'npucc', dict(x=x))
            assert out == {'q': bytes([0x57, 1]), 'y': x.tobytes()}

        # Halfway values round before adding the odd zero point. Keep the
        # codes observable as they feed a second per-axis conversion.
        x = np.array([[-1.25, -500], [.75, 1], [500, 5]], 'f')
        scales = np.array([.5, 2], 'f')
        zeros = np.array([-3, 1], 'i1')
        args = [info('x', 1, x.shape), info('s', 1, [2]), info('z', 3, [2])]
        nodes = [node('QuantizeLinear', ['x', 's', 'z'], ['q'], axis=-1),
                 node('DequantizeLinear', ['q', 's', 'z'], ['y'], axis=-1)]
        outputs = [info('q', 3, x.shape), info('y', 1, x.shape)]
        model = helper.make_model(helper.make_graph(nodes, 'codes', args, outputs))
        compile_sequence(model, None, work / 'npucc', d / 'codes', fuse=True)
        out = emulate(d / 'codes', work / 'npucc', dict(x=x.tobytes(), s=scales.tobytes(), z=zeros.tobytes()))
        codes = np.array([[-5, -128], [-1, 1], [127, 3]], 'i1')
        assert out['q'] == codes.tobytes()
        assert out['y'] == ((codes.astype('f') - zeros) * scales).tobytes()

        # Even a quotient that overflows binary32 must clip to the byte range.
        tiny = np.full(2, np.finfo('f').tiny, 'f')
        out = emulate(d / 'codes', work / 'npucc', dict(x=x * 8, s=tiny, z=zeros))
        assert out['q'] == np.where(x < 0, -128, 127).astype('i1').tobytes()

        # Signed logits cross zero. The second row saturates the winning probability.
        x = np.array([[-8, -4, 0, 4], [-128, 127, 0, -1]], 'i1')
        params = dict(xs=np.float32(.25), xz=np.int8(-25), ps=np.float32(1/256), pz=np.int8(-128))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        nodes = [node('DequantizeLinear', ['x', 'xs', 'xz'], ['logits']),
                 node('Softmax', ['logits'], ['mass'], axis=-1),
                 node('QuantizeLinear', ['mass', 'ps', 'pz'], ['p'])]
        g = helper.make_graph(nodes, 'scores', [info('x', 3, x.shape)], [info('p', 3, x.shape)], tensors)
        compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'scores')
        mass = np.exp((x.astype(float) + 25) / 4)
        expected = np.rint(256 * mass / mass.sum(axis=1, keepdims=True)).clip(0, 255) - 128
        assert emulate(d / 'scores', work / 'npucc', dict(x=x.tobytes()))['p'] == expected.astype('i1').tobytes()

        # The unequal split exposes both parts. One also feeds a strided crop.
        x = np.arange(5*6*7, dtype='i1').reshape(1, 5, 6, 7)
        bounds = dict(sizes=[2, 3], starts=[1, 1, -6], ends=[3, 6, 7], axes=[1, 2, 3], steps=[1, 2, 3])
        tensors = [numpy_helper.from_array(np.asarray(v, 'i8'), k) for k, v in bounds.items()]
        nodes = [node('Split', ['x', 'sizes'], ['a', 'b'], axis=-3),
                 node('Slice', ['b', 'starts', 'ends', 'axes', 'steps'], ['crop'])]
        expected = dict(crop=x[:, 3:, 1::2, 1::3], b=x[:, 2:], a=x[:, :2])
        outputs = [info(k, 3, v.shape) for k, v in expected.items()]
        g = helper.make_graph(nodes, 'split', [info('x', 3, x.shape)], outputs, tensors)
        annotation = g.quantization_annotation.add(tensor_name='a')
        for key, value in [('SCALE_TENSOR', np.float32(.25)), ('ZERO_POINT_TENSOR', np.int8(-7))]:
            g.initializer.append(numpy_helper.from_array(np.asarray(value), key))
            annotation.quant_parameter_tensor_names.add(key=key, value=key)
        compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'split', fuse=True)
        result = emulate(d / 'split', work / 'npucc', dict(x=x.tobytes()))
        assert result == {k: v.tobytes() for k, v in expected.items()}
        crop = json.loads((d / 'split/plan.json').read_text())['output_formats']['crop']
        assert (crop['scale'], crop['zero']) == ('0.25', '-7')

        # Pack seven axes without joining a transposed block across the concat axis.
        x = np.arange(192, dtype='<f4').reshape(2, 2, 2, 3, 2, 2, 2)
        z = x.transpose(0, 1, 4, 2, 3, 5, 6)
        nodes = [node('Transpose', ['x'], ['z'], perm=[0, 1, 4, 2, 3, 5, 6]),
                 node('Concat', ['z', 'z'], ['y'], axis=2)]
        y = np.concatenate([z, z], axis=2)
        g = helper.make_graph(nodes, 'packed-axes', [info('x', T.FLOAT, x.shape)],
                              [info('y', T.FLOAT, y.shape)])
        compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'packed-axes', fuse=True)
        assert emulate(d / 'packed-axes', work / 'npucc', dict(x=x))['y'] == y.tobytes()

        # Reuse one plan with both stride signs and opposite cropped edges.
        # Preserve both words of every INT64 sample during each gather.
        controls = ['start', 'end', 'axis', 'step']
        inputs = [info('x', 7, [2, 6]), *(info(k, 7, [1]) for k in controls), info('pads', 7, [2])]
        outputs = [info('part', 7, [2, 3]), info('y', 7, [2, 5])]
        nodes = [node('Slice', ['x', *controls], ['part']),
                 node('Pad', ['part', 'pads', '', 'axis'], ['y'], mode='wrap')]
        g = helper.make_graph(nodes, 'windows', inputs, outputs)
        path = d / 'windows'
        compile_sequence(helper.make_model(g, opset_imports=[helper.make_opsetid('', 19)]),
                         None, work / 'npucc', path, fuse=True)
        x = np.arange(12, dtype='<i8').reshape(2, 6) * (2**35 + 1)
        for start, end, axis, step, left in [(5, -2**63, -1, -2, -1), (0, 2**63-1, 1, 2, 3)]:
            feeds = {k: np.array([v], '<i8') for k, v in zip(controls, (start, end, axis, step))}
            part = x[:, start:end:step]
            y = np.pad(part[:, 1:] if left < 0 else part[:, :-1],
                       ((0, 0), (max(0, left), max(0, 2-left))), mode='wrap')
            feeds.update(x=x, pads=np.array([left, 2-left], '<i8'))
            assert emulate(path, work / 'npucc', feeds) == dict(part=part.tobytes(), y=y.tobytes())

        # Only x is a graph input. Copy each row across two embedded
        # regions and two bindings of x without interpreting float bits.
        x = np.arange(6, dtype='<f4').reshape(2, 3)
        c = np.array([[0x80000000], [0x7fc01234]], '<u4').view('<f4')
        g = helper.make_graph([node('Concat', ['c', 'x', 'c', 'x'], ['y'], axis=-1)], 'join',
                              [info('x', 1, x.shape)], [info('y', 1, [2, 8])], [numpy_helper.from_array(c, 'c')])
        compile_sequence(helper.make_model(g), None, work / 'npucc', d / 'embedded', fuse=True)
        got = emulate(d / 'embedded', work / 'npucc', dict(x=x.tobytes()))
        assert got['y'] == np.concatenate([c, x, c, x], axis=-1).tobytes()

        concat = network(helper.make_node('Concat', ['x', 'u', 'x'], ['y'], axis=0), [1, 8], [1, 8], [3, 8])
        compile_sequence(concat, 'f16,f16,f16', work / 'npucc', d / 'concat')
        x, u = bytes(16), np.ones(8, '<f2').tobytes()
        assert emulate(d / 'concat', work / 'npucc', dict(x=x, u=u))['y'] == x + u + x
        with np.testing.assert_raises(ValueError):
            compile_sequence(concat, 'q-1,q0,q-1', work / 'npucc', d / 'concat-mixed')
        compile_sequence(concat, 'q-1,q-1,q-1', work / 'npucc', d / 'concat-q')
        assert emulate(d / 'concat-q', work / 'npucc', dict(x=x, u=u))['y'] == x + u + x
        plan = json.loads((d / 'concat-q/plan.json').read_text())
        assert plan['output_formats']['y']['fraction'] == '-1'
        for v in (*concat.graph.input, *concat.graph.output):
            v.type.tensor_type.elem_type = 3
        annotation = concat.graph.quantization_annotation.add(tensor_name='u')
        for key, value in [('SCALE_TENSOR', np.float32(.25)), ('ZERO_POINT_TENSOR', np.int8(-7))]:
            concat.graph.initializer.append(numpy_helper.from_array(np.asarray(value), key))
            annotation.quant_parameter_tensor_names.add(key=key, value=key)
        compile_sequence(concat, None, work / 'npucc', d / 'concat-i8')
        x, u = bytes(range(128, 136)), bytes(range(120, 128))
        assert emulate(d / 'concat-i8', work / 'npucc', dict(x=x, u=u))['y'] == x + u + x
        plan = json.loads((d / 'concat-i8/plan.json').read_text())
        for port in (*plan['input_formats'].values(), plan['output_formats']['y']):
            assert (port['format'], port['scale'], port['zero']) == ('3', '0.25', '-7')
        # A visible result feeds more disjoint ports than one job can bind.
        concat.graph.node.append(helper.make_node('Concat', ['y']*9, ['wide'], axis=-1))
        concat.graph.output.append(helper.make_tensor_value_info('wide', 3, [3, 72]))
        compile_sequence(concat, None, work / 'npucc', d / 'repeated', fuse=True)
        row = x + u + x
        actual = emulate(d / 'repeated', work / 'npucc', dict(x=x, u=u))
        assert actual == dict(y=row, wide=x*9+u*9+x*9)
        concat.graph.initializer[-1].CopyFrom(numpy_helper.from_array(np.asarray(7, 'u1'), 'ZERO_POINT_TENSOR'))
        with np.testing.assert_raises(ValueError):
            compile_sequence(concat, None, work / 'npucc', d / 'concat-bad-zero')

        # A private Q3 sum fits in SRAM. Exposing it requires a separate
        # stage. Both paths multiply the same stored codes by a Q-1 input.
        x, z, w, mid, y = [helper.make_tensor_value_info(name, 1, [1, 1, 1, 5]) for name in ('x', 'z', 'w', 'mid', 'y')]
        nodes = [helper.make_node('Add', ['x', 'z'], ['mid']), helper.make_node('Mul', ['mid', 'w'], ['y'])]
        data = dict(x=struct.pack('<5e', 1/16, 3/16, -3/16, 8192, -8192), z=bytes(10), w=struct.pack('<h', 1)*5)
        for name, outputs in [('private-sum', [y]), ('visible-sum', [y, mid])]:
            model = helper.make_model(helper.make_graph(nodes, name, [x, z, w], outputs))
            compile_sequence(model, 'f16,f16,q-1,q3,q1', work / 'npucc', d / name, fuse=True)
            assert json.loads((d / name / 'npu.json').read_text())['slots'] == len(outputs)
            result = emulate(d / name, work / 'npucc', data)
            assert result['y'] == struct.pack('<5h', 0, 1, -1, 16384, -16384)
            if mid in outputs:
                assert result['mid'] == struct.pack('<5h', 0, 2, -2, 32767, -32768)

        # Standalone Add needs halves. Keep Mul with the final Add unless
        # an explicit conversion rounds the Q0 product from -2049 to -2048.
        nodes = [helper.make_node('Add', ['x', 'z'], ['mid']), helper.make_node('Mul', ['w', 'mid'], ['p']),
                 helper.make_node('Add', ['p', 'x'], ['y'])]
        model = helper.make_model(helper.make_graph(nodes, 'rounded', [x, z, w], [y]))
        data = dict(x=struct.pack('<e', 2048)*5, z=struct.pack('<e', 1)*5, w=struct.pack('<h', -1)*5)
        for name, product, expected in [('fixed', 'q0', -1), ('rounded', 'q0>f16', 0)]:
            compile_sequence(model, f'f16,f16,q0,q0,{product},q0', work / 'npucc', d / name, fuse=True)
            assert emulate(d / name, work / 'npucc', data)['y'] == struct.pack('<h', expected)*5

        # Keep the shared signed maxima intact. Absorb ReLU into the
        # outgoing half conversion, or the incoming scale if private.
        image = helper.make_tensor_value_info('x', 1, [1, 2, 4, 4])
        relu = helper.make_tensor_value_info('positive', 1, [1, 2, 2, 2])
        mean = helper.make_tensor_value_info('mean', 1, [1, 2, 1, 1])
        nodes = [helper.make_node('MaxPool', ['x'], ['peak'], kernel_shape=[2, 2], strides=[2, 2]),
                 helper.make_node('Relu', ['peak'], ['positive']),
                 helper.make_node('GlobalAveragePool', ['peak'], ['mean'])]
        model = helper.make_model(helper.make_graph(nodes, 'mixed', [image], [relu, mean]))
        compile_sequence(model, 'f16,f16>q12,q12>f16,q12', work / 'npucc', d / 'mixed')
        plan = json.loads((d / 'mixed/plan.json').read_text())
        assert plan['edges'] == [[0, 0, 1, 0], [1, 0, 2, 0], [1, 0, 3, 0]]
        pixels = (np.arange(-16, 16) / 8192).astype('<f2')
        peak = np.rint(pixels.reshape(2, 2, 2, 2, 2).max(axis=(2, 4)) * 4096).astype('<i2')
        result = emulate(d / 'mixed', work / 'npucc', dict(x=pixels.tobytes()))
        assert result['positive'] == (np.maximum(peak, 0) / 4096).astype('<f2').tobytes()
        assert result['mean'] == np.rint(peak.mean(axis=(1, 2))).astype('<i2').tobytes()

        model = helper.make_model(helper.make_graph(nodes[:2], 'private', [image], [relu]))
        compile_sequence(model, 'f16,f16>q12,q12', work / 'npucc', d / 'private')
        assert json.loads((d / 'private/plan.json').read_text())['edges'] == [[0, 0, 1, 0]]
        result = emulate(d / 'private', work / 'npucc', dict(x=pixels.tobytes()))
        assert result['positive'] == np.maximum(peak, 0).tobytes()
        single = helper.make_model(helper.make_graph(
            [helper.make_node('Relu', ['x'], ['y'])], 'clamp', [image],
            [helper.make_tensor_value_info('y', 1, [1, 2, 4, 4])]))
        assert compile_args(single, 'f16,q12') == (['compile', 'relu', '1', '2', '4', '4', 'f16', 'q12'], None)

        # The SDK's 2x2 mean uses a tap of 255 with step 1/1020.
        # Binary32 scaling places nominal half steps just above the tie.
        image = helper.make_tensor_value_info('x', 1, [1, 8, 7, 7])
        mean = helper.make_tensor_value_info('y', 1, [1, 8, 3, 3])
        pool = helper.make_node('AveragePool', ['x'], ['y'], kernel_shape=[2, 2], strides=[2, 2])
        model = helper.make_model(helper.make_graph([pool], 'average', [image], [mean]))
        values = np.zeros((1, 8, 7, 7), dtype='f')
        values[0, 0], values[0, 1] = -31.5, 96
        values[0, 2, 0, :2] = [-63, 192]  # Input step 1, output step 0.5, both zero points 63.
        np.save(d / 'images.npy', values)
        compile_sequence(model, None, work / 'npucc', d / 'avg', d / 'images.npy')
        pixels = np.full(values.shape, 63, 'u1')
        pixels[0, :, 0, 0] = np.arange(60, 68)
        expected = np.full((8, 9), 63, 'u1')
        expected[:, 0] = [61, 62, 62, 63, 64, 64, 65, 65]
        assert emulate(d / 'avg', work / 'npucc', dict(x=pixels.tobytes()))['y'] == expected.tobytes()

        # A projection followed by a 7x7 global mean. The pinned SDK
        # changes the output zero point to 147 and saturates channel 4.
        eye = np.eye(8, dtype='f')
        mix = numpy_helper.from_array((eye - np.roll(eye, 1, axis=1))[:, :, None, None], 'mix')
        nodes = [helper.make_node('Conv', ['x', 'mix'], ['a']),
                 helper.make_node('GlobalAveragePool', ['a'], ['y'])]
        mean = helper.make_tensor_value_info('y', 1, [1, 8, 1, 1])
        model = helper.make_model(helper.make_graph(nodes, 'global', [image], [mean], [mix]))
        compile_sequence(model, None, work / 'npucc', d / 'global', d / 'images.npy', fuse=True)
        actual = emulate(d / 'global', work / 'npucc', dict(x=np.arange(392).astype('u1').tobytes()))
        assert actual['y'] == bytes([91, 91, 91, 91, 255, 153, 91, 247])

        # Center taps select the lower-right pixel of each stride square for
        # SAME_UPPER on even axes and the upper-left for SAME_LOWER. The
        # explicit first halo leaves an odd column before 2x2 max pooling.
        image = helper.make_tensor_value_info('x', 1, [1, 2, 13, 18])
        result = helper.make_tensor_value_info('y', 1, [1, 2, 2, 2])
        center = [0]*4 + [1] + [0]*4
        k = helper.make_tensor('k', 1, [2, 2, 3, 3], center + [0]*18 + center)
        dw = helper.make_tensor('dw', 1, [2, 1, 3, 3], center*2)
        nodes = [helper.make_node('Conv', ['x', 'k'], ['a'], pads=[0, 1, 1, 0]),
                 helper.make_node('MaxPool', ['a'], ['b'], kernel_shape=[2, 2], strides=[2, 2]),
                 helper.make_node('Conv', ['b', 'dw'], ['c'], group=2, strides=[2, 2], auto_pad='SAME_UPPER'),
                 helper.make_node('Conv', ['c', 'k'], ['y'], strides=[2, 2], auto_pad='SAME_LOWER')]
        model = helper.make_model(helper.make_graph(nodes, 'pads', [image], [result], [k, dw]))
        values = np.arange(2*13*18).astype('u1').reshape(1, 2, 13, 18)
        values[0, 1, 4, 3] = 255  # Keep the same unit scale at every stage.
        np.save(d / 'input.npy', values.astype('f'))
        compile_sequence(model, None, work / 'npucc', d / 'pads', d / 'input.npy', fuse=True)
        peaks = values[:, :, 1:, :16].reshape(2, 6, 2, 8, 2).max(axis=(2, 4))
        assert emulate(d / 'pads', work / 'npucc', dict(x=values.tobytes()))['y'] == peaks[:, 1::4, 1::4].tobytes()

        # Unsigned filters can exceed the signed range after centering.
        # At the input zero, Q31 rounds 255/512 up and -256/512 down.
        # With equal image scales one ulp above 1, the binary32 product
        # with 3/4 rounds up. A bias of -2 then scales below the -1.5 tie.
        params = dict(s=np.float32(1+2**-23), z=np.uint8(77), w=np.array([0, 255, 179], 'u1').reshape(3, 1, 1, 1),
                      ws=np.array([1/512, 1/512, .75], 'f4'), wz=np.full(3, 179, 'u1'), yz=np.uint8(186),
                      b=np.array([255, -256, -2], 'i4'))
        conv = node('QLinearConv', ['x', 's', 'z', 'w', 'ws', 'wz', 's', 'yz', 'b'], ['y'])
        conv.metadata_props.add(key='sunstone.rounding', value='q31')
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        g = helper.make_graph([conv], 'unsigned', [info('x', 2, [1, 1, 1, 3])], [info('y', 2, [1, 3, 1, 3])], tensors)
        path = d / 'unsigned-dot'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
        codes = emulate(path, work / 'npucc', dict(x=bytes([77, 0, 255])))
        assert codes['y'] == bytes([187, 213, 124, 185, 174, 212, 184, 184, 184])

        # 1020*(x-128)+255 crosses both INT16 limits. Two shifted filters
        # cover the unsaturated range. At zero, 255/512 rounds up in Q31.
        # The second channel shifts left, with the same two signed windows.
        params = dict(s=np.float32(1), z=np.uint8(128),
                      w=np.array([[255]*4, [1, 0, 0, 0]], 'u1').reshape(2, 4, 1, 1),
                      ws=np.array([1/512, 2], 'f4'), wz=np.zeros(2, 'u1'),
                      yz=np.uint8(128), b=np.array([255, 0], 'i4'))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        g = helper.make_graph([conv], 'wide', [info('x', 2, [1, 4, 1, 9])], [info('y', 2, [1, 2, 1, 9])], tensors)
        path = d / 'wide'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
        assert json.loads((path / 'npu.json').read_text())['graphs'] == 1
        image = dict(x=bytes([0, 64, 96, 127, 128, 129, 160, 192, 255])*4)
        for steps in (None, 100000):
            codes = emulate(path, work / 'npucc', image, steps=steps)
            assert codes['y'] == bytes([0, 1, 65, 127, 129, 130, 192, 255, 255,
                                        0, 0, 64, 126, 128, 130, 192, 255, 255])

        # QLinearConv already stores accumulator bias. The low bit in
        # the first channel would be lost on a float32 round-trip.
        image = helper.make_tensor_value_info('x', 2, [1, 2, 4, 6])
        result = helper.make_tensor_value_info('y', 2, [1, 2, 2, 3])
        for group in (1, 2):
            w = np.arange(36 // group, dtype='u1').reshape(2, 2 // group, 3, 3)
            b = np.array([-16777217, 37], '<i4') if group == 1 else np.zeros(2, '<i4')
            params = dict(xs=np.float32(.5), xz=np.uint8(119), w=w, ws=np.float32(.125),
                          wz=np.uint8(13), ys=np.float32(.25), yz=np.uint8(7))
            if group == 1:
                params['b'] = b
            else:
                # A uniform per-filter vector has the scalar encoding.
                params['ws'] = np.repeat(params['ws'], 2)
                params['wz'] = np.repeat(params['wz'], 2)
            conv = helper.make_node('QLinearConv', ['x', *params], ['y'], group=group,
                                    strides=[2, 2], auto_pad='SAME_UPPER')
            tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
            model = helper.make_model(helper.make_graph([conv], 'codes', [image], [result], tensors))
            cmd, data = compile_args(model, None)
            assert cmd == ('compile conv 6 4 2 2 0.5 119 0.125 13 0.25 7 3 0,0,1,1 2'.split()
                           + (['2'] if group == 2 else []))
            assert data == w.tobytes() + b.tobytes()
        with np.testing.assert_raises(ValueError):
            compile_args(model, None, calibration={})
        model.graph.initializer[3].CopyFrom(numpy_helper.from_array(np.array([.125, .25], 'f'), 'ws'))
        with np.testing.assert_raises(ValueError):
            compile_args(model, None)

        # A single UINT8 NN descriptor cannot encode unequal filter
        # scales. The sequence retains both and accumulates centered taps.
        x = np.arange(48, dtype='u1').reshape(1, 2, 4, 6) + 96
        patches = np.lib.stride_tricks.sliding_window_view(
            np.pad(x.astype('i4') - 119, ((0, 0), (0, 0), (0, 1), (0, 1))), (3, 3), axis=(2, 3))
        sums = np.einsum('bcyxij,cij->bcyx', patches[:, :, ::2, ::2], w[:, 0].astype('i4') - 13)
        expected = np.clip(np.rint(sums * np.array([.25, .5])[:, None, None]) + 7, 0, 255)
        path = d / 'unequal-scales'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=x))['y'] == expected.astype('u1').tobytes()

        # 3/8 rounds ±1 to zero in one step. The TFLite high product
        # rounds 3/4 first, then divides by two with ties away from zero.
        image = helper.make_tensor_value_info('x', 3, [1, 1, 1, 4])
        result = helper.make_tensor_value_info('y', 3, [1, 1, 1, 4])
        params = dict(s=np.float32(1), z=np.int8(0), ws=np.float32(.375), w=np.ones((1, 1, 1, 1), 'i1'))
        conv = helper.make_node('QLinearConv', ['x', 's', 'z', 'w', 'ws', 'z', 's', 'z'], ['y'])
        conv.metadata_props.add(key='sunstone.rounding', value='q31')
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        model = helper.make_model(helper.make_graph([conv], 'round', [image], [result], tensors))
        path = d / 'round'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        codes = struct.pack('<4b', -8, -1, 1, 8)
        assert emulate(path, work / 'npucc', dict(x=codes))['y'] == struct.pack('<4b', -3, -1, 1, 3)

        # Rebase signed input and weights for the NN engine. At half gain
        # a sum of 1 rounds up and a sum of -1 rounds to zero.
        params = dict(s=np.float32(1), z=np.int8(-3), w=np.ones((16, 32, 1, 1), 'i1'),
                      ws=np.float32(.5), wz=np.int8(0), yz=np.int8(-7),
                      b=np.array([1, -1] * 8, 'i4'))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        signed = node('QLinearConv', ['x', 's', 'z', 'w', 'ws', 'wz', 's', 'yz', 'b'], ['y'])
        signed.metadata_props.add(key='sunstone.rounding', value='q31')
        g = helper.make_graph([signed], 'rebase', [info('x', 3, [1, 32, 1, 9])], [info('y', 3, [1, 16, 1, 9])], tensors)
        path = d / 'rebase'
        compile_sequence(helper.make_model(g), None, work / 'npucc', path, fuse=True)
        assert json.loads((path / 'npu.json').read_text())['graphs'] == 2  # Rebase and fused filter.
        data = np.array([-128, -11, -4, -3, -2, 0, 4, 5, 127], 'i1')
        expected = (16 * (data.astype(int) + 3) + np.array([[-6], [-7]])).clip(-128, 127)
        assert emulate(path, work / 'npucc', dict(x=data.tobytes()*32), steps=100000)['y'] == expected.astype('i1').tobytes()*8

        # The same two INT8 filters read one shared plane or one plane each.
        result = helper.make_tensor_value_info('y', 3, [1, 2, 1, 4])
        x = np.array([[-128, -4, 1, 127], [4, -3, 5, -10]], 'i1')
        w = np.array([-4, 8], 'i1').reshape(2, 1, 1, 1)
        b = np.array([6, -4], '<i4')
        for group, ws in ((1, np.float32(.25)), (2, np.array([.5, .25], '<f4'))):
            image = helper.make_tensor_value_info('x', 3, [1, group, 1, 4])
            params = dict(xs=np.float32(.5), xz=np.int8(-3), w=w, ws=ws, wz=np.zeros_like(ws, 'i1'),
                          ys=np.float32(.5), yz=np.int8(-7), b=b)
            conv = helper.make_node('QLinearConv', ['x', *params], ['y'], group=group)
            tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
            model = helper.make_model(helper.make_graph([conv], 'signed', [image], [result], tensors))
            cmd, data = compile_args(model, None)
            graph.write_bytes(run(*cmd, data=data))
            sums = (x[:group].T.astype(int) + 3) * w.ravel() + b
            expected = (np.rint(sums * ws) - 7).clip(-128, 127).astype('i1')
            assert run('emulate', graph, data=x[:group].tobytes()) == expected.T.tobytes()
            # Bias units may use one entry per output even for a scalar filter scale.
            bs = np.broadcast_to(params['xs'] * ws, b.shape)
            tensors.append(numpy_helper.from_array(bs, 'bs'))
            node = helper.make_node
            nodes = [node('DequantizeLinear', ['x', 'xs', 'xz'], ['data']),
                     node('DequantizeLinear', ['w', 'ws'], ['weights'], axis=0),
                     node('DequantizeLinear', ['b', 'bs'], ['bias'], axis=0),
                     node('Conv', ['data', 'weights', 'bias'], ['scores'], group=group),
                     node('QuantizeLinear', ['scores', 'ys', 'yz'], ['y'])]
            qdq = helper.make_model(helper.make_graph(nodes, 'qdq', [image], [result], tensors))
            path = d / f'qdq{group}'
            compile_sequence(qdq, None, work / 'npucc', path, fuse=True)
            assert emulate(path, work / 'npucc', dict(x=x[:group].tobytes()))['y'] == expected.T.tobytes()
        # Folding a rounded multiplier of 1/6 would send 3 to 1. FP32
        # division gives exactly 0.5, so the even byte is zero.
        args = dict(xs=np.float32(1), xz=np.int8(0), w=np.ones((1, 1, 1, 1), 'i1'),
                    ws=np.float32(1), ys=np.float32(6), yz=np.int8(0))
        parts = [nodes[0], nodes[1], node('Conv', ['data', 'weights'], ['scores']), nodes[-1]]
        one = info('x', 3, [1, 1, 1, 1])
        q = helper.make_graph(parts, 'tie', [one], [info('y', 3, [1, 1, 1, 1])],
                              [numpy_helper.from_array(np.asarray(v), k) for k, v in args.items()])
        compile_sequence(helper.make_model(q), None, work / 'npucc', d / 'tie')
        assert emulate(d / 'tie', work / 'npucc', dict(x=b'\x03'))['y'] == b'\0'

        # A signed chain keeps the intermediate zero point and rounding step.
        conv.output[0] = 'middle'
        second = node('QLinearConv', ['middle', 'ys', 'yz', 'w', 'ws', 'wz', 'xs', 'xz', 'b'], ['y'], group=2)
        chain = helper.make_model(helper.make_graph([conv, second], 'chain', [image], [result], tensors[:-1]))
        path = d / 'signed-chain'
        compile_sequence(chain, None, work / 'npucc', path, fuse=True)
        assert struct.unpack_from('<Q', (path / 'models.region').read_bytes(), 8)[0] == 1
        sums = (expected.astype(int) + 7) * w.ravel() + b
        y = (np.rint(sums * ws) - 3).clip(-128, 127).astype('i1')
        assert emulate(path, work / 'npucc', dict(x=x.tobytes()))['y'] == y.T.tobytes()
        model.graph.initializer[4].raw_data = bytes([0, 1])
        with np.testing.assert_raises(ValueError):
            compile_args(model, None)

        # Convert one private range while joining. The caller observes
        # both the original joined codes and the resulting probabilities.
        image = helper.make_tensor_value_info('x', 2, [1, 2, 8, 3])
        other = helper.make_tensor_value_info('a', 2, [1, 1, 16])
        outputs = [helper.make_tensor_value_info(k, 2, [1, 4, 16]) for k in ('p', 'j')]
        params = dict(src=np.float32(.125), dst=np.float32(.0625), prob=np.float32(1/256),
                      xz=np.uint8(128), yz=np.uint8(0), dims=np.array([1, 3, 16], 'i8'))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        nodes = [node('Transpose', ['x'], ['planes'], perm=[0, 3, 1, 2]),
                 node('Reshape', ['planes', 'dims'], ['flat']),
                 node('DequantizeLinear', ['flat', 'src', 'xz'], ['real']),
                 node('QuantizeLinear', ['real', 'dst', 'xz'], ['rescaled']),
                 node('Concat', ['a', 'rescaled'], ['j'], axis=1),
                 node('DequantizeLinear', ['j', 'dst', 'xz'], ['joined']),
                 node('Sigmoid', ['joined'], ['score']),
                 node('QuantizeLinear', ['score', 'prob', 'yz'], ['p'])]
        mixed = helper.make_model(helper.make_graph(nodes, 'joined', [image, other], outputs, tensors))
        pixels = (np.arange(48) * 5).reshape(16, 3)
        codes = np.r_[np.arange(16) + 120, (2*pixels.T-128).clip(0, 255).ravel()]
        probs = np.rint(256 / (1 + np.exp((128-codes)/16))).clip(0, 255)
        inputs = dict(x=pixels.astype('u1').tobytes(), a=bytes(range(120, 136)))
        for fused in (False, True):
            path = d / f'join-{fused}'
            compile_sequence(mixed, None, work / 'npucc', path, fuse=fused)
            assert json.loads((path/'npu.json').read_text())['graphs'] == 4 - fused
            assert emulate(path, work / 'npucc', inputs) == dict(
                j=codes.astype('u1').tobytes(), p=probs.astype('u1').tobytes())

        # One lookup for a private float expression. Reverse subtraction
        # checks the operand order. Hardmax reads other elements.
        shape = (1, 256)
        image, result = info('x', 3, shape), info('y', 2, shape)
        params = dict(xs=np.float32(.0625), xz=np.int8(1), ys=np.float32(.03125), yz=np.uint8(103),
                      k=np.float32(.5), gain=np.float32(.25))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        nodes = [node('DequantizeLinear', ['x', 'xs', 'xz'], ['a']),
                 node('Sub', ['k', 'a'], ['b']), node('Tanh', ['b'], ['c']),
                 node('Div', ['c', 'gain'], ['d']), node('QuantizeLinear', ['d', 'ys', 'yz'], ['y'])]
        model = helper.make_model(helper.make_graph(nodes, 'pointwise', [image], [result], tensors))
        path = d / 'pointwise'
        compile_sequence(model, None, work / 'npucc', path)
        assert json.loads((path / 'npu.json').read_text())['graphs'] == 1
        x = np.arange(-128, 128, dtype='i1')
        y = np.rint(128 * np.tanh(.5 - (x.astype(float) - 1) / 16)) + 103
        assert emulate(path, work / 'npucc', dict(x=x.tobytes()))['y'] == y.clip(0, 255).astype('u1').tobytes()
        model.graph.node[2].op_type = 'Hardmax'
        path = d / 'nonlocal'
        compile_sequence(model, None, work / 'npucc', path)
        assert json.loads((path / 'npu.json').read_text())['graphs'] > 1
        y = np.full(shape, 103, dtype='u1')
        y[0, x.argmin()] += 128
        assert emulate(path, work / 'npucc', dict(x=x.tobytes()))['y'] == y.tobytes()

        # The transpose and pool preserve codes. Both edges of this byte
        # region must carry the same nontrivial scale into the linked pack.
        pixels = np.arange(-12, 12, dtype='f4').reshape(1, 4, 3, 2) / 16
        nodes = [node('QuantizeLinear', ['x', 'xs', 'xz'], ['q']),
                 node('Transpose', ['q'], ['planes'], perm=[0, 3, 1, 2]),
                 node('MaxPool', ['planes'], ['p'], kernel_shape=[2, 2]),
                 node('DequantizeLinear', ['p', 'xs', 'xz'], ['y'])]
        model = helper.make_model(helper.make_graph(nodes, 'byte-pool',
            [info('x', 1, pixels.shape)], [info('y', 1, [1, 2, 3, 2])], tensors[:2]))
        path = d / 'byte-pool'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=pixels.tobytes()))['y'] == (
            pixels[:, 1:, 1:].transpose(0, 3, 1, 2).tobytes())

        # With an odd zero point the tie at +0.5 distinguishes rounding
        # the centered mean from rounding the shifted code.
        shape = (1, 1, 2, 2)
        domain = 'com.microsoft'
        params = dict(s=np.float32(.5), t=np.float32(1), out=np.float32(2), z=np.int8(0), b=np.int8(3))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        nodes = [node('QLinearAveragePool', ['x', 's', 'z', 't', 'b'], [name], domain=domain,
                      kernel_shape=[2, 2], strides=[2, 2], pads=[pad, pad, 0, 0])
                 for name, pad in [('whole', 0), ('edge', 1)]]
        nodes.append(node('QLinearAdd', ['whole', 't', 'b', 'edge', 't', 'b', 'out', 'b'], ['sum'], domain=domain))
        outputs = [info(k, 3, [1, 1, 1, 1]) for k in ('whole', 'edge', 'sum')]
        g = helper.make_graph(nodes, 'pools', [info('x', 3, shape)], outputs, tensors)
        model = helper.make_model(g, opset_imports=[helper.make_opsetid('', 18), helper.make_opsetid(domain, 1)])
        path = d / 'quantized-pools'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert emulate(path, work / 'npucc', dict(x=bytes([1] * 4))) == dict(
            whole=bytes([3]), edge=bytes([4]), sum=bytes([4]))
        model.graph.node[0].domain = 'unknown'
        with np.testing.assert_raises_regex(ValueError, 'domain'):
            compile_sequence(model, None, work / 'npucc', d / 'unknown')

        # 128 * 128.125 = 16400 rounds to 16384 in port B's correction.
        # Centering that input on port A preserves the zero and the scale.
        nodes = [node('DequantizeLinear', ['a', 's', 'z'], ['u']),
                 node('DequantizeLinear', ['b', 't', 'h'], ['v']),
                 node('Add', ['u', 'v'], ['sum']), node('QuantizeLinear', ['sum', 's', 'z'], ['y'])]
        params = [helper.make_tensor(k, t, [], [x]) for k, t, x in
                  [('s', 1, 1), ('t', 1, 128.125), ('z', 2, 0), ('h', 2, 128)]]
        a, b, y = [info(k, 2, [1, 1, 1, 4]) for k in 'aby']
        model = helper.make_model(helper.make_graph(nodes, 'add', [a, b], [y], params))
        path = d / 'centered'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        data = dict(a=bytes([0, 1, 200, 255]), b=bytes([128, 129, 127, 130]))
        assert emulate(path, work / 'npucc', data)['y'] == bytes([0, 129, 72, 255])

        # The gate DQ occurs before the image DQ. Port order must follow
        # the broadcast, preserving the scales and every intermediate Q.
        shape = (1, 2, 3, 3)
        image = info('x', 2, shape)
        params = dict(xs=np.float32(.25), xz=np.uint8(128), hs=np.float32(1/12),
                      hz=np.int8(0), gs=np.float32(.125), gz=np.int8(-4), size=np.array([5, 4], 'i8'))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        nodes = [node('DequantizeLinear', ['x', 'xs', 'xz'], ['u']),
                 node('HardSwish', ['u'], ['swish']),
                 node('QuantizeLinear', ['swish', 'hs', 'hz'], ['h']),
                 node('DequantizeLinear', ['h', 'hs', 'hz'], ['a']),
                 node('GlobalAveragePool', ['a'], ['avg']),
                 node('QuantizeLinear', ['avg', 'gs', 'gz'], ['g']),
                 node('DequantizeLinear', ['g', 'gs', 'gz'], ['gate']),
                 node('DequantizeLinear', ['h', 'hs', 'hz'], ['b']),
                 node('Mul', ['gate', 'b'], ['product']),
                 node('QuantizeLinear', ['product', 'gs', 'gz'], ['scaled']),
                 node('Resize', ['scaled', '', '', 'size'], ['y'], axes=[2, 3],
                      mode='nearest', coordinate_transformation_mode='asymmetric', nearest_mode='floor')]
        outputs = [info('h', 3, shape), info('y', 3, [1, 2, 5, 4])]
        model = helper.make_model(helper.make_graph(nodes, 'gated', [image], outputs, tensors))
        path = d / 'gated'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        x = np.arange(118, 154, 2, dtype='u1').reshape(shape)
        u = (x.astype('f') - 128) / 4
        h = np.rint(u * np.clip(u * np.float32(1/6) + .5, 0, 1) / params['hs'])
        gate = np.rint(h.mean((2, 3), keepdims=True) * params['hs'] * 8)
        scaled = (np.rint(h * params['hs'] * gate) - 4).clip(-128, 127)
        resized = scaled[:, :, np.arange(5)*3//5, :][:, :, :, np.arange(4)*3//4]
        assert emulate(path, work / 'npucc', dict(x=x.tobytes())) == dict(
            h=h.astype('i1').tobytes(), y=resized.astype('i1').tobytes())

        # The first swap exchanges two batched axes with a 4199-byte
        # suffix and a split row tile. The second moves two axes together.
        x = np.random.default_rng(7).integers(-128, 128, (2, 3, 11, 13, 17, 19), dtype='i1')
        order = [0, 2, 4, 5, 1, 3]
        y = x.transpose(order)
        nodes = [node('Transpose', ['x'], ['y'], perm=order)]
        model = helper.make_model(helper.make_graph(nodes, 'permute', [info('x', 3, x.shape)],
                                                     [info('y', 3, y.shape)]))
        path = d / 'permute'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert json.loads((path/'npu.json').read_text())['graphs'] == 2
        assert emulate(path, work / 'npucc', dict(x=x.tobytes()))['y'] == y.tobytes()
        run('compile', 'transpose-u8', 1, 0, 3, 1, 42, 42, 'blocks', 2, 4, reject=True)

        # A pair of identity filters sees planar values through the input
        # transpose. No host deinterleaving or extra graph is needed.
        image = helper.make_tensor_value_info('pixels', 2, [1, 5, 7, 3])
        result = helper.make_tensor_value_info('out', 2, [1, 3, 5, 7])
        params = dict(s=np.float32(1), z=np.uint8(0), w=np.eye(3, dtype='u1')[:, :, None, None])
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        nodes = [helper.make_node('Transpose', ['pixels'], ['planes'], perm=[0, 3, 1, 2])]
        for src, dst in [('planes', 'middle'), ('middle', 'out')]:
            nodes.append(helper.make_node('QLinearConv', [src, 's', 'z', 'w', 's', 'z', 's', 'z'], [dst]))
        model = helper.make_model(helper.make_graph(nodes, 'rgb', [image], [result], tensors))
        compile_sequence(model, None, work / 'npucc', d / 'rgb', fuse=True)
        pixels = np.arange(105, dtype='u1').reshape(5, 7, 3)
        actual = emulate(d / 'rgb', work / 'npucc', dict(pixels=pixels.tobytes()))
        assert actual['out'] == pixels.transpose(2, 0, 1).tobytes()
        pack = (d / 'rgb/models.region').read_bytes()
        off, size = struct.unpack_from('<QQ', pack, 16)
        # One extra row starts inside the allocation but ends past the tensor.
        graph.write_bytes(nbg_fixture.rewrite(pack[off:off+size], lambda s: struct.pack_into(
            '<I', s[nbg_fixture.PATCH], 2*28+16, 21)))
        run('inspect', graph, reject=True)

        # A private join can use one device graph. When an application
        # requests a branch as well, keep its output and link normal jobs.
        def identity(src, dst, weight='w'):
            return helper.make_node('QLinearConv', [src, 's', 'z', weight, 's', 'z', 's', 'z'], [dst])

        tensors.append(numpy_helper.from_array(np.eye(3, 6, dtype='u1')[:, :, None, None], 'pick'))
        nodes = [*nodes[:2], helper.make_node('MaxPool', ['middle'], ['pooled'], kernel_shape=[3, 3],
                                            auto_pad='SAME_UPPER'),
                 identity('pooled', 'left'), identity('middle', 'right'),
                 helper.make_node('Concat', ['left', 'right'], ['join'], axis=1),
                 identity('join', 'out', 'pick')]
        model = helper.make_model(helper.make_graph(nodes, 'branches', [image], [result], tensors))
        planes = pixels.transpose(2, 0, 1)
        padded = np.pad(planes, ((0, 0), (1, 1), (1, 1)))
        maximum = np.maximum.reduce([padded[:, y:y+5, x:x+7] for y in range(3) for x in range(3)])
        for visible in (False, True):
            directory = d / ('branch-visible' if visible else 'branch-private')
            if visible:
                model.graph.output.append(helper.make_tensor_value_info('right', 2, [1, 3, 5, 7]))
            compile_sequence(model, None, work / 'npucc', directory, fuse=True)
            actual = emulate(directory, work / 'npucc', dict(pixels=pixels.tobytes()))
            assert actual['out'] == maximum.tobytes()
            assert (json.loads((directory / 'npu.json').read_text())['graphs'] == 1) == (not visible)
            if visible:
                assert actual['right'] == planes.tobytes()

        # A second fork can stay in SRAM. The second 192-byte slice
        # begins partway through a burst. Its writers must share the
        # 512-byte ring that the consuming filter will read.
        image = info('x', 2, [1, 3, 8, 8])
        result = info('out', 2, [1, 3, 8, 8])
        nodes = [identity('x', 'a')]
        for src, dst in (('a', 'b'), ('b', 'out')):
            left, right = src + 'l', src + 'r'
            nodes += [identity(src, left), identity(src, right),
                      node('Concat', [left, right], [src + 'j'], axis=1),
                      identity(src + 'j', dst, 'pick')]
        model = helper.make_model(helper.make_graph(nodes, 'joined-rings', [image], [result], tensors))
        path = d / 'joined-rings'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        samples = np.arange(192, dtype='u1')
        assert emulate(path, work / 'npucc', dict(x=samples.tobytes()))['out'] == samples.tobytes()
        pack = (path / 'models.region').read_bytes()
        off, size = struct.unpack_from('<QQ', pack, 16)
        sections = sections_of(pack[off:off+size])
        desc = list(struct.iter_unpack('<48I', sections[7]))
        # Each ring length counts 64-byte lines. The old plan gave
        # the two writers disjoint three-line rings and failed on silicon.
        assert [op[18] & 0x3ffffff for op in desc[-3:-1]] == [8, 8]
        assert desc[-1][20] & 0x3ffffff == 8
        ends = [p[4] for p in struct.iter_unpack('<7I', sections[10]) if p[1] == 76]
        assert ends[-2] == ends[-1] and not ends[-1] % 256

        # Concat's first slice stays live after the joined tensor's last
        # read. The final Add reads x again across a queue boundary.
        shape = [1, 1, 3, 5]
        params = dict(s=np.float32(1), z=np.int8(0), w=np.ones((1, 1, 1, 1), 'i1'),
                      twice=np.full((1, 1, 1, 1), 2, 'i1'), pair=np.ones((1, 2, 1, 1), 'i1'),
                      join=np.ones((1, 4, 1, 1), 'i1'))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        nodes = [node('Concat', ['x', 'x'], ['xx'], axis=1),
                 identity('xx', 'a', 'pair'), identity('xx', 'b', 'pair'),
                 node('Concat', ['a', 'b'], ['ab'], axis=1), identity('ab', 'p', 'pair'),
                 identity('p', 'q'), identity('p', 'r', 'twice'), identity('a', 't'),
                 node('Concat', ['q', 'r'], ['qr'], axis=1),
                 node('Concat', ['qr', 't', 't'], ['k'], axis=1), identity('k', 'out', 'join'),
                 node('DequantizeLinear', ['out', 's', 'z'], ['left']),
                 node('DequantizeLinear', ['x', 's', 'z'], ['right']),
                 node('Add', ['left', 'right'], ['sum']), node('QuantizeLinear', ['sum', 's', 'z'], ['y'])]
        shared = helper.make_graph(nodes, 'shared', [info('x', 3, shape)], [info('y', 3, shape)], tensors)
        model = helper.make_model(shared)
        path = d / 'signed-branches'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        x = np.arange(-7, 8, dtype='i1')
        assert json.loads((path / 'npu.json').read_text())['graphs'] == 3
        assert emulate(path, work / 'npucc', dict(x=x.tobytes()))['y'] == (17*x).tobytes()

        # A public tap can feed a private chain. Padded windows retain
        # negative maxima when every real sample is negative.
        nodes = [identity('x', 'tap'), identity('tap', 'a'),
                 node('MaxPool', ['a'], ['m'], kernel_shape=[2, 2], auto_pad='SAME_UPPER'),
                 identity('m', 'y')]
        outputs = [info(name, 3, shape) for name in ('tap', 'y')]
        model = helper.make_model(helper.make_graph(nodes, 'pool', [info('x', 3, shape)], outputs, tensors))
        path = d / 'signed-pool'
        compile_sequence(model, None, work / 'npucc', path, fuse=True)
        assert json.loads((path / 'npu.json').read_text())['graphs'] == 2
        codes = x.reshape(3, 5)[::-1]
        padded = np.pad(codes, ((0, 1), (0, 1)), constant_values=-128)
        expected = np.lib.stride_tricks.sliding_window_view(padded, (2, 2)).max((2, 3))
        assert emulate(path, work / 'npucc', dict(x=codes.tobytes())) == dict(
            tap=codes.tobytes(), y=expected.tobytes())

        # Each projection doubles the signal, so the residual is 4x + 2x.
        # The second projection also halves its code scale, leaving the skip unchanged.
        image = helper.make_tensor_value_info('x', 2, [1, 4, 1, 1])
        logits = helper.make_tensor_value_info('codes', 2, [1, 4, 1, 1])
        prob = helper.make_tensor_value_info('prob', 2, [1, 4])
        params = dict(w=8 * np.eye(4, dtype='u1')[:, :, None, None], ws=np.float32(.25), zero=np.uint8(0),
                      s=np.float32(1/16), half=np.float32(1/32), z=np.uint8(128), p=np.float32(1/256))
        tensors = [numpy_helper.from_array(np.asarray(v), k) for k, v in params.items()]
        node = helper.make_node
        nodes = [node('QLinearConv', ['x', 's', 'z', 'w', 'ws', 'zero', 's', 'z'], ['skip']),
                 node('QLinearConv', ['skip', 's', 'z', 'w', 'ws', 'zero', 'half', 'z'], ['branch']),
                 node('DequantizeLinear', ['branch', 'half', 'z'], ['a']),
                 node('DequantizeLinear', ['skip', 's', 'z'], ['b']),
                 node('Add', ['b', 'a'], ['sum']),  # Independent of DQ order.
                 node('QuantizeLinear', ['sum', 's', 'z'], ['codes']),
                 node('Flatten', ['codes'], ['row']),
                 node('DequantizeLinear', ['row', 's', 'z'], ['scores']),
                 node('Softmax', ['scores'], ['mass']),
                 node('QuantizeLinear', ['mass', 'p', 'zero'], ['prob'])]
        # The skip decoder can run before the independent projection. Both
        # decoders still belong to the same quantized Add.
        order = [nodes[0], nodes[3], nodes[1], nodes[2], *nodes[4:]]
        model = helper.make_model(helper.make_graph(order, 'skip', [image], [logits, prob], tensors))
        compile_sequence(model, None, work / 'npucc', d / 'skip', fuse=True)
        for x in (np.zeros(4, int), np.array([-4, 0, 12, 4])):
            actual = emulate(d / 'skip', work / 'npucc', dict(x=(128 + x).astype('u1').tobytes()))
            assert actual['codes'] == (128 + 6 * x).astype('u1').tobytes()
            mass = np.exp(6 * x / 16)
            assert actual['prob'] == np.rint(256 * mass / mass.sum()).astype('u1').tobytes()
        # A nonstandard probability zero point needs the general path
        # because the byte Softmax kernel can only encode zero at code 0.
        shifted = helper.make_model(model.graph)
        shifted.graph.node[-1].input[2] = 'z'
        compile_sequence(shifted, None, work / 'npucc', d / 'shifted', fuse=True)
        actual = emulate(d / 'shifted', work / 'npucc', dict(x=(128 + x).astype('u1').tobytes()))
        assert actual['prob'] == (128 + np.rint(256 * mass / mass.sum())).clip(0, 255).astype('u1').tobytes()
        bad = helper.make_model(model.graph)
        bad.graph.node[-3].input[1] = 'half'
        with np.testing.assert_raises_regex(ValueError, 'incompatible quantization'):
            compile_sequence(bad, None, work / 'npucc', d / 'bad', fuse=True)

        # Move the skip to the graph input. Saturation happens before Add,
        # and the branch's code scale differs from the skip's.
        nodes[3].input[0] = 'x'
        block = helper.make_model(helper.make_graph(nodes[:6], 'residual', [image], [logits], tensors))
        compile_sequence(block, None, work / 'npucc', d / 'block', fuse=True)
        assert not json.loads((d / 'block/plan.json').read_text())['edges']
        codes = np.array([-32, -7, 9, 32])
        got = emulate(d / 'block', work / 'npucc', dict(x=(128 + codes).astype('u1').tobytes()))
        expected = 128 + codes + np.rint((8 * codes).clip(-128, 127) / 2)
        assert got['codes'] == expected.astype('u1').tobytes()
        pack = (d / 'block/models.region').read_bytes()
        offset, count = struct.unpack_from('<QQ', pack, 16)
        # Switching input capacity mid-group can stall the accelerator.
        graph.write_bytes(nbg_fixture.rewrite(pack[offset:offset+count], lambda s: struct.pack_into(
            '<I', s[nbg_fixture.STATES], 40 + 4, 0x0493e040)))
        run('inspect', graph, reject=True)
        # A different start within the same ring would consume stale bytes.
        graph.write_bytes(nbg_fixture.rewrite(pack[offset:offset+count], lambda s: struct.pack_into(
            '<I', s[nbg_fixture.PATCH], -4 * 28 + 16,
            struct.unpack_from('<I', s[nbg_fixture.PATCH], -4 * 28 + 16)[0] + 1)))
        run('inspect', graph, reject=True)

        # A complete OIHW bank is larger than the decoder's weight array.
        # The final partial bank must retain its biases and NCHW offset.
        rng = np.random.default_rng(12)
        x = rng.integers(-3, 4, size=(256, 4, 5), dtype=np.int32)
        weights = rng.integers(-2, 3, size=(259, 256, 3, 3), dtype=np.int32)
        bias = np.arange(259, dtype=np.int32) - 129
        image = helper.make_tensor_value_info('x', 1, [1, 256, 4, 5])
        result = helper.make_tensor_value_info('y', 1, [1, 259, 2, 3])
        conv = helper.make_node('Conv', ['x', 'w', 'b'], ['y'])
        params = [numpy_helper.from_array(weights.astype('f'), 'w'), numpy_helper.from_array(bias.astype('f'), 'b')]
        model = helper.make_model(helper.make_graph([conv], 'banks', [image], [result], params))
        cmd, data = compile_args(model, None, [1, 119, 1, 123, 8, 111])
        banked = d / 'banks.nb'
        banked.write_bytes(run(*cmd, data=data))
        raw = (x + 119).astype('u1').tobytes()
        actual = run('emulate', banked, data=raw)
        windows = np.lib.stride_tricks.sliding_window_view(x, (3, 3), axis=(1, 2))
        sums = np.einsum('cyxij,ocij->oyx', windows, weights) + bias[:, None, None]
        assert actual == (np.rint(sums / 8) + 111).clip(0, 255).astype('u1').tobytes()

        # A hidden 64x88x100 exceeds the entire image cache. The top
        # taps must see their actual preceding row at every strip seam.
        image = helper.make_tensor_value_info('x', 1, [1, 4, 88, 100])
        result = helper.make_tensor_value_info('y', 1, [1, 64, 44, 50])
        eye = np.eye(4, dtype='f')[:, :, None, None]
        expand = np.tile(eye, (16, 1, 1, 1))
        shifts = np.eye(9, dtype='f')[np.arange(64) % 9].reshape(64, 1, 3, 3)
        params = [numpy_helper.from_array(k, name) for k, name in
                  [(eye, 'k'), (expand, 'pw'), (shifts, 'dw')]]
        nodes = [helper.make_node('Conv', ['x', 'k'], ['a']),
                 helper.make_node('Conv', ['a', 'pw'], ['b']),
                 helper.make_node('Conv', ['b', 'dw'], ['c'], group=64, strides=[2, 2], auto_pad='SAME_LOWER'),
                 helper.make_node('Conv', ['c', 'dw'], ['y'], group=64, pads=[1]*4)]
        model = helper.make_model(helper.make_graph(nodes, 'strips', [image], [result], params))
        values = np.random.default_rng(9).integers(256, size=(1, 4, 88, 100), dtype='u1')
        np.save(d / 'input.npy', values.astype('f') - 121)
        compile_sequence(model, None, work / 'npucc', d / 'strips', d / 'input.npy', fuse=True)
        # Bands with the same encoded weights and biases share one span.
        pack = (d / 'strips/models.region').read_bytes()
        offset, count = struct.unpack_from('<QQ', pack, 16)
        fields = sections_of(pack[offset:offset+count])
        spans = list(struct.iter_unpack('<2I', fields[23]))
        assert len(set(spans)) < len(spans)
        assert sum(n for _, n in set(spans)) == len(fields[24])
        channels = np.arange(64)
        expected = values[0, channels % 4]
        rows, cols = np.divmod(channels % 9, 3)
        for step in (2, 1):
            padded = np.pad(expected, ((0, 0), (1, 1), (1, 1)), constant_values=121)
            windows = np.lib.stride_tricks.sliding_window_view(padded, (3, 3), axis=(1, 2))
            expected = windows[channels, ::step, ::step, rows, cols]
        assert emulate(d / 'strips', work / 'npucc', dict(x=values.tobytes()))['y'] == expected.tobytes()

        # Discard the odd right and bottom borders before calibration.
        # A private ReLU clips the negative first window, then the next
        # convolution consumes exactly the stored pooled image.
        image = helper.make_tensor_value_info('x', 1, [1, 1, 5, 5])
        result = helper.make_tensor_value_info('y', 1, [1, 1, 2, 2])
        taps = helper.make_tensor('k', 1, [1, 1, 3, 3], [0]*4 + [1] + [0]*4)
        nodes = [helper.make_node('Conv', ['x', 'k'], ['h'], pads=[1]*4),
                 helper.make_node('Relu', ['h'], ['r']),
                 helper.make_node('MaxPool', ['r'], ['p'], kernel_shape=[2, 2], strides=[2, 2]),
                 helper.make_node('Conv', ['p', 'k'], ['y'], pads=[1]*4)]
        model = helper.make_model(helper.make_graph(nodes, 'pool', [image], [result], [taps]))
        values = np.arange(25, dtype='f4').reshape(1, 1, 5, 5) - 8
        values[:, :, -1, :] = values[:, :, :, -1] = 247
        np.save(d / 'input.npy', values)
        compile_sequence(model, None, work / 'npucc', d / 'pool', d / 'input.npy', fuse=True)
        pixels = dict(x=(values + 8).astype('u1').tobytes())
        # Maxima [-2, 0, 8, 10] become [0, 0, 8, 10] with a 10/255 step.
        assert emulate(d / 'pool', work / 'npucc', pixels)['y'] == bytes([0, 0, 204, 255])

        # A private image view and a real projection both feed the same
        # affine reduction. The latter has logits [0, 1, -2] (zero code 170).
        shape = helper.make_tensor('shape', 7, [2], [1, -1])
        view = helper.make_node('Reshape', ['p', 'shape'], ['row'])
        flat = helper.make_node('Flatten', ['p'], ['row'])
        weights = helper.make_tensor('w', 1, [4, 3], [0]*6 + [1, 0, 0, 0, 1, 0])
        bias = helper.make_tensor('b', 1, [3], [-8, -9, -2])
        dense = helper.make_node('Gemm', ['row', 'w', 'b'], ['logits'])
        for name, head, params, scores in [('view', [view], [shape], [0, 0, 8, 10]),
                                           ('dense', [flat, dense], [weights, bias], [0, 1, -2])]:
            softmax = helper.make_node('Softmax', [head[-1].output[0]], ['prob'])
            prob = helper.make_tensor_value_info('prob', 1, [1, len(scores)])
            graph = helper.make_graph(nodes[:-1] + head + [softmax], name, [image], [prob], [taps, *params])
            compile_sequence(helper.make_model(graph), None, work / 'npucc', d / name, d / 'input.npy', fuse=True)
            assert json.loads((d / name / 'plan.json').read_text())['edges'] == [[0, 0, 1, 0]]
            actual = emulate(d / name, work / 'npucc', pixels)['prob']
            expected = np.exp(scores)
            np.testing.assert_allclose(np.frombuffer(actual, '<f2'), expected / expected.sum(), atol=np.finfo(np.float16).eps)

        # Before opset 13 axis 1 flattens C,H,W. With H=W=1 both
        # definitions reduce channels without changing the image shape.
        image = helper.make_tensor_value_info('x', 1, [1, 1, 1, 1])
        result = helper.make_tensor_value_info('out', 1, [1, 3, 1, 1])
        taps = helper.make_tensor('k', 1, [3, 1, 1, 1], [1, 2, 3])
        nodes = [helper.make_node('Conv', ['x', 'k'], ['c']),
                 helper.make_node('Softmax', ['c'], ['out'], axis=1)]
        graph = helper.make_graph(nodes, 'head', [image], [result], [taps])
        np.save(d / 'input.npy', np.ones((1, 1, 1, 1), 'f'))
        head = d / 'head'
        compile_sequence(helper.make_model(graph), None, work / 'npucc', head, d / 'input.npy', fuse=True)
        assert json.loads((head / 'plan.json').read_text())['output_formats']['out']['sizes'] == '1,1,3,1,1,1'
        probs = np.exp([1., 2., 3.])
        assert emulate(head, work / 'npucc', dict(x=b'\xff'))['out'] == (probs / probs.sum()).astype('<f2').tobytes()
        from import_onnx import softmax_width
        assert softmax_width((2, 3, 4), 1, 11) == 12
        with np.testing.assert_raises(ValueError):
            softmax_width((2, 3, 4), 1, 13)

        # Spatial 1x1 still denotes an NCHW image. Only a classifier flattens it.
        image = helper.make_tensor_value_info('x', 1, [1, 1, 5, 5])
        result = helper.make_tensor_value_info('out', 1, [1, 1, 1, 1])
        taps = helper.make_tensor('k', 1, [1, 1, 3, 3], [0]*4 + [1] + [0]*4)
        filters = [helper.make_node('Conv', [x, 'k'], [y]) for x, y in [('x', 'h'), ('h', 'y')]]
        alias = helper.make_node('Identity', ['y'], ['out'])
        model = helper.make_model(helper.make_graph(filters + [alias], 'image', [image], [result], [taps]))
        np.save(d / 'pixels.npy', np.arange(25, dtype='f4').reshape(1, 1, 5, 5))
        for target in ('linked', 'fused'):
            compile_sequence(model, None, work / 'npucc', d / target, d / 'pixels.npy', fuse=target == 'fused')
        plan = json.loads((d / 'fused/plan.json').read_text())
        assert not plan['edges'] and plan['output_formats']['out']['rank'] == '4'
        pixels = dict(x=bytes(range(25)))
        assert emulate(d / 'fused', work / 'npucc', pixels) == emulate(d / 'linked', work / 'npucc', pixels)

        # The source needs row bands, but the classifier consumes every
        # position. Its last coefficient reads the final retained row.
        pixels = np.arange(640*11*64, dtype='u1').reshape(1, 640, 11, 64)
        image = helper.make_tensor_value_info('x', 1, pixels.shape)
        result = helper.make_tensor_value_info('logits', 1, [1, 2])
        filters = numpy_helper.from_array(np.eye(22, 640, dtype='f')[:, :, None, None], 'k')
        w = np.zeros((22*11*64, 2), 'f')
        w[0, 0] = w[-1, 1] = 1
        params = [filters, numpy_helper.from_array(w, 'w')]
        nodes = [node('Conv', ['x', 'k'], ['p']), flat, node('Gemm', ['row', 'w'], ['logits'])]
        graph = helper.make_graph(nodes, 'spatial', [image], [result], params)
        np.save(d / 'pixels.npy', pixels.astype('f'))
        compile_sequence(helper.make_model(graph), None, work / 'npucc', d / 'spatial', d / 'pixels.npy', fuse=True)
        assert emulate(d / 'spatial', work / 'npucc', dict(x=pixels.tobytes()))['logits'] == bytes([0, 255])
