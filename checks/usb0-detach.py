#!/usr/bin/env python3
"""Build and run the host model of USB0's soft disconnect (checks/usb0-detach.c, include/a733_usb0_detach.h).

The detach must store only the PCTL byte, only when the controller's gate and resets say it runs, read SoftConn back
clear before it counts its 250 us hold (two high-speed microframes; USB 2.0 section 7.1.7.3), and give up after a bounded
number of tries. The same header is what the EL3 stop (apps/os/boot.c a733_smp_stop) calls before any reset or halt.
With --image, the linked OS image's a733_smp_stop is disassembled and the PCTL byte store must come before the first
address build of WDT0 (0x0205xxxx, resident_reset) and before the terminal wfe: every path that ends a boot (the stop
the OS asked for, a fatal exit, a refused renewal, a fault on core 0, an admission refusal) enters that one function, so
one order covers them all. No hardware is accessed."""
import argparse, subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--compiler', default='clang-21')
    parser.add_argument('--image', type=Path, help='a linked OS image (sunstone-a733-os.elf) to check the order in')
    parser.add_argument('--objdump', default='llvm-objdump-21')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    model = args.output / 'usb0-detach'
    subprocess.run([args.compiler, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I' + str(ROOT / 'include'), str(ROOT / 'checks/usb0-detach.c'), '-o', str(model)], check=True)
    out = subprocess.run([str(model)], check=True, capture_output=True, text=True).stdout
    (args.output / 'run.log').write_text(out)
    assert 'PASS usb0-detach' in out, out
    print(out.strip())
    if args.image:
        order(args)


def order(args):
    text = subprocess.run([args.objdump, '-d', '--no-show-raw-insn', '--disassemble-symbols=a733_smp_stop', str(args.image)],
                          check=True, capture_output=True, text=True).stdout.splitlines()
    ins = [l.split(':', 1)[1].split() for l in text if l[:1] in '0123456789abcdef' and ':' in l and '<' not in l]
    first = lambda pred: next(n for n, i in enumerate(ins) if i and pred(i))
    strb = first(lambda i: i[0] == 'strb')
    usb = first(lambda i: i[0] == 'movk' and i[2:3] == ['#0x410,'])
    wdt = first(lambda i: i[0] == 'movk' and i[2:3] == ['#0x205,'])
    wfe = first(lambda i: i[0] == 'wfe')
    assert usb < strb < wdt < wfe, (usb, strb, wdt, wfe)
    print('image order: USB0 PCTL address %d, byte store %d, WDT0 address %d, terminal wfe %d (instructions of a733_smp_stop)'
          % (usb, strb, wdt, wfe))


if __name__ == '__main__':
    main()
