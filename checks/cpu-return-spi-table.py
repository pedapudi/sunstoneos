#!/usr/bin/env python3
"""Execute ARM SPI return snapshots sized by the generated image route table.

GIC effects are modeled. The generated declarations and the monitor PTE loop
are compiled from current source; this does not qualify whole-boot cache or
physical security behavior.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shlex
import subprocess
from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP
from harness import Image, machine, save, environment

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{build:ret-radio-scan}', '--output', '{output}']]
CHECK_INPUTS = ['apps/os/cpu-return-spi.c', 'apps/os/cpu-return.h', 'apps/os/cpu-return-spi.h', 'apps/os/image-tables.c',
                'checks/cpu-return-spi-table.py', 'platform/a733-smp-cached/irq_table.h',
                'platform/a733-smp-cached/irq_table.c', 'platform/a733-smp-cached/memory.c',
                'platform/a733-smp-cached/link.ld', 'include/a733_cpu_continue.h']
GIC, MONITOR, TABLES = 0x03400000, 0x42000000, 0x421f0000


def compile_image(args, profile, mutant=None):
    where = args.output/(profile + ('-' + mutant if mutant else ''))
    where.mkdir()
    tables = (args.tree/'apps/os/image-tables.c').read_text()
    begin = tables.index('const struct a733_irq_route a733_irq_routes[]')
    end = tables.index('\n', tables.index('const unsigned os_return_irq_capacity=', begin))
    declaration = tables[begin:end]
    memory = (args.tree/'platform/a733-smp-cached/memory.c').read_text()
    start = memory.index('    for (unsigned i = 0; i < 512; ++i) {\n        uintptr_t a = 0x42000000')
    end_mapping = memory.index(';', memory.index('    a733_cached_el1_l2[16] = 0;', start))+1
    backing_start = memory.index('    const uintptr_t stack_backing = ')
    backing_end = memory.index('    if (a733_cpu_coherence_flush(stack_backing,', backing_start)
    mapping = memory[backing_start:backing_end] + memory[start:end_mapping]
    handlers = sorted(set(re.findall(r',\s*([A-Za-z_]\w*)\s*}', declaration)))
    fixture = ('#include "os.h"\n#include "irq_table.h"\n#include "a733_smp_placement.h"\n'
               '#include "cpu-return-runtime.h"\n#include "a733_cpu_continue.h"\n')
    fixture += '\n'.join('void '+name+'(void){}' for name in handlers) + '\n' + declaration + '\n'
    fixture += '''
#define MONITOR_DATA __attribute__((section(".bss.a733_smp_monitor")))
volatile struct qualification_report a733_qualification_report MONITOR_DATA;
const unsigned fixture_snapshot_bytes=sizeof(struct os_return_irq);
uint64_t fixture_time MONITOR_DATA;
uint64_t a733_smp_counter(void){return ++fixture_time;}
#define TABLE __attribute__((section(".bss.a733_cached_tables"),aligned(4096)))
uint64_t a733_cached_el3_l2[512] TABLE,a733_cached_el3_l3[512] TABLE;
/* Every OS image links the USB host's memory aliases, whose L3 tables the monitor mapping marks like the others. */
#if defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
#include "a733_usb_memory.h"
uint64_t a733_cached_usb_el1_l3[A733_USB_MEMORY_ALIAS_TABLES][512] TABLE;
#endif
uint64_t a733_cached_el1_l1[512] TABLE,a733_cached_el1_l2[512] TABLE;
unsigned char a733_cpu_el1_stacks[8*A733_CONTINUE_STACK_BYTES]
    __attribute__((section(".bss.a733_os_el1_stacks"), aligned(4096)));
extern unsigned char __tables_start[],__tables_end[];
#define BIT(n) (UINT64_C(1)<<(n))
void fixture_monitor_mapping(void){
''' + mapping + '\n}\n'
    (where/'fixture.c').write_text(fixture)
    command = next(row for row in json.loads((args.build/'compile_commands.json').read_text())
                   if row['file'].endswith('/apps/os/cpu-return-spi.c'))
    flags = list(command.get('arguments') or shlex.split(command['command']))
    compiler, flags = flags[0], flags[1:]
    # Keep the selected native ABI, dependency roots and generated runtime
    # header. Replace only the input/output and the selected route features.
    for option in ('-o', '-c'):
        index = flags.index(option)
        del flags[index:index+2]
    flags += ['-I'+str(args.tree/'apps/os'), '-I'+str(args.tree/'platform/a733-smp-cached'),
              '-USUNSTONE_A733_HW_FACTS', '-USUNSTONE_A733_OS_SD_WRITE',
              '-USUNSTONE_BOARD_USB2_IRQ']
    if 'usb' in profile:
        flags += ['-DSUNSTONE_BOARD_USB2_IRQ=1']
    source = args.tree/'apps/os/cpu-return-spi.c'
    if mutant in ('hardcap-four', 'stale-resave', 'usb0-level-refused'):
        text = source.read_text()
        if mutant == 'hardcap-four':
            old = 'a733_irq_route_count>os_return_irq_capacity'
            assert text.count(old) == 1
            text = text.replace(old, 'a733_irq_route_count>4u')
        elif mutant == 'stale-resave':
            assert text.count('saved_count=0;') == 1
            text = text.replace('saved_count=0;', '')
        else:
            # The return before the USB0 line was routed everywhere: every routed line's enable and pending bits refuse.
            old = 'return id==OS_USB0_INTID?1u<<(id%32):0;'
            assert text.count(old) == 1
            text = text.replace(old, 'return 0;')
        source = where/'cpu-return-spi-mutant.c'
        source.write_text(text)
    objects = []
    for index, unit in enumerate((source, args.tree/'platform/a733-smp-cached/irq_table.c', where/'fixture.c')):
        obj = where/(str(index)+'.o')
        subprocess.run([compiler, *flags, '-c', str(unit), '-o', str(obj)], check=True, env=environment())
        objects.append(obj)
    script = where/'link.ld'
    script.write_text('''ENTRY(os_cpu_return_spi_save)
SECTIONS {
 . = 0x41000000; .text : { *(.text*) }
 . = ALIGN(4096); .rodata : { *(.rodata*) }
 .monitor_bss 0x42005000 (NOLOAD) : ALIGN(128) { *(.bss.a733_smp_monitor) }
 .os_el1_stacks (NOLOAD) : ALIGN(4096) { *(.bss.a733_os_el1_stacks) }
 .tables 0x421f0000 (NOLOAD) : ALIGN(4096) { __tables_start = .; *(.bss.a733_cached_tables) __tables_end = .; }
 .bss 0x41200000 (NOLOAD) : { *(.bss*) *(COMMON) }
 /DISCARD/ : { *(.comment) *(.note*) }
}
''')
    output = where/'fixture.elf'
    linker = re.search(r'^CMAKE_LINKER:FILEPATH=(.+)$', (args.build/'CMakeCache.txt').read_text(), re.M)
    assert linker, 'The native build must declare its configured linker'
    subprocess.run([linker[1], '-T', str(script), '-o', str(output), *map(str, objects)],
                   check=True, env=environment())
    return output, hashlib.sha256(mapping.encode()).hexdigest(), hashlib.sha256(declaration.encode()).hexdigest()


def readonly_word(elf, symbols, name):
    symbol = symbols[name]
    section = elf.get_section(symbol['st_shndx'])
    offset = symbol['st_value']-section['sh_addr']
    return int.from_bytes(section.data()[offset:offset+4], 'little')


def run(path, profile, case):
    image = Image(path, {'qualification_report', 'os_return_irq'})
    with path.open('rb') as stream:
        elf = ELFFile(stream)
        symbols = {symbol.name: symbol for symbol in elf.get_section_by_name('.symtab').iter_symbols()}
        expected = readonly_word(elf, symbols, 'a733_irq_route_count')
        stride = readonly_word(elf, symbols, 'fixture_snapshot_bytes')
        snapshot = symbols['os_return_irq_saved']
        section = elf.get_section(snapshot['st_shndx'])
        assert snapshot['st_size'] == expected*stride and snapshot['st_value'] % 128 == 0
        assert section['sh_type'] == 'SHT_NOBITS' and section['sh_flags'] & 3 == 3
        assert MONITOR <= snapshot['st_value'] < snapshot['st_value']+snapshot['st_size'] < TABLES
        assert not elf.get_section(symbols['os_return_irq_capacity']['st_shndx'])['sh_flags'] & 1
        stack = symbols['a733_cpu_el1_stacks']
        stack_start, stack_end = stack['st_value'], stack['st_value'] + stack['st_size']
        assert MONITOR < stack_start < stack_end < TABLES and (stack_start | stack_end) % 4096 == 0
    u = machine()
    u.mem_map(0x41000000, 0x1400000)
    u.mem_map(GIC, 0x10000)
    for at, data in image.parts:
        if data:
            u.mem_write(at, data)
    def put(at, value, width=4):
        u.mem_write(at, int(value).to_bytes(width, 'little'))
    def get(at, width=4):
        return int.from_bytes(u.mem_read(at, width), 'little')
    count = image.address('a733_irq_route_count')
    capacity = image.address('os_return_irq_capacity')
    assert get(count) == get(capacity) == expected
    ids = [get(image.address('a733_irq_routes')+16*i, 2) for i in range(expected)]
    assert {35,71,97} <= set(ids)
    # Every OS image routes DMA0's line (143) to its one owner's handler (os_dma0_irq), and the radio module's line (194)
    # and UART1 (35) to the radio owner.
    assert 143 in ids and 194 in ids, (case, 'DMA0 or radio station line not routed')
    # Every image routes the USB0 line; the fixture's returning session grants no USB device, so no owner enables it.
    assert 188 in ids, (case, 'USB0 line not routed')
    # Every OS image links the GPU queue and routes its line.
    assert expected >= 5 and 95 in ids
    if 'usb' in profile:
        assert 187 in ids
    original = {}
    for ident in ids:
        for off in (0x80+ident//32*4, 0xd00+ident//32*4, 0xc00+ident//16*4, 0x400+ident//4*4):
            original[GIC+off] = 0xa5a50000 | off
        original[GIC+0x6000+ident*8] = 0x1234567800000000 | ident<<8
    for address, value in original.items():
        put(address, value, 8 if address >= GIC+0x6000 else 4)
    report = image.address('a733_qualification_report')
    put(report+image.layouts['qualification_report']['deadline'], 100000, 8)
    state = {'post_clean': False, 'writes': [], 'gic_reads': 0, 'fail_readback': False, 'held': None}
    def invoke(name):
        u.reg_write(UC_ARM64_REG_SP, 0x420e0000)
        u.reg_write(UC_ARM64_REG_LR, 0x423ff000)
        u.emu_start(image.address(name), 0x423ff000, count=1000000)
        assert u.reg_read(UC_ARM64_REG_PC) == 0x423ff000, (case, 'instruction budget')
        return u.reg_read(UC_ARM64_REG_X0)
    invoke('fixture_monitor_mapping')
    def monitor_pte(address):
        return get(image.address('a733_cached_el3_l3')+(address-MONITOR)//4096*8, 8)

    def device(address):
        if not MONITOR <= address < TABLES:
            return False
        pte = monitor_pte(address)
        return pte & 3 == 3 and pte & ((7<<2)|(1<<5)) == 0

    assert all(not monitor_pte(address) for address in range(stack_start, stack_end, 4096))
    assert device(stack_start-1) and device(stack_end)
    assert all(device(address) for address in (snapshot['st_value'], snapshot['st_value']+snapshot['st_size']-1,
                                               image.address('saved_count'), 0x420dfff0))
    assert not get(image.address('a733_cached_el1_l2')+16*8, 8)
    def write(uc, access, address, size, value, unused):
        if state['post_clean']:
            assert GIC <= address < GIC+0x10000 or device(address), ('post-clean Normal write', case, hex(address))
        if GIC <= address < GIC+0x10000:
            state['writes'].append((address, size, value))
            if 0x280 <= address-GIC < 0x300:
                target = address-0x80
                held = state['held']
                keep = 1<<(held%32) if held is not None and target == GIC+0x200+held//32*4 else 0
                put(target, get(target)&~(value&~keep))
    def read(uc, access, address, size, value, unused):
        if GIC <= address < GIC+0x10000:
            state['gic_reads'] += 1
            if state['fail_readback'] and address == GIC+0x80+ids[0]//32*4:
                put(address, get(address)^1)
    u.hook_add(UC_HOOK_MEM_WRITE, write)
    u.hook_add(UC_HOOK_MEM_READ, read)
    last = [ident for ident in ids if ident != 188][-1]
    usb0_enable = GIC+0x100+188//32*4
    # The boot ROM hands over with the USB0 line enabled: GICD_ISENABLER5 is 0x10000000 in all 1,398 return reports
    # (run/return-report.bin, the runtime's record of the ROM's enable words) in the board queue to 2026-12-13.
    put(usb0_enable, 1<<(188%32))
    def runtime_disable():
        # The runtime writes GICD_ICENABLER for every line after the save and before the restore.
        put(usb0_enable, get(usb0_enable) & ~(1<<(188%32)))
    if case in ('save-enabled', 'save-pending', 'save-active'):
        base = {'save-enabled':0x100, 'save-pending':0x200, 'save-active':0x300}[case]
        put(GIC+base+last//32*4, 1<<(last%32))
    if case == 'usb0-pending-save':
        # The ROM's MUSB may also hold its level line from before the boot: the save keeps that pending bit too.
        put(GIC+0x200+188//32*4, 1<<(188%32))
    invoke('os_cpu_return_spi_save')
    saved_count = image.address('saved_count')
    if case == 'usb0-pending-save':
        assert get(saved_count) == expected, (case, 'held line refused at save')
        return {'case':case, 'routes':expected, 'saved':True}
    if case == 'usb0-enabled-save':
        assert get(saved_count) == expected, (case, 'held line refused at save')
        return {'case':case, 'routes':expected, 'saved':True}
    if case == 'usb0-held':
        # usb0-held: in a returning lifetime no owner serves the MUSB, which stays as the boot ROM's FEL service left it.
        # A bus event during the session (the host suspending the idle link) raises its level line, INTID 188, after
        # the save; the distributor then shows the line pending again after every GICD_ICPENDR write. The return must
        # survive it with the line routed in every image.
        state['held'] = 188
        put(GIC+0x200+188//32*4, get(GIC+0x200+188//32*4) | 1<<(188%32))
        runtime_disable()
        result = invoke('os_cpu_return_spi_restore')
        assert result, (case, 'routed held line', 188 in ids, get(saved_count))
        return {'case':case, 'routes':expected, 'usb0_routed':188 in ids, 'restored':bool(result)}
    if case.startswith('save-'):
        assert get(saved_count) == 0 and not invoke('os_cpu_return_spi_restore'), (case, 'failed initial save accepted')
        return {'case':case, 'routes':expected, 'refused':True}
    assert get(saved_count) == expected, (case, 'declaration-sized save refused', expected)
    fields = image.layouts['os_return_irq']
    for index, ident in enumerate(ids):
        at = snapshot['st_value']+index*stride
        assert get(at+fields['intid']) == ident and get(at+fields['valid']) == 1
        assert get(at+fields['route'], 8) == original[GIC+0x6000+ident*8]
    if case in ('resave-overflow', 'resave-table', 'resave-enabled'):
        if case == 'resave-overflow':
            put(count, expected+1)
        elif case == 'resave-table':
            put(image.address('a733_irq_routes')+16, ids[0], 2)
        else:
            put(GIC+0x100+last//32*4, 1<<(last%32))
        invoke('os_cpu_return_spi_save')
        if case == 'resave-overflow':
            put(count, expected)
        if case == 'resave-enabled':
            assert all(not get(snapshot['st_value']+i*stride+fields['valid']) for i in range(expected))
        runtime_disable()
        restored = invoke('os_cpu_return_spi_restore')
        assert get(saved_count) == 0 and not restored, (case, 'old save survived refused re-save', restored)
        return {'case':case, 'routes':expected, 'refused':True}
    for address in original:
        put(address, 0, 8 if address >= GIC+0x6000 else 4)
    state['post_clean'] = True
    runtime_disable()
    if case == 'restore-control':
        put(GIC, 1<<31)
    elif case == 'restore-enabled':
        put(GIC+0x100+last//32*4, 1<<(last%32))
    elif case == 'restore-active-deadline':
        put(GIC+0x300+last//32*4, 1<<(last%32))
        put(report+image.layouts['qualification_report']['deadline'], 1, 8)
    elif case == 'restore-readback':
        state['fail_readback'] = True
    result = invoke('os_cpu_return_spi_restore')
    assert bool(result) == (case == 'success'), (case, result)
    if result:
        assert state['writes']
        for address, value in original.items():
            assert get(address, 8 if address >= GIC+0x6000 else 4) == value
    return {'case':case, 'routes':expected, 'restored':bool(result), 'device_writes':len(state['writes'])}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--tree', type=Path, default=ROOT)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    rows = []
    mapping_hash = table_hash = None
    cases = ('success', 'save-enabled', 'save-pending', 'save-active', 'resave-overflow',
             'resave-table', 'resave-enabled', 'restore-control', 'restore-enabled',
             'restore-active-deadline', 'restore-readback', 'usb0-held', 'usb0-pending-save', 'usb0-enabled-save')
    for profile in ('radio', 'usb-radio'):
        image, mapping_hash, table_hash = compile_image(args, profile)
        rows.extend(run(image, profile, case) for case in cases)
    rejected, mutants = [], {}
    for name, case in (('hardcap-four', 'success'), ('stale-resave', 'resave-table'), ('usb0-level-refused', 'usb0-held'),
                       ('usb0-level-refused', 'usb0-pending-save'), ('usb0-level-refused', 'usb0-enabled-save')):
        if name not in mutants:
            mutants[name] = compile_image(args, 'radio', name)[0]
        image = mutants[name]
        try:
            run(image, 'radio', case)
        except AssertionError as error:
            diagnostic = {'hardcap-four': 'declaration-sized save refused', 'stale-resave': 'old save survived refused re-save',
                          'usb0-level-refused': 'routed held line' if case == 'usb0-held' else 'held line refused at save'}[name]
            assert diagnostic in str(error), (name, 'wrong mutant failure', str(error))
            rejected.append({'mutation':name, 'failure':str(error)})
        else:
            raise AssertionError(('regression mutation passed', name))
    save(args.output/'results.json', {'physical_access':False, 'cases':rows, 'negative_controls':rejected,
         'monitor_mapping_block_sha256':mapping_hash, 'generated_table_block_sha256':table_hash,
         'scope':'ARM snapshot/table/monitor-PTE code with modeled GIC effects; no wholeboot or hardware qualification.'})
    print('PASS declaration-sized SPI return:', len(rows), 'ARM cases;', len(rejected), 'mutations rejected')


if __name__ == '__main__':
    main()
