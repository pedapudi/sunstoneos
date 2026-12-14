"""Model of the AArch32 SRAM launcher that starts a prepared OS image.

The launcher runs on CPU0 in AArch32 from SRAM at 0x52000. It checks the
request at 0x52c00 against the contract at 0x42004000. On admission it publishes the contract's deadlines, writes the
AArch64 entry address to RVBAR and requests a warm reset into AArch64; on
refusal it writes a report and returns with every register restored. The
model executes the actual launcher instructions on a Cortex-A15 and supplies
the system registers, the counter and the watchdog, CPU-control and RVBAR
registers. It stops at the reset request or at the return.

checks/board-runner.py runs the OS bench launcher through execute.
"""
import struct

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import (UC_CPU_ARM_CORTEX_A15, UC_ARM_REG_R0, UC_ARM_REG_PC, UC_ARM_REG_CPSR,
                               UC_ARM_REG_SP, UC_ARM_REG_LR)

# Unicorn's register of each AArch32 register number of an instruction encoding: r0-r12 are consecutive, sp and lr not.
REGISTERS = [UC_ARM_REG_R0 + i for i in range(13)] + [UC_ARM_REG_SP, UC_ARM_REG_LR]

CONTRACT, REQUEST, REPORT = 0x42004000, 0x52c00, 0x52d00
MODE, CONFIG, FLAG, ALT, RVBAR = 0x02050014, 0x02050010, 0x070501c0, 0x070501d4, 0x08001004
COUNTER_HZ = 24000000
# MRC reads of SCTLR, MPIDR, CNTFRQ and RMR, by encoding with the destination
# register masked.
SYSTEM = {0xee110f10: 0, 0xee100fb0: 0x81000000, 0xee1e0f10: COUNTER_HZ, 0xee1c0f50: 0}


class Launch:
    """The outcome of one launcher execution."""

    def __init__(self, name, contract_size):
        self.name = name
        self.contract_size = contract_size
        self.reads = []
        self.writes = []
        self.events = []
        self.ticks = []
        self.restart_ticks = []
        self.stop = []


def execute(segments, code, request, contract, contract_magic, contract_size, name, *, watchdog=None, resident=False, registers=None):
    """Run the launcher once and return its Launch.

    The memory hooks refuse any access outside the report, stack, contract
    deadline words and the modeled registers, and RVBAR writes before the
    contract carries contract_magic.
    """
    launch = Launch(name, contract_size)
    cpu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    cpu.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_A15)
    for base, size in [(0x50000, 0x30000), (0x41000000, 0x1200000), (0x02050000, 4096),
                       (0x07050000, 4096), (0x07090000, 4096), (0x08001000, 4096)]:
        cpu.mem_map(base, size)
    for address, data in segments:
        if data:
            cpu.mem_write(address, data)
    for address, data in [(0x52000, code), (REQUEST, request), (CONTRACT, contract)]:
        cpu.mem_write(address, bytes(data))
    cpu.mem_write(0x52ff0, b'A' * 16)
    cpu.reg_write(UC_ARM_REG_CPSR, 0xa80f0053)
    saved = {UC_ARM_REG_R0 + i: 0x12340000 + i * 0x101 for i in range(13)}
    saved.update({UC_ARM_REG_SP: 0x70000, UC_ARM_REG_LR: 0x60000, UC_ARM_REG_CPSR: cpu.reg_read(UC_ARM_REG_CPSR)})
    for register, value in saved.items():
        cpu.reg_write(register, value)
    # Every OS launch reads the ROM redirect words and GP2 (tools/board_images.py launcher).
    mmio = {MODE: 0, CONFIG: 0, FLAG: 0, ALT: 0, 0x070501c4: 0, 0x07090108: 0, RVBAR: 0, RVBAR + 4: 0}
    if watchdog is not None:
        mmio.update({MODE: watchdog[0], CONFIG: watchdog[1], 0x02050018: watchdog[2]})
    if resident:
        mmio.update({0x0205000c: 0})
    if registers:
        assert set(registers) <= mmio.keys()
        mmio.update(registers)

    def read(uc, access, address, size, value, unused):
        if address < 0x02000000 or address >= 0x41000000:
            return
        assert address in mmio and size == 4, (name, hex(address), size)
        launch.reads.append(address)
        launch.events.append(('read', address))
        uc.mem_write(address, struct.pack('<I', mmio[address]))

    def write(uc, access, address, size, value, unused):
        if address < 0x02000000:
            assert REPORT <= address < REPORT + 128 or 0x53000 <= address < 0x54000 or 0x70000 - 60 <= address < 0x70000
        elif address >= 0x41000000:
            assert (CONTRACT <= address < CONTRACT + 8 or CONTRACT + 80 <= address < CONTRACT + 112 or
                    (resident and CONTRACT + 120 <= address < CONTRACT + 144))
        else:
            assert size == 4
            if resident and address == 0x0205000c:
                assert value == 0x14af and not launch.restart_ticks
                assert (mmio[MODE], mmio[CONFIG], mmio[0x02050018]) == (0x41, 1, 2)
                assert not any(mmio[a] for a in (FLAG, ALT, 0x070501c4, 0x07090108))
                assert struct.unpack('<Q', uc.mem_read(CONTRACT, 8))[0] == 0 and launch.ticks
                launch.restart_ticks.append(launch.ticks[-1])
            else:
                assert address in (RVBAR, RVBAR + 4)
                assert struct.unpack('<Q', uc.mem_read(CONTRACT, 8))[0] == contract_magic
            launch.writes.append((address, value))
            launch.events.append(('write', address))
            mmio[address] = value

    def instruction(uc, address, size, unused):
        if address == 0x60000:
            launch.stop.append('return')
            uc.emu_stop()
            return
        word = struct.unpack('<I', uc.mem_read(address, 4))[0]
        if word & 0xffff0fff in SYSTEM:
            uc.reg_write(REGISTERS[(word >> 12) & 15], SYSTEM[word & 0xffff0fff])
            uc.reg_write(UC_ARM_REG_PC, address + 4)
        elif word & 0xfff00fff == 0xec500f0e:
            # MRRC of the physical counter: successive reads advance by 100.
            value = 100000000 + 100 * len(launch.ticks)
            launch.ticks.append(value)
            uc.reg_write(REGISTERS[(word >> 12) & 15], value & 0xffffffff)
            uc.reg_write(REGISTERS[(word >> 16) & 15], value >> 32)
            uc.reg_write(UC_ARM_REG_PC, address + 4)
        elif word == 0xee0c0f50:
            # MCR to RMR: the warm-reset request into AArch64.
            assert uc.reg_read(UC_ARM_REG_R0) == 3 and mmio[RVBAR] == 0x41000000 and mmio[RVBAR + 4] == 0
            launch.stop.append('handoff')
            uc.emu_stop()
        elif word == 0xe320f003:
            raise AssertionError(name + ' unexpectedly parked')

    cpu.hook_add(UC_HOOK_MEM_READ, read)
    cpu.hook_add(UC_HOOK_MEM_WRITE, write)
    cpu.hook_add(UC_HOOK_CODE, instruction)
    cpu.emu_start(0x52000, 0x52c00, count=20000)
    launch.report = struct.unpack('<16Q', cpu.mem_read(REPORT, 128))
    launch.published = bytes(cpu.mem_read(CONTRACT, contract_size))
    launch.canary_intact = bytes(cpu.mem_read(0x52ff0, 16)) == b'A' * 16
    launch.registers = [(register, value, cpu.reg_read(register)) for register, value in saved.items()]
    return launch
