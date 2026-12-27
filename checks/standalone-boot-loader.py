#!/usr/bin/env python3
"""Execute the stage-2 monitor against modeled card images.

The actual boot0 parser and cleanup produce the inherited header. The linked
AArch64 monitor then runs from 0x47000000: cold-entry gate, stage-2 loader,
cold SD admission and card detection, SD core, SHA-256 and the ROM-return
request. System registers, the counter, the SD controller and card, and the
SMHC0 clock and PF bank registers that boot0 leaves are modeled. SCTLR_EL3 and
CPTR_EL3 follow the monitor's writes: the SHA-256 instructions must run with
CPTR_EL3.TFP clear on 8-byte aligned blocks, and every stop and the OS entry
must find the instruction cache off and CPTR_EL3 as the monitor found it. The
emulator executes the SHA-256 instructions, so a digest that differed from the
host tool's would refuse the slot.
Card images come from tools/boot-slots.py.
Remote and CPU/cache ownership are modeled as granted for card loading. Trial
cases execute through the branch to the OS. The actual admission predicates
and early ownership refusals are checked by remote-writers-model.py --stage2-build.
"""
import argparse
import contextlib
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn import arm64_const as a64

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [
    ['--build', '{build:stage2}', '--boot0', '{cache}/sources/board-boot/boot0_sdcard_orangepizero3w.fex', '--output', '{output}'],
]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    loaded = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded


slots = module('boot_slots', 'tools/boot-slots.py')
BUILD_ID = bytes(range(0x60, 0x80))  # the build ID of every slot image here
cold = module('cold_entry_check', 'checks/cold-entry.py')
marks_rule = module('stage2_marks', 'checks/stage2_marks.py')

SDC0, RVBAR = 0x04020000, 0x08001000
GP2, WDT0 = 0x07090108, 0x02050000
CCU, PIO = 0x02002000, 0x02000000
SMHC0_CLK, SMHC0_BGR = CCU + 0xd00, CCU + 0xd0c
POW_MOD_SEL, POW_VAL, POW_VAL_SET_CTL = PIO + 0x40, PIO + 0x48, PIO + 0x70
PF_CFG0, PF_DAT, PF_PUL0 = PIO + 0x300, PIO + 0x310, PIO + 0x330
# The state boot0 leaves after reading the monitor package: SMHC0 bus open and
# its module clock running at a transfer rate (PERI0_400M / 4 here; the exact
# rate is not modeled), PF0..PF5 SDC0 function 2 with pull-up from the boot0
# header, PF6 at its IO-disabled reset value, and the PF bank at 3.3 V.
BOOT0_STATE = {SMHC0_CLK: 0x81000003, SMHC0_BGR: 0x00010001, POW_MOD_SEL: 0,
               POW_VAL: 0x01155950, POW_VAL_SET_CTL: 1, PF_CFG0: 0x0f222222, PF_PUL0: 0x555,
               0x07090160:0x10000002, CCU:0xf8636300, CCU+0xa0:0xfe106300,
               CCU+0xa8:0, CCU+0xac:0, CCU+0x1908:0x08060806, CCU+0x1988:0x08060000,
               0x03400000:0,0x03400118:0,0x03400218:0,0x03400318:0,
               # Crumb TAG with one boot-loop time the card gate recorded (include/a733_card_fel_gate.h); stage 2
               # reads it at entry and puts it back before the OS entry, which these cases do not reach.
               0x07090100:0xb0000729}
# Admission's writes: PF6 pull-up, PF6 input, then the module clock gated,
# moved to SYS_CLK24M / (2 * 30) and enabled.
SELECTED = [(PF_PUL0, 0x1555), (PF_CFG0, 0x00222222), (SMHC0_CLK, 0x01000003),
            (SMHC0_CLK, 0x0000011d), (SMHC0_CLK, 0x8000011d)]
SETTLE_TICKS = 24000
RAM, RAM_END = 0x41000000, 0x47400000
AREA_MAPPED = 4 << 20  # the emulated memory at the application image area's base, enough for slot B's area extent
REPORT_MAGIC = int.from_bytes(b'AS73STG2', 'big')
COLD_MAGIC = 0x41533733434f4c44
SUNXI_MMC_ADMISSION = 4
HEADER_STATES = {0: 'unread', 1: 'valid', 2: 'read', 3: 'absent', 4: 'digest', 5: 'fields', 6: 'pending'}
LOAD_STATES = {0: 'none', 1: 'done', 2: 'read', 3: 'digest'}
CARD_SECTORS = 131072  # 64 MiB; the modeled CSD encodes (127 + 1) * 1024 sectors.
# ID_AA64ISAR0_EL1 of a Cortex-A55 with and without the Cryptographic Extension (TRM B2.58): SHA2 is bits 15:12.
ISAR0_CRYPTO, ISAR0_PLAIN = 0x0000100010211120, 0x0000100010210000
# CPTR_EL3 at entry: TFP (bit 10) set, so the SHA-256 instructions run only if stage 2 clears it, and the restore is
# visible. The A55 resets TFP to 0 (TRM B2.27); stage 2 restores whatever it found.
CPTR_ENTRY, TFP, ICACHE = 0x400, 0x400, 0x1000


def header_extents(card_bytes, sector):
    """(first sector, bytes, load) of each used extent of the header on the card (docs/boot-slots.md layout)."""
    raw = card_bytes[sector * 512:(sector + 1) * 512]
    count = struct.unpack_from('<I', raw, 32)[0]
    return [struct.unpack_from('<3Q', raw, 64 + 64 * i) for i in range(min(count, 6))]


def field(words, first, count, value):
    for bit in range(count):
        position = first + bit
        word, shift = 3 - position // 32, position % 32
        words[word] = words[word] & ~(1 << shift) | ((value >> bit) & 1) << shift


class Card:
    """SD controller and SDHC card, following the accepted SD mode and IDMAC models."""

    def __init__(self, image, fail_sector=None):
        assert len(image) == CARD_SECTORS * 512
        self.image, self.fail_sector, self.writes = image, fail_sector, 0
        self.reg = [0] * (0x304 // 4)
        for offset, value in ((0x300, 0x03050530), (0x5c, 0x81710331), (0x10c, 0x80001234),
                              (0x54, 0x12345676), (0x58, 0xffff), (0x104, 7), (0x140, 0xa5a40000)):
            self.reg[offset // 4] = value
        self.csd, self.cid = [0] * 4, [0x12345678 + i for i in range(4)]
        field(self.csd, 126, 2, 1)
        field(self.csd, 80, 4, 9)
        field(self.csd, 96, 8, 0x32)
        field(self.csd, 84, 12, 5 | (1 << 10))
        field(self.csd, 48, 22, CARD_SECTORS // 1024 - 1)
        self.state, self.app, self.ocr_calls, self.selected = 0, False, 0, False
        self.data, self.position, self.data_command = b'', 0, 0
        self.commands, self.reads, self.accesses = [], [], 0
        self.owner=None; self.dma=None; self.dma_events=[]; self.variant='normal'
        self.reset_reads={}; self.idle_reads=0; self.dma_polls=0; self.dmac_values=[]

    def ownership(self,uc,buffer,size,phase):
        assert not buffer&63 and not size&511 and 512<=size<=131072
        if phase==0:
            assert self.owner is None and self.dma is None
            self.owner=(buffer,size)
        else:
            assert phase==1 and self.owner==(buffer,size) and self.dma and self.dma['complete']
            assert not self.reg[0x80//4] and not self.reg[0]&0x27 and not self.idle_reads
            assert all(not struct.unpack('<I',uc.mem_read(d,4))[0]&(1<<31) for d in self.dma['descriptors'])
            self.owner=None; self.dma=None
        self.dma_events.append((phase,buffer,size))

    def dma_command(self,uc,value):
        count=self.reg[0x14//4]; first=self.reg[0x1c//4]; area=self.reg[0x84//4]<<2
        assert self.owner and self.owner[1]==count and not self.reg[0]&(1<<31)
        if self.owner[0]!=self.bounce:
            matches=[e for e in self.extents if e['first_sector']<=first<e['first_sector']+(e['bytes']+511)//512]
            assert len(matches)==1
            e=matches[0]; displacement=(first-e['first_sector'])*512
            assert self.owner[0]==e['load']+displacement and count<=e['bytes']-displacement

        assert value&63 in (17,18) and not value&(1<<10) and not self.reg[0x8c//4]
        buffer,_=self.owner; n=(count+4095)//4096; descriptors=[]
        for i in range(n):
            d=area+16*i; flags=(1<<31)|16|2|(8 if i==0 else 0)
            if i==n-1: flags=(flags|4)&~2
            assert struct.unpack('<4I',uc.mem_read(d,16))==(flags,min(4096,count-i*4096),(buffer+i*4096)>>2,(d+16)>>2)
            descriptors.append(d)
        assert bytes(uc.mem_read(area+16*n,16))==bytes(16)
        self.dma=dict(complete=False,descriptors=descriptors,buffer=buffer,
                      data=bytes(self.image[first*512:first*512+count]))
        self.dma_polls=0


    def read(self, uc, offset, size, user):
        assert size == 4 and offset <= 0x300 and not offset & 3, hex(offset)
        self.accesses += 1
        if offset in self.reset_reads:
            self.reset_reads[offset]-=1
            if not self.reset_reads[offset]:
                self.reg[offset//4]&=~(1 if offset==0x80 else 7)
                del self.reset_reads[offset]
        if offset==0x88 and self.idle_reads:
            if self.variant!='idle-stuck': self.idle_reads-=1
            self.reg[offset//4]=(self.reg[offset//4]&~0x1e000)|(0x2000 if self.idle_reads else 0)
        if self.dma and offset==0x38 and not self.dma['complete']:
            self.dma_polls+=1
            if self.variant=='dma-error': self.reg[0x88//4]|=4
            elif self.dma_polls>=3 and not (self.variant=='counter-late-stall' and len(self.reads)>=3):
                self.dma['complete']=True; self.position=len(self.data)
                uc.mem_write(self.dma['buffer'],self.dma['data'])
                for d in self.dma['descriptors']:
                    flags=struct.unpack('<I',uc.mem_read(d,4))[0]
                    uc.mem_write(d,struct.pack('<I',flags&~(1<<31)))
                self.reg[0x88//4]=2
        if offset==0x48: return min(512,len(self.data)) if self.dma else 0
        drained = self.position == len(self.data)
        if offset == 0x38 and self.data_command and drained:
            self.reg[0x38 // 4] |= 8 | ((1 << 14) if self.data_command & (1 << 12) else 0)
        if offset == 0x3c:
            return 4 if drained else 0
        if offset == 0x200:
            assert not drained
            value = int.from_bytes(self.data[self.position:self.position + 4], 'little')
            self.position += 4
            return value
        if offset == 0x80:
            # DMAC bits 30:8 are reserved (A733 manual 11.3.8.25), so nothing promises they read 0. The model makes
            # bits 10:8 read the burst size in FTRGL bits 30:28, as the DesignWare host's BMOD register (PBL) does;
            # FTRGL and the IDMAC layouts match that host's. After any DMA read DMAC reads 0x200 with the IDMAC off.
            value = self.reg[0x80 // 4] & ~0x700 | (self.reg[0x40 // 4] >> 28 & 7) << 8
            self.dmac_values.append(value)
            return value
        return self.reg[offset // 4]

    def write(self, uc, offset, size, value, user):
        assert size == 4 and offset <= 0x300 and not offset & 3 and offset != 0x200, hex(offset)
        self.accesses += 1
        self.writes += 1
        if offset == 0x38:
            assert not value & 0xffff0000
            self.reg[0x38 // 4] &= ~value
        elif offset == 0x88:
            self.reg[offset//4]&=~value
        elif offset==0x80:
            self.reg[offset//4]=value
            if value==1:
                if self.variant!='reset-stuck' or self.dma is None: self.reset_reads[offset]=2
                if self.dma: self.idle_reads=2
        elif offset == 0:
            self.reg[0] = value
            if value&7: self.reset_reads[offset]=2
            if value & 7:
                self.data, self.position = b'', 0
        else:
            self.reg[offset // 4] = value
        if offset == 0x18:
            self.command(value)
            if value&(1<<9) and self.reg[0]&32:
                self.dma_command(uc,value)

    def command(self, value):
        if value & (1 << 21):
            self.reg[0x18 // 4] = value if self.variant=='stop-stuck' and len(self.reads)>=6 else 0
            return
        assert not value & (1 << 10), 'write-direction command'
        number, argument = value & 63, self.reg[0x1c // 4]
        self.commands.append(number)
        self.reg[0x18 // 4] = value & ~(1 << 31)
        self.reg[0x38 // 4] = 4
        self.reg[0x20 // 4] = self.state << 9 | 0x100
        self.data, self.position, self.data_command = b'', 0, 0
        if number == 0:
            assert value & (1 << 15) and not argument
            self.state = 0
        elif number == 8:
            assert self.state == 0 and argument == 0x1aa
            self.reg[0x20 // 4] = 0x1aa
        elif number == 55:
            assert argument == (0x12340000 if self.selected else 0)
            self.app = True
            self.reg[0x20 // 4] |= 1 << 5
        elif number == 41:
            assert self.app and argument == 0x40300000
            self.app, self.ocr_calls = False, self.ocr_calls + 1
            self.reg[0x20 // 4] = 0x00300000 | 1 << 30 | ((1 << 31) if self.ocr_calls >= 2 else 0)
            self.state = 1 if self.ocr_calls >= 2 else 0
        elif number in (2, 9):
            assert self.state == (1 if number == 2 else 3) and argument == (0 if number == 2 else 0x12340000)
            for i, word in enumerate(self.cid if number == 2 else self.csd):
                self.reg[(0x2c - 4 * i) // 4] = word
            self.state = 2 if number == 2 else 3
        elif number == 3:
            assert self.state == 2
            self.state, self.reg[0x20 // 4] = 3, 0x12340700
        elif number == 7:
            assert self.state == 3 and argument == 0x12340000
            self.state, self.selected = 4, True
        elif number == 13 and self.app:
            assert self.selected and not argument and value & (1 << 9) and not self.reads
            assert self.reg[0x10 // 4] == self.reg[0x14 // 4] == 64 and not self.reg[0] & 32
            data = bytearray(64)
            data[10], data[14] = self.au[0] << 4, self.au[1]
            self.app, self.data, self.data_command = False, bytes(data), value
        elif number == 13:
            assert self.selected and argument == 0x12340000
            self.reg[0x20 // 4] = 0x900
        elif number==51:
            assert self.app and self.selected and not argument and self.reg[0x14//4]==8
            self.app=False; self.data=bytes([2,5,0,0,0,0,0,0]); self.data_command=value
        elif number==6:
            if self.app:
                assert self.selected and argument==2 and not value&(1<<9)
                self.app=False
            else:
                assert argument in (0x00fffff1,0x80fffff1) and self.reg[0x14//4]==64
                data=bytearray(64); data[13]=2; data[16]=1
                self.data=bytes(data); self.data_command=value
        elif number in (17, 18):
            total = self.reg[0x14 // 4]
            assert self.selected and self.reg[0x10 // 4] == 512 and value & (1 << 9)
            assert 512 <= total <= 131072 and not total % 512 and (number == 18) == bool(value & (1 << 12))
            assert argument + total // 512 <= CARD_SECTORS
            self.reads.append((argument, total // 512))
            self.data = bytes(self.image[argument * 512:argument * 512 + total])
            self.data_command = value
            self.reg[0x20 // 4] = self.reg[0x24 // 4] = 0x900
            if argument == self.fail_sector:
                self.reg[0x38 // 4] |= 1 << 7  # Response CRC error.
        else:
            raise AssertionError('unsupported card command %d' % number)


class Board:
    """SMHC0 clock and bus registers and the PF bank, starting from `changes` over BOOT0_STATE.

    PF6 reads low while the card is present. After the card model has served
    `removed_after_reads` reads the card is gone; after `changed_after_reads`
    reads, as (count, address, value), another writer changes a register."""

    def __init__(self, card, counter, changes=None, stuck=(), present=True,
                 removed_after_reads=None, changed_after_reads=None):
        self.values = {**BOOT0_STATE, **(changes or {})}
        self.card, self.counter, self.stuck, self.present = card, counter, stuck, present
        self.removed_after_reads, self.changed_after_reads = removed_after_reads, changed_after_reads
        self.writes, self.detect_reads, self.gp2_writes, self.marks = [], [], [], []

    def page(self, base):
        def read(uc, offset, size, user):
            address = base + offset
            assert size == 4 and (address in self.values or address == PF_DAT), hex(address)
            reads = len(self.card.reads)
            if self.changed_after_reads and reads >= self.changed_after_reads[0]:
                self.values[self.changed_after_reads[1]] = self.changed_after_reads[2]
            if address == PF_DAT:
                self.detect_reads.append(self.counter())
                gone = self.removed_after_reads is not None and reads >= self.removed_after_reads
                return 0 if self.present and not gone else 1 << 6
            return self.values[address]

        def write(uc, offset, size, value, user):
            address = base + offset
            if address == GP2:  # The gate record, kept apart from admission's writes.
                assert size == 4
                self.gp2_writes.append((value, len(self.card.reads)))
                if address not in self.stuck:
                    self.values[address] = value
                return
            if address >> 12 == 0x07090:  # Progress words: never GP2 (above) or the marker.
                assert marks_rule.allowed(address, size), hex(address)
                self.marks.append((address, value))
                if address == marks_rule.SNAPSHOT:
                    self.values[address] = value  # SD admission reuses the trial's low attempt word.
                return
            assert size == 4 and address in (SMHC0_CLK, PF_CFG0, PF_PUL0), hex(address)
            self.writes.append((address, value, self.counter()))
            if address not in self.stuck:
                self.values[address] = value
        return read, write


def symbols(path):
    """Return uniquely defined symbols; repeated local names are left out."""
    with path.open('rb') as stream:
        elf = ELFFile(stream)
        found = {}
        for symbol in elf.get_section_by_name('.symtab').iter_symbols():
            if symbol.name and not symbol.name.startswith('$'):
                found.setdefault(symbol.name, set()).add(symbol['st_value'])
        table = {name: values.pop() for name, values in found.items() if len(values) == 1}
        assert elf['e_entry'] == table['a733_cold_image'] == 0x47000000
    return table


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True, help='stage-2 CMake build directory')
    parser.add_argument('--boot0', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--sd-only', action='store_true', help='Changed high-speed/DMA path only')
    parser.add_argument('--sd-extra', action='store_true', help='Remaining DMA ownership/counter cases')
    parser.add_argument('--case', action='append', default=[], help='Select an --sd-extra case')
    args = parser.parse_args()
    if args.case and not args.sd_extra: parser.error("--case requires --sd-extra")
    if args.sd_extra: args.sd_only=True
    args.output.mkdir(parents=True, exist_ok=False)
    raw = (args.build / 'a733-stage2.bin').read_bytes()
    table = symbols(args.build / 'a733-stage2.elf')
    assert table['a733_cold_report'] == 0x47008000
    assert table['a733_stage2_report'] == table['a733_stage2_bss_start'] == 0x47008200
    assert len(raw) <= 0x8000 and table['a733_stage2_stack_top'] <= 0x47400000
    inherited, predecessor = cold.inherited_payload(args.boot0.read_bytes(), raw, args.output)
    disassembler = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    system, invalidates = {}, []
    for offset in range(0, len(raw) - 3, 4):
        instruction = next(disassembler.disasm(raw[offset:offset + 4], 0x47000000 + offset), None)
        if instruction and instruction.mnemonic in ('mrs', 'msr', 'wfi', 'wfe'):
            system[instruction.address] = (instruction.mnemonic, instruction.op_str.lower())
        elif instruction and instruction.mnemonic == 'ic':
            invalidates.append(instruction.address)

    # Card images are produced by the actual host tool on sparse ordinary files.
    work = args.output / 'cards'
    work.mkdir()

    def tool(argv):
        with (work / 'boot-slots.log').open('a') as log, contextlib.redirect_stdout(log):
            slots.main(argv)

    empty = work / 'empty.img'
    with empty.open('xb') as stream:
        stream.truncate(CARD_SECTORS * 512)
    allocation = work / 'allocation.json'
    tool(['allocate', '--backup', str(empty), '--slot-a', '40960:8192',
                '--slot-b', '49152:8192', '--allocation-unit-sectors', '8192', '--output', str(allocation)])
    payloads = {}
    # area2: slot B's application image area extent, several requests long with a partial last sector.
    for name, size, seed in (('image1', 6000, 1), ('asset1', 3000, 2), ('image2', 131600 if args.sd_only else 7000, 3), ('asset2', 513 if args.sd_only else 2500, 4),
                             ('area2', 300001, 5), ('asset2b', 1200, 6), ('asset2c', 4097, 7), ('asset2d', 77, 8)):
        data = bytes((i * 131 + seed * 17 + i // 251) & 255 for i in range(size))
        payloads[name] = data
        (work / name).write_bytes(data)

    def copy(source, name):
        target = work / name
        shutil.copyfile(source, target)
        return target

    # The default cases give slot B an application image area extent (kind 3) at the area's base and three more assets,
    # so its header uses all six extents.
    number_area = None if args.sd_only else 2
    more = ['--asset', '%s@0x44100000' % (work / 'asset2b'), '--asset', '%s@0x44200000' % (work / 'asset2c'),
            '--asset', '%s@0x44300000' % (work / 'asset2d')]
    def plan(source, number, name):
        tool(['plan', '--allocation', str(allocation), '--card-image', str(source),
                    '--image', '%s@0x41000000' % (work / ('image%d' % number)),
                    '--entry', '0x41000000', '--asset', '%s@0x%x' % (work / ('asset%d' % number), 0x44000001 if args.sd_only else 0x44000000),
                    *(['--area', '%s@0x%x' % (work / 'area2', slots.AREA_BASE)] + more if number == number_area else []),
                    '--build-id', BUILD_ID.hex(), '--output', str(work / name)])
        return work / name / 'plan.json'

    first = copy(empty, 'card-a.img')
    tool(['apply', '--plan', str(plan(empty, 1, 'plan-a')), '--card-image', str(first)])
    both = copy(first, 'card-ab.img')
    plan_b = plan(first, 2, 'plan-b')
    tool(['apply', '--plan', str(plan_b), '--card-image', str(both)])
    interrupted = copy(first, 'card-a-interrupted.img')
    tool(['apply', '--plan', str(plan_b), '--card-image', str(interrupted), '--stop-after', 'payload'])
    headers = {'A': json.loads((work / 'plan-a' / 'plan.json').read_text()),
               'B': json.loads(plan_b.read_text())}
    extent = lambda s, i: headers[s]['extents'][i]

    def image(path, *flips):
        data = bytearray(path.read_bytes())
        for sector, offset in flips:
            data[sector * 512 + offset] ^= 0x40
        return data

    windows = [(e['load'], e['load'] + e['bytes']) for s in 'AB' for e in headers[s]['extents']]
    cases = []

    def run(name, card_bytes, expected, fail_sector=None, registers=None, vector=False,
            counter_step=2400, expect_writes='all', sdc0=None, variant='normal', gate=None,
            gate_record=0, refused_check=None, extra_extents=(), au=(9, 0), **board_state):
        card = Card(card_bytes, fail_sector)
        handoff = gate is not None and 'handoff' in gate
        card.au = au
        card.variant=variant
        card.bounce=table["chunk"];card.extents=[e for plan in headers.values() for e in plan["extents"]]+list(extra_extents)
        allowed = windows + [(e['load'], e['load'] + e['bytes']) for e in extra_extents]
        for offset, value in (sdc0 or {}).items():
            card.reg[offset // 4] = value
        if gate is not None:
            board_state['changes'] = {GP2: gate['gp2'], **board_state.get('changes', {})}
        board = Board(card, lambda: values['cntpct_el0'], **board_state)
        cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        cpu.mem_map(RAM, RAM_END - RAM)
        cpu.mem_map(slots.AREA_BASE, AREA_MAPPED)
        cpu.mem_map(RVBAR, 0x1000)
        cpu.mmio_map(SDC0, 0x1000, card.read, None, card.write, None)
        for base in (PIO, CCU, CCU+0x1000, 0x07090000, 0x03400000):
            read, write = board.page(base)
            cpu.mmio_map(base, 0x1000, read, None, write, None)
        wdt = {0x10: 0, 0x14: 0, 0x18: 0, 0x0c: 0}
        wlog, enter_hit = [], []
        if gate is not None:  # WDT0 and the ROM redirect words, as the card first stage leaves them.
            wdt.update({0x10: gate['config'], 0x14: gate['mode'], 0x18: gate['output']})

            def wdt_read(u, offset, size, user):
                assert size == 4 and offset in wdt, hex(offset)
                return wdt[offset]

            def wdt_write(u, offset, size, value, user):
                assert size == 4 and offset in wdt, hex(offset)
                wlog.append((offset, value, len(card.reads), board.values[GP2]))
                if offset != 0x0c:
                    wdt[offset] = value & 0xffff
            cpu.mmio_map(WDT0, 0x1000, wdt_read, None, wdt_write, None)
            cpu.mmio_map(0x07050000, 0x1000, lambda u, o, sz, d: 0, None, None, None)
        cpu.mem_write(0x47000000, inherited)
        # A previous result and the pending trial must coexist in the report.
        # The OS reads words 24..39 before rotating fault slots (fault-capture.py).
        previous = bytes(128)
        if handoff and gate['handoff']:
            previous = struct.pack('<16Q', 0x415337334f535231, *range(1, 16))
            cpu.mem_write(0x42000000, previous)
        canaries={e['load']+e['bytes']:0xa7 for e in headers['B']['extents']}
        for address,value in canaries.items(): cpu.mem_write(address,bytes([value]))
        cpu.mem_write(0x47008000, b'\xa5' * (table['a733_stage2_stack_top'] - 0x47008000))
        values = {'currentel': 12, 'mpidr_el1': 0x81000000, 'midr_el1': 0x412fd050,
                  'sctlr_el3': 0x30c50832, 'scr_el3': 0x30, 'cntfrq_el0': 0,
                  'cntpct_el0': 24000123, 'daif': 0x3c0, 'rvbar_el3': 0x47000000,
                  'esr_el3': 0x96000010, 'far_el3': 0xdead0000,
                  'elr_el3': table['a733_stage2_main'], 'spsr_el3': 0x3cd, 'cptr_el3': CPTR_ENTRY,
                  'id_aa64isar0_el1': ISAR0_CRYPTO, **(registers or {})}
        entry_sctlr = values['sctlr_el3']
        controls, stops, foreign, report_writes, entered, unaligned = [], [], [], [], [], []
        cold_at_entry, terminal_state, invalidated, ce_blocks = [], [], [True], [0, 0]

        def ownership(u,address,size,context):
            buffer=u.reg_read(a64.UC_ARM64_REG_X1); count=u.reg_read(a64.UC_ARM64_REG_X2)
            phase=u.reg_read(a64.UC_ARM64_REG_X3)
            assert (table['chunk']<=buffer and buffer+count<=table['chunk']+131072 or
                    any(lo<=buffer and buffer+count<=hi for lo,hi in allowed)), (name,hex(buffer),count)
            card.ownership(u,buffer,count,phase)
            if variant=='chain-buffer' and phase==0:
                u.mem_write(table['descriptors']+8,struct.pack('<I',(buffer+64)>>2))

        cpu.hook_add(UC_HOOK_CODE,ownership,begin=table['dma_sync'],end=table['dma_sync'])


        def instruction(u, address, size, context):
            mnemonic, operands = system[address]
            if mnemonic in ('wfi', 'wfe'):
                stops.append(mnemonic)
                u.emu_stop()
                return
            first_operand, second_operand = operands.split(', ')
            if mnemonic == 'mrs':
                value = values[second_operand]
                if second_operand == 'cntpct_el0':
                    step=counter_step
                    if len(card.reads)>=3:
                        if variant=='counter-late-stall': step=0
                        elif variant=='lifetime-expired': step=24*31000000
                    values['cntpct_el0'] += step
                u.reg_write(getattr(a64, 'UC_ARM64_REG_' + first_operand.upper()), value)
            else:
                assert first_operand in ('daifset', 'vbar_el3', 'rmr_el3', 'sctlr_el3', 'cptr_el3'), first_operand
                value = second_operand if second_operand.startswith('#') else \
                    u.reg_read(getattr(a64, 'UC_ARM64_REG_' + second_operand.upper()))
                controls.append([first_operand, value])
                if first_operand == 'rmr_el3':
                    terminal_state.append((values['sctlr_el3'], values['cptr_el3'], invalidated[0]))
                # 'icache-stuck': a write that clears SCTLR_EL3.I does not take effect.
                if first_operand in ('sctlr_el3', 'cptr_el3') and not (
                        variant == 'icache-stuck' and first_operand == 'sctlr_el3' and not value & ICACHE):
                    values[first_operand] = value
                    if first_operand == 'sctlr_el3':
                        invalidated[0] = False
            u.reg_write(a64.UC_ARM64_REG_PC, address + 4)

        # IC IALLU executes; the model notes whether one followed the last SCTLR_EL3 write.
        def invalidate(u, address, size, context):
            invalidated[0] = True

        # The SHA-256 instructions trap at EL3 unless CPTR_EL3.TFP is clear, and their 64-bit element loads fault on
        # Device memory unless the blocks are 8-byte aligned. Blocks count against the slot whose load has started.
        def sha256_ce(u, address, size, context):
            p, blocks = u.reg_read(a64.UC_ARM64_REG_X1), u.reg_read(a64.UC_ARM64_REG_X2)
            assert not values['cptr_el3'] & TFP and values['sctlr_el3'] & ICACHE and not p % 8, (
                name, hex(values['cptr_el3']), hex(values['sctlr_el3']), hex(p))
            last = [v for a, v in board.marks if a == marks_rule.LAST][-1]
            assert marks_rule.step(last)[0] == 8, (name, hex(last))
            ce_blocks[marks_rule.step(last)[1]] += blocks

        # The cold report is final once the loader starts; keep its bytes.
        def stage2(u, address, size, context):
            cold_at_entry.append(bytes(u.mem_read(0x47008000, 512)))

        def loaded(u, address, size, context):
            entered.append(address)
            terminal_state.append((values['sctlr_el3'], values['cptr_el3'], invalidated[0]))
            u.emu_stop()

        def prerequisite(u, address, size, context):
            u.reg_write(a64.UC_ARM64_REG_X0, context)
            u.reg_write(a64.UC_ARM64_REG_PC, u.reg_read(a64.UC_ARM64_REG_LR))

        # With the MMU off every data access is Device memory, which faults
        # when unaligned; the emulator does not enforce that by itself.
        def aligned(u, access, address, size, value, context):
            if address % min(size, 8):
                unaligned.append([hex(address), size])

        def write(u, access, address, size, value, context):
            aligned(u, access, address, size, value, context)
            end = address + size
            storage = 0x47008200 if cold_at_entry else 0x47008000
            if 0x47008200 <= address < 0x47008400:
                report_writes.append(address)
            elif not (storage <= address and end <= table['a733_stage2_stack_top']
                      or 0x08001004 <= address and end <= 0x0800100c
                      or SDC0 <= address and end <= SDC0 + 0x1000
                      or address in (SMHC0_CLK, PF_CFG0, PF_PUL0) and size == 4
                      or marks_rule.allowed(address, size)
                      or handoff and gate['handoff'] and address == 0x42000000 and size == 8 and value == 0
                      or handoff and 0x42004000 <= address and end <= 0x42004000 + 224
                      or gate is not None and size == 4 and (WDT0 <= address < WDT0 + 0x1000 or address == GP2)
                      or any(lo <= address and end <= hi for lo, hi in allowed)):
                foreign.append(hex(address))

        for address in system:
            cpu.hook_add(UC_HOOK_CODE, instruction, begin=address, end=address)
        for address in invalidates:
            cpu.hook_add(UC_HOOK_CODE, invalidate, begin=address, end=address)
        cpu.hook_add(UC_HOOK_CODE, sha256_ce, begin=table['storage_sha256_ce'], end=table['storage_sha256_ce'])
        cpu.hook_add(UC_HOOK_CODE, stage2, begin=table['a733_stage2_main'], end=table['a733_stage2_main'])
        stubs = [('a733_stage2_remote_writers_excluded', 1), ('a733_stage2_cpu_cache_owned', 1)]
        if gate is None: stubs += [('a733_stage2_gate_entry', 0), ('a733_stage2_reset_policy', 0)]
        elif not handoff: cpu.hook_add(UC_HOOK_CODE, lambda u, a, sz, c: (
                               enter_hit.append(a), terminal_state.append((values['sctlr_el3'], values['cptr_el3'],
                                                                         invalidated[0])), u.emu_stop()),
                           begin=table['enter'], end=table['enter'])
        for symbol, granted in stubs:
            cpu.hook_add(UC_HOOK_CODE, prerequisite, user_data=granted, begin=table[symbol], end=table[symbol])
        cpu.hook_add(UC_HOOK_CODE, loaded, begin=RAM, end=0x46ffffff)
        cpu.hook_add(UC_HOOK_MEM_WRITE, write)
        cpu.hook_add(UC_HOOK_MEM_READ, aligned)
        start = table['a733_cold_vectors'] + 512 if vector else 0x47000000
        cpu.emu_start(start, 0, count=60000000)
        assert (stops or enter_hit or entered) and not foreign and not unaligned, (
            name, stops, entered, foreign[:4], unaligned[:4])
        assert bytes(cpu.mem_read(0x47000000, len(inherited))) == inherited
        # SCTLR_EL3 changes only in its I bit, on then off around each load, with CPTR_EL3.TFP cleared for the load and
        # CPTR_EL3 then restored. At the OS entry, the ROM return and every park the instruction cache is off and was
        # invalidated after the last SCTLR_EL3 write, and CPTR_EL3 is as found; a stuck I bit must stop the boot first.
        modes = [c for c in controls if c[0] in ('sctlr_el3', 'cptr_el3')]
        assert modes == [['cptr_el3', CPTR_ENTRY & ~TFP], ['sctlr_el3', entry_sctlr | ICACHE], ['sctlr_el3', entry_sctlr],
                         ['cptr_el3', CPTR_ENTRY]] * (len(modes) // 4), (name, modes)
        if stops:
            terminal_state.append((values['sctlr_el3'], values['cptr_el3'], invalidated[0]))
        if variant == 'icache-stuck':
            assert modes and not enter_hit and terminal_state[-1][0] & ICACHE, (name, terminal_state)
        else:
            assert terminal_state and all(state == (entry_sctlr, CPTR_ENTRY, True) for state in terminal_state), (
                name, terminal_state)
            assert not entry_sctlr & 0x1005
        if values['id_aa64isar0_el1'] >> 12 & 15 == 0:
            assert ce_blocks == [0, 0], (name, ce_blocks)
        if entered:
            assert handoff and entered == [RAM], (name, entered)
        if gate is not None and not gate.get('enters'):  # Refused states change nothing.
            assert not enter_hit, name
        if gate is not None and not (gate.get('consumed') or gate.get('clear_fails')):
            assert not wlog and not board.gp2_writes, (name, wlog, board.gp2_writes)
        if gate is not None and gate.get('consumed'):
            # Restart first, then the clear, both before the first card read; one restart
            # follows every card read, so the 16 s interval cannot expire during a load.
            policy = 0xb0070c02 if gate.get('handoff') else 0
            writes = [(0, 0)] + ([(policy, len(card.reads))] if policy else [])
            assert wlog[0][:3] == (0x0c, 0x14af, 0) and board.gp2_writes == writes, (name, wlog, board.gp2_writes)
            assert all(w[:2] == (0x0c, 0x14af) for w in wlog), (name, wlog)
            total = len(card.reads)
            assert total >= 3 and {w[2] for w in wlog} >= set(range(0, total + 1)), (name, total, wlog)
            assert wdt[0x14] == 0xb1 and wdt[0x10] == 1 and wdt[0x18] == 2 and board.values[GP2] == policy
        if gate is not None and gate.get('clear_fails'):
            assert [w[:3] for w in wlog] == [(0x0c, 0x14af, 0)] and board.gp2_writes == [(0, 0)], (name, wlog)
        # The progress words (boot/a733/stage2/marks.h): the tag and step 1 once stage 2 runs, every step in order,
        # and the SD admission snapshot naming the check that refused boot0's state.
        words = dict(board.marks)
        steps = [marks_rule.step(v) for a, v in board.marks if a == marks_rule.LAST]
        if vector:
            assert words[marks_rule.FAULT] == marks_rule.EXCEPTION | 4 and words[marks_rule.ESR] == 0x96000010, (name, words)
            assert words[marks_rule.FAR] == 0xdead0000 and words[marks_rule.ELR] == table['a733_stage2_main'] & 0xffffffff
        elif cold_at_entry:
            tag = BOOT0_STATE[marks_rule.TAG] if entered else marks_rule.TAG_VALUE
            assert words.get(marks_rule.TAG) == tag and steps and steps[0][0] == 1, (name, steps, board.marks)
            assert [n for n, _ in steps] == sorted(n for n, _ in steps), (name, steps)
        if refused_check is not None:
            assert words[marks_rule.SNAPSHOT] >> 16 & 0xff == refused_check, (name, hex(words[marks_rule.SNAPSHOT]))
        if handoff:
            assert entered and not card.owner and not card.dma, name
            report = bytes(cpu.mem_read(0x47008200, 512))
            assert struct.unpack_from('<4Q', report) == (REPORT_MAGIC, 1, 512, 6)
            assert report[192:320] == previous and not any(cpu.mem_read(0x42000000, 8)), name
            contract = struct.unpack('<28Q', cpu.mem_read(0x42004000, 224))
            order = [s for n, s in steps if n == 8]
            status, entry, selected, generation = struct.unpack_from('<4Q', report, 24)
            assert (selected, generation, order) == expected and status == 6 and entry == RAM, (name, steps)
            assert struct.unpack_from('<Q', report, 368)[0] == gate_record
            attempt, unit, *identity = struct.unpack_from('<2Q4I', report, 400)
            assert attempt == gate['handoff'] and unit == 8192 and identity == card.cid
            assert contract[:3] == (0x415337334f534331, 3, 224)
            assert contract[3] == struct.unpack_from('<Q', report, 112)[0] and contract[4] == generation
            assert contract[18] == policy and contract[25:] == ((attempt, selected, attempt ^ (2**64 - 1)) if attempt else (0, 0, 0))
            digests = b''.join(card_bytes[s*512+480:s*512+512] for s,_ in card.reads[1::-1])
            assert report[432:496] == (digests if attempt else bytes(64))
            for first_sector, size, address in header_extents(card_bytes, card.reads[selected][0]):
                offset = first_sector * 512
                assert cpu.mem_read(address, size) == card_bytes[offset:offset + size], (name, hex(address))
            result = dict(case=name, card_reads=len(card.reads), loaded=order, selected=selected, attempt=attempt)
            cases.append(result)
            return result
        if enter_hit:
            assert gate.get('enters'), name
            assert steps[-1][0] == 0x0a, (name, steps)
            report = bytes(cpu.mem_read(0x47008200, 512))
            assert struct.unpack_from('<Q', report, 368)[0] == gate_record, name
            result = {'case': name, 'entered_image_step': True, 'card_reads': len(card.reads),
                      'final_dmac': hex(card.dmac_values[-1]),
                      'wdt_writes': [[hex(o), hex(v), r] for o, v, r, _ in wlog]}
            cases.append(result)
            return result
        cold_report = bytes(cpu.mem_read(0x47008000, 512))
        report = bytes(cpu.mem_read(0x47008200, 512))
        # Admission writes only PF6 and the SMHC0 module clock, in order, and
        # samples card detection only after the PF6 pull-up has settled.
        observed=[w[:2] for w in board.writes]
        initial=expect_writes if isinstance(expect_writes,list) else SELECTED
        if expect_writes:
            assert observed[:len(initial)]==initial[:len(observed)],(name,observed)
            extra=observed[len(initial):]
            sequence=[(SMHC0_CLK,0x11d),(SMHC0_CLK,0x01000003),
                      (SMHC0_CLK,0x81000003),(SMHC0_CLK,0x01000003)]
            assert extra==sequence[:len(extra)],(name,observed)
            if board.detect_reads and len(board.writes)>1 and not isinstance(expect_writes,list):
                assert board.detect_reads[0]-board.writes[1][2]>=SETTLE_TICKS,name
        else:
            assert not board.writes and not board.detect_reads,(name,board.writes)
        result = {'case': name, 'stops': stops, 'controls': controls, 'card_accesses': card.accesses,
                  'card_writes': card.writes, 'card_reads': len(card.reads),
                  'board_writes': [[hex(a), hex(v)] for a, v, _ in board.writes],
                  'detect_samples': len(board.detect_reads),
                  'counter_samples': (values['cntpct_el0'] - 24000123) // counter_step if counter_step else None}
        if expected is None:  # Refused before stage-2 storage or the loader.
            status = struct.unpack_from('<Q', cold_report, 24)[0]
            assert stops == ['wfe'] and card.accesses == 0
            assert report == b'\xa5' * 512 and not any(c[0] == 'rmr_el3' for c in controls)
            result['cold_status'] = status if cold_report[:8] != b'\xa5' * 8 else None
            cases.append(result)
            return result
        assert struct.unpack_from('<4Q', cold_report) == (COLD_MAGIC, 1, 512, 1)
        assert cold_at_entry == [cold_report], name
        fields = struct.unpack_from('<16Q', report)
        per_slot = [struct.unpack_from('<4Q', report, 128 + 32 * s) for s in range(2)]
        status, detail, selected, generation = fields[3], fields[4], fields[5], fields[6]
        assert fields[:3] == (REPORT_MAGIC, 1, 512) and report_writes[-1] == 0x47008200
        assert not any(report[192:320]) and not any(report[400:]) and not any(report[112:128])
        # reserved1[24..25]: the counter after the slot headers and the SHA-256 time as a duration.
        tl_hdr, tl_hash = struct.unpack_from('<2Q', report, 384)
        if status == 1:
            if counter_step:
                assert fields[8] < tl_hdr and 0 < tl_hash and tl_hdr + tl_hash < fields[9], (
                    name, fields[8], tl_hdr, tl_hash, fields[9])
            else:
                assert fields[8] <= tl_hdr and tl_hdr + tl_hash <= fields[9]
        elif status in (3, 4):
            assert (fields[8] < tl_hdr < fields[9] if counter_step else fields[8] <= tl_hdr <= fields[9]), (
                name, fields[8], tl_hdr, fields[9])
            assert tl_hash == 0, (name, tl_hash)
        elif status == 5:
            assert tl_hdr == 0 and tl_hash == 0, (name, tl_hdr, tl_hash)
        # reserved1[23]: the TAG word as stage 2 read it at entry (the card gate's boot-loop times).
        assert struct.unpack_from('<Q', report, 376)[0] == board.values[0x07090100], name
        assert struct.unpack_from('<Q', report, 368)[0] == gate_record, name
        sd=struct.unpack_from('<6Q',report,320)
        if status==11:
            assert stops==['wfe'] and not any(c[0]=='rmr_el3' for c in controls)
            assert not sd[4] and not entered
        else:
            assert controls[-1] == ['rmr_el3', 2] and stops == ['wfi']
            assert struct.unpack('<2I', cpu.mem_read(0x08001004, 8)) == (0x20, 0)
        if status in (1,3,4):
            assert list(zip(card.commands, card.commands[1:])).count((55, 13)) == 1
            assert card.reads[:2] == [(49152 if max(au) == 10 else 8192, 1), (16384, 1)]
            assert sd[:2]==(1,50000000) and sd[4]==1 and card.owner is None
            assert len(card.dma_events)==2*len(card.reads) and sd[5]==len(card.dma_events)
            assert card.reg[0xc//4]==1 and card.reg[0x4//4]==0 and not board.values[SMHC0_CLK]&(1<<31)
            assert 11 not in card.commands and 19 not in card.commands and 6 in card.commands
        result['sd']=sd;result['dma_events']=card.dma_events
        if status==1 and selected==1:
            assert all(bytes(cpu.mem_read(a,1))==bytes([v]) for a,v in canaries.items())
            result['tail_canaries']=True
        result['retained_dma']=card.owner is not None
        assert fields[8] < fields[9] if counter_step else fields[8] == fields[9]
        result.update({'status': status, 'detail': detail, 'mmc_error': fields[10],
                       'selected': 'AB'[selected] if selected < 2 else None, 'generation': generation,
                       'slots': {s: {'header': HEADER_STATES.get(r[0], r[0]), 'generation': r[1],
                                     'load': LOAD_STATES[r[2]], 'extent': r[3]}
                                 for s, r in zip('AB', per_slot)},
                       'report_sha256': hashlib.sha256(report).hexdigest()})
        assert (status, result['selected']) == expected[:2], (name, result)
        assert words[marks_rule.FAULT] == marks_rule.FINISH | (status << 8 | detail if status in (11, 12) else status), (
            name, hex(words[marks_rule.FAULT]))
        result['marks'] = [[hex(a), hex(v)] for a, v in board.marks]
        result['sha256_instruction_blocks'] = ce_blocks
        if status == 1:
            assert fields[7] == CARD_SECTORS and detail == 0x41000000
            for e in headers[result['selected']]['extents'] if not extra_extents else []:
                assert bytes(cpu.mem_read(e['load'], e['bytes'])) == payloads[e['name']], (name, e)
            loaded_extents = header_extents(card_bytes, card.reads[selected][0])
            for first, size, load in loaded_extents:
                assert bytes(cpu.mem_read(load, size)) == bytes(card_bytes[first * 512:first * 512 + size]), (name, hex(load))
            # Every whole block of an 8-byte aligned extent goes through the SHA-256 instructions when the core has
            # them; a misaligned extent and every tail take the C path.
            whole = sum(size // 64 for _, size, load in loaded_extents if not load % 8)
            crypto = values['id_aa64isar0_el1'] >> 12 & 15 != 0
            assert ce_blocks[selected] == (whole if crypto else 0), (name, ce_blocks, whole)
        if expected[2]:
            # The host tool's selection must agree with the loader on the same bytes.
            path = args.output / (name + '.img')
            path.write_bytes(card_bytes)
            fd = os.open(path, os.O_RDONLY)
            try:
                host = slots.public(slots.inspect(fd, CARD_SECTORS))
            finally:
                os.close(fd)
            path.unlink()
            assert host['selected'] == result['selected'], (name, host)
            for s in 'AB':
                assert {k: host['slots'][s][k] for k in ('header', 'generation', 'load', 'extent')} \
                    == result['slots'][s], (name, s, host['slots'][s], result['slots'][s])
            result['host_tool_agrees'] = True
        cases.append(result)
        (args.output/(name+'.json')).write_text(json.dumps(result,indent=2)+'\n')
        return result

    if args.sd_extra:
        if not args.case or 'stop-stuck' in args.case:
            failed=run('stop-stuck',image(both),(11,'B',False),variant='stop-stuck')
            assert not failed['retained_dma'] and failed['card_reads']==6,failed
        if not args.case or 'direct-tail-canaries' in args.case:
            run('direct-tail-canaries',image(both),(1,'B',True))
        for variant in ('counter-late-stall','lifetime-expired'):
            if args.case and variant not in args.case: continue
            failed=run(variant,image(both),(11,None,False),variant=variant)
            assert failed['retained_dma'] and failed['card_reads']==3,failed
        for name,kwargs in (('parent-changed',{'changed_after_reads':(3,CCU+0xa0,0xde106300)}),
                            ('irq-became-pending',{'changed_after_reads':(3,0x03400218,2)}),
                            ('card-removed-during-dma',{'removed_after_reads':3})):
            if args.case and name not in args.case: continue
            failed=run(name,image(both),(11,None,False),**kwargs)
            assert failed['retained_dma'] and failed['card_reads']==3 and failed['mmc_error']==SUNXI_MMC_ADMISSION,failed
    elif args.sd_only:
        run('direct-256-tail-unaligned',image(both),(1,'B',True))
        run('clean-digest-fallback',image(both,(extent('B',1)['first_sector'],7)),(1,'A',True))
        for variant in ('dma-error','reset-stuck','idle-stuck','chain-buffer'):
            failed=run(variant,image(both),(11,None,False),variant=variant)
            assert failed['retained_dma'] and failed['card_reads']<=1,failed
        for name,change in (('parent-unlocked',{CCU+0xa0:0xde106300}),
                            ('irq-pending',{0x03400218:2})):
            failed=run(name,image(both),(11,None,False),changes=change,expect_writes=False,refused_check=1 if name=='parent-unlocked' else 2)
            assert failed['card_accesses']==0 and failed['mmc_error']==SUNXI_MMC_ADMISSION
        failed=run('counter-stopped',image(both),(5,None,False),counter_step=0,expect_writes=False)
        assert failed['card_accesses']==0
    else:
        # The larger unit governs even in high-speed mode. Leave the newer B
        # header in place with its old payload outside the new B window.
        wide = image(both)
        moved = []
        for e in headers['A']['extents']:
            sector = 65536 + e['first_sector'] - 40960
            wide[sector * 512:sector * 512 + e['bytes']] = payloads[e['name']]
            moved.append(dict(e, first_sector=sector))
        wide[49152 * 512:49153 * 512] = slots.pack_header('A', 1, 0x41000000, moved, BUILD_ID)
        loaded = run('wide-slot-a', wide, (1, 'A', False), au=(9, 10), extra_extents=moved)
        assert loaded['slots']['B']['header'] == 'fields'
        for name, units in (('unknown-unit', (0, 0)), ('oversize-unit', (11, 9))):
            assert run(name, wide, (2, None, False), au=units)['card_reads'] == 0
        del wide
        header_b = slots.HEADER_SECTORS['B']
        admitted = run('slot-a-only', image(first), (1, 'A', True), refused_check=0)
        # boot0 writes 0x01155550 to the withstand mode register, which leaves PF adaptive (01); admission accepts it.
        run('pf-bank-adaptive', image(first), (1, 'A', True), changes={POW_MOD_SEL: 0x01155550}, refused_check=0)
        run('slot-b-newer', image(both), (1, 'B', True))
        # A core without the SHA-256 instructions hashes in C and reaches the same decisions.
        run('slot-b-newer-without-sha2', image(both), (1, 'B', True), registers={'id_aa64isar0_el1': ISAR0_PLAIN})
        run('slot-b-payload-digest-without-sha2', image(both, (extent('B', 1)['first_sector'], 7)), (1, 'A', True),
            registers={'id_aa64isar0_el1': ISAR0_PLAIN})
        run('slot-b-payload-digest', image(both, (extent('B', 1)['first_sector'], 7)), (1, 'A', True))
        run('slot-b-header-digest', image(both, (header_b, 16)), (1, 'A', True))
        run('slot-b-interrupted-before-header', image(interrupted), (1, 'A', True))
        run('no-valid-slot', image(first, (slots.HEADER_SECTORS['A'], 16)), (3, None, True))
        run('both-payloads-digest', image(both, (extent('A', 0)['first_sector'], 3),
                                          (extent('B', 0)['first_sector'], 3)), (4, None, True))
        forged = image(both)
        plan_data = headers['B']
        bad = [dict(e) for e in plan_data['extents']]
        bad[1]['load'] = 0x47000000 - 1024  # Asset would run into the monitor reservation.
        forged[header_b * 512:header_b * 512 + 512] = slots.pack_header('B', 2, 0x41000000, bad, BUILD_ID)
        run('slot-b-load-window', forged, (1, 'A', True))
        # The application image area: slot B's area extent loads at the area's base (slot-b-newer above). An area extent
        # that leaves the area, or one that overlaps another extent, makes the header 'fields' and the loader falls back
        # to slot A.
        area = [e for e in plan_data['extents'] if e['kind'] == slots.AREA]
        assert len(area) == 1 and area[0]['load'] == slots.AREA_BASE and area[0]['bytes'] == len(payloads['area2'])
        # Two more area extents, each a run of the area's load segments, at free sectors of slot B's allocation: with the
        # image, two assets and slot B's area extent they fill the header's six extents. The second loads 3
        # bytes past an 8-byte boundary, so it goes through the bounce buffer and its blocks take the C path.
        free = max(e['first_sector'] + (e['bytes'] + 511) // 512 for e in plan_data['extents'])
        runs = []
        for index, (size, offset) in enumerate(((131072 + 4097, 0), (777, 3))):
            data = bytes((i * 29 + index * 7 + i // 509) & 255 for i in range(size))
            runs.append(dict(name='area2-run%d' % index, first_sector=free + 8, bytes=size, kind=slots.AREA,
                             load=slots.AREA_BASE + ((2 + index) << 20) + offset, sha256=hashlib.sha256(data).hexdigest(),
                             data=data))
            free += 8 + (size + 511) // 512
        kept = [e for e in plan_data['extents'] if e['name'] not in ('asset2c', 'asset2d')]
        assert sorted(e['kind'] for e in kept + runs) == [slots.IMAGE, slots.ASSET, slots.ASSET] + [slots.AREA] * 3
        sparse = image(both)
        for e in runs:
            sparse[e['first_sector'] * 512:e['first_sector'] * 512 + e['bytes']] = e['data']
        for name, changed in (('slot-b-area-beyond', [dict(e, load=slots.AREA_LIMIT - 4096) if e['kind'] == slots.AREA else e
                                                      for e in plan_data['extents']]),
                              ('slot-b-area-below', [dict(e, load=slots.AREA_BASE - 4096) if e['kind'] == slots.AREA else e
                                                     for e in plan_data['extents']]),
                              ('slot-b-area-runs-overlap', kept + [runs[0], dict(runs[1], load=runs[0]['load'] + 4096)])):
            forged = bytearray(sparse)
            forged[header_b * 512:header_b * 512 + 512] = slots.pack_header('B', 2, 0x41000000, changed, BUILD_ID)
            assert run(name, forged, (1, 'A', True), extra_extents=runs)['slots']['B']['header'] == 'fields'
        # Three area extents load and verify. The host tool admits as many area extents as AREA_EXTENTS says (one
        # until it rises with this loader), so it is compared only once it admits them too.
        forged = bytearray(sparse)
        forged[header_b * 512:header_b * 512 + 512] = slots.pack_header('B', 2, 0x41000000, kept + runs, BUILD_ID)
        admitted = getattr(slots, 'AREA_EXTENTS', 1) >= 3
        loaded = run('slot-b-area-runs', forged, (1, 'B', admitted), extra_extents=runs)
        assert loaded['slots']['B']['header'] == 'valid' and loaded['sha256_instruction_blocks'][1] > 2048, loaded
        forged[(runs[0]['first_sector'] + 100) * 512 + 5] ^= 0x40
        failed = run('slot-b-area-runs-payload-digest', forged, (1, 'A', admitted), extra_extents=runs)
        assert failed['slots']['B']['load'] == 'digest' and failed['slots']['B']['extent'] == len(kept), failed
        # A pending header without the autonomous bit is malformed.
        for name, flags, expected in (('slot-b-autonomous-flag', 1, 'B'), ('slot-b-unknown-flag', 2, 'A')):
            flagged = image(both)
            flagged[header_b * 512:header_b * 512 + 512] = slots.pack_header('B', plan_data['generation'], plan_data['entry'],
                                                                             plan_data['extents'], BUILD_ID, flags)
            run(name, flagged, (1, expected, True))
        # The header's build ID goes into the OS contract, and the image refuses a contract without its own. A header
        # whose build ID is zero (a slot written before the header carried one) is 'fields', and slot A loads.
        unnamed = image(both)
        unnamed[header_b * 512:header_b * 512 + 512] = slots.pack_header('B', plan_data['generation'], plan_data['entry'],
                                                                         plan_data['extents'], bytes(32), slots.AUTONOMOUS)
        assert run('slot-b-no-build-id', unnamed, (1, 'A', True))['slots']['B']['header'] == 'fields'
        faulted = run('read-fault', image(both), (11, None, False),
                      fail_sector=extent('B', 0)['first_sector'])
        assert faulted['mmc_error'] == 6 and faulted['slots']['B']['load'] == 'read'
        # A PF6 left as an input with pull-up needs only the clock writes.
        run('pf6-already-input', image(both), (1, 'B', True), expect_writes=SELECTED[2:],
            changes={PF_CFG0: 0x00222222, PF_PUL0: 0x1555})
        # boot0 state that admission refuses before any write or SD command.
        for case, change, check in (('module-clock-gated', {SMHC0_CLK: 0x01000003}, 4),
                                    ('bus-reset-asserted', {SMHC0_BGR: 0x00000001}, 3),
                                    ('pf3-not-sdc0', {PF_CFG0: 0x0f223222}, 5),
                                    ('pf-pull-missing', {PF_PUL0: 0x551}, 6),
                                    ('pf6-output', {PF_CFG0: 0x01222222}, 5),
                                    ('pf-bank-1v8', {POW_VAL_SET_CTL: 0}, 7),
                                    ('pf-bank-mode-1v8', {POW_MOD_SEL: 3 << 10}, 7)):
            refused = run(case, image(both), (11, None, False), expect_writes=False, changes=change, refused_check=check)
            assert refused['mmc_error'] == SUNXI_MMC_ADMISSION and refused['card_accesses'] == 0, case
        for case, registers, check in (('controller-command-pending', {0x18: 1 << 31}, 8),
                                       ('internal-dma-enabled', {0x80: 1 << 7}, 10)):
            refused = run(case, image(both), (11, None, False), expect_writes=False, sdc0=registers, refused_check=check)
            assert refused['mmc_error'] == SUNXI_MMC_ADMISSION and not refused['card_writes'], case
        # No card: the writes happen, then card detection refuses.
        nocard = run('no-card', image(both), (11, None, False), present=False, refused_check=14)
        assert nocard['mmc_error'] == SUNXI_MMC_ADMISSION and not nocard['card_writes']
        # A gated module clock that does not read back stops admission at that write.
        stuck = run('module-clock-not-read-back', image(both), (11, None, False), expect_writes=True,
                    stuck=(SMHC0_CLK,), refused_check=12)
        assert stuck['mmc_error'] == SUNXI_MMC_ADMISSION and len(stuck['board_writes']) == 3
        assert not stuck['card_writes']
        # Two header reads and the first slot B chunk, then card-detect reports no card.
        removed = run('card-removed', image(both), (11, None, False), removed_after_reads=3)
        assert removed['mmc_error'] == SUNXI_MMC_ADMISSION and removed['card_reads'] == 3
        assert removed['slots']['B']['load'] == 'read' and removed['slots']['A']['load'] == 'none'
        # Another writer restores a transfer clock after the same reads.
        changed = run('module-clock-changed', image(both), (11, None, False),
                      changed_after_reads=(3, SMHC0_CLK, 0x8000011d))
        assert changed['mmc_error'] == SUNXI_MMC_ADMISSION and changed['card_reads'] == 3
        stopped = run('counter-stopped', image(both), (5, None, False), counter_step=0, expect_writes=False)
        assert stopped['card_accesses'] == 0
        # The card first stage's cold state (WDT0 at 0xb1 with configuration 1 and
        # output 2, GP2 holding its record): consumed at entry, then the unstubbed
        # reset policy and entry state admit the load and the loader reaches enter().
        armed = dict(mode=0xb1, config=1, output=2)
        # Same card after a clean trial request, an interrupted candidate load
        # and an unconfirmed reset. The gate consumes the request before boot0.
        pending = image(both)
        for i, slot in enumerate('AB'):
            pos = slots.HEADER_SECTORS[slot] * 512
            pending[pos:pos+512] = slots.pack_header(slot, i+1, RAM, headers[slot]['extents'], BUILD_ID,
                                                     slots.AUTONOMOUS | (slots.PENDING if i else 0))
        attempt = 0x123456789abcdef0
        cid = [0x12345678 + i for i in range(4)]
        def trial(name, copied, result, request=0x0c028500, identity=cid):
            key = hashlib.sha256(struct.pack('<4I3Q', *identity, 1, 2, attempt)).digest()
            rtc = {marks_rule.SNAPSHOT: attempt & 0xffffffff, marks_rule.FAR: attempt >> 32,
                   marks_rule.ESR: int.from_bytes(key[:4], 'little'), marks_rule.ELR: int.from_bytes(key[4:8], 'little'),
                   0x02002e00: 0}
            policy = dict(gp2=request, **armed, consumed=True)
            if result:
                policy['handoff'] = attempt if result[0] else 0
            return run(name, copied, result or (4, None, False), gate=policy, gate_record=request, changes=rtc)
        trial('trial-handoff', pending, (1, 2, [0, 1]))
        fallback = (0, 1, [0])
        normal = trial('trial-unconfirmed-reboot', pending, fallback, request=0x0c0290b1)
        swapped = trial('trial-changed-card', pending, fallback, identity=[cid[0]^1, *cid[1:]])
        assert normal['card_reads'] == swapped['card_reads']
        shared = bytearray(pending)
        moved = [dict(headers['B']['extents'][0], first_sector=40960 + 2048)]
        shared[pos:pos+512] = slots.pack_header('B', 2, RAM, moved, BUILD_ID, slots.AUTONOMOUS | slots.PENDING)
        trial('trial-shared-fallback-unit', shared, fallback)
        del shared
        # A corrupt candidate overwrites part of the verified fallback before
        # its digest fails. Require the reloaded fallback bytes at OS entry.
        damaged = bytearray(pending)
        damaged[extent('B', 1)['first_sector']*512] ^= 1
        trial('trial-corrupt-candidate', damaged, (0, 1, [0, 1, 0]))
        pending[extent('A', 0)['first_sector']*512] ^= 1
        bad = trial('trial-corrupt-fallback', pending, None)
        assert bad['slots']['A']['load'] == 'digest' and bad['slots']['B']['load'] == 'none'
        del damaged, pending
        for case, record in (('gate-cold', 0x0c0280b1), ('gate-cold-once', 0x0c0290b1), ('gate-cold-mode-0', 0x0c028000)):
            loaded = run(case, image(both), None, gate=dict(gp2=record, **armed, consumed=True, enters=True),
                         gate_record=record)
            # The card stop read DMAC 0x200 (burst length only) and entered, as 3-3's boot-once run would have
            # (entry 1796766276219039595-2eb811dd parked at LAST 0x0c030a01 when the stop required DMAC to read 0).
            assert loaded['card_reads'] >= 3 and loaded['final_dmac'] == '0x200', case
        # An instruction cache left on after the load: the entry state check refuses it, and the boot returns to FEL
        # with the slot loaded (status 1) instead of entering the image.
        stuck = run('gate-cold-once-icache-left-on', image(both), (1, 'B', False), variant='icache-stuck',
                    gate=dict(gp2=0x0c0290b1, **armed, consumed=True), gate_record=0x0c0290b1)
        assert stuck['detail'] == 0x41000000 and not stuck.get('entered_image_step'), stuck
        # State (a): WDT0 disarmed and GP2 zero; nothing is written before enter().
        run('gate-absent-disarmed', image(both), None, gate=dict(gp2=0, mode=0, config=0, output=0, enters=True))
        # The clear does not read back: refused after one restart and one clear, before any card access.
        failed = run('gate-clear-not-read-back', image(both), (7, None, False), expect_writes=False, stuck=(GP2,),
                     gate=dict(gp2=0x0c0280b1, **armed, clear_fails=True), gate_record=0)
        assert failed['card_reads'] == 0 and failed['detail'] == 5 and failed['card_accesses'] == 0
        # Rejected states: no watchdog or GP2 write, and the loaded slot is not entered.
        for case, state in (('gate-warm', dict(gp2=0x0c02c0b1, **armed)),
                            ('gate-unmarked', dict(gp2=0x0c02a0b1, **armed)),
                            ('gate-refused-step', dict(gp2=0x0c0281b1, **armed)),
                            ('gate-refused-step-high', dict(gp2=0x0c028ab1, **armed)),
                            ('gate-cold-bit-clear', dict(gp2=0x0c0200b1, **armed)),
                            ('gate-vendor-request', dict(gp2=0x5aa5a55a, **armed)),
                            ('gate-request-record', dict(gp2=0x0c0248b1, **armed)),
                            ('gate-boot-once-value', dict(gp2=0xb0070c02, **armed)),
                            ('gate-wdt-0x41-gp2-zero', dict(gp2=0, mode=0x41, config=1, output=2)),
                            ('gate-wdt-0xb1-gp2-zero', dict(gp2=0, **armed)),
                            ('gate-wdt-config-2', dict(gp2=0x0c0280b1, mode=0xb1, config=2, output=2)),
                            ('gate-wdt-output-1', dict(gp2=0x0c0280b1, mode=0xb1, config=1, output=1))):
            refused = run(case, image(both), (1, 'B', False), gate=state)
            assert refused['detail'] == 0x41000000, (case, refused['detail'])
        run('wrong-el-parks', image(both), None, registers={'currentel': 4}, expect_writes=False)
        run('exception-parks', image(both), None, vector=True, expect_writes=False)
        assert cases[-1]['cold_status'] == 3 and cases[-2]['cold_status'] is None
    assert cases and (not args.case or {c['case'] for c in cases}==set(args.case))
    result = {'passed': True, 'physical_access': False, 'physical_boot_qualified': False,
              'monitor_sha256': hashlib.sha256(raw).hexdigest(),
              'inherited_monitor_sha256': hashlib.sha256(inherited).hexdigest(),
              'predecessor': predecessor, 'cases': cases,
              'limitations': [
                  'System registers, the 24 MHz counter, the SD controller and card, and the SMHC0 clock, bus and PF bank registers left by boot0 are modeled; the boot0 module clock value is representative, not measured.',
                  'The card supply is not modeled: admission relies on boot0 having read this card, which no model establishes.',
                  'Execution stops at or before OS entry. Remote-writer exclusion, memory ownership and the cold ROM return remain unqualified.',
                  'Card images are sparse ordinary files written by tools/boot-slots.py; no card or block device was opened.']}
    # The rule this model applies to RTC writes refuses GP2, the marker and anything outside 0x100..0x11c.
    result['rtc_rule_negative_cases'] = marks_rule.negative_cases()
    (args.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print('PASS stage-2 monitor:', len(cases), 'instruction-model cases and',
          len(result['rtc_rule_negative_cases']), 'RTC rule negative cases')


if __name__ == '__main__':
    main()
