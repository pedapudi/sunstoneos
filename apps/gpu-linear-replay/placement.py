#!/usr/bin/env python3
"""Model channel splits on the qualified CPU profile and the exact grid replay."""
import argparse
import json
import math
from pathlib import Path


# Mimus e7e35f3a, docs/status/sunstoneos-gpu.md, Overlap prediction.
CPU_LINEAR_US = 55_473.453
CPU_LINEAR_MACS = 1_688_444_384
CPU_COMPLETE_US = 135_474
# docs/designs/gpu-fast-path.md, board entry 1796951068182903285-b2530211.
DEVICE_TAIL_US = 90.792
EMPTY_ROUND_TRIP_US = 102.583

# The 48-channel bucket includes attention output and convolution projection 2.
OUTPUTS = {64: 176, 240: 704, 48: 176, 112: 352, 368: 1025}


def estimate(shape):
    rows = shape['rows']
    channels = shape['channels']
    columns = OUTPUTS[channels]
    work_per_column = rows * shape['depth'] * shape['projections']
    cpu_per_column = work_per_column * CPU_LINEAR_US / CPU_LINEAR_MACS
    device_us = shape['kick_us'] / shape['jobs']
    if device_us <= DEVICE_TAIL_US:
        raise ValueError('The replay time is shorter than the fixed device term')
    gpu_per_column = (device_us - DEVICE_TAIL_US) / channels
    cpu = columns * cpu_per_column
    gpu = EMPTY_ROUND_TRIP_US + columns * gpu_per_column

    # The maximum of the declining CPU and rising GPU paths is convex.
    # Evaluate both neighbors of their intersection on the 16-column grid.
    crossing = (cpu - EMPTY_ROUND_TRIP_US) / (cpu_per_column + gpu_per_column)
    left = 16 * math.floor(max(0, crossing) / 16)
    choices = [(cpu, 0)]
    for n in (left, min(left + 16, columns), columns):
        if n:
            choices.append((max((columns - n) * cpu_per_column,
                                EMPTY_ROUND_TRIP_US + n * gpu_per_column), n))
    duration, n = min(choices)
    return dict(rows=rows, depth=shape['depth'], projections=shape['projections'],
                full_columns=columns, split_columns=n, cpu_us=round(cpu, 3),
                gpu_us=round(gpu, 3), saved_us=round((cpu - duration) * shape['jobs'], 3))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('result', type=Path)
    parser.add_argument('kernel')
    args = parser.parse_args()
    record = json.loads(args.result.read_text())
    shapes = record['decoded']['kernels'][args.kernel]['shapes']
    if sum(shape['jobs'] for shape in shapes) != 148:
        parser.error('the model requires the original 148-grid recording')
    splits = [estimate(shape) for shape in shapes]
    saved = sum(shape['saved_us'] for shape in splits)
    print(json.dumps(dict(shapes=splits, saved_us=round(saved, 3),
                          recording_gain_percent=round(100 * saved / CPU_COMPLETE_US, 3)), indent=2))


if __name__ == '__main__':
    main()
