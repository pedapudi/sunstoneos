#!/usr/bin/env python3
"""Run the linked DI tasks with modeled clocks, DI, IOMMU and IRQ."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from harness import Image, hook_addresses, machine
from unicorn.arm64_const import (UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP,
                                 UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                 UC_ARM64_REG_X3, UC_ARM64_REG_X4, UC_ARM64_REG_X5, UC_ARM64_REG_X6,
                                 UC_ARM64_REG_X7,
                                 UC_ARM64_REG_PSTATE)

GATE_RUNS = [['--image', '{build:a733-applications}/sunstone-a733-deinterlace-probe.elf',
              '--retained', '{build:a733-applications}/sunstone-a733-deinterlace.elf', '--output', '{output}']]
CHECK_INPUTS = ['apps/deinterlace/probe.c', 'apps/deinterlace/probe-platform.c',
                'apps/deinterlace/probe-decode.py', 'drivers/deinterlace/a733_deinterlace.c',
                'drivers/iommu/a733_iommu_owner.c', 'cmake/a733-deinterlace.cmake',
                'apps/deinterlace/native.c', 'apps/deinterlace/boot.patch', 'apps/deinterlace/memory.c',
                'apps/deinterlace/usb.c', 'drivers/gpu/gicv3_spi.c']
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


class Retained(Model):
    """Bind a two-frame upload, dispatch INTID 84 and run the real copy/refill path."""

    layouts = {'board_provider', 'a733_native_usb', 'a733_board_session',
               'deinterlace_application', 'a733_pmic_request'}

    def field(self, member):
        return self.image.address('deinterlace') + self.image.layouts['deinterlace_application'][member]

    def bind(self):
        self.deadline_us = self.time // 24 + 19_990_000
        self.contention = 0
        self.completion_waits = 0
        self.settle_started = None
        self.locked, self.retained, self.line_stuck = False, False, False
        self.u.mem_map(0x48000000, 0x200000)
        self.u.mem_map(0x78000000, 0x200000)
        self.registers[GIC] = 0x30
        self.registers[GIC + 4] = 15
        self.u.mem_write(self.field('handle'), struct.pack('<Q', 1))
        layouts = self.image.layouts
        ready = (self.image.address('providers') + layouts['board_provider']['shared'] +
                 layouts['a733_native_usb']['pmic_ready'])
        self.u.mem_write(ready, struct.pack('<I', 1))
        board = bytearray(592)
        for member, value in (('epoch', 1), ('generation', 1), ('deadline_us', self.deadline_us + 10_000)):
            struct.pack_into('<Q', board, layouts['a733_board_session'][member], value)
        raw = (board + struct.pack('<6Q', 0x4153373344494131, 1, 888, 1, 1, 0) + bytes(128) +
               hashlib.sha256(self.frame).digest() + bytes(32) +
               struct.pack('<13I2H', 1, 300000000, 0x10007, 0x10007, 800000, 1,
                           640, 480, 640, 640, 0x3231564e, 1, 1, 0, 1))
        self.u.mem_write(self.field('session'), bytes(raw))
        self.u.mem_write(self.image.address('board'), bytes(board))
        for name, hook in {
            'board_live': lambda: self.ret(1),
            'a733_counter_clock_now': self.counter_us,
            'sunstone_deadline_now_us': lambda: self.ret(self.time // 24),
            'aarch64_device_translate': self.translation,
            'a733_device_memory_ready': lambda: self.ret(1),
            'vTaskEnterCritical': lambda: self.ret(),
            'vTaskExitCritical': lambda: self.ret(),
            'a733_rail_acquire': lambda: self.token(UC_ARM64_REG_X5),
            'a733_rail_poll': lambda: self.ret(),
            'a733_pmic_submit': self.pmic_submit,
            'a733_pmic_result': self.pmic_result,
            'a733_clock_acquire': lambda: self.token(UC_ARM64_REG_X7),
            'a733_clock_token_status': lambda: self.ret(),
            'a733_gpu_resources_acquire': lambda: self.token(UC_ARM64_REG_X4),
            'a733_platform_lock_step': self.lock,
            'a733_platform_lock_leave': self.unlock,
            'a733_platform_lock_retain': self.retain,
            'sunstone_deadline_register': lambda: self.ret(1),
            'sunstone_deadline_wait_until': self.wait,
            'vTaskGenericNotifyGiveFromISR': self.notify,
            'ulTaskGenericNotifyTake': lambda: self.halt('terminal'),
        }.items():
            self.hook(name, hook)
        for operation in ('a733_memory_uncached_prepare', 'a733_memory_reservations_prepare',
                          'deinterlace_upload_allocate'):
            assert self.invoke(operation) == 'return' and self.reg(UC_ARM64_REG_X0) == 1, operation
        self.u.reg_write(UC_ARM64_REG_X0, self.time + 24000)
        self.u.reg_write(UC_ARM64_REG_X1, self.image.address('a733_smp_counter'))
        assert self.invoke('a733_irq_table_route') == 'return' and self.reg(UC_ARM64_REG_X0) == 1
        self.registers[GIC] = 0x33

    def counter_us(self):
        self.u.mem_write(self.reg(UC_ARM64_REG_X1), struct.pack('<Q', self.time // 24))
        self.time += 24
        self.ret(1)

    def translation(self):
        address = self.reg(UC_ARM64_REG_X0)
        if 0x48000000 <= address < 0x78000000:
            attrs, shareable = 0xff, 3
        elif 0x78000000 <= address < 0x79000000:
            attrs, shareable = 0x44, 3
        else:
            attrs, shareable = 0, 2
        self.u.mem_write(self.reg(UC_ARM64_REG_X2), struct.pack('<QII', address, attrs, shareable))
        self.ret(1)

    def token(self, register):
        self.u.mem_write(self.reg(register), struct.pack('<Q', 1))
        self.ret()

    def pmic_submit(self):
        address = self.reg(UC_ARM64_REG_X5) + self.image.layouts['a733_pmic_request']['id']
        self.u.mem_write(address, struct.pack('<Q', 1))
        self.ret()

    def pmic_result(self):
        self.u.mem_write(self.reg(UC_ARM64_REG_X2), struct.pack('<I6B2xIII', 1, 0, 3, 0, 0xff, 30, 0, 1, 1, 800000))
        self.ret(2)

    def lock(self):
        assert not self.locked
        if self.case == 'contended' and self.status == 1 and not self.contention:
            self.contention += 1
            self.time += 24_000
            self.ret(0)
        else:
            self.locked = True
            self.ret(1)

    def unlock(self):
        assert self.locked and not self.retained
        self.locked = False
        self.ret()
        if self.pending and self.case == 'early-irq':
            self.halt('irq')

    def retain(self):
        assert self.locked
        self.retained = True
        self.ret(1)

    def wait(self):
        until = self.reg(UC_ARM64_REG_X0)
        assert until <= self.deadline_us
        if until == self.deadline_us and not self.triggers:
            self.ret(0)
            self.halt('upload')
        elif self.pending:
            assert until == self.deadline_us and not self.locked
            self.completion_waits += 1
            if self.case == 'lost-irq':
                self.time = until * 24
                self.ret(1)
            else:
                self.ret(0)
                self.halt('irq')
        else:
            self.time = max(self.time, until * 24)
            self.ret(1)

    def upload(self):
        context = self.u.context_save()
        header = struct.pack('<4I2Q', 0x55494453, 1, len(self.frame), 0, 1, 1)
        packets = [header] + [self.frame[i:i + 4096] for i in range(0, len(self.frame), 4096)]
        for i, packet in enumerate(packets):
            self.u.mem_write(STACK, packet)
            args = (self.field('supplied'), self.field('session'), self.image.address('upload_now'),
                    0, self.deadline_us, STACK, len(packet))
            for reg, value in zip((UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                   UC_ARM64_REG_X4, UC_ARM64_REG_X5, UC_ARM64_REG_X6), args):
                self.u.reg_write(reg, value)
            assert self.invoke('deinterlace_input_feed') == 'return'
            assert self.reg(UC_ARM64_REG_X0) == (i == len(packets) - 1), i
        self.u.context_restore(context)
        return self.run()

    def start(self, value):
        assert value == 1 and self.locked and not self.pending and not self.status

    def read(self, uc, off, size, base):
        if size == 8:
            assert base == GIC and off == 0x6000 + 8 * 84
            return self.registers.get(base + off, 0)
        if self.line_stuck and base + off == GIC:
            return 0x33 | 1 << 31
        return super().read(uc, off, size, base)

    def write(self, uc, off, size, value, base):
        if size == 8:
            assert base == GIC and off == 0x6000 + 8 * 84 and value == 0
            self.registers[base + off] = value
            return
        super().write(uc, off, size, value, base)

    def dispatch(self):
        self.u.reg_write(UC_ARM64_REG_X0, 84)
        self.u.reg_write(UC_ARM64_REG_X1, 0)
        assert not self.locked
        stopped = self.invoke('a733_irq_table_dispatch')
        if self.case == 'stuck-line':
            self.line_stuck = True
            self.settle_started = self.time
        return stopped

    def check(self):
        assert self.invoke('deinterlace_task') == 'upload'
        reason = self.upload()
        while reason == 'irq':
            reason = self.deliver()
        assert reason == 'terminal' and not self.locked and not self.retained
        ok = self.case in ('normal', 'early-irq', 'contended')
        result, = struct.unpack('<I', self.u.mem_read(self.field('result'), 4))
        assert result == (1 if ok else 2), result
        if ok:
            assert self.notifications == self.acknowledgments == self.triggers == 2
            assert self.completion_waits == (0 if self.case == 'early-irq' else 2)
            assert not self.gic_enabled and self.registers[DI + 0x14] == self.status == 0
            payload, = struct.unpack('<Q', self.u.mem_read(self.field('payload'), 8))
            assert bytes(self.u.mem_read(payload, len(self.frame))) == self.frame
            assert self.contention == (self.case == 'contended')
        else:
            assert self.triggers == 1 and self.completion_waits == 1
            assert self.acknowledgments == (self.case == 'stuck-line')
            assert self.notifications == (self.case != 'lost-irq')
            if self.case == 'stuck-line':
                assert 100000 <= (self.time - self.settle_started) // 24 <= 100100
        assert self.registers[MMU + 0x14] == self.registers[MMU + 0x10014] == 1
        assert self.registers[CCU + 0xa24] == 0x10001
        assert not self.gic_enabled
        print(f'PASS retained DI301 {self.case}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--retained', type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    image = Image(args.image, set())
    reference = tool('producer').field_pattern()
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
    if args.retained:
        retained = Image(args.retained, Retained.layouts)
        frames = tool('producer').field_pattern(repeats=1)
        for case in ('normal', 'early-irq', 'contended', 'lost-irq', 'busy-irq', 'stuck-line'):
            Retained(retained, frames, case).check()


if __name__ == '__main__':
    main()
