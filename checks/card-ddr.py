#!/usr/bin/env python3
"""Execute the composed FEL-gate + card DRAM restore first stage in Unicorn.

Tests the exact composed binary (boot0-fel-first-stage.fex built by
tools/prepare-card-ddr.py and tools/card-fel-image.py --restore-variant) across:
- gate warm path and FEL request to ROM 0x20;
- boot-once cold path -> boot0 -> THS DDR read -> restore success (both
  temperature-stamped and --experimental-unknown-temperature records);
- temperature admission: in-band, out-of-band fallback, bad SID calibration,
  THS timeout, band cap exceeded, and default build rejecting unknown-temp;
- pre-admission fallbacks (corrupt header/payload CRC, wrong-board SID, bad
  strap, bad helper CRC, paired copy selection);
- post-edit failures on bench boot-once reaching card_stop, writing the RTC
  FAULT crumb 0x0c0600XX, then returning to FEL through the gate's warm path
  with the crumb preserved and decoded by tools/a733-crumbs.py;
- post-edit failures on autonomous cold power-on setting the one-shot retrain
  flag (GP2 = A733_CARD_FEL_RETRAIN, FAULT = 0x0c0601XX), retrying once via the
  gate into full training (FAULT = 0x0c0602XX), and entering FEL on any second
  reset without looping;
- inactive timer equivalence, 4 s (96,000,000-tick) PIO timeout, host
  validate_variant refusals, and the 20+20+4+4 MiB paired card allocation.

No USB or block device is opened; MMIO and boot0 setup/training are modeled.
"""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import *

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'boot/a733/card-ddr-entry.S', 'boot/a733/card-ddr-helper.S',
    'boot/a733/card-ddr-main.c', 'boot/a733/ddr-restore.c',
    'boot/a733/card-fel-gate.S', 'include/a733_card_fel_gate.h',
    'include/a733_card_ddr_decision.h',
    'tools/card_ddr_layout.py', 'tools/prepare-card-ddr.py',
    'tools/card-fel-image.py', 'tools/prepare-microsd-boot.py',
    'tools/training-record.py', 'tools/a733-crumbs.py', 'tools/boot-slots.py',
]
GATE_RUNS = [[
    '--gate-elf', '{build:card-fel-recovery}/card-fel-recovery/gate.elf',
    '--gate-bin', '{build:card-fel-recovery}/card-fel-recovery/gate.bin',
    '--restore-set', '{cache}/evidence/dram-restore-v6-1208/restore-set-v6.json',
    '--boot0', '{cache}/sources/board-boot/boot0_sdcard_orangepizero3w.fex',
    '--output', '{output}',
]]


def load_tool(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


sys.path.insert(0, str(ROOT / 'tools'))
import card_ddr_layout as layout
training = load_tool('card_ddr_training', 'tools/training-record.py')
prepare_ddr = load_tool('card_ddr_prepare', 'tools/prepare-card-ddr.py')
fel_image = load_tool('card_ddr_fel_image', 'tools/card-fel-image.py')
crumbs = load_tool('card_ddr_crumbs', 'tools/a733-crumbs.py')
slots = load_tool('card_ddr_slots', 'tools/boot-slots.py')

# Hardware constants shared with the gate, THS driver and quick check.
RTC_BASE = 0x07090000
RTC_TAG, RTC_LAST, RTC_GP2, RTC_FAULT = 0x07090100, 0x07090104, 0x07090108, 0x07090110
RTC_ESR, RTC_ELR, RTC_FAR = 0x07090114, 0x07090118, 0x0709011c
RTC_MARKER = 0x070901f0
MARKER_KEYED = 0x16aa16aa
DECISION_MAGIC = 0x43445231  # A733_CARD_DDR_MAGIC ("CDR1") in include/a733_card_ddr_decision.h
TIMELINE_ADDR = 0x86080
TIMELINE_MAGIC = 0x42544c31  # A733_BOOT_TIMELINE_MAGIC ("BTL1") in include/a733_card_ddr_decision.h
WDT_RESTART, WDT_CONFIG, WDT_MODE, WDT_OUTPUT = 0x0205000c, 0x02050010, 0x02050014, 0x02050018
THS_GPADC24M, THS_BGR = 0x02002fc0, 0x02002fe4
THS_BASE = 0x02522000
THS_SID = 0x03006244
DRAM_PAGES = sorted({(0x40000000 + (1 << (n + 1) if n else 0)) & ~0xfff for n in range(31)}
                    | {0x40000000 + w * 0x0c000000 for w in range(16)})
CALLEE_REGS = [UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
               UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11]


def ths_code_for_mc(temp_mc):
    """Inverse of a733_thermal_temperature for room/hot codes."""
    if temp_mc <= 65000:
        code = round(2822 - temp_mc / 62.0)
        assert code > 1769
    else:
        code = round(2835 - temp_mc / 59.0)
        assert code <= 1769
    return code


def ths_sid_words(factory_tenth_c=300, factory_code=2338):
    """Pack factory temp (bits 11:0) and channel-1 DDR factory code (bits 35:24)."""
    w0 = (factory_tenth_c & 0xfff) | ((factory_code & 0xff) << 24)
    w1 = (factory_code >> 8) & 0xf
    return w0, w1


def run_composed_gate(composed, rtc_regs=None, wdt_mode=0x41, sctlr=0x00c50838, cntpct=9888000):
    """Execute the exact composed first stage from 0x47000 through word-0 branch and gate."""
    cpu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    cpu.mem_map(0, 0x1000)
    cpu.mem_map(0x40000, 0x50000)
    cpu.mem_write(0x47000, composed)
    regs = {
        RTC_TAG: 0x5c0d0123, RTC_LAST: 0, RTC_GP2: 0, RTC_FAULT: 0,
        RTC_MARKER: MARKER_KEYED, WDT_CONFIG: 1, WDT_MODE: wdt_mode, WDT_OUTPUT: 2,
    }
    if rtc_regs:
        regs.update(rtc_regs)
    state = {'terminal': None, 'sctlr': sctlr, 'restarts': 0, 'writes': [], 'cntpct': cntpct}
    md_arm = Cs(CS_ARCH_ARM, CS_MODE_ARM)

    def read(uc, offset, size, base):
        return regs.get(base + offset, 0)

    def write(uc, offset, size, value, base):
        addr = base + offset
        state['writes'].append((addr, value))
        if addr in (WDT_MODE, WDT_CONFIG, WDT_OUTPUT):
            assert value >> 16 == 0x16aa
            value &= 0xffff
        elif addr == WDT_RESTART:
            assert value == 0x14af and regs[WDT_MODE] & 1
            state['restarts'] += 1
            return
        elif addr == RTC_MARKER:
            if value >> 16 != 0x16aa:
                return
        regs[addr] = value

    for base in (0x02050000, 0x07050000, 0x07090000):
        cpu.mmio_map(base, 0x1000, read, base, write, base)

    def code(uc, address, size, _):
        if address == 0x20:
            state['terminal'] = 'rom'
            uc.emu_stop()
            return
        if address == 0x47b00:
            state['terminal'] = 'cold'
            uc.emu_stop()
            return
        ins = next(md_arm.disasm(bytes(uc.mem_read(address, 4)), address))
        if ins.mnemonic == 'mrc':
            reg = re.search(r'\br\d+\b', ins.op_str)[0]
            uc.reg_write(getattr(sys.modules['unicorn.arm_const'], 'UC_ARM_REG_' + reg.upper()), state['sctlr'])
            uc.reg_write(UC_ARM_REG_PC, address + 4)
        elif ins.mnemonic == 'mrrc':
            regs_m = re.findall(r'\br\d+\b', ins.op_str)
            uc.reg_write(getattr(sys.modules['unicorn.arm_const'], 'UC_ARM_REG_' + regs_m[0].upper()), cntpct & 0xffffffff)
            uc.reg_write(getattr(sys.modules['unicorn.arm_const'], 'UC_ARM_REG_' + regs_m[1].upper()), cntpct >> 32)
            uc.reg_write(UC_ARM_REG_PC, address + 4)
        elif ins.mnemonic == 'mcr':
            if 'c1, c0' in ins.op_str:
                reg = re.search(r'\br\d+\b', ins.op_str)[0]
                state['sctlr'] = uc.reg_read(getattr(sys.modules['unicorn.arm_const'], 'UC_ARM_REG_' + reg.upper()))
            uc.reg_write(UC_ARM_REG_PC, address + 4)
        elif ins.mnemonic == 'wfi':
            state['terminal'] = 'park'
            uc.emu_stop()

    cpu.reg_write(UC_ARM_REG_CPSR, 0x60000153)
    cpu.reg_write(UC_ARM_REG_SP, 0xf3400)
    cpu.hook_add(UC_HOOK_CODE, code)
    cpu.emu_start(0x47000, 0, count=20000)
    assert state['terminal'] is not None
    state['timeline_bytes'] = bytes(cpu.mem_read(TIMELINE_ADDR, 32))
    state['timeline'] = struct.unpack('<2I3Q', state['timeline_bytes'])
    return state['terminal'], regs, state


def run_card_boot(composed, original, manifest, helper, record_a, record_b, parsed,
                  rtc_regs, case='nominal', ths_temp_mc=30000, ths_mode='ok',
                  helper_a_corrupt=False, helper_b_corrupt=False, tick_step=100,
                  gpadc_init=0, cntfrq=0, sctlr=0x00c50838, selector=0, sd0_overrides=None,
                  gate_timeline=None, start_ticks=17000000):
    """Execute card_boot (at 0x5e216) inside the exact composed first stage with modeled boot0 + THS + PHY.

    Defaults match real A733 card-boot hardware state before init_DRAM:
    - cntfrq=0: neither BROM (physical-rom.bin) nor boot0 (829ea8e3) writes CNTFRQ;
    - sctlr=0x00c50838: boot0 0x47b1c..0x47b30 clears M, A, C, I and V and sets Z;
    - selector=0 and SD0 globals as populated by 0x49ab4 -> 0x5dab0 -> 0x5d528 -> 0x5ce50 -> 0x5c6b4.
    """
    phy = [(run['base'] + 2 * i, v) for run in parsed['runs'][1:] for i, v in enumerate(run['values'])]
    masks = {v['address']: v['mask'] for v in parsed['masks']}
    cpu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    for address, size in ([(0x40000, 0xc0000), (0x03006000, 0x1000), (0x04020000, 0x1000),
                           (0x0a900000, 0x200000)] + [(page, 0x1000) for page in DRAM_PAGES]):
        cpu.mem_map(address, size)
    # Load the exact composed image (first 0x3c000 bytes are boot0; 0x3c000..0x3c400 is the gate,
    # which boot0's BSS overwrites after gate->0x47b00, just as on hardware).
    cpu.mem_write(0x47000, composed)
    if gate_timeline is not None:
        cpu.mem_write(TIMELINE_ADDR, gate_timeline)
    cpu.mem_write(0x831f8, original[0x574:0x5f4])
    cpu.mem_write(0x03006200, struct.pack('<4I', *parsed['chip_id']))
    # Non-trivial SID thermal calibration words at 0x03006244..0x0300624b so corr != 2048.
    # Writing corr into channel 0's half of 0xa0 instead of channel 1's half leaves 0xa0[27:16]
    # at 0x800 (2048), shifting the modeled 0xc4 reading by 17*62 = 1054 mC and clobbering 0xa0[15:0].
    cal_offset = 17
    fcode = ths_code_for_mc(30000) + cal_offset
    ftemp_mc = ((fcode - 2822) * -62) if fcode > 1769 else ((fcode - 2835) * -59)
    expected_corr = 2048 - int((300 * 100 - ftemp_mc) / -62)
    assert expected_corr != 2048 and 0 <= expected_corr <= 4095
    if ths_mode == 'bad-cal':
        w0, w1 = 0xffffffff, 0xffffffff
    else:
        w0, w1 = ths_sid_words(300, fcode)
    cpu.mem_write(THS_SID, struct.pack('<2I', w0, w1))

    def w32(addr, val):
        cpu.mem_write(addr, struct.pack('<I', val))

    def r32(addr):
        return struct.unpack('<I', cpu.mem_read(addr, 4))[0]

    def ret(val=0):
        cpu.reg_write(UC_ARM_REG_R0, val)
        cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))

    sd0_state = {
        0x83c14: 1,                  # 0x5daee: sunxi_mmc_init_for_boot0 initialized flag
        0x83648: 0x838f8,            # 0x5ce52: mmc_devices[0]
        0x838f8 + 0x20: 0x83858,     # 0x5d58a: mmc->priv (SD0 host)
        0x838f8 + 0xa8: 0x5b32d,     # 0x5d584: mmc->send_cmd
        0x838f8 + 0x90: 512,         # 0x5c7dc / 0x5c83a: read_bl_len
        0x838f8 + 0xe8: 0xffff,      # 0x5ce60: b_max
        0x838f8 + 0xec: 200000,      # 0x5cace: capacity in 512-byte sectors
        0x83858: 0x04020000,         # 0x5d5f8: SMHC0 reg base
        0x83858 + 0x14: 0x04020200,  # 0x5d5fe: SMHC0 FIFO addr
    }
    if sd0_overrides:
        sd0_state.update(sd0_overrides)
    for addr, val in sd0_state.items():
        w32(addr, val)
    cpu.mem_write(0x60670, b'\x05')
    cpu.mem_write(0x0aaa0000, b'\x01\x00')

    # MMIO state for RTC, CCU (GPADC24M/THS BGR), and THS peripheral.
    # GPADC24M defaults to 0 (clock off on cold reset) so the enable-and-restore path runs;
    # 0xa0 carries channel 0 sentinel 0x07a5 in bits 15:0 and default 2048 (0x800) in channel 1.
    ch0_sentinel = 0x07a5
    raw_adc_code = ths_code_for_mc(ths_temp_mc) - (expected_corr - 2048)
    rtc = dict(rtc_regs)
    ccu = {THS_GPADC24M: gpadc_init, THS_BGR: 0x10001 if ths_mode == 'bgr-open' else 0}
    ths = {0x04: 0, 0x20: 0, 0xa0: (2048 << 16) | ch0_sentinel, 0x00: 0, 0x08: 0, 0x30: 0}
    ths_state = {'polls': 0, 'opened': False, 'gpadc_enabled': False, 'gpadc_writes': []}

    def rtc_read(uc, offset, size, base):
        return rtc.get(base + offset, 0)

    def rtc_write(uc, offset, size, value, base):
        rtc[base + offset] = value

    def ccu_read(uc, offset, size, base):
        return ccu.get(base + offset, 0)

    def ccu_write(uc, offset, size, value, base):
        ccu[base + offset] = value
        if base + offset == THS_GPADC24M:
            ths_state['gpadc_writes'].append(value)
            if value & 0x80000000:
                ths_state['gpadc_enabled'] = True
        if base + offset == THS_BGR and value == 0x10001:
            ths_state['opened'] = True

    def ths_read(uc, offset, size, base):
        assert (ccu[THS_BGR] & 0x10001) == 0x10001, 'THS accessed while gated/in reset'
        if offset in (0x20, 0xc4) and (ths[0x04] & 2):
            assert (ccu[THS_GPADC24M] & 0x80000000) == 0x80000000, 'THS converting with GPADC24M off'
        if offset == 0x20:
            ths_state['polls'] += 1
            if ths_mode == 'ok' and (ths[0x04] & 2) and ths_state['polls'] >= 2:
                ths[0x20] |= 2
        if offset == 0xc4:
            corr_ch1 = (ths[0xa0] >> 16) & 0xfff
            return (raw_adc_code + (corr_ch1 - 2048)) & 0xfff
        return ths.get(offset, 0)

    def ths_write(uc, offset, size, value, base):
        assert (ccu[THS_BGR] & 0x10001) == 0x10001, 'THS written while gated/in reset'
        if offset == 0x04 and (value & 2):
            assert (ccu[THS_GPADC24M] & 0x80000000) == 0x80000000, 'THS enabled with GPADC24M off'
        if offset == 0x20:
            ths[0x20] &= ~value
        else:
            ths[offset] = value

    cpu.mmio_map(RTC_BASE, 0x1000, rtc_read, RTC_BASE, rtc_write, RTC_BASE)
    cpu.mmio_map(0x02002000, 0x1000, ccu_read, 0x02002000, ccu_write, 0x02002000)
    cpu.mmio_map(THS_BASE, 0x1000, ths_read, THS_BASE, ths_write, THS_BASE)

    # Card sector map for units A and B.
    sectors = {}
    for name, data, bad_h in [('A', record_a, helper_a_corrupt), ('B', record_b, helper_b_corrupt)]:
        base = manifest['units'][name]['first']
        sectors[base] = (data[:128] + bytes(384)) if data else bytes(512)
        if data and len(data) > 128:
            for i in range((len(data) - 128 + 511) // 512):
                sectors[base + 1 + i] = data[128 + i * 512:128 + (i + 1) * 512].ljust(512, b'\0')
        h = bytearray(helper)
        if bad_h:
            h[0] ^= 1
        for i in range((len(h) + 511) // 512):
            sectors[base + 64 + i] = bytes(h[i * 512:(i + 1) * 512]).ljust(512, b'\0')

    # Discover mrrc/mrc sites in bootstrap (Thumb) and helper (ARM).
    md_thumb = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    md_arm = Cs(CS_ARCH_ARM, CS_MODE_ARM)
    thumb_sites = {}
    for section in manifest['bootstrap_sections']:
        address = 0x476f8 + (section['slot'] - 8) * 128
        for ins in md_thumb.disasm(composed[address - 0x47000:address - 0x47000 + section['bytes']], address):
            if ins.mnemonic in ('mrrc', 'mrc'):
                thumb_sites[ins.address] = (ins.mnemonic, ins.op_str)
    arm_sites = {}
    for ins in md_arm.disasm(helper, 0x92000):
        if ins.mnemonic in ('mrrc', 'mrc'):
            arm_sites[ins.address] = (ins.mnemonic, ins.op_str)

    state = {
        'ticks': start_ticks, 'instructions': 0, 'reads': 0, 'init': 0, 'timing': 0,
        'continuation': 0, 'writes': 0, 'dram': 0, 'stop': 0, 'fault': False,
        'ucclk': [], 'wfe': False, 'returned': False,
    }
    stop_addr = manifest['symbols']['card_stop']

    def code(uc, address, size, _):
        state['instructions'] += 1
        if address in thumb_sites:
            mnemonic, operands = thumb_sites[address]
            if mnemonic == 'mrc':
                uc.reg_write(UC_ARM_REG_R0, cntfrq if 'c14' in operands else sctlr)
            else:
                state['ticks'] += tick_step
                lo, hi = state['ticks'] & 0xffffffff, state['ticks'] >> 32
                pair = (UC_ARM_REG_R0, UC_ARM_REG_R1) if 'r0, r1' in operands else (UC_ARM_REG_R2, UC_ARM_REG_R3)
                uc.reg_write(pair[0], lo)
                uc.reg_write(pair[1], hi)
            uc.reg_write(UC_ARM_REG_PC, (address + 4) | 1)
            return
        if address in arm_sites:
            mnemonic, operands = arm_sites[address]
            if mnemonic == 'mrc':
                reg = re.search(r'\br\d+\b', operands)[0]
                uc.reg_write(getattr(sys.modules['unicorn.arm_const'], 'UC_ARM_REG_' + reg.upper()),
                             cntfrq if 'c14' in operands else sctlr)
            else:
                step = 600000 if ths_mode == 'timeout' else tick_step
                state['ticks'] += step
                lo, hi = state['ticks'] & 0xffffffff, state['ticks'] >> 32
                regs_m = re.findall(r'\br\d+\b', operands)
                uc.reg_write(getattr(sys.modules['unicorn.arm_const'], 'UC_ARM_REG_' + regs_m[0].upper()), lo)
                uc.reg_write(getattr(sys.modules['unicorn.arm_const'], 'UC_ARM_REG_' + regs_m[1].upper()), hi)
            uc.reg_write(UC_ARM_REG_PC, address + 4)
            return
        if address == 0x5e21a:
            state['returned'] = True
            state['dram_size'] = uc.reg_read(UC_ARM_REG_R0)  # boot0 uses r0 here as the DRAM size
            uc.reg_write(UC_ARM_REG_PC, 0xf0000)
            return
        if address == 0x5da64:
            ret(selector)
            return
        if address == 0x5db08:
            state['reads'] += 1
            assert uc.reg_read(UC_ARM_REG_R1) == 1 and bytes(uc.mem_read(0x60670, 1)) == b'\0'
            assert r32(manifest['symbols']['read_active']) == 1
            if case == 'read-error':
                ret(1)
                return
            if case == 'timeout':
                state['ticks'] += manifest['io_budget_ticks']
            sector = uc.reg_read(UC_ARM_REG_R0)
            dest = uc.reg_read(UC_ARM_REG_R2)
            assert 0x92000 <= dest < 0xae000
            uc.mem_write(dest, sectors[sector])
            ret(0)
            return
        if address == stop_addr:
            state['stop'] = uc.reg_read(UC_ARM_REG_R0)
        # Detect wfe inside slot 14 (card_stop terminal loop).
        if stop_addr <= address < stop_addr + 124 and bytes(uc.mem_read(address, 2)) == b'\x20\xbf':
            state['wfe'] = True
            uc.emu_stop()
            return
        if address == 0x49bdc:
            state['init'] += 1
            assert state['init'] == 1
            assert uc.reg_read(UC_ARM_REG_R0) == 0 and uc.reg_read(UC_ARM_REG_R1) == 0x831f8
            assert 0x8b000 <= uc.reg_read(UC_ARM_REG_SP) <= 0x8c000
            state['return'] = uc.reg_read(UC_ARM_REG_LR)
            state['sp'] = uc.reg_read(UC_ARM_REG_SP)
            state['saved'] = [uc.reg_read(x) for x in CALLEE_REGS]
            state['restore'] = bool(r32(0x86038))
            state['calls_left'] = 1 if state['restore'] else 4
            if not state['restore']:
                assert bytes(uc.mem_read(0x831f8, 128)) == original[0x574:0x5f4]
            uc.reg_write(UC_ARM_REG_SP, state['sp'] - 0x100)
            for i, reg in enumerate(CALLEE_REGS):
                uc.reg_write(reg, 0xaabb0000 + i)
            uc.reg_write(UC_ARM_REG_PC, 0x56143)
            return
        if address == 0x4bca8:
            state['timing'] += 1
            assert not state['fault']
            ret(0)
            return
        if address == 0x56146:
            state['continuation'] += 1
            assert not state['fault']
            state['calls_left'] -= 1
            if state['calls_left']:
                uc.reg_write(UC_ARM_REG_R0, 0)
                uc.reg_write(UC_ARM_REG_R1, 0x831f8)
                uc.reg_write(UC_ARM_REG_PC, 0x56143)
                return
            if case == 'final-readback':
                addr, val = phy[0]
                uc.mem_write(addr, struct.pack('<H', val ^ masks[addr]))
            uc.mem_write(0x0aa80100, b'\0\0')
            for reg, val in zip(CALLEE_REGS, state['saved']):
                uc.reg_write(reg, val)
            uc.reg_write(UC_ARM_REG_SP, state['sp'])
            uc.reg_write(UC_ARM_REG_LR, state['return'])
            ret(4096 if case == 'size' else 12288)

    def memory(uc, access, address, size, value, _):
        if access == 17 and address in masks:
            state['writes'] += 1
        if access == 17 and address == 0x0aa80100:
            state['ucclk'].append(value & 0xffff)
        if access == 16 and case == 'readback' and state['writes'] and address == phy[0][0] and not state['fault']:
            uc.mem_write(address, struct.pack('<H', phy[0][1] ^ masks[address]))
            state['fault'] = True
        if address >= 0x40000000:
            assert not state['fault']
            state['dram'] += size
            if access == 16 and case == 'memory':
                uc.mem_write(address, b'\xff' * size)
                state['fault'] = True

    cpu.reg_write(UC_ARM_REG_CPSR, 0x1d3)
    cpu.reg_write(UC_ARM_REG_SP, 0x8c000)
    cpu.reg_write(UC_ARM_REG_LR, 0xf0001)
    cpu.reg_write(UC_ARM_REG_R0, 0)
    cpu.reg_write(UC_ARM_REG_R1, 0x831f8)
    for i, reg in enumerate(CALLEE_REGS):
        cpu.reg_write(reg, 0x12340000 + i)
    cpu.hook_add(UC_HOOK_CODE, code)
    cpu.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, memory)
    cpu.emu_start(0x5e217, 0xf0000, count=5000000)
    assert state['instructions'] < 5000000, (case, state)
    # THS invariants:
    # - GPADC24M must always be restored to its exact entry value (and opened when started off).
    # - Unless BGR started open (refused without touch), THS must be left gated and in reset.
    # - When THS opened, channel 0 calibration in 0xa0[15:0] must stay untouched and channel 1
    #   calibration in 0xa0[27:16] must hold expected_corr.
    assert ccu[THS_GPADC24M] == gpadc_init, (case, hex(ccu[THS_GPADC24M]), hex(gpadc_init))
    if ths_mode != 'bgr-open':
        assert ccu[THS_BGR] == 0 and (ths[0x04] & 31) == 0, (case, ccu[THS_BGR], ths[0x04])
    if ths_state['opened']:
        assert (ths[0xa0] & 0xffff) == ch0_sentinel, (case, hex(ths[0xa0]))
        assert ((ths[0xa0] >> 16) & 0xfff) == expected_corr, (case, hex(ths[0xa0]), hex(expected_corr))
        if not (gpadc_init & 0x80000000):
            assert ths_state['gpadc_enabled'] and len(ths_state['gpadc_writes']) == 2, (case, ths_state)
        else:
            assert not ths_state['gpadc_writes'], (case, ths_state)
    mail = [r32(0x86000 + 4 * i) for i in range(32)]
    state['timeline'] = struct.unpack('<2I3Q', bytes(cpu.mem_read(TIMELINE_ADDR, 32)))
    if state['returned']:
        assert cpu.reg_read(UC_ARM_REG_SP) == 0x8c000
        for i, reg in enumerate(CALLEE_REGS):
            assert cpu.reg_read(reg) == 0x12340000 + i
        assert state['dram_size'] == (4096 if case == 'size' else 12288), (case, state['dram_size'])
        assert bytes(cpu.mem_read(0x60670, 1)) == b'\x05'
        assert r32(manifest['symbols']['read_active']) == 0
    return state, rtc, mail


def run_card_stop_direct(composed, manifest, rtc_regs, stop_code):
    """Execute card_stop(stop_code) directly in the composed first stage to verify FAULT preservation."""
    cpu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    cpu.mem_map(0x40000, 0xc0000)
    cpu.mem_write(0x47000, composed)
    rtc = dict(rtc_regs)
    stopped = {'wfe': False}
    stop_addr = manifest['symbols']['card_stop']

    def rtc_read(uc, offset, size, base):
        return rtc.get(base + offset, 0)

    def rtc_write(uc, offset, size, value, base):
        rtc[base + offset] = value

    cpu.mmio_map(RTC_BASE, 0x1000, rtc_read, RTC_BASE, rtc_write, RTC_BASE)

    def code(uc, address, size, _):
        if stop_addr <= address < stop_addr + 124 and bytes(uc.mem_read(address, 2)) == b'\x20\xbf':
            stopped['wfe'] = True
            uc.emu_stop()

    cpu.reg_write(UC_ARM_REG_CPSR, 0x1d3)
    cpu.reg_write(UC_ARM_REG_SP, 0x9f000)
    cpu.reg_write(UC_ARM_REG_R0, stop_code)
    cpu.hook_add(UC_HOOK_CODE, code)
    cpu.emu_start(stop_addr | 1, 0, count=2000)
    assert stopped['wfe']
    return rtc, struct.unpack('<I', cpu.mem_read(0x8601c, 4))[0]


def check_pio_timer(composed, original, manifest):
    """Inactive timer equivalence and active 4 s (96,000,000-tick) timeout."""
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    sites = set()
    for section in manifest['bootstrap_sections']:
        address = 0x476f8 + (section['slot'] - 8) * 128
        for ins in md.disasm(composed[address - 0x47000:address - 0x47000 + section['bytes']], address):
            if ins.mnemonic == 'mrrc':
                sites.add(ins.address)
    for ticks in (0, 0xffffffff, 0x100000100, 0x123456789abcdef):
        states = []
        for data, patched in ((original, False), (composed[:0x3c000], True)):
            cpu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
            cpu.mem_map(0x40000, 0xc0000)
            cpu.mem_write(0x47000, data)
            cpu.reg_write(UC_ARM_REG_CPSR, 0x1d3)
            cpu.reg_write(UC_ARM_REG_SP, 0x9e000)
            cpu.reg_write(UC_ARM_REG_LR, 0xf0001)
            for idx, reg in enumerate((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4)):
                cpu.reg_write(reg, 0x12340000 + idx)

            def hook(uc, address, size, _, patched=patched, ticks=ticks):
                if address in (sites if patched else {0x48d6c}):
                    uc.reg_write(UC_ARM_REG_R2, ticks & 0xffffffff)
                    uc.reg_write(UC_ARM_REG_R3, ticks >> 32)
                    uc.reg_write(UC_ARM_REG_PC, (address + 4) | 1)

            cpu.hook_add(UC_HOOK_CODE, hook)
            cpu.emu_start(0x48d6d, 0xf0000, count=100)
            states.append([cpu.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
                                                     UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_CPSR, UC_ARM_REG_SP)])
        assert states[0] == states[1], (ticks, states)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('gate-elf', 'gate-bin', 'restore-set', 'boot0', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)

    # 1. Build model card with the 20 + 20 + 4 + 4 MiB allocation inside [40960, 139264).
    card_img = args.output / 'card.img'
    with card_img.open('xb') as f:
        f.truncate(200000 * 512)
        mbr = bytearray(512)
        struct.pack_into('<4xB3xII', mbr, 446, 0x0c, 139264, 60000)
        mbr[510:512] = b'\x55\xaa'
        f.write(mbr)
    allocation = args.output / 'allocation.json'
    slots.main(['allocate', '--backup', str(card_img),
                '--slot-a', layout.CARD_ALLOCATION_DEFAULT['slot_a'],
                '--slot-b', layout.CARD_ALLOCATION_DEFAULT['slot_b'],
                '--allocation-unit-sectors', '8192',
                '--training-record-a', layout.CARD_ALLOCATION_DEFAULT['training_record_a'],
                '--training-record-b', layout.CARD_ALLOCATION_DEFAULT['training_record_b'],
                '--output', str(allocation)])

    # Load preserved records for ports 3-3 and 3-1.
    kept = json.loads((args.restore_set.parent / 'records.json').read_text())['records']
    rec_33 = (args.restore_set.parent / next(r for r in kept if r['port'] == '3-3')['file']).read_bytes()
    rec_31 = (args.restore_set.parent / next(r for r in kept if r['port'] == '3-1')['file']).read_bytes()
    parsed_33 = training.parse(rec_33)
    assert training.parse(rec_31)['chip_id'] != parsed_33['chip_id']
    # Build temperature-stamped records (30 C +/- 15 C, generations 1 and 2).
    spec_t1 = copy.deepcopy(parsed_33)
    spec_t1['temperature_mc'] = 30000
    spec_t1['temperature_limit_mc'] = layout.DEFAULT_TEMP_BAND_MC
    spec_t1['generation'] = 1
    rec_t1 = training.build(spec_t1)
    spec_t2 = copy.deepcopy(spec_t1)
    spec_t2['generation'] = 2
    rec_t2 = training.build(spec_t2)
    analysis = training.restore_set(args.restore_set)
    training.admit_restore(rec_t1, analysis)

    original = args.boot0.read_bytes()

    # 2. Build both default (temperature-enforced) and experimental variants, and compose each with the FEL gate.
    builds = {}
    for label, extra in (('default', []), ('exp', ['--experimental-unknown-temperature'])):
        vdir = args.output / ('variant-' + label)
        subprocess.run([sys.executable, '-B', str(ROOT / 'tools/prepare-card-ddr.py'),
                        '--boot0', str(args.boot0), '--restore-set', str(args.restore_set),
                        '--allocation', str(allocation), '--backup', str(card_img),
                        '--output', str(vdir), *extra], check=True)
        cdir = args.output / ('composed-' + label)
        subprocess.run([sys.executable, '-B', str(ROOT / 'tools/card-fel-image.py'),
                        '--gate-elf', str(args.gate_elf), '--gate-bin', str(args.gate_bin),
                        '--boot0', str(args.boot0), '--restore-variant', str(vdir / 'manifest.json'),
                        '--output', str(cdir)], check=True)
        builds[label] = {
            'manifest': json.loads((vdir / 'manifest.json').read_text()),
            'helper': (vdir / 'card-ddr-helper.bin').read_bytes(),
            'composed': (cdir / 'boot0-fel-first-stage.fex').read_bytes(),
            'first_stage': json.loads((cdir / 'first-stage.json').read_text()),
            'vdir': vdir,
        }
        assert len(builds[label]['composed']) == 0x3c400
        assert struct.unpack_from('<I', builds[label]['composed'], 12)[0] == fel_image.checksum(builds[label]['composed'])
        assert builds[label]['manifest']['io_budget_ticks'] == layout.DEFAULT_IO_BUDGET_TICKS
        assert builds[label]['manifest']['temp_band_mc'] == layout.DEFAULT_TEMP_BAND_MC
        assert builds[label]['manifest']['temp_band_basis'] == 'not yet measured'
        assert builds[label]['first_stage']['restore_variant']['temp_band_mc'] == layout.DEFAULT_TEMP_BAND_MC

    cases = []

    # 3. Gate paths on the EXACT composed binary from 0x47000.
    comp_def = builds['default']['composed']
    man_def = builds['default']['manifest']
    hlp_def = builds['default']['helper']
    comp_exp = builds['exp']['composed']
    man_exp = builds['exp']['manifest']
    hlp_exp = builds['exp']['helper']

    term, regs, gst = run_composed_gate(comp_def, {RTC_MARKER: MARKER_KEYED, RTC_GP2: 0}, wdt_mode=1)
    assert term == 'rom' and regs[WDT_MODE] == 0 and regs[RTC_GP2] == 0x0c024001
    assert gst['timeline'] == (0, 0, 0, 0, 0)
    cases.append('composed-warm-to-fel')

    term, regs, gst = run_composed_gate(comp_def, {RTC_MARKER: 0, RTC_GP2: 0x5aa5a55a}, wdt_mode=0x41)
    assert term == 'rom' and regs[WDT_MODE] == 0 and regs[RTC_GP2] == 0x0c024841
    assert gst['timeline'] == (0, 0, 0, 0, 0)
    cases.append('composed-request-to-fel')

    # 4. Boot-once -> composed gate -> card_boot -> temperature-stamped restore success (35 C vs 30 C +/- 15 C),
    # running with real card-boot defaults (CNTFRQ=0, SCTLR=0x00c50838).
    term, regs, gst = run_composed_gate(comp_def, {RTC_MARKER: MARKER_KEYED, RTC_GP2: crumbs.BOOT_ONCE}, wdt_mode=0)
    assert term == 'cold' and regs[RTC_GP2] == 0x0c029000 and regs[WDT_MODE] == 0xb1
    assert gst['timeline'] == (TIMELINE_MAGIC, 0, gst['cntpct'], 0, 0)
    st, rtc, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                  rtc_regs=regs, ths_temp_mc=35000, gate_timeline=gst['timeline_bytes'])
    assert st['returned'] and st['stop'] == 0 and st['timing'] == 1 and st['writes'] == 879
    assert st['ucclk'] == [3, 0] and mail[19] == 2 and mail[20] == 1 and abs(mail[21] - 35000) <= 62
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x01000002, [hex(x) for x in mail[:2]]
    tl_magic, tl_unused, tl_gate, tl_enter, tl_ready = st['timeline']
    assert tl_magic == TIMELINE_MAGIC and tl_unused == 0 and tl_gate == gst['cntpct'] and tl_gate < tl_enter < tl_ready, st['timeline']
    cases.append('composed-boot-once-temp-stamped-restore-newest-B-cntfrq-0')

    # 4.1 Card boot without gate timeline magic (stock gate) initializes timeline with the gate word zero (absent).
    st_nogate, _, _ = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                    rtc_regs=regs, ths_temp_mc=35000, gate_timeline=None)
    tl_magic, tl_unused, tl_gate, tl_enter, tl_ready = st_nogate['timeline']
    assert tl_magic == TIMELINE_MAGIC and tl_unused == 0 and tl_gate == 0 and 0 < tl_enter < tl_ready, st_nogate['timeline']
    cases.append('composed-timeline-without-gate-leaves-gate-absent')

    # 4a. CNTFRQ=24 MHz also admits; foreign CNTFRQ and enabled SCTLR M/C/I bits decline with exact decision words.
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                rtc_regs=regs, ths_temp_mc=35000, cntfrq=24000000)
    assert st['returned'] and st['timing'] == 1 and mail[0] == DECISION_MAGIC and mail[1] == 0x01000002
    cases.append('composed-cntfrq-24mhz-admits')

    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                rtc_regs=regs, ths_temp_mc=35000, cntfrq=25000000, gate_timeline=gst['timeline_bytes'])
    assert st['returned'] and st['timing'] == 4 and st['reads'] == 0 and st['writes'] == 0
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x02040002, [hex(x) for x in mail[:2]]
    tl_magic, tl_unused, tl_gate, tl_enter, tl_ready = st['timeline']
    assert tl_magic == TIMELINE_MAGIC and tl_unused == 0 and tl_gate < tl_enter < tl_ready, st['timeline']
    cases.append('composed-foreign-cntfrq-declines')

    for bit_name, bit_val in (('M', 0x1), ('C', 0x4), ('I', 0x1000)):
        st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                    rtc_regs=regs, ths_temp_mc=35000, sctlr=0x00c50838 | bit_val)
        assert st['returned'] and st['timing'] == 4 and st['reads'] == 0 and st['writes'] == 0
        assert mail[0] == DECISION_MAGIC and mail[1] == 0x02040001, (bit_name, [hex(x) for x in mail[:2]])
    cases.append('composed-sctlr-mci-declines')

    # 4a2. Non-SD0 selector, every boot0 SD0 metadata mismatch (details 1..8), and undersized card capacity.
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                rtc_regs=regs, ths_temp_mc=35000, selector=2)
    assert st['returned'] and st['timing'] == 4 and st['reads'] == 0
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x02020002, [hex(x) for x in mail[:2]]
    cases.append('composed-non-sd0-selector-declines')

    for detail, ov in (
        (1, {0x83c14: 0}),
        (2, {0x83648: 0x83800}),
        (3, {0x838f8 + 0x20: 0}),
        (4, {0x83858: 0x04021000}),
        (5, {0x83858 + 0x14: 0x04020000}),
        (6, {0x838f8 + 0xa8: 0x5b32c}),
        (7, {0x838f8 + 0x90: 1024}),
        (8, {0x838f8 + 0xe8: 0}),
    ):
        st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                    rtc_regs=regs, ths_temp_mc=35000, sd0_overrides=ov)
        assert st['returned'] and st['timing'] == 4 and st['reads'] == 0
        assert mail[0] == DECISION_MAGIC and mail[1] == (0x02030000 | detail), (detail, [hex(x) for x in mail[:2]])
    cases.append('composed-sd0-metadata-mismatches-decline-with-detail')

    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                rtc_regs=regs, ths_temp_mc=35000, sd0_overrides={0x838f8 + 0xec: 131072 + 127})
    assert st['returned'] and st['timing'] == 4 and st['reads'] == 0
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x02040004, [hex(x) for x in mail[:2]]
    cases.append('composed-undersized-card-capacity-declines')

    # 4b. GPADC24M already on (e.g. non-default divider bits) is left untouched.
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                rtc_regs=regs, ths_temp_mc=35000, gpadc_init=0x80000003)
    assert st['returned'] and st['stop'] == 0 and st['timing'] == 1 and mail[20] == 1
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x01000002
    cases.append('composed-ths-gpadc-already-on-preserved')

    # 5. Default build rejects unknown-temperature record -> full 4-P-state training.
    st, rtc, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_33, rec_33, parsed_33,
                                  rtc_regs=regs, ths_temp_mc=30000)
    assert st['returned'] and st['stop'] == 0 and st['timing'] == 4 and st['writes'] == 0
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x02061010, [hex(x) for x in mail[:2]]
    cases.append('composed-default-rejects-unknown-temperature')

    # 6. Experimental build admits unknown-temperature record (copy A only, copy B blank).
    st, rtc, mail = run_card_boot(comp_exp, original, man_exp, hlp_exp, rec_33, bytes(len(rec_33)), parsed_33,
                                  rtc_regs=regs, ths_temp_mc=30000)
    assert st['returned'] and st['stop'] == 0 and st['timing'] == 1 and st['writes'] == 879 and mail[19] == 1
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x01000001, [hex(x) for x in mail[:2]]
    cases.append('composed-experimental-admits-unknown-temperature')

    # 7. Temperature admission negative cases: out-of-band, bad calibration, THS timeout, THS BGR already open, band > cap.
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                rtc_regs=regs, ths_temp_mc=50000)
    assert st['returned'] and st['timing'] == 4 and st['writes'] == 0
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x02061010
    cases.append('composed-temp-out-of-band-fallback')

    for tmode in ('bad-cal', 'timeout', 'bgr-open'):
        st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                    rtc_regs=regs, ths_mode=tmode)
        assert st['returned'] and st['timing'] == 4 and st['writes'] == 0 and mail[20] == 0
        assert mail[0] == DECISION_MAGIC and mail[1] == 0x02061010
        cases.append('composed-ths-' + tmode + '-fallback')

    wide = copy.deepcopy(spec_t1)
    wide['temperature_limit_mc'] = layout.DEFAULT_TEMP_BAND_MC + 1
    rec_wide = training.build(wide)
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_wide, rec_wide, parsed_33,
                                rtc_regs=regs, ths_temp_mc=30000)
    assert st['returned'] and st['timing'] == 4 and st['writes'] == 0
    assert mail[0] == DECISION_MAGIC and mail[1] == 0x02061010
    cases.append('composed-temp-limit-above-cap-fallback')

    # 8. Pre-admission corruption & paired copy fallbacks, verifying exact decision words.
    bad_hcrc = bytearray(rec_t1); bad_hcrc[24] ^= 1
    bad_pcrc = bytearray(rec_t1); bad_pcrc[136] ^= 1
    bad_strap = bytearray(rec_t1); bad_strap[56] ^= 1
    struct.pack_into('<I', bad_strap, 124, training.crc(bad_strap[:124]))
    blank = bytes(len(rec_t1))
    for cname, ra, rb, ha, hb, want_dec in (
        ('corrupt-header-crc', bytes(bad_hcrc), blank, False, False, 0x02061102),
        ('corrupt-payload-crc', bytes(bad_pcrc), bytes(bad_pcrc), False, False, 0x02060303),
        ('wrong-board-sid', rec_31, blank, False, False, 0x02061104),
        ('bad-strap-crc', bytes(bad_strap), blank, False, False, 0x02061106),
        ('both-helpers-corrupt', rec_t1, rec_t2, True, True, 0x02050003),
    ):
        st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, ra, rb, parsed_33,
                                    rtc_regs=regs, ths_temp_mc=30000, helper_a_corrupt=ha, helper_b_corrupt=hb)
        assert st['returned'] and st['timing'] == 4 and st['writes'] == 0, cname
        assert mail[0] == DECISION_MAGIC and mail[1] == want_dec, (cname, [hex(x) for x in mail[:2]], hex(want_dec))
        cases.append('composed-fallback-' + cname)

    # Helper A corrupt -> falls back to helper B and restores.
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                rtc_regs=regs, ths_temp_mc=30000, helper_a_corrupt=True)
    assert st['returned'] and st['timing'] == 1 and st['writes'] == 879 and mail[19] == 2
    cases.append('composed-helper-A-corrupt-uses-B')

    # Tie generation picks A; only-A restores A; high 64-bit generation picks A.
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t1, parsed_33,
                                rtc_regs=regs, ths_temp_mc=30000)
    assert st['returned'] and st['timing'] == 1 and mail[19] == 1
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, bytes(len(rec_t1)), parsed_33,
                                rtc_regs=regs, ths_temp_mc=30000)
    assert st['returned'] and st['timing'] == 1 and mail[19] == 1
    hi_a = copy.deepcopy(spec_t1); hi_a['generation'] = 1 << 32
    hi_b = copy.deepcopy(spec_t1); hi_b['generation'] = 0xffffffff
    st, _, mail = run_card_boot(comp_def, original, man_def, hlp_def, training.build(hi_a), training.build(hi_b),
                                parsed_33, rtc_regs=regs, ths_temp_mc=30000)
    assert st['returned'] and st['timing'] == 1 and mail[19] == 1
    cases.append('composed-paired-selection-tie-onlyA-high64')

    # 9. Post-edit / I/O failures on bench BOOT_ONCE -> card_stop -> RTC FAULT crumb -> WDT0 reset -> gate warm path to FEL.
    for fname, code in (('readback', 7), ('size', 8), ('memory', 9), ('timeout', 12), ('read-error', 13), ('final-readback', 15)):
        term, gate_regs, _ = run_composed_gate(comp_def, {RTC_MARKER: MARKER_KEYED, RTC_GP2: crumbs.BOOT_ONCE, RTC_FAULT: 0}, wdt_mode=0)
        assert term == 'cold' and gate_regs[RTC_GP2] == 0x0c029000
        st, rtc_after, mail = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                            rtc_regs=gate_regs, case=fname, ths_temp_mc=30000)
        assert st['wfe'] and not st['returned'] and st['stop'] == code and mail[7] == code, (fname, st, mail[7])
        assert rtc_after[RTC_FAULT] == (0x0c060000 | code), (fname, hex(rtc_after[RTC_FAULT]))
        assert rtc_after[RTC_GP2] == 0x0c029000  # Bench boot-once must NOT set RETRAIN!
        # Simulate WDT0 0xb1 reset: re-enter the EXACT composed binary at 0x47000 with retained RTC words.
        term2, regs2, _ = run_composed_gate(comp_def, rtc_regs=rtc_after, wdt_mode=0xb1)
        assert term2 == 'rom' and regs2[WDT_MODE] == 0 and regs2[RTC_GP2] == 0x0c02c0b1
        assert regs2[RTC_FAULT] == (0x0c060000 | code)
        decoded = crumbs.decode({'tag': 0, 'last': 0, 'time': 0, 'fault': regs2[RTC_FAULT], 'esr': 0, 'elr': 0, 'far': 0}, 0)
        assert decoded['card_ddr_stop']['code'] == code and not decoded['card_ddr_stop']['retrain_pending']
        cases.append('composed-boot-once-stop-' + fname + '-returns-fel-with-crumb')

    # 10. Autonomous cold power-on failure -> one-shot retrain flag -> gate cold once -> full training -> no loop!
    for fname, code in (('readback', 7), ('memory', 9)):
        # Step 1: cold power-on (IC_CHARA = 0, GP2 = 0) -> gate marks epoch and writes plain cold record 0x0c028000.
        term, gate_regs, _ = run_composed_gate(comp_def, {RTC_MARKER: 0, RTC_GP2: 0, RTC_FAULT: 0}, wdt_mode=0)
        assert term == 'cold' and gate_regs[RTC_GP2] == 0x0c028000 and gate_regs[RTC_MARKER] == MARKER_KEYED
        # Step 2: card_boot hits forced failure -> card_stop sets FAULT=0x0c0601XX and GP2=RETRAIN.
        st, rtc_after, _ = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                         rtc_regs=gate_regs, case=fname, ths_temp_mc=30000)
        assert st['wfe'] and st['stop'] == code
        assert rtc_after[RTC_FAULT] == (0x0c060100 | code) and rtc_after[RTC_GP2] == crumbs.RETRAIN
        # Step 3: WDT0 0xb1 reset -> exact composed gate takes cold path once, replacing GP2 with 0x0c0280b1 (stage-2 valid).
        term2, gate_regs2, _ = run_composed_gate(comp_def, rtc_regs=rtc_after, wdt_mode=0xb1)
        assert term2 == 'cold' and gate_regs2[RTC_GP2] == 0x0c0280b1 and gate_regs2[RTC_FAULT] == (0x0c060100 | code)
        # Step 4: boot0 enters card_boot -> card_policy_gate consumes retrain (FAULT=0x0c0602XX) and trains fully with 0 reads!
        st2, rtc_after2, mail2 = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                               rtc_regs=gate_regs2, case=fname, ths_temp_mc=30000)
        assert st2['returned'] and st2['timing'] == 4 and st2['reads'] == 0 and st2['writes'] == 0
        assert mail2[0] == DECISION_MAGIC and mail2[1] == 0x02010002, [hex(x) for x in mail2[:2]]
        assert rtc_after2[RTC_FAULT] == (0x0c060200 | code)
        decoded = crumbs.decode({'tag': 0, 'last': 0, 'time': 0, 'fault': rtc_after2[RTC_FAULT], 'esr': 0, 'elr': 0, 'far': 0}, 0)
        assert decoded['card_ddr_stop']['retrain_consumed'] and not decoded['card_ddr_stop']['retrain_pending']
        # Step 5: a subsequent reset finds plain cold record + marker set -> gate takes warm path to FEL (no loop).
        term3, regs3, _ = run_composed_gate(comp_def, rtc_regs=rtc_after2, wdt_mode=0xb1)
        assert term3 == 'rom' and regs3[RTC_GP2] == 0x0c02c0b1
        cases.append('composed-autonomous-' + fname + '-retrains-once-no-loop')

    # 10b. Serving-OS hang with FAULT=0xfa... and ESR/ELR/FAR:
    # - card_policy_gate falls back to full training without touching FAULT/ESR/ELR/FAR;
    # - even direct card_stop keeps a non-card_stop FAULT and ESR/ELR/FAR intact and does not set RETRAIN;
    # - when FAULT is 0, card_stop clears stale ESR/ELR/FAR so a733-crumbs.py never decodes a mix.
    os_fault = {
        RTC_MARKER: MARKER_KEYED, RTC_GP2: 0x0c0280b1,
        RTC_FAULT: 0xfa0b0500, RTC_ESR: 0x11112222, RTC_ELR: 0x41001234, RTC_FAR: 0xdeadbeef,
    }
    st_os, rtc_os, mail_os = run_card_boot(comp_def, original, man_def, hlp_def, rec_t1, rec_t2, parsed_33,
                                           rtc_regs=os_fault, ths_temp_mc=30000)
    assert st_os['returned'] and st_os['timing'] == 4 and st_os['reads'] == 0 and st_os['writes'] == 0
    assert mail_os[0] == DECISION_MAGIC and mail_os[1] == 0x02010001, [hex(x) for x in mail_os[:2]]
    for k in (RTC_FAULT, RTC_ESR, RTC_ELR, RTC_FAR, RTC_GP2):
        assert rtc_os[k] == os_fault[k], (hex(k), hex(rtc_os[k]))
    cases.append('composed-os-fault-hang-falls-back-and-preserves-fault')

    rtc_direct, sram_code = run_card_stop_direct(comp_def, man_def, os_fault, 9)
    assert sram_code == 9
    for k in (RTC_FAULT, RTC_ESR, RTC_ELR, RTC_FAR, RTC_GP2):
        assert rtc_direct[k] == os_fault[k], (hex(k), hex(rtc_direct[k]))
    term_os, regs_os, _ = run_composed_gate(comp_def, rtc_regs=rtc_direct, wdt_mode=0xb1)
    assert term_os == 'rom' and regs_os[RTC_FAULT] == os_fault[RTC_FAULT] and regs_os[RTC_ELR] == os_fault[RTC_ELR]
    cases.append('composed-card-stop-preserves-existing-os-fault')

    stale_stop = {
        RTC_MARKER: MARKER_KEYED, RTC_GP2: 0x0c029000,
        RTC_FAULT: 0, RTC_ESR: 0x1234, RTC_ELR: crumbs.OS_STOP_RECORD_MAGIC, RTC_FAR: 0x5678,
    }
    rtc_clr, _ = run_card_stop_direct(comp_def, man_def, stale_stop, 9)
    assert rtc_clr[RTC_FAULT] == 0x0c060009 and rtc_clr[RTC_ESR] == 0 and rtc_clr[RTC_ELR] == 0 and rtc_clr[RTC_FAR] == 0
    # Decoder guard: even with synthetic nonzero ELR beside 0x0c06xxxx, stop_record/result/probe_policy are not mixed in.
    mixed_dec = crumbs.decode({'tag': 0x5c0d0001, 'last': 0x01010000, 'time': 0,
                               'fault': 0x0c060009, 'esr': 0x1234, 'elr': crumbs.OS_STOP_RECORD_MAGIC, 'far': 0x5678}, 1)
    assert mixed_dec['card_ddr_stop']['code'] == 9 and 'stop_record' not in mixed_dec
    assert 'card DRAM restore stopped with memory (9)' in mixed_dec['summary']
    cases.append('composed-card-stop-clears-stale-words-and-no-mixed-decode')

    # 11. Inactive timer shim equivalence.
    check_pio_timer(comp_def, original, man_def)
    cases.append('inactive-timer-shim-equivalence')

    # 12. Host validate_variant refusals.
    vdir = builds['default']['vdir']
    base_m = json.loads((vdir / 'manifest.json').read_text())
    base_blob = (vdir / 'boot0-card-restore.bin').read_bytes()
    for kind in ('policy', 'io-budget', 'temp-band', 'helper-crc', 'units', 'qualification', 'presence', 'changed-body'):
        d = args.output / ('refuse-' + kind)
        d.mkdir()
        m = copy.deepcopy(base_m)
        blob = bytearray(base_blob)
        if kind == 'policy':
            m['experimental_unknown_temperature'] = not m['experimental_unknown_temperature']
        elif kind == 'io-budget':
            m['io_budget_ticks'] += 1
        elif kind == 'temp-band':
            m['temp_band_mc'] += 1
        elif kind == 'helper-crc':
            m['helper_crc32'] ^= 1
        elif kind == 'units':
            m['units']['A']['first'] += 8192
        elif kind == 'qualification':
            m['qualification']['physical_boot'] = True
        elif kind == 'presence':
            blob[0x6f4] = 1
        elif kind == 'changed-body':
            blob[0x1000] ^= 1
        if kind in ('presence', 'changed-body'):
            struct.pack_into('<I', blob, 12, prepare_ddr.checksum(blob))
            m['files']['boot0-card-restore.bin'] = {'bytes': len(blob), 'sha256': prepare_ddr.sha(blob)}
        (d / 'boot0-card-restore.bin').write_bytes(blob)
        (d / 'card-ddr-helper.bin').write_bytes(hlp_def)
        (d / 'manifest.json').write_text(json.dumps(m))
        try:
            prepare_ddr.validate_variant(d / 'manifest.json', original)
        except ValueError:
            cases.append('validate-refuses-' + kind)
        else:
            raise AssertionError('validate_variant admitted ' + kind)

    # 13. Ungated prepare-microsd-boot.py refuses --restore-variant (CLI and programmatic).
    r_cli = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/prepare-microsd-boot.py'),
                            '--input', str(args.output / 'unused.json'), '--boot0', str(args.boot0),
                            '--restore-variant', str(vdir / 'manifest.json'), '--output', str(args.output / 'ungated')],
                           capture_output=True, text=True)
    assert r_cli.returncode != 0
    microsd = load_tool('card_ddr_microsd', 'tools/prepare-microsd-boot.py')
    mon_bin = bytearray(0x10c)
    struct.pack_into('<I', mon_bin, 0, 0x14000042)
    mon_bin[4:12] = b'monitor\0'
    struct.pack_into('<I', mon_bin, 0x2c, 0x47000000)
    struct.pack_into('<I', mon_bin, 0x108, 0xd503201f)
    mon_path = args.output / 'synth-mon.bin'
    mon_path.write_bytes(mon_bin)
    mon_json = args.output / 'synth-mon.json'
    mon_json.write_text(json.dumps({'schema': 1, 'kind': microsd.INPUT_KIND, 'monitor': {
        'format': microsd.MONITOR_FORMAT, 'path': mon_path.name,
        'bytes': len(mon_bin), 'sha256': microsd.digest(bytes(mon_bin))}}))
    from types import SimpleNamespace
    try:
        microsd.prepare(SimpleNamespace(input=mon_json, boot0=args.boot0, packer=None,
                                        restore_variant=vdir / 'manifest.json', output=args.output / 'ungated-api'))
    except ValueError as exc:
        assert 'FEL recovery gate' in str(exc)
    else:
        raise AssertionError('prepare-microsd-boot.py admitted restore_variant without FEL gate')
    cases.append('prepare-microsd-boot-refuses-ungated-restore-variant')

    # 14. Real-card live slot overlap refusal: a card holding a 16.6 MiB slot B (90112..124095)
    # causes boot-slots.py allocate/plan and prepare-card-ddr.py to refuse overlapping extents
    # while accepting the 20 + 4 + 20 + 4 MiB layout (40960:40960, 81920:8192, 90112:40960, 131072:8192).
    live_card = args.output / 'live-card.img'
    with live_card.open('xb') as f:
        f.truncate(200000 * 512)
        f.write(mbr)
        bid = bytes(range(0x10, 0x30))
        ext_a = [{'first_sector': 40960, 'bytes': 20507 * 512, 'load': 0x41000000, 'kind': 1, 'sha256': '11' * 32}]
        ext_b = [{'first_sector': 90112, 'bytes': 33984 * 512, 'load': 0x41000000, 'kind': 1, 'sha256': '22' * 32}]
        f.seek(slots.HEADER_SECTORS['A'] * 512)
        f.write(slots.pack_header('A', 73, 0x41000000, ext_a, bid, slots.AUTONOMOUS))
        f.seek(slots.HEADER_SECTORS['B'] * 512)
        f.write(slots.pack_header('B', 72, 0x41000000, ext_b, bid, slots.AUTONOMOUS))
    for bad_name, sa, sb, ra, rb in (
        ('moved-slot-b-overlap', '40960:40960', '81920:40960', '122880:8192', '131072:8192'),
        ('shrunk-slot-b-overlap', '40960:40960', '90112:32768', '122880:8192', '131072:8192'),
        ('shrunk-slot-a-overlap', '40960:16384', '90112:40960', '57344:8192', '131072:8192'),
    ):
        r_bad = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/boot-slots.py'), 'allocate',
                                '--backup', str(live_card), '--slot-a', sa, '--slot-b', sb,
                                '--allocation-unit-sectors', '8192',
                                '--training-record-a', ra, '--training-record-b', rb,
                                '--output', str(args.output / (bad_name + '.json'))],
                               capture_output=True, text=True)
        assert r_bad.returncode != 0, bad_name
        cases.append('planner-refuses-' + bad_name)
    # A forged allocation built against an empty MBR card is still refused by prepare-card-ddr.py on live_card.
    forged_alloc = args.output / 'forged-alloc.json'
    slots.main(['allocate', '--backup', str(card_img), '--slot-a', '40960:40960', '--slot-b', '81920:40960',
                '--allocation-unit-sectors', '8192', '--training-record-a', '122880:8192',
                '--training-record-b', '131072:8192', '--output', str(forged_alloc)])
    r_forged = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/prepare-card-ddr.py'),
                               '--boot0', str(args.boot0), '--restore-set', str(args.restore_set),
                               '--allocation', str(forged_alloc), '--backup', str(live_card),
                               '--output', str(args.output / 'forged-variant')],
                              capture_output=True, text=True)
    assert r_forged.returncode != 0
    cases.append('prepare-card-ddr-refuses-forged-overlap-on-live-card')
    # The 20 + 4 + 20 + 4 layout is accepted on the live 16.6 MiB card.
    live_alloc = args.output / 'live-alloc.json'
    slots.main(['allocate', '--backup', str(live_card),
                '--slot-a', layout.CARD_ALLOCATION_DEFAULT['slot_a'],
                '--slot-b', layout.CARD_ALLOCATION_DEFAULT['slot_b'],
                '--allocation-unit-sectors', '8192',
                '--training-record-a', layout.CARD_ALLOCATION_DEFAULT['training_record_a'],
                '--training-record-b', layout.CARD_ALLOCATION_DEFAULT['training_record_b'],
                '--output', str(live_alloc)])
    cases.append('planner-accepts-20-4-20-4-on-live-16.6mib-card')

    (args.output / 'results.json').write_text(json.dumps({
        'passed': True, 'physical_access': False, 'cases': cases,
        'composed_default_sha256': fel_image.sha(comp_def),
        'composed_exp_sha256': fel_image.sha(comp_exp),
        'io_budget_ticks': man_def['io_budget_ticks'],
        'temp_band_mc': man_def['temp_band_mc'],
    }, indent=2) + '\n')
    print(f'PASS card-ddr composed first stage: {len(cases)} cases; no hardware access.')


if __name__ == '__main__':
    main()
