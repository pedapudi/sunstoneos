#!/usr/bin/env python3
"""Check the linked integrated OS image's EL3 identity hook (apps/os/identity.c).

Only board_identity_prepare executes, under unicorn; the exception level, SCTLR_EL3, the SID block and the cache
publication are modeled. The hook runs once at EL3 before the MMU and caches are on, reads the chip's four SID words
(which the radio owner derives the module's addresses from), publishes the 24-byte record and marks it read:

- at EL3 with the MMU and data cache off it reads the four words and publishes the record once; a second call
  publishes nothing and returns 0;
- at another exception level, or with SCTLR_EL3.M or .C set, it reads and publishes nothing;
- a publication that fails leaves the record unmarked and returns 0.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ
from elf_segments import load_segments
from harness import machine as harness_machine, map_segments
from unicorn import arm64_const as reg
GATE_RUNS = [
    ['--build', '{build:sup}', '--output', '{output}'],
]

SID_WORDS = (0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00)
DEADLINE = 100000


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True, help='configured and built OS build directory')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    image = args.build / 'sunstone-a733-os.elf'
    config = json.loads((args.build / 'os-image/link-check.json').read_text())
    radio = config.get('radio', False)
    assert radio, 'every OS image links the radio station'
    with image.open('rb') as source:
        elf = ELFFile(source)
        segments = load_segments(elf)
        symbols = {}
        for s in elf.get_section_by_name('.symtab').iter_symbols():
            if s['st_value'] and s['st_info']['type'] == 'STT_FUNC':
                symbols.setdefault(s.name, []).append((s['st_value'], s['st_size']))

    def symbol(name):
        assert len(symbols.get(name, [])) == 1, name
        return symbols[name][0][0]
    entry = symbol('board_identity_prepare')
    length = symbols['board_identity_prepare'][0][1]
    publish_symbol = symbol('a733_cpu_coherence_publish')
    record_address = None
    for s in ELFFile(image.open('rb')).get_section_by_name('.symtab').iter_symbols():
        if s.name == 'identity' and s['st_info']['type'] == 'STT_OBJECT' and s['st_size'] == 24:
            assert record_address is None, 'two identity records'
            record_address = s['st_value']
    assert record_address, 'the image has no identity record'

    def run(calls_made=1, el=12, sctlr=0, published=1):
        cpu = harness_machine()
        map_segments(cpu, segments, extra=((0x50000000, 0x100000), (0x03006000, 0x1000)))
        cpu.mem_write(0x03006200, struct.pack('<4I', *SID_WORDS))
        reads = {}
        for insn in Cs(CS_ARCH_ARM64, CS_MODE_ARM).disasm(bytes(cpu.mem_read(entry, length)), entry):
            if insn.mnemonic == 'mrs':
                target, name = insn.op_str.lower().split(', ')
                assert name in ('currentel', 'sctlr_el3'), name
                reads[insn.address] = (getattr(reg, 'UC_ARM64_REG_' + target.upper()), el if name == 'currentel' else sctlr)
        sid_reads, calls, returned = [], [], []

        def ret(value):
            cpu.reg_write(reg.UC_ARM64_REG_X0, value)
            cpu.reg_write(reg.UC_ARM64_REG_PC, cpu.reg_read(reg.UC_ARM64_REG_LR))

        def hook(machine, address, size, unused):
            if address == 0x500ff000:
                returned.append(cpu.reg_read(reg.UC_ARM64_REG_X0))
                if len(returned) < calls_made:
                    cpu.reg_write(reg.UC_ARM64_REG_X0, DEADLINE)
                    cpu.reg_write(reg.UC_ARM64_REG_PC, entry)
                else:
                    cpu.emu_stop()
            elif address in reads:
                target, value = reads[address]
                cpu.reg_write(target, value)
                cpu.reg_write(reg.UC_ARM64_REG_PC, address + 4)
            elif address == publish_symbol:
                calls.append(tuple(cpu.reg_read(reg.UC_ARM64_REG_X0 + n) for n in range(3)))
                ret(published)

        def read(machine, access, address, size, value, unused):
            sid_reads.append(address)
        cpu.hook_add(UC_HOOK_CODE, hook)
        cpu.hook_add(UC_HOOK_MEM_READ, read, begin=0x03006200, end=0x0300620f)
        cpu.reg_write(reg.UC_ARM64_REG_X0, DEADLINE)
        cpu.reg_write(reg.UC_ARM64_REG_SP, 0x500f0000)
        cpu.reg_write(reg.UC_ARM64_REG_LR, 0x500ff000)
        cpu.emu_start(entry, 0, count=1000000)
        marked, *words = struct.unpack('<Q4I', bytes(cpu.mem_read(record_address, 24)))
        return calls, returned, sid_reads, marked, tuple(words)

    cases = []
    calls, returned, sid_reads, marked, words = run(calls_made=2)
    assert returned == [1, 0], returned
    assert sid_reads == [0x03006200 + 4 * i for i in range(4)], sid_reads
    assert calls == [(record_address, 24, DEADLINE)], calls
    assert marked == 1 and words == SID_WORDS, (marked, words)
    cases.append({'case': 'el3-once', 'publications': len(calls), 'second-call-refused': True})
    for name, el, sctlr in (('el1', 4, 0), ('el2', 8, 0), ('mmu-on', 12, 1), ('dcache-on', 12, 4)):
        calls, returned, sid_reads, marked, _ = run(el=el, sctlr=sctlr)
        assert returned == [0] and not calls and not sid_reads and not marked, (name, returned, calls, sid_reads, marked)
        cases.append({'case': name, 'refused': True})
    calls, returned, sid_reads, marked, _ = run(published=0)
    assert returned == [0] and len(calls) == 1 and not marked, (returned, calls, marked)
    cases.append({'case': 'publication-refused', 'marked': False})

    # Also check the EL3 card DRAM restore & boot timeline capture hook (apps/os/dram-restore.c).
    ddr_entry = symbol('board_dram_restore_prepare')
    ddr_length = symbols['board_dram_restore_prepare'][0][1]
    ddr_getter = symbol('board_dram_restore_decision')
    tl_getter = symbol('board_boot_timeline')
    tl_ready_fn = symbol('board_boot_timeline_ready')
    ddr_record, ddr_size = None, None
    for s in ELFFile(image.open('rb')).get_section_by_name('.symtab').iter_symbols():
        if s.name == 'dram_restore' and s['st_info']['type'] == 'STT_OBJECT':
            assert ddr_record is None, 'two dram_restore records'
            ddr_record, ddr_size = s['st_value'], s['st_size']
    assert ddr_record and ddr_size == 136, (ddr_record, ddr_size)

    TL_STRUCT = struct.Struct('<15Q')  # struct a733_boot_timeline in apps/os/boot-timeline.h
    assert TL_STRUCT.size == 120
    worker_stop = 0x8600020100000002

    def run_ddr(boot_source=1, sysctrl=2, sram_magic=0x43445231, sram_decision=0x01000001,
                tl_magic=0x42544c31, tl_gate=9888000, tl_enter=17544000, tl_ready=21648000,
                stg2_magic=0x4153373353544732, stg2_status=6, stg2_start=29592000, stg2_hdr=29784000,
                stg2_hash=29280000, stg2_end=147000000, stg2_armed=146999000,
                sd_timing=1, sd_hz=50000000, sd_bytes=10496000,
                res_start=190608000, el1_ready=191832000,
                calls_made=1, el=12, sctlr=0, published=1, gate_record=0x0c0280b1):
        cpu = harness_machine()
        map_segments(cpu, segments, extra=((0x50000000, 0x100000), (0x03000000, 0x1000),
                                           (0x00086000, 0x1000), (0x47008000, 0x1000)))
        cpu.mem_write(0x03000008, struct.pack('<I', sysctrl))
        cpu.mem_write(0x00086000, struct.pack('<2I', sram_magic, sram_decision))
        cpu.mem_write(0x00086080, struct.pack('<2I3Q', tl_magic, 0, tl_gate, tl_enter, tl_ready))
        # Stage-2 report at 0x47008200 (512 bytes = 64 u64 words).
        stg2 = [0] * 64
        stg2[:4] = stg2_magic, 1, 512, stg2_status
        stg2[5], stg2[6], stg2[14] = 1, 0x100000002, stg2_armed
        stg2[8], stg2[9] = stg2_start, stg2_end
        stg2[40], stg2[41], stg2[43] = sd_timing, sd_hz, sd_bytes
        stg2[46] = gate_record
        stg2[48], stg2[49] = stg2_hdr, stg2_hash
        cpu.mem_write(0x47008200, struct.pack('<64Q', *stg2))
        cpu.mem_write(0x42000008, struct.pack('<2Q', 146999000, 0x100000002))  # admitted epoch and generation
        # RESULT->start_counter at 0x42000000 + 48.
        cpu.mem_write(0x42000030, struct.pack('<Q', res_start))
        reads = {}
        for insn in Cs(CS_ARCH_ARM64, CS_MODE_ARM).disasm(bytes(cpu.mem_read(ddr_entry, ddr_length)), ddr_entry):
            if insn.mnemonic == 'mrs':
                target, name = insn.op_str.lower().split(', ')
                assert name in ('currentel', 'sctlr_el3'), name
                reads[insn.address] = (getattr(reg, 'UC_ARM64_REG_' + target.upper()), el if name == 'currentel' else sctlr)
        sram_reads, calls, returned = [], [], []

        def ret(value):
            cpu.reg_write(reg.UC_ARM64_REG_X0, value)
            cpu.reg_write(reg.UC_ARM64_REG_PC, cpu.reg_read(reg.UC_ARM64_REG_LR))

        def hook(machine, address, size, unused):
            if address == 0x500ff000:
                returned.append(cpu.reg_read(reg.UC_ARM64_REG_X0))
                if len(returned) < calls_made:
                    cpu.reg_write(reg.UC_ARM64_REG_X0, boot_source)
                    cpu.reg_write(reg.UC_ARM64_REG_X1, DEADLINE)
                    cpu.reg_write(reg.UC_ARM64_REG_X2, worker_stop)
                    cpu.reg_write(reg.UC_ARM64_REG_PC, ddr_entry)
                else:
                    cpu.emu_stop()
            elif address in reads:
                target, value = reads[address]
                cpu.reg_write(target, value)
                cpu.reg_write(reg.UC_ARM64_REG_PC, address + 4)
            elif address == publish_symbol:
                calls.append(tuple(cpu.reg_read(reg.UC_ARM64_REG_X0 + n) for n in range(3)))
                ret(published)

        def read(machine, access, address, size, value, unused):
            sram_reads.append(address)
        cpu.hook_add(UC_HOOK_CODE, hook)
        cpu.hook_add(UC_HOOK_MEM_READ, read, begin=0x00086000, end=0x0008609f)
        cpu.reg_write(reg.UC_ARM64_REG_X0, boot_source)
        cpu.reg_write(reg.UC_ARM64_REG_X1, DEADLINE)
        cpu.reg_write(reg.UC_ARM64_REG_X2, worker_stop)
        cpu.reg_write(reg.UC_ARM64_REG_SP, 0x500f0000)
        cpu.reg_write(reg.UC_ARM64_REG_LR, 0x500ff000)
        cpu.emu_start(ddr_entry, 0, count=1000000)
        if el1_ready:
            cpu.reg_write(reg.UC_ARM64_REG_X0, el1_ready)
            cpu.reg_write(reg.UC_ARM64_REG_SP, 0x500f0000)
            cpu.reg_write(reg.UC_ARM64_REG_LR, 0x500ff008)
            cpu.emu_start(tl_ready_fn, 0x500ff008, count=100000)
        # Call the EL1 getters to verify decision word and boot timeline.
        cpu.reg_write(reg.UC_ARM64_REG_SP, 0x500f0000)
        cpu.reg_write(reg.UC_ARM64_REG_LR, 0x500ff004)
        cpu.emu_start(ddr_getter, 0x500ff004, count=100000)
        got = cpu.reg_read(reg.UC_ARM64_REG_X0) & 0xffffffff
        out_buf = 0x500e0000
        cpu.reg_write(reg.UC_ARM64_REG_X0, out_buf)
        cpu.reg_write(reg.UC_ARM64_REG_SP, 0x500f0000)
        cpu.reg_write(reg.UC_ARM64_REG_LR, 0x500ff00c)
        cpu.emu_start(tl_getter, 0x500ff00c, count=100000)
        tl_rc = cpu.reg_read(reg.UC_ARM64_REG_X0) & 0xffffffff
        tl = TL_STRUCT.unpack(bytes(cpu.mem_read(out_buf, TL_STRUCT.size)))
        sram_after = struct.unpack('<I', bytes(cpu.mem_read(0x00086000, 4)))[0]
        tl_magic_after = struct.unpack('<I', bytes(cpu.mem_read(0x00086080, 4)))[0]
        stg2_magic_after = struct.unpack('<Q', bytes(cpu.mem_read(0x47008200, 8)))[0]
        return calls, returned, sram_reads, got, tl_rc, tl, sram_after, tl_magic_after, stg2_magic_after

    calls, returned, sram_reads, got, tl_rc, tl, sram_after, tl_magic_after, stg2_after = run_ddr(
        calls_made=2, sram_decision=0x02061106)
    assert returned == [1, 0] and got == 0x02061106 and sram_after == 0 and tl_magic_after == 0
    assert stg2_after == 0x4153373353544732  # 0x47008200 preserved for a733_fault_boot
    assert calls == [(ddr_record, ddr_size, DEADLINE)]
    assert tl_rc == 1 and tl == (1, 9888000, 17544000, 21648000, 29592000, 29784000,
                                 29280000, 147000000, 190608000, 191832000, 10496000, 50000000, 1, 0x100000002, worker_stop), tl
    cases.append({'case': 'dram-restore-and-timeline-card-captured-and-cleared', 'decision': hex(got)})

    calls, returned, sram_reads, got, tl_rc, tl, _, _, _ = run_ddr(
        sram_magic=0, sram_decision=0x12345678, tl_magic=0, stg2_magic=0, res_start=190608000, el1_ready=191832000)
    assert returned == [1] and got == 0 and tl_rc == 1
    assert tl[:8] == (0,) * 8 and tl[8] == 190608000 and tl[9] == 191832000 and tl[10:] == (0,) * 5
    cases.append({'case': 'dram-restore-card-stock-absent'})

    calls, returned, sram_reads, got, tl_rc, tl, _, _, _ = run_ddr(sysctrl=0)
    assert returned == [1] and got == 0 and not sram_reads and tl[1:4] == (0, 0, 0) and tl[8] == 190608000
    cases.append({'case': 'dram-restore-npu-sram-routing-skipped'})

    calls, returned, sram_reads, got, tl_rc, tl, sram_after, tl_magic_after, _ = run_ddr(boot_source=2)
    assert returned == [1] and got == 0 and not sram_reads and sram_after == 0x43445231 and tl_magic_after == 0x42544c31
    assert tl[:8] == (0,) * 8 and tl[8:10] == (190608000, 191832000) and not tl[-1]
    cases.append({'case': 'dram-restore-bench-boot-skipped'})

    _, _, _, _, _, tl, _, _, _ = run_ddr(stg2_armed=146998000)
    assert tl[4:8] == (0,) * 4 and tl[10:] == (0,) * 5
    cases.append({'case': 'previous-boot-same-generation-report-skipped'})

    _, _, _, _, _, tl, _, _, _ = run_ddr(gate_record=0x0c0290b1)
    assert tl[-2] == 0x100000002 and not tl[-1]
    cases.append({'case': 'forced-boot-skips-retained-stop'})

    for name, el, sctlr in (('el1', 4, 0), ('mmu-on', 12, 1), ('dcache-on', 12, 4)):
        calls, returned, sram_reads, got, tl_rc, tl, _, _, _ = run_ddr(el=el, sctlr=sctlr)
        assert returned == [0] and not calls and not sram_reads and got == 0 and tl_rc == 0 and not any(tl)
    cases.append({'case': 'dram-restore-el3-guards-enforced'})

    calls, returned, _, got, tl_rc, tl, _, _, _ = run_ddr(published=0)
    assert returned == [0] and len(calls) == 1 and got == 0 and tl_rc == 0 and not any(tl)
    cases.append({'case': 'dram-restore-publication-refused'})

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps({'passed': True, 'image_sha256': hashlib.sha256(image.read_bytes()).hexdigest(),
                                       'cases': cases, 'physical_access': False}, indent=2) + '\n')
    print('PASS OS identity, dram-restore & boot-timeline hooks: %d cases' % len(cases))


if __name__ == '__main__':
    main()
