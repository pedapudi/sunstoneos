#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Encode the HFP peer's 500 Hz test tone as mSBC frames with the pinned libsbc.

tools/bluetooth_hfp_peer.py --msbc FILE sends these frames over a transparent
eSCO link, each in its 60-byte H2 unit, and loops the file. The tone is 500 Hz
at 16 kHz, 32 samples a period; a frame holds 120 samples, so every four
frames end on a whole period and a file of whole four-frame groups loops
without a phase step. The encoder runs eight frames before the first kept one
so the kept frames come from its steady state.
"""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
WARMUP, FRAMES = 8, 64
GENERATOR = r'''
#include <math.h>
#include <stdio.h>
#include <sbc/sbc.h>
int main(int argc, char **argv)
{
    sbc_t sbc;
    if (argc != 2 || sbc_init_msbc(&sbc, 0)) return 1;
    sbc.endian = SBC_LE;
    FILE *out = fopen(argv[1], "wb");
    if (!out) return 1;
    for (unsigned f = 0; f < %(warmup)d + %(frames)d; ++f) {
        short pcm[120];
        unsigned char frame[57];
        ssize_t written = 0;
        for (unsigned i = 0; i < 120; ++i)
            pcm[i] = (short)lround(8192 * sin(2 * M_PI * ((f * 120 + i) %% 32) / 32.0));
        if (sbc_encode(&sbc, pcm, sizeof(pcm), frame, sizeof(frame), &written) != 240 || written != 57) return 1;
        if (f >= %(warmup)d && fwrite(frame, 1, 57, out) != 57) return 1;
    }
    sbc_finish(&sbc);
    return fclose(out) != 0;
}
''' % {'warmup': WARMUP, 'frames': FRAMES}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--sbc', type=Path, required=True, help='the pinned libsbc source directory')
    parser.add_argument('--output', type=Path, required=True, help='a new directory for the generator and the frames')
    options = parser.parse_args()
    for source in json.loads((ROOT / 'drivers/bluetooth/msbc-source.json').read_text())['sources']:
        if hashlib.sha256((options.sbc / source['path']).read_bytes()).hexdigest() != source['sha256']:
            raise SystemExit('pinned libsbc input differs: ' + source['path'])
    options.output.mkdir(parents=True, exist_ok=False)
    generator = options.output / 'tone.c'
    generator.write_text(GENERATOR)
    binary = options.output / 'tone'
    # SBC_HIGH_PRECISION, as in the image, also selects libsbc's generic C primitives.
    subprocess.run(['cc', '-std=gnu11', '-O2', '-DSBC_HIGH_PRECISION=1', '-I', options.sbc, generator, options.sbc / 'sbc/sbc.c',
                    options.sbc / 'sbc/sbc_primitives.c', '-lm', '-o', binary], check=True)
    frames = options.output / 'tone.msbc'
    subprocess.run([binary, frames], check=True)
    if frames.stat().st_size != FRAMES * 57:
        raise SystemExit('unexpected frame file size')
    print(frames)


if __name__ == '__main__':
    main()
