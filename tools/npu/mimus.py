#!/usr/bin/env python3
"""Calibrate a Mimus encoder, import an existing calibration or compile a release pack.

Build reads the calibration and source tensors, never the reference binaries.
The loader is a trusted Python file from the matching Mimus checkout.
"""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import signal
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
from mimus_calibration import ports, sections_of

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


def layer_header(pack, graphs):
    """Derive the version 4 Mimus layer header from the compiled ports and masks."""
    header = bytearray(16384)
    struct.pack_into('<11I', header, 0, 0x59414c4e, 4, 0, 128, 64, 4, 44, 176, 15, 0, 16)
    for (slot, stage), graph in zip(stages(), graphs):
        layer, index = divmod(slot, 6)
        offset, size = struct.unpack_from('<QQ', pack, 16 + slot*16)
        inputs, outputs = ports(sections_of(memoryview(pack)[offset:offset + size]))
        base = 72 + 656*layer
        if stage is subsample:
            struct.pack_into('<4I', header, base, 128, 515, 257, 80)
            groups = (inputs + outputs,)
        else:
            if stage is attention:
                struct.pack_into('<2e', header, base+8, *graph['mask'])
            groups = (inputs, outputs)
        for side, tensors in enumerate(groups):
            for i, spec in enumerate(tensors):
                struct.pack_into('<ii', header, base+16+128*index+64*side+8*i, *spec)
    return header


def extract(pack, layers):
    if len(layers) != 16384:
        raise ValueError('expected a 16 KiB Mimus layer region')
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
            mask = list(struct.unpack_from('<2e', layers, 80 + 656*(slot//6)))
            # One division program. Rebuild its arithmetic from the
            # profile without carrying over any program words.
            start, size = struct.unpack('<II', sections_of(graph)[25])
            if start or size not in (42*16, 55*16):
                raise ValueError('unknown attention reciprocal program')
            graphs[-1].update(alias=not length, mask=mask, check_midpoint=size == 55*16)
    if layer_header(pack, graphs) != layers:
        raise ValueError('Mimus layer metadata disagrees with the compiled graph ports')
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
            keys.update(('alias', 'mask', 'check_midpoint'))
        if (type(graph) is not dict or graph.keys() != keys or graph['stage'] != stage.__name__
                or (stage is attention and (type(graph['alias']) is not bool
                                            or type(graph['check_midpoint']) is not bool))
                or not integers(graph['formats'], count, -126, 126)
                or type(graph['steps']) is not list or len(graph['steps']) != len(channels)
                or type(graph['dictionaries']) is not list or len(graph['dictionaries']) not in (0, books)):
            raise ValueError(f'invalid calibration for slot {slot}')
        if stage is attention:
            mask = graph['mask']
            if (type(mask) is not list or len(mask) != 2
                    or any(type(x) not in (int, float) or not -65504 <= x < 0 for x in mask)):
                raise ValueError(f'invalid mask or initial maximum in slot {slot}')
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


    # Mimus rejects left shifts between signed fixed-point ports. The
    # residuals entering context and temporal are half, so they can rescale.
    previous = -1
    for i in range(16):
        e, a, c, t, f = [g['formats'] for g in graphs[5*i:5*i+5]]
        outputs = (previous, e[7], e[8], e[9], a[8], a[8], c[5], t[5])
        inputs = (e[0], a[0], a[1], a[3], a[4], c[0], t[0], f[0])
        if any(x > y for x, y in zip(inputs, outputs)):
            raise ValueError(f'layer {i} would shift a fixed-point input left')
        previous = f[6]


def build(npucc, model, graphs):
    # Append in registration order. Only the second attention slot can
    # need a prior payload. A zero length identifies an alias by slot.
    region = bytearray(PAGE)
    region[:16] = HEADER

    def put(slot, payload):
        if isinstance(payload, int):
            struct.pack_into('<QQ', region, 16 + 16 * slot, payload, 0)
        else:
            struct.pack_into('<QQ', region, 16 + 16 * slot, len(region), len(payload))
            region.extend(payload)
            region.extend(bytes(-len(payload) % PAGE))

    for (slot, stage), graph in zip(stages(), graphs):
        formats = graph['formats']
        data = stage.inputs(model, slot // 6, formats, graph['steps'], graph['dictionaries'])
        name = 'attention-rounded' if graph.get('check_midpoint') else stage.__name__
        command = [npucc, 'compile', name, *map(str, formats)]
        try:
            payload = subprocess.check_output(command, input=data)
        except subprocess.CalledProcessError as error:
            raise ValueError(f'compiler rejected slot {slot} ({stage.__name__})') from error
        if not payload:
            raise ValueError(f'compiler returned an empty graph for slot {slot}')
        put(slot, payload)
        if stage is attention:
            repeat = slot if graph['alias'] else payload
        if stage is feedforward:
            put(slot + 1, repeat)
    for slot, source in enumerate(SPARES, start=97):
        put(slot, source)
    return region


def inspect(compiler, path):
    report = subprocess.check_output([compiler, 'inspect', path], text=True)
    return {k: int(v) for k, v in (field.split('=') for field in report.split())}


def package(directory, compiler, model, graphs):
    data = build(compiler, model, graphs)
    layers = layer_header(data, graphs)
    files = {'npu_graphs': data, 'npu_layers': layers}
    regions = []
    for name, contents in files.items():
        path = directory / (name + '.region')
        path.write_bytes(contents)
        regions.append(dict(name=name, file=path.name, bytes=len(contents),
                            sha256=hashlib.sha256(contents).hexdigest()))
    sizes = inspect(compiler, directory / 'npu_graphs.region')
    # layers.c links matching temporal and final formats in both queue slots.
    links = int(graphs[0]['formats'][0] == -1)
    for i in range(16):
        dw, ff = graphs[5*i+3:5*i+5]
        links += 2 * (dw['formats'][-1] == ff['formats'][0])
    npu = dict(slots=COUNT, in_flight=64, graphs=COUNT, links=links, graph_region='npu_graphs')
    for key in ('graph_bytes', 'tensor_bytes'):
        npu[key] = (sizes[key] + PAGE - 1) // PAGE * PAGE
    (directory / 'npu.json').write_text(json.dumps(dict(npu=npu, regions=regions), indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(required=True, dest='mode')
    read = modes.add_parser('extract', help='import the calibration of a deployed encoder')
    train = modes.add_parser('calibrate', help='derive calibration from real encoder inputs')
    write = modes.add_parser('build', help='compile both regions and the application manifest')
    read.add_argument('--pack', required=True, type=Path)
    read.add_argument('--layers', required=True, type=Path)
    train.add_argument('--window', action='append', metavar=('X', 'POSITIONS'), type=Path,
                       nargs=2, required=True, help='float32 .npy pair, repeat for independent windows')
    write.add_argument('--calibration', type=Path, required=True)
    for mode in (read, write):
        mode.add_argument('--npucc', required=True)
    for mode in (train, write):
        mode.add_argument('--loader', type=Path, required=True, help='trusted Mimus npu-mimus-linear.py')
        mode.add_argument('--models', type=Path, required=True, nargs='+')
    for mode in (read, train, write):
        mode.add_argument('--output', required=True, type=Path, help='new package directory' if mode == write else 'calibration JSON')
    args = parser.parse_args()
    if args.mode == 'build' and args.output.exists() and (
            not args.output.is_dir() or any(args.output.iterdir())):
        parser.error('choose a new package directory')

    with np.errstate(over='raise', invalid='raise', divide='raise'):
        if args.mode == 'extract':
            inspect(args.npucc, args.pack)
            graphs = extract(memoryview(args.pack.read_bytes()), args.layers.read_bytes())
        else:
            tensors = runpy.run_path(str(args.loader))['tensors']
            model = {k: v for path in args.models for k, v in tensors(path).items()}
            if args.mode == 'calibrate':
                from calibrate_mimus import calibrate
                graphs = calibrate(model, args.window)
            else:
                graphs = json.loads(args.calibration.read_bytes())
        validate(graphs)
        with TemporaryDirectory(dir=args.output.parent) as tmp:
            root = Path(tmp)
            if args.mode == 'build':
                # Publish both regions and their manifest in one rename.
                out = root / 'package'
                out.mkdir(mode=0o700)
                package(out, args.npucc, model, graphs)
                out.rename(args.output)
            else:
                result = root / 'calibration.json'
                result.write_text(json.dumps(graphs, separators=(',', ':'), allow_nan=False))
                result.replace(args.output)
    print(args.output)


if __name__ == '__main__':
    # Unwind the temporary package and stop an active compiler child.
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    try:
        main()
    except KeyboardInterrupt:
        raise SystemExit(130)
    except (ValueError, KeyError, OverflowError, FloatingPointError, struct.error, OSError,
            subprocess.CalledProcessError) as error:
        raise SystemExit(str(error))
