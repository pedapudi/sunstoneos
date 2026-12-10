#!/usr/bin/env python3
"""The LE link (drivers/bluetooth/bt_le.c) over the HCI model of checks/bt-hci.py, and the host's scan duplicate filter
(drivers/bluetooth/bt_unique.c).

bt-hci.py builds the pinned Linux wire-layout header and runs the HCI model; this check then compiles checks/bt-le.c
against the same header with the UART, H4, HCI, LE and filter sources under ASan and UBSan, runs it, and compiles
bt_le.c and bt_unique.c for the board's target, freestanding."""
import argparse
import pathlib
import shutil
import subprocess
import sys

GATE_RUNS = [['--source', '{cache}/sources/bluetooth-hci', '--output', '{output}']]
parser = argparse.ArgumentParser()
parser.add_argument('--source', type=pathlib.Path, required=True)
parser.add_argument('--output', type=pathlib.Path, required=True)
args = parser.parse_args()
root = pathlib.Path(__file__).resolve().parents[1]
args.output.mkdir(parents=True, exist_ok=False)
hci = args.output / 'hci'
subprocess.run([sys.executable, '-B', str(root / 'checks/bt-hci.py'), '--source', str(args.source), '--output', str(hci)],
               cwd=root, check=True, stdout=subprocess.DEVNULL)
cc = shutil.which('clang-21')
assert cc


def run(command):
    return subprocess.check_output(command, cwd=root, stderr=subprocess.STDOUT, text=True)


model = args.output / 'bt-le-model'
log = run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g', '-Iinclude', '-Ichecks',
           '-I' + str(hci), 'drivers/uart/a733_uart.c', 'drivers/bluetooth/bt_h4.c', 'drivers/bluetooth/bt_hci.c',
           'drivers/bluetooth/bt_le.c', 'drivers/bluetooth/bt_unique.c', 'checks/bt-le.c', '-o', str(model)])
log += run([str(model)])
log += run([cc, '--target=aarch64-none-elf', '-std=c11', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin',
            '-O2', '-Iinclude', '-c', 'drivers/bluetooth/bt_le.c', '-o', str(args.output / 'bt_le.o')])
log += run([cc, '--target=aarch64-none-elf', '-std=c11', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin',
            '-O2', '-Iinclude', '-c', 'drivers/bluetooth/bt_unique.c', '-o', str(args.output / 'bt_unique.o')])
(args.output / 'model.log').write_text(log)
print(log, end='')
print('LE link model under ASan/UBSan and native compilation passed.')
