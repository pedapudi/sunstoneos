#!/usr/bin/env python3
"""Run the linked DI tasks with modeled clocks, DI, IOMMU and IRQ."""
import argparse
import importlib.util
import json
from pathlib import Path
import struct

from harness import Image, hook_addresses, machine
from unicorn.arm64_const import (UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP,
                                 UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                 UC_ARM64_REG_X3,
                                 UC_ARM64_REG_PSTATE)

GATE_RUNS = [['--image', '{elf:di301}', '--output', '{output}']]
CHECK_INPUTS = ['apps/deinterlace/probe.c', 'apps/deinterlace/probe-platform.c',
                'apps/deinterlace/probe-decode.py', 'drivers/deinterlace/a733_deinterlace.c',
                'drivers/iommu/a733_iommu_owner.c', 'cmake/a733-deinterlace.cmake',
                'apps/deinterlace/pattern.py', 'drivers/gpu/gicv3_spi.c']
ROOT = Path(__file__).resolve().parents[1]
DI, GIC, MMU, CCU = 0x05400000, 0x03400000, 0x03900000, 0x02002000
STOP, STACK = 0x42010000, 0x42020000
SPI = 1 << (84 % 32)
FRAME = 460800


def tool(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / 'apps/deinterlace' / (name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Model:
    def __init__(self, image, frame, case):
        self.image, self.frame, self.case = image, frame, case
        self.u = machine()
        self.u.mem_map(0x41000000, 0x1200000)
        self.u.reg_write(UC_ARM64_REG_PSTATE, 4)
        self.gic_enabled, self.rwp_reads, self.pending = 0, 0, False
        self.status, self.irq_armed, self.triggers = 0, False, 0
        self.waits, self.notifications, self.acknowledgments = 0, 0, 0
        self.time, self.smc_limit = 24_000_000, 0
        self.stop, self.exit_code, self.fault = None, None, None
        self.programmed = set()
        self.registers = {
            CCU: 0xf8675f00, CCU + 0xa0: 0xff126310, CCU + 0x1908: 0x8fff0fff,
            CCU + 0x1988: 0x0fff0000, CCU + 0x5c0: 0x1101037f, CCU + 0x5e0: 0xf1045803,
            CCU + 0xa74: 0x10000, CCU + 0x58c: 0x10007, CCU + 0x5b4: 0x10007,
            CCU + 0xa20: 0x02000002, 0x07090160: 0x983fb0f7,
            0x070101ac: 1, 0x07061000: 8, 0x07061008: 8,
            MMU + 0x20: 0x1234, MMU + 0x10020: 0x1234, MMU + 0x404: 1,
            MMU + 0x10a04: 1, GIC: 0x33,
        }
        if case == 'domain-off':
            self.registers[0x07061008] = 0
        self.initial = dict(self.registers)
        self.writes = []
        for base, size in ((CCU, 0x2000), (GIC, 0x10000), (MMU, 0x20000), (DI, 0x5000),
                           (0x07010000, 0x1000), (0x07061000, 0x1000), (0x07090000, 0x1000)):
            self.u.mmio_map(base, size, self.read, base, self.write, base)
        counters, smcs = set(), set()
        for address, data in image.parts:
            self.u.mem_write(address, data)
            for i, (word,) in enumerate(struct.iter_unpack('<I', data[:len(data) // 4 * 4])):
                if word & ~31 == 0xd53be020:
                    counters.add(address + 4 * i)
                elif word == 0xd4000003:
                    smcs.add(address + 4 * i)
        hook_addresses(self.u, counters, self.read_counter)
        hook_addresses(self.u, smcs, self.smc)
        hook_addresses(self.u, {STOP}, lambda *_: self.halt('return'))
        self.bind()

    def hook(self, name, hook):
        hook_addresses(self.u, {self.image.address(name)}, lambda *_: hook())

    def bind(self):
        self.put('sunstone_probe_deadline', self.time + 20 * 24_000_000)
        self.put('owner', 1)
        self.u.mem_write(self.image.address('sunstone_probe_input'), self.frame)
        self.u.mem_write(0x42004000 + 5 * 8, struct.pack('<Q', 1))  # Probe session lease.
        for name, hook in {
            'a733_i2c_open': self.i2c_open, 'a733_i2c_read8': self.i2c_read,
            'a733_i2c_close': lambda: self.ret(),
            'aarch64_device_translate': self.translation,
            'vPortEnterCritical': lambda: self.ret(), 'vPortExitCritical': self.exit_critical,
            'vTaskGenericNotifyGiveFromISR': self.notify,
            'ulTaskGenericNotifyTake': self.wait,
        }.items():
            self.hook(name, hook)
        assert self.invoke('a733_memory_uncached_prepare') == 'return' and self.reg(UC_ARM64_REG_X0) == 1

    def put(self, name, value):
        self.u.mem_write(self.image.address(name), struct.pack('<Q', value))

    def reg(self, register):
        return self.u.reg_read(register)

    def ret(self, value=0):
        self.u.reg_write(UC_ARM64_REG_X0, value)
        self.u.reg_write(UC_ARM64_REG_PC, self.reg(UC_ARM64_REG_LR))

    def halt(self, reason):
        self.stop = reason
        self.u.emu_stop()

    def invoke(self, symbol):
        self.u.reg_write(UC_ARM64_REG_PC, self.image.address(symbol))
        self.u.reg_write(UC_ARM64_REG_SP, STACK + 0x8000)
        self.u.reg_write(UC_ARM64_REG_LR, STOP)
        return self.run()

    def run(self):
        self.stop = None
        self.u.emu_start(self.reg(UC_ARM64_REG_PC), 0, count=100_000_000)
        assert self.stop is not None, ('instruction budget', hex(self.reg(UC_ARM64_REG_PC)))
        return self.stop

    def read_counter(self, uc, address, _size, _data):
        self.time += 24
        reg = int.from_bytes(uc.mem_read(address, 4), 'little') & 31
        assert reg < 29
        uc.reg_write(UC_ARM64_REG_X0 + reg, self.time)
        uc.reg_write(UC_ARM64_REG_PC, address + 4)

    def smc(self, uc, address, _size, _data):
        op = self.reg(UC_ARM64_REG_X0)
        if op == 0x734:
            self.smc_limit = self.time + 2 * 24_000_000
            uc.reg_write(UC_ARM64_REG_PC, address + 4)
        elif op == 0x735:
            self.fault = (self.reg(UC_ARM64_REG_X1), self.reg(UC_ARM64_REG_X2))
            self.halt('fault')
        else:
            assert op == 0x733, hex(op)
            self.exit_code = self.reg(UC_ARM64_REG_X1)
            assert self.exit_code != 0xffffffff, 'quiesce predicate failed'
            self.halt('complete')

    def read(self, _uc, off, size, base):
        address = base + off
        assert size == 4
        if address == GIC:
            if self.rwp_reads:
                self.rwp_reads -= 1
                return 0x33 | 1 << 31
        if address == GIC + 0x108:
            return self.gic_enabled
        if address == DI + 0x18:
            return self.status
        if address == DI + 0x10:
            return 0
        return self.registers.get(address, 0)

    def write(self, _uc, off, size, value, base):
        address = base + off
        assert size == 4
        self.writes.append((address, value))
        if address == GIC + 0x108:
            self.gic_enabled |= value
        elif address == GIC + 0x188:
            self.gic_enabled &= ~value
            self.rwp_reads = 3
        elif address == DI + 0x18:
            assert value == 1
            if self.status & 1:
                self.acknowledgments += 1
            self.status &= ~value
        elif address == DI + 0x10:
            self.start(value)
            assert self.gic_enabled & SPI and self.registers[DI + 0x14] & 1
            assert self.registers[DI + 0x30] == (479 << 16) | 639
            assert len(self.programmed) == 34
            self.triggers += 1
            self.programmed.clear()
            self.status = 0x100
            self.pending = True
        elif address in (MMU + 0x30, MMU + 0x10030, MMU + 0x418, MMU + 0x10a18):
            if address in (MMU + 0x30, MMU + 0x10030):
                self.registers[address] = value
        else:
            if DI <= address < DI + 0x5000 and address != DI + 0x14:
                self.programmed.add(address)
            if self.case == 'restore-stuck' and self.triggers and address == DI + 0x14 and value == 0:
                return
            self.registers[address] = value

    def start(self, value):
        assert self.triggers == 0 and value == 1 and self.smc_limit > self.time

    def i2c_open(self):
        self.u.mem_write(self.reg(UC_ARM64_REG_X0), struct.pack('<4I', 0x40, 0xf8, 0, 1))
        self.ret()

    def i2c_read(self):
        assert self.reg(UC_ARM64_REG_X1) == 0x36
        map_ = {0xff: 0, 0x0e: 3, 0x0f: 0, 0x10: 0xff, 0x13: 30}
        byte = map_[self.reg(UC_ARM64_REG_X2)]
        self.u.mem_write(self.reg(UC_ARM64_REG_X3), bytes([byte]))
        self.ret()

    def translation(self):
        address = self.reg(UC_ARM64_REG_X0)
        assert 0x41c00000 <= address < 0x41e00000
        self.u.mem_write(self.reg(UC_ARM64_REG_X2), struct.pack('<QII', address, 0x44, 3))
        self.ret(1)

    def exit_critical(self):
        self.ret()
        if self.pending and self.case == 'early-irq':
            self.halt('irq')

    def notify(self):
        assert self.reg(UC_ARM64_REG_X0) == 1
        self.notifications += 1
        self.ret()

    def wait(self):
        self.waits += 1
        assert self.smc_limit > self.time and self.pending, 'lost or duplicate notification'
        self.ret(1)
        self.halt('timeout' if self.case == 'lost-irq' else 'irq')

    def deliver(self):
        context = self.u.context_save()
        self.pending = False
        src_iova, dst_iova = (self.registers[DI + off] for off in (0xb0, 0x110))
        assert self.registers[MMU + 0x14] == self.registers[MMU + 0x10014] == 1
        assert self.registers[MMU + 0x10a04] == 0 and self.registers[MMU + 0x404] == 1
        table = self.registers[MMU + 0x10020] << 14
        source, destination = [], []
        for iova, access, pages in ((src_iova, 4, source), (dst_iova, 12, destination)):
            l2 = struct.unpack('<I', self.u.mem_read(table + 4 * (iova >> 22), 4))[0]
            assert l2 & 1
            for off in range(0, FRAME, 4096):
                word = struct.unpack('<I', self.u.mem_read((l2 & ~4095) + ((iova + off) >> 12 & 1023) * 4, 4))[0]
                assert word & 15 == access | 2
                pages.append(word & ~4095)
        for i, (src, dst) in enumerate(zip(source, destination)):
            length = min(4096, FRAME - 4096 * i)
            data = self.u.mem_read(src, length)
            if self.case == 'pixel-diff' and i == 0:
                data[0] ^= 1
            self.u.mem_write(dst, bytes(data))
        self.status = 0x101 if self.case == 'busy-irq' else 1
        reason = self.dispatch()
        if reason == 'return':
            self.u.context_restore(context)
            return self.run()
        return reason

    def dispatch(self):
        return self.invoke('di_probe_interrupt')

    def payload(self):
        used = struct.unpack('<Q', self.u.mem_read(0x42004000 + 128, 8))[0]
        return bytes(self.u.mem_read(self.image.address('sunstone_probe_payload'), used))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    image = Image(args.image, set())
    reference = tool('pattern').field_pattern()
    decoder = tool('probe-decode')
    for case in ('normal', 'early-irq', 'pixel-diff', 'domain-off', 'busy-irq', 'lost-irq', 'restore-stuck'):
        m = Model(image, reference, case)
        stop = m.invoke('probe_task')
        if stop == 'irq':
            stop = m.deliver()
        if case in ('normal', 'early-irq', 'pixel-diff'):
            assert stop == 'complete' and m.exit_code == (case == 'pixel-diff'), (case, stop, m.fault, m.exit_code)
            assert m.notifications == m.acknowledgments == m.triggers == 1
            assert m.waits == (case != 'early-irq')
            assert m.registers[CCU + 0xa20] == m.initial[CCU + 0xa20]
            assert m.registers[CCU + 0xa24] == 0 and m.gic_enabled == 0
            assert m.registers[MMU + 0x14] == m.registers[MMU + 0x10014] == 0
            assert m.registers[MMU + 0x20] == m.registers[MMU + 0x10020] == 0x1234
            payload = m.payload()
            outcome = decoder.decode(payload)
            assert outcome['passed'] == (case != 'pixel-diff')
            assert outcome['differing_bytes'] == (case == 'pixel-diff')
            if case == 'normal':
                (args.output / 'output.bin').write_bytes(payload)
            (args.output / (case + '.json')).write_text(json.dumps(outcome, indent=2) + '\n')
        elif case == 'domain-off':
            assert stop == 'complete' and m.exit_code == 1 and not m.writes
            assert decoder.decode(m.payload())['refusal'] == 0x842
        elif case == 'lost-irq':
            assert stop == 'timeout' and m.smc_limit and m.waits == 1 and not m.notifications
            assert (m.registers[MMU + 0x14], m.registers[MMU + 0x10014]) == (1, 1)
            assert m.registers[CCU + 0xa24] == 0x10001
        else:
            expected = 0x846 if case == 'busy-irq' else 0x848
            assert stop == 'fault' and m.fault[0] == expected, (case, stop, m.fault)
            assert (m.registers[MMU + 0x14], m.registers[MMU + 0x10014]) == (1, 1)
            assert m.registers[CCU + 0xa24] == 0x10001
        print(f'PASS DI301 {case}')


if __name__ == '__main__':
    main()
