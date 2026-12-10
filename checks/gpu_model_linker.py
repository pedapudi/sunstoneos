"""Link the A733 extended device pools in the QEMU graphics checks."""


def script(base):
    text = base.read_text()
    text = text.replace('    RAM (rw) : ORIGIN = 0x41200000, LENGTH = 14M',
        '''    RAM (rw) : ORIGIN = 0x41200000, LENGTH = 14M
    DEVICE_WB (rw) : ORIGIN = 0x48000000, LENGTH = 768M
    DEVICE_NC (rw) : ORIGIN = 0x78000000, LENGTH = 16M
    DEVICE_RECORDS (rw) : ORIGIN = ORIGIN(RAM) + LENGTH(RAM),
                          LENGTH = ORIGIN(DEVICE_WB) - (ORIGIN(RAM) + LENGTH(RAM))''')
    # The declared pool sizes set the record arrays. Place them in write-back
    # RAM outside the payload pools before the wildcard .bss collects them.
    text = text.replace('    .bss (NOLOAD)', '''    .device_records (NOLOAD) : {
        *(.bss.boot_pool_records) *(.bss.uncached_pool_records)
    } > DEVICE_RECORDS
    .bss (NOLOAD)''')
    return text.replace('    /DISCARD/', '''    .got : { *(.got*) } > RAM
    __heap_end = .;
    .device_pool (NOLOAD) : {
        __device_pool_start = .; . += LENGTH(DEVICE_WB); __device_pool_end = .;
    } > DEVICE_WB
    .uncached_pool (NOLOAD) : {
        __uncached_pool_start = .; . += LENGTH(DEVICE_NC); __uncached_pool_end = .;
    } > DEVICE_NC
    /DISCARD/''')


def check_records(elf, symbols):
    records = elf.get_section_by_name('.device_records')
    assert records['sh_type'] == 'SHT_NOBITS' and records['sh_size'] > 0
    first, end = records['sh_addr'], records['sh_addr'] + records['sh_size']
    assert symbols['__heap_end'] <= first < end <= symbols['__device_pool_start']
    for name in ('boot_pool_records', 'uncached_pool_records'):
        symbol, = elf.get_section_by_name('.symtab').get_symbol_by_name(name)
        assert first <= symbol['st_value'] < symbol['st_value'] + symbol['st_size'] <= end
