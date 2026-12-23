#!/usr/bin/env python3
"""Run the serial-loopback application against a model of the UART and compare its record with the prediction.

apps/serial-loopback/main.c, the stream engine (drivers/uart/a733_uart_stream.c) and the UART driver
(drivers/uart/a733_uart.c) are compiled unmodified and linked to
checks/serial-loopback-model.c: a DesignWare UART in its internal loop (FIFOs, shifter, receive trigger, character timeout,
TX-empty interrupt, overrun, HALT) and a fake serial class with the owner and interrupt latencies. The run's record is decoded by
apps/serial-loopback/host.py, whose failures() holds the prediction of docs/designs/serial-class.md. The model is only as good as its
description of the hardware (manual 18.10): it shows that the sequence, the record layout, the decoder and the arithmetic of the
predictions agree, and that each prediction can fail. The board run is what tests the hardware.

Mutants, each of which must fail the decoder with the named departure:
- trigger-one: the old one-character trigger on the 64-byte ports and every port, so the trigger case sees one interrupt per byte.
- fifo16: a 16-byte FIFO, so the depth case sees 16 where 256 and 64 are predicted.
- no-timeout: the receive timeout never fires, so the short burst is never reported.
- missed-wake: the reader wakes at its deadline with the entire trigger burst in the ring.

The image's interrupt route table (apps/os/image-tables.c) is also checked for the interrupt routes and the absence of
serial storage.

Usage: serial-loopback.py --output DIR"""
import argparse
import importlib.util
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]


def load_host():
    spec = importlib.util.spec_from_file_location('serial_loopback_host', ROOT / 'apps/serial-loopback/host.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(command, **kwargs):
    return subprocess.run(command, cwd=ROOT, check=True, capture_output=True, text=True, **kwargs).stdout


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=False)
    host = load_host()
    tables = (ROOT / 'apps/os/image-tables.c').read_text()
    # The image routes every serial port's line, and the tables carry no serial storage: the ring and the trace are taken
    # at open (apps/os/serial.c).
    for intid, name in ((36, 'uart2'), (37, 'uart3'), (38, 'uart4'), (39, 'uart5'), (40, 'uart6'), (233, 's_uart0'),
                        (234, 's_uart1')):
        assert '{%d,0,0xd8,os_serial_irq_%s},' % (intid, name) in tables, name
    assert 'ss_serial_' not in tables
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = a.output / 'serial-loopback-model'
    run([compiler, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g', '-Iinclude',
         '-Ichecks/control-stop-config', 'apps/serial-loopback/main.c', 'checks/serial-loopback-model.c',
         'drivers/uart/a733_uart.c', 'drivers/uart/a733_uart_stream.c', '-o', str(exe)])
    results = {}
    for mutant in ('none', 'trigger-one', 'fifo16', 'no-timeout', 'missed-wake'):
        out = a.output / f'record-{mutant}.bin'
        run([str(exe), str(out), mutant])
        decoded = host.decode(out.read_bytes())
        results[mutant] = (decoded, host.failures(decoded))
    decoded, problems = results['none']
    assert not problems, 'the unmodified model run departs from the prediction:\n  ' + '\n  '.join(problems)
    assert decoded['count'] == 4 and not decoded['failed']
    for mutant, needle in (('trigger-one', 'trigger case'), ('fifo16', 'TX FIFO depth'), ('no-timeout', 'timeout case')):
        found = results[mutant][1]
        assert any(needle in line for line in found), f'mutant {mutant} was not caught ({needle!r}): {found}'
    late, failures = results['missed-wake']
    trigger = late['records'][0]['trigger']
    assert trigger['status'] == 2 and trigger['received'] == trigger['bytes'] and not trigger['mismatches']
    assert len(failures) == 1 and 'trigger case' in failures[0], failures
    print('\n'.join(host.summary(decoded)))
    print('PASS serial-loopback run against the UART model matches the prediction on 4 configurations; '
          '4 mutants (one-character trigger, 16-byte FIFO, no receive timeout, missed wake) are each caught')


if __name__ == '__main__':
    main()
