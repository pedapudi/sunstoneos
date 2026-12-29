"""Compile ShuffleNetV2 from recovered quantized filters and replay its stages."""

import argparse
import json
import struct
import subprocess
import sys
from pathlib import Path

import numpy as np

from graph_pack import pack, sections_of
from vision import Vision, elements


def extract(compiler, graph, archive):
    """Recover codes and effective scales. Original floating scales are unknown."""
    data = subprocess.check_output([compiler, 'extract-conv', graph])
    arrays = {}
    offset = 0
    for i in range(60):
        o, c, k, groups, step, pad, xz, wz, yz, scale = struct.unpack_from('<9If', data, offset)
        offset += 40
        arrays[f'w{i}'] = np.frombuffer(data, 'u1', o*c*k*k, offset).reshape(o, c, k, k)
        offset += o*c*k*k
        arrays[f'b{i}'] = np.frombuffer(data, '<i4', o, offset)
        offset += 4*o
        arrays[f'conv{i}'] = np.array([groups, step, pad, xz, wz, yz], dtype='<i4')
        arrays[f'multiplier{i}'] = np.float32(scale)
    if offset != len(data):
        raise ValueError('unexpected filter count')
    with archive.open('wb') as f:
        np.savez(f, **arrays)


def stages(x, conv):
    """Two branches per unit. Interleave whole planes after concatenation."""
    x = conv(x)
    for units in (4, 8, 4):
        for unit in range(units):
            if unit:
                left, right = np.split(x, 2)
            else:
                left, right = conv(conv(x)), x
            right = conv(conv(conv(right)))
            if units == 8 and unit == 2:
                # A quantized concat rescales the bypass, then both branches
                # together. Both roundings precede the channel shuffle.
                left = conv(left)
                both = np.stack((left, right))
                left, right = conv(both.reshape(2, len(left), -1)).reshape(both.shape)
            x = np.stack((left, right), axis=1).reshape(-1, *left.shape[1:])
    x = conv(conv(x))
    return conv(x.reshape(-1, 1, 1))


def lower(compiler, folder, params, layout, x):
    i = len(layout)
    w, b = params[f'w{i}'], params[f'b{i}']
    groups, step, pad, xz, wz, yz = map(int, params[f'conv{i}'])
    scale = float(params[f'multiplier{i}'])
    if x.shape[1:] == (1, 1) and w.shape[2:] != (1, 1):
        # The classifier consumes the same flattened codes as a 1x1 filter.
        w = w.reshape(len(w), -1, 1, 1)
    outputs, inputs, k, kw = w.shape
    channels, height, width = x.shape
    if ((groups != 1 and (groups != outputs or inputs != 1)) or channels != groups*inputs
            or kw != k or b.shape != (outputs,) or w.dtype != 'u1' or b.dtype != '<i4'):
        raise ValueError(f'invalid filter bank {i}')
    # Only depthwise filters can split the input planes. Reserve the
    # minimum kernel cache and let the compiler check compressed sizes.
    block = outputs
    if groups > 1:
        block = min(outputs, (416*1024 - 2560) // (height*width))
        if not block:
            raise ValueError(f'input plane exceeds the image cache in bank {i}')
    parts = [(start, start+block, height, start) for start in range(0, outputs, block)]
    # Keep all depthwise filters together for spatial strips. A single
    # kernel window suffices to encode the coefficients for that layout.
    if block < outputs and (k, pad, step) == (3, 1, 2):
        parts.append((0, outputs, k + (height % 2 == 0), 'rows'))
    for start, stop, rows, name in parts:
        weights = w[start:stop]
        n = len(weights)
        count = n if groups > 1 else 1
        # Unit activation steps leave the exact combined multiplier intact.
        args = [width, rows, inputs*count, n, 1, xz, scale, wz, 1, yz, k, pad, step, count]
        binary = subprocess.check_output([compiler, 'compile', 'conv', *map(str, args)],
                                         input=weights.tobytes() + b[start:start+n].tobytes())
        (folder / f'{i}-{name}.nb').write_bytes(binary)
    shape = (outputs, 1+(height+2*pad-k)//step, 1+(width+2*pad-k)//step)
    layout.append([shape, block, groups])
    return np.zeros(shape, np.uint8)


def fuse(compiler, folder, layout):
    """Schedule the branches in a shared external pool. Release each tensor
    after its final reader. A split only changes the starting address."""
    live = {}
    program = Vision()
    bank = 0

    def alloc(size):
        base = 0
        for start, length in sorted(live.items()):
            if base + size <= start:
                break
            base = (start + length + 255) & ~255
        live[base] = size
        return base

    def conv(src, *, keep=False, final=False, dst=None, pitch=0):
        nonlocal bank
        (channels, h, w), block, groups = layout[bank]
        if dst is None:
            dst = 0 if final else alloc(channels * h * w)
        if block <= 0 or (block < channels and groups != channels):
            raise ValueError('only depthwise planes can split')
        for start in range(0, channels, block):
            fields = sections_of((folder / f'{bank}-{start}.nb').read_bytes())
            width, height, inputs = struct.unpack_from('<3I', fields[1], 4)
            shape = struct.unpack_from('<3I', fields[2], 4)
            if shape != (w, h, min(block, channels-start)) or len(fields[7]) != 192:
                raise ValueError(f'wrong shape in filter bank {bank}')
            x = src + start * width * height
            if bank and not any(a <= x and x + width * height * inputs <= a + n for a, n in live.items()):
                raise ValueError(f'unallocated input to filter bank {bank}')
            program.conv(fields, x, dst + start*(pitch or h*w), pitch=pitch, whole=block == channels,
                         consume=not keep and bank and live[src] == width * height * inputs)
        if bank and not keep:
            del live[src]
        bank += 1
        return dst

    def downsample(src):
        nonlocal bank
        (channels, h, w), block, _ = layout[bank + 1]
        path = folder / f'{bank+1}-{"rows" if block < channels else "0"}.nb'
        if path.exists():
            point = sections_of((folder / f'{bank}-0.nb').read_bytes())
            depth = sections_of(path.read_bytes())
            shape = struct.unpack_from('<3I', point[2], 4)
            if shape != (2*w, 2*h, channels) or live[src] != elements(point[1]):
                raise ValueError('wrong shape for downsampling')
            dst = alloc(channels * h * w)
            if program.strips(point, depth, src, dst):
                del live[src]
                bank += 2
                return dst
            del live[dst]
        return conv(conv(src))

    x = conv(0)
    for units in (4, 8, 4):
        for unit in range(units):
            # Write both branches into the shuffled result. A bypass has
            # no final filter, so it needs one strided copy.
            (channels, h, w), _, _ = layout[bank + (2 if unit else 4)]
            plane = h * w
            half = channels * plane
            if not unit:
                # Reserve the join before short-lived branch temporaries.
                out = alloc(2 * half)
                conv(conv(x, keep=True), dst=out, pitch=2*plane)
                conv(downsample(x), dst=out + plane, pitch=2*plane)
                x = out
                continue
            right = conv(conv(x + half, keep=True))
            out = alloc(2 * half)
            if units == 8 and unit == 2:
                # This join requantizes each half and then both together.
                # Preserve the two rounding boundaries before interleaving.
                conv(right, dst=out + half)
                conv(x, dst=out)
                both = conv(out)
                x = alloc(2 * half)
                program.copy(both, x, channels, plane, 2*plane)
                program.copy(both + half, x + plane, channels, plane, 2*plane)
                del live[both]
                continue
            conv(right, dst=out + plane, pitch=2*plane)
            program.copy(x, out, channels, plane, 2*plane)
            del live[x]
            x = out
    conv(conv(conv(x)), final=True)
    if bank != len(layout) or live:
        raise ValueError('incomplete schedule')
    # The recovered effective multipliers include all quantization steps.
    # Preserve the published external scales (pixels divided by 255 and scores).
    return program.compile(compiler, 0x3b808081, 0x3ad50e53, 2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', default='npucc')
    commands = parser.add_subparsers(dest='action', required=True)
    export = commands.add_parser('extract')
    export.add_argument('graph', type=Path)
    export.add_argument('archive', type=Path)
    build = commands.add_parser('compile')
    build.add_argument('archive', type=Path)
    build.add_argument('folder', type=Path)
    link = commands.add_parser('fuse', help='run channel joins and shuffles on the NPU')
    link.add_argument('folder', type=Path)
    link.add_argument('output', type=Path)
    region = commands.add_parser('pack', help='write a resident graph index in execution order')
    region.add_argument('folder', type=Path)
    region.add_argument('output', type=Path)
    replay = commands.add_parser('emulate')
    replay.add_argument('folder', type=Path)
    args = parser.parse_args()
    if args.action == 'extract':
        extract(args.compiler, args.graph, args.archive)
        return
    layout = []
    if args.action == 'compile':
        args.folder.mkdir()
        with np.load(args.archive, allow_pickle=False) as params:
            stages(np.zeros((3, 224, 224), np.uint8),
                   lambda x: lower(args.compiler, args.folder, params, layout, x))
        (args.folder / 'layout.json').write_text(json.dumps(layout))
        return

    layout = json.loads((args.folder / 'layout.json').read_text())
    if len(layout) != 60:
        raise ValueError('expected 60 filter banks')
    if args.action == 'fuse':
        args.output.write_bytes(fuse(args.compiler, args.folder, layout))
        return
    if args.action == 'pack':
        files = [args.folder / f'{i}-{start}.nb'
                 for i, (shape, block, _) in enumerate(layout)
                 for start in range(0, shape[0], block)]
        args.output.write_bytes(pack(len(files), (p.read_bytes() for p in files)))
        return
    banks = enumerate(layout)

    def conv(x):
        i, (shape, block, groups) = next(banks)
        results = []
        for start in range(0, shape[0], block):
            path = args.folder / f'{i}-{start}.nb'
            data = x[start:start+block] if groups > 1 else x
            raw = subprocess.check_output([args.compiler, 'emulate', path], input=data.tobytes())
            results.append(np.frombuffer(raw, 'u1'))
        return np.concatenate(results).reshape(shape)

    data = np.frombuffer(sys.stdin.buffer.read(), 'u1').reshape(3, 224, 224)
    sys.stdout.buffer.write(stages(data, conv).tobytes())


if __name__ == '__main__':
    main()
