"""Rebuild the published LeNet filters and affine Softmax in directory format."""

import argparse
from pathlib import Path
import struct
import subprocess

from graph_pack import native_compiler, sections_of
from vision import Vision


def rebuild(compiler, graph):
    data = subprocess.check_output([compiler, 'extract-conv', graph])
    xs, ys = struct.unpack_from('<2I', data, len(data) - 8)
    scale, = struct.unpack_from('<f', data, len(data) - 4)
    program = Vision()
    header = struct.Struct('<12If')
    offset = 0
    while offset < len(data) - 8:
        w, h, pool, outputs, inputs, k, groups, step, pad, xz, wz, yz, multiplier = header.unpack_from(data, offset)
        offset += header.size
        if pool > 1 or groups != 1:
            raise ValueError('expected ordinary LeNet filters')
        size = (inputs * k * k + 4) * outputs
        params = data[offset:offset + size]
        offset += size
        if k == w == h and not pad:
            # A whole-image dot product has the same contiguous OIHW
            # weights after flattening the input into channels.
            inputs *= k * k
            w = h = k = 1
        args = [w, h, inputs, outputs, 1, xz, multiplier, wz, 1, yz, k, pad, step, groups]
        if pool:
            args.append('maxpool')
        layer = subprocess.check_output([compiler, 'compile', 'conv', *map(str, args)], input=params)
        program.conv(sections_of(layer), 0, 0)
    if offset + 8 != len(data) or program.links + 1 != program.steps:
        raise ValueError('expected a single SRAM chain with two port scales')
    logits = program.compile(compiler, xs, ys, 2)
    probabilities = subprocess.check_output(
        [compiler, 'compile', 'softmax-u8', '1', str(outputs), str(scale), str(yz)])
    return logits, probabilities


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler')
    parser.add_argument('graph', type=Path)
    parser.add_argument('folder', type=Path)
    args = parser.parse_args()
    scores, probabilities = rebuild(native_compiler(args.compiler), args.graph)
    args.folder.mkdir(parents=True, exist_ok=True)
    (args.folder / 'logits.nb').write_bytes(scores)
    (args.folder / 'softmax.nb').write_bytes(probabilities)
