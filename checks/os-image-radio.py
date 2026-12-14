#!/usr/bin/env python3
"""The radio profile the OS image builds from the volume's /sunstone/firmware/radio-profile.bin, on the host.

checks/os-image-radio.c includes apps/os/radio_profile.c unchanged, with a modeled boot record, and shows for each stage
the station may run to that the words naming the board and this boot (owner tokens, handoff, wiring identity, bus
fabric) come from include/a733_board.h and the boot record whatever the file holds, that a file's record words are kept
and a file without them takes the boot's generation, that the radio, the station's startup and the client have no end
(the OS runs until stopped) while the firmware bootstrap keeps its configured 120 s, and that a profile of another layout,
with network fields that disagree with its stage, or read into its own output is refused. No device, radio or network is
modeled.
"""
import argparse
from pathlib import Path
import subprocess

from harness import CLANG, SANITIZE, environment
from host_rtos import KERNEL

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    exe = args.output / 'os-image-radio'
    subprocess.run([CLANG, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *SANITIZE,
                    '-Iinclude', '-Iapps/os', '-Iapps/os/config', '-Iplatform/a733-smp-cached', '-Ichecks/host',
                    '-I' + str(KERNEL / 'include'), 'checks/os-image-radio.c', '-o', exe],
                   cwd=ROOT, env=environment(), check=True)
    done = subprocess.run([exe], capture_output=True, text=True, env=environment())
    (args.output / 'check.log').write_text(done.stdout + done.stderr)
    assert done.returncode == 0, done.stdout + done.stderr
    print(done.stdout, end='')


if __name__ == '__main__':
    main()
