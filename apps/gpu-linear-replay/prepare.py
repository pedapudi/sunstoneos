#!/usr/bin/env python3
"""Pack a linear-layer queue trace for a paired board replay."""
import argparse
from collections import Counter
import json
from pathlib import Path
import struct


def prepare(replay, trace, overlay, output):
    tensors = {tensor["ordinal"]: tensor for tensor in replay["tensors"]}
    cases = []
    shapes = {}
    grids = []
    for job in replay["jobs"]:
        rows = job["rows"]
        depth = job["k"]
        channels = job["n_gpu"]
        weights = [tensors[index] for index in job["ordinals"]]
        if (not rows or not depth or depth % 8 or not channels or
                len(weights) != job["projection_count"] or not 1 <= len(weights) <= 3):
            raise ValueError("Unsupported replay shape")
        stride = weights[0]["stride"]
        if any(t["k"] != depth or t["stride"] != stride or channels > t["n_gpu"] for t in weights):
            raise ValueError("Replay projections must have the same shape and weight stride")
        grid = ((channels + 15) // 16, (rows + 15) // 16, len(weights))
        offsets = [t["offset"] | t["region"] << 31 for t in weights]
        shape = (rows, depth, channels, len(weights))
        case = shapes.setdefault(shape, len(shapes))
        cases.append((case, *shape, stride, *offsets, *([0] * (3 - len(offsets)))))
        grids.append(grid)
    if trace is not None:
        measured = []
        for line in trace.read_text(errors="replace").splitlines():
            if line.startswith("GPUTIME "):
                measured.append(tuple(int(v) for v in line.split()[3:6]))
        if measured != grids:
            if Counter(measured) != Counter(grids):
                raise ValueError("Placement and measured grid dimensions differ")
            # Reorder distinct jobs of each observed grid by the trace.
            # Preserve placement order among jobs with the same grid.
            by_grid = {grid: [case for case, g in zip(cases, grids) if g == grid] for grid in set(grids)}
            cases = [by_grid[grid].pop(0) for grid in measured]

    output.mkdir(parents=True, exist_ok=True)
    suffix = (-len(overlay)) % 4
    boundary_offset = len(overlay) + suffix
    # A 512-term full-range dot product reaches +2^31. Test it with one
    # row, one channel and a 64-bit result. The historical int32 ABI
    # accepts symmetric quantizer values, so it skips this extra case.
    cases.append((len(shapes), 1, 512, 1, 1, 512, 0x80000000 | boundary_offset, 0, 0))
    header = struct.pack("<4sIII", b"GLR1", len(cases), len(shapes) + 1, len(cases) - 1)
    (output / "cases.bin").write_bytes(header + b"".join(struct.pack("<9I", *case) for case in cases))
    (output / "overlay-with-edge.bin").write_bytes(overlay + bytes(suffix) + bytes([0x80]) * 512)
    print(f"{len(cases) - 1} measured grid shapes in trace order, {len(shapes)} distinct cases, one boundary job")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("replay", type=Path)
    parser.add_argument("overlay", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--trace", type=Path)
    args = parser.parse_args()
    prepare(json.loads(args.replay.read_text()), args.trace, args.overlay.read_bytes(), args.output)


if __name__ == "__main__":
    main()
