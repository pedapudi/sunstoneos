#!/usr/bin/env python3
"""The fixed combined-field NV12 frames of the DI301 probe and its check (checks/deinterlace-probe.py)."""


def field_pattern(mode=1, repeats=0):
    """Deterministic Y/UV lines distinguish both fields and every plane row.

    Each later frame shifts the luma and chroma values, so every job of a
    sequence reads different frames."""
    if mode not in (1, 2, 3) or not 0 <= repeats <= 3:
        raise ValueError('Unsupported DI301 mode or repeats.')
    y = bytes(16 + ((x // 16 + row // 2 * 3 + (row & 1) * 71) % 220)
              for row in range(480) for x in range(640))
    uv = bytes((32 + ((x // 2 + row // 2 * 5 + (row & 1) * 83) % 192))
               for row in range(240) for x in range(640))
    frames = repeats + (1 if mode == 1 else 2)
    return b''.join(bytes(16 + (value - 16 + 23 * k) % 220 for value in y) +
                    bytes(32 + (value - 32 + 17 * k) % 192 for value in uv)
                    for k in range(frames))


if __name__ == '__main__':
    import argparse
    from pathlib import Path
    parser = argparse.ArgumentParser(description='Write the probe input frame (WEAVE, one frame).')
    parser.add_argument('output', type=Path)
    path = parser.parse_args().output
    with path.open('xb') as f:
        f.write(field_pattern())
