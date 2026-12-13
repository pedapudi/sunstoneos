#!/usr/bin/env python3
"""Check that a returning image routes an interrupt line only where the line's owner can run.

The CPU return saves the distributor state of every routed line and refuses to restore a line it cannot clear
(apps/os/cpu-return-spi.c, reason 32). A line is cleared by its owner, which acknowledges or quiesces its controller
before the return. A line whose owner the returning lifetime never starts has no one to clear it: 506a03ff3 routed
INTID 188 (USB0) in every image, the MUSB kept the boot ROM's FEL state, and every returning run that reached the
return stopped there. The boot ROM hands over with that line enabled (every return report in the board queue), so the
save refused it.

USB0 is the one exception, by design: INTID 188 is routed in every image so that USB0 serves in every lifetime that
grants it, and the return keeps that line's enable and pending bits as the ROM device's state (apps/os/cpu-return-spi.c
rom_held; checks/cpu-return-spi-table.py runs it). HELD names it, and the check requires the exception in the source.

For each built returning image the check reads the route table (a733_irq_routes) and, for each handler whose owner
runs only under a session grant, runs the image's own os_composition_refused(grant, A733_LIFETIME_RETURN) in the
emulator. A route whose owner's grant the returning lifetime refuses fails the check. Every handler must be named
below, so a new route needs a decision. The mutation case treats the USB0 route as an ordinary granted one, as before
the exception, and must fail.
"""
import argparse
import importlib.util
from pathlib import Path
import struct
import sys

from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_W0, UC_ARM64_REG_W1

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'checks'))
from elftools.elf.elffile import ELFFile  # noqa: E402
from harness import load_segments, machine, map_segments, save  # noqa: E402

GATE_RUNS = [['--output', '{output}', '--image', '{elf:ret-g2d}', '--image', '{elf:ret-vdec}', '--image', '{elf:ret-venc}', '--image', '{elf:ret-rtc}',
              '--image', '{elf:ret-serial}', '--image', '{elf:ret-gpu}', '--image', '{elf:ret-npu-load}',
              '--image', '{elf:ret-radio-scan}', '--image', '{elf:ret-latency}']]
CHECK_INPUTS = ['checks/returning-irq-owners.py', 'apps/os/image-tables.c', 'apps/os/grants.c', 'apps/os/os-services.h',
                'apps/os/cpu-return-spi.c']

A733_LIFETIME_RETURN = 3  # enum a733_lifetime, include/a733_board_application.h
# Grant bits: OS_GRANT_ROWS in apps/os/os-services.h.
GRANT = {'NPU': 1 << 0, 'AUDIO': 1 << 1, 'CPU_CLOCK': 1 << 2, 'DMA': 1 << 3, 'RADIO': 1 << 4, 'HEADSET': 1 << 5,
         'USB0': 1 << 6}
# Handlers whose owner starts only when the session grants a service, with the grant and where the owner checks it.
GRANTED = {
    'os_usb0_irq': ('USB0', 'apps/os/usb0.c: the USB0 task suspends unless os_granted(OS_GRANT_USB0)'),
    'os_audio_irq': ('AUDIO', 'apps/os/audio.c: the I2S stream starts only under os_granted(OS_GRANT_AUDIO)'),
    'os_radio_irq': ('RADIO', 'apps/os/session.c: the radio device bit grants the radio station'),
    'os_headset_uart_irq': ('HEADSET', 'apps/os/session.c: the headset device bit grants the headset'),
    'os_bluetooth_irq': ('RADIO', 'apps/os/session.c: the bluetooth device bit needs the radio device, and '
                         'apps/os/bluetooth.c opens UART1 only under both'),
    'os_dma0_irq': ('DMA', 'apps/os/dma.c: the RAM-copy service owns DMA0 when granted, else the I2S stream'),
}
# Handlers routed without their owner in the returning lifetime, whose line the return keeps pending as the device's own
# level: the handler, its INTID and the source text of the exception.
HELD = {'os_usb0_irq': (188, '#define OS_USB0_INTID 188u')}
# Handlers whose owner no grant gates. The Type-C, power and USB2 owners start for host workloads, which the returning
# lifetime admits; the others start whenever the image links them. Each quiesces its controller in the registered return
# (docs/designs/failure-return-audit.md), and the hardware-facts probe takes its lines itself. In a session that starts
# no owner for such a line its controller stays in reset or with its interrupt disabled; this check does not cover that.
UNGATED = {'os_hio_irq', 'os_thermal_irq', 'board_host_irq', 'os_npu_irq', 'os_sd_irq', 'os_g2d_irq', 'os_video_decode_irq', 'os_video_encode_irq',
           'os_gpu_queue_irq', 'os_rtc_irq', 'os_typec_irq', 'os_hw_facts_irq',
           'os_ce_irq'}  # apps/os/ce.c: its owner starts in every session and retires the CE in its own quiesce step
UNGATED_PREFIXES = ('os_i2c_irq_', 'os_serial_irq_')
SENTINEL = 0x7fff0000


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


placement = load('returning_irq_placement', ROOT/'checks/service-placement.py')


class Linked:
    """The image's load segments in one emulated machine, and the address of its os_composition_refused (symbol table
    only: the function is pure and the check needs no type information)."""

    def __init__(self, path):
        with open(path, 'rb') as stream:
            elf = ELFFile(stream)
            segments = load_segments(elf)
            found = {int(s['st_value']) for s in elf.get_section_by_name('.symtab').iter_symbols()
                     if s.name == 'os_composition_refused'} - {0}
        assert len(found) == 1, ('os_composition_refused', path, found)
        self.entry = found.pop()
        self.machine = machine()
        map_segments(self.machine, segments, extra=((SENTINEL, 0x10000),))
        self.rows = {}

    def refused_in_return(self, grant):
        """Run the image's os_composition_refused(grant, A733_LIFETIME_RETURN); nonzero is the refusing row plus one."""
        if grant not in self.rows:
            u = self.machine
            u.reg_write(UC_ARM64_REG_SP, SENTINEL + 0x8000)
            u.reg_write(UC_ARM64_REG_LR, SENTINEL)
            u.reg_write(UC_ARM64_REG_W0, grant)
            u.reg_write(UC_ARM64_REG_W1, A733_LIFETIME_RETURN)
            u.emu_start(self.entry, SENTINEL, count=100000)
            assert u.reg_read(UC_ARM64_REG_PC) == SENTINEL, 'os_composition_refused did not return'
            self.rows[grant] = u.reg_read(UC_ARM64_REG_W0)
        return self.rows[grant]


def refusals(image, routes, held=HELD):
    out = []
    spi = (ROOT/'apps/os/cpu-return-spi.c').read_text()
    for intid, (_, handler) in sorted(routes.items()):
        if handler in held:
            line, text = held[handler]
            if intid != line or text not in spi or 'rom_held(id)' not in spi:
                out.append('INTID %d reaches %s without the return keeping its level (apps/os/cpu-return-spi.c)' % (intid, handler))
        elif handler in GRANTED:
            name, where = GRANTED[handler]
            row = image.refused_in_return(GRANT[name])
            if row:
                out.append('INTID %d reaches %s, whose owner needs the %s grant (%s); the returning lifetime refuses it '
                           '(refused_compositions row %d)' % (intid, handler, name, where, row - 1))
        elif handler not in UNGATED and not handler.startswith(UNGATED_PREFIXES):
            out.append('INTID %d reaches %s, which this check does not name' % (intid, handler))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--image', type=Path, action='append', required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for path in args.image:
        image = Linked(path)
        routes = placement.routes(path)
        found = refusals(image, routes)
        assert not found, '%s: %s' % (path, '; '.join(found))
        # 506a03ff3: the USB0 route in every image, without the return's exception. Its owner's grant is refused here.
        assert routes.get(188, (0, None))[1] == 'os_usb0_irq', '%s: INTID 188 is not routed' % path
        assert refusals(image, routes, held={}), '%s: the USB0 route without the exception was accepted' % path
        rows.append({'image': str(path), 'routes': {str(k): v[1] for k, v in sorted(routes.items())}})
        print('PASS %s: %d routes, each owner runs in the returning lifetime; the USB0 mutation fails'
              % (path.name, len(routes)))
    save(args.output/'returning-irq-owners.json', rows)
    print('PASS returning interrupt owners: %d images' % len(rows))


if __name__ == '__main__':
    main()
