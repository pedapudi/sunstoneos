#!/usr/bin/env python3
"""Extract calibration from a Mimus NMDL pack or build a pack from source tensors.

Extract reads only the pack. Build reads only the JSON calibration, a trusted
Mimus tensor loader and the base and overlay .mimus files. Compare the resulting
region with the original separately if byte identity is required.
"""
import argparse
import json
from pathlib import Path
import runpy
import struct
import subprocess
from tempfile import TemporaryDirectory

import numpy as np

import attention
import context
import entry
import feedforward
import subsample
import temporal

# Each encoder layer registers five computations and a second attention slot.
# The subsampler follows, then three spare registrations per layer.
STAGES = (entry, attention, context, temporal, feedforward)
SPARES = [6 * layer + stage for layer in range(16) for stage in (0, 3, 4)]
COUNT = 97 + len(SPARES)
HEADER = struct.pack('<4sIQ', b'NMDL', 2, COUNT)
PAGE = 4096

# Format arguments, output channel counts in projection order, compression dictionaries.
SCHEMA = {
    entry: (10, (704, 176, 352, 180, 176), 0),
    attention: (21, (), 0),
    context: (6, (176, 352), 0),
    temporal: (6, (176,), 1),
    feedforward: (7, (704, 176), 0),
    subsample: (0, (), 3),
}


def stages():
    for layer in range(16):
        for i, stage in enumerate(STAGES):
            yield 6 * layer + i, stage
    yield 96, subsample


def extract(pack):
    if pack[:16] != HEADER:
        raise ValueError('expected a 145-slot Mimus version 2 pack')
    index = list(struct.iter_unpack('<QQ', pack[16:16 + 16 * COUNT]))
    if index[97:] != [(slot, 0) for slot in SPARES]:
        raise ValueError('unexpected spare registrations')
    graphs = []
    for slot, stage in stages():
        offset, size = index[slot]
        if not size:
            raise ValueError(f'expected a graph in slot {slot}')
        graph = pack[offset:offset + size]
        formats, steps, books = stage.extract(graph)
        graphs.append(dict(stage=stage.__name__, formats=formats, steps=steps, dictionaries=books))
        if stage is attention:
            # Older packs store the same bytes twice. Newer packs use a copy entry.
            start, length = index[slot + 4]
            same = pack[start:start + length] == graph if length else start == slot
            if not same:
                raise ValueError(f'attention slots {slot} and {slot + 4} differ')
            graphs[-1]['alias'] = not length
    return graphs


def integers(values, count, low, high):
    return (type(values) is list and len(values) == count and
            all(type(v) is int and low <= v <= high for v in values))


def validate(graphs):
    if type(graphs) is not list or len(graphs) != 81:
        raise ValueError('expected 81 calibrated graphs')
    for (slot, stage), graph in zip(stages(), graphs):
        count, channels, books = SCHEMA[stage]
        keys = {'stage', 'formats', 'steps', 'dictionaries'}
        if stage is attention:
            keys.add('alias')
        if (type(graph) is not dict or graph.keys() != keys or graph['stage'] != stage.__name__
                or (stage is attention and type(graph['alias']) is not bool)
                or not integers(graph['formats'], count, -126, 126)
                or type(graph['steps']) is not list or len(graph['steps']) != len(channels)
                or type(graph['dictionaries']) is not list or len(graph['dictionaries']) != books):
            raise ValueError(f'invalid calibration for slot {slot}')
        for steps, width in zip(graph['steps'], channels):
            if (type(steps) is not list or len(steps) != width
                    or any(type(x) is not float for x in steps)):
                raise ValueError(f'invalid weight steps in slot {slot}')
            values = np.asarray(steps, dtype='f4')
            if not np.all(np.isfinite(values) & (values > 0)):
                raise ValueError(f'invalid weight steps in slot {slot}')
        for book in graph['dictionaries']:
            if (type(book) is not dict or book.keys() != {'runs', 'ranks'}
                    or type(book['runs']) is not list or len(book['runs']) not in (0, 4, 10, 18)
                    or not integers(book['runs'], len(book['runs']), 1, 256)
                    or not integers(book['ranks'], 8, 0, 8)):
                raise ValueError(f'invalid compression dictionary in slot {slot}')


def build(npucc, model, graphs):
    slots = [None] * 97 + SPARES
    for (slot, stage), graph in zip(stages(), graphs):
        formats = graph['formats']
        data = stage.inputs(model, slot // 6, formats, graph['steps'], graph['dictionaries'])
        command = [npucc, 'compile', stage.__name__, *map(str, formats)]
        slots[slot] = subprocess.check_output(command, input=data)
        if not slots[slot]:
            raise ValueError(f'compiler returned an empty graph for slot {slot}')
        if stage is attention:
            slots[slot + 4] = slot if graph['alias'] else slots[slot]

    # Copy entries use the original slot number in place of a byte offset.
    region = bytearray(PAGE)
    region[:16] = HEADER
    for slot, data in enumerate(slots):
        if isinstance(data, int):
            offset, size = data, 0
        else:
            offset, size = len(region), len(data)
            region.extend(data)
            region.extend(bytes(-size % PAGE))
        struct.pack_into('<QQ', region, 16 + 16 * slot, offset, size)
    return region


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(required=True, dest='mode')
    read = modes.add_parser('extract', help='extract calibration from a version 2 pack')
    write = modes.add_parser('build', help='compile 81 graphs and assemble the graph region')
    for mode in (read, write):
        mode.add_argument('--npucc', required=True)
        mode.add_argument('--output', required=True, type=Path)
    read.add_argument('--pack', required=True, type=Path)
    write.add_argument('--calibration', type=Path, required=True)
    write.add_argument('--loader', type=Path, required=True, help='trusted Mimus npu-mimus-linear.py')
    write.add_argument('--models', type=Path, required=True, nargs='+')
    args = parser.parse_args()

    def inspect(path):
        subprocess.run([args.npucc, 'inspect', path], check=True, stdout=subprocess.DEVNULL)

    with np.errstate(over='raise', invalid='raise', divide='raise'):
        if args.mode == 'extract':
            inspect(args.pack)
            graphs = extract(memoryview(args.pack.read_bytes()))
            validate(graphs)
            result = json.dumps(graphs, separators=(',', ':'), allow_nan=False).encode()
        else:
            graphs = json.loads(args.calibration.read_bytes())
            validate(graphs)
            tensors = runpy.run_path(str(args.loader))['tensors']
            model = {k: v for path in args.models for k, v in tensors(path).items()}
            result = build(args.npucc, model, graphs)

    with TemporaryDirectory(dir=args.output.parent) as directory:
        output = Path(directory) / 'result'
        output.write_bytes(result)
        if args.mode == 'build':
            inspect(output)
        output.replace(args.output)
    print(f'{args.output} ({len(result)} bytes)')


if __name__ == '__main__':
    try:
        main()
    except (ValueError, FloatingPointError, struct.error, OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(str(error))
