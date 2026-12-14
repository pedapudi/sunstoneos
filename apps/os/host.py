#!/usr/bin/env python3
"""Offline SunstoneOS image and result records.

Application payloads remain opaque. Device evidence and transport ownership
are validated by the caller before it uses these records for a board launch.
"""
import importlib.util
import io
from pathlib import Path
import struct
from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[2]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


abi = module('ss_host_abi', ROOT / 'tools/sunstone_abi.py')
memory_layout = module('ss_host_memory_layout', ROOT / 'tools/memory_layout.py')
RESULT_MAGIC, RESULT_VERSION, RESULT_FINISHED = 0x31544c5553455241, 1, 1
RESULT_FAILED, RESULT_PUBLISHED = 2, 3
# struct ss_failure (include/sunstone_host.h)
FAILURE = struct.Struct('<Q2I2Q2IQ')
FAILURE_V1 = struct.Struct('<Q4IQ2IQ')
FAILURE_MAGIC, FAILURE_VERSION = 0x3130454c49414653, 2
FAILURE_CONTEXTS = {1: 'running', 2: 'startup', 3: 'fault'}
RESULT = struct.Struct('<7Q')
# The image's fixed result record (OS_RESULT_FIXED_BYTES in apps/os/application.h): the header and the failure record.
RESULT_FIXED_BYTES = RESULT.size + FAILURE.size
FRAME_MAGIC, RESULT_OP = 0x424d494d, 0x80
FRAME = struct.Struct('<8I2Q16s')
REQUEST = struct.Struct('<BBHIQ')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def image_info(image):
    """The image's ELF, its defined symbols ({name: (address, size)}) and its application's registered name (None in an
    image without one), read from the linked image."""
    raw = Path(image).read_bytes() if isinstance(image, (str, Path)) else bytes(image)
    elf = ELFFile(io.BytesIO(raw))
    table = elf.get_section_by_name('.symtab')
    symbols = {s.name: (int(s['st_value']), int(s['st_size'])) for s in (table.iter_symbols() if table else ())
               if s.name and s['st_shndx'] != 'SHN_UNDEF'}

    def read(address, size):
        for section in elf.iter_sections():
            low = section['sh_addr']
            if section['sh_type'] == 'SHT_PROGBITS' and low <= address and address + size <= low + section['sh_size']:
                return section.data()[address - low:address - low + size]
        return b''

    # struct ss_application (apps/os/application.h): the name pointer first, null without an application.
    application = None
    if 'ss_application' in symbols:
        pointer = int.from_bytes(read(symbols['ss_application'][0], 8) or bytes(8), 'little')
        if pointer:
            text = read(pointer, 80)
            application = text.split(b'\0', 1)[0].decode() if text else None
    return {'elf': elf, 'symbols': symbols, 'application': application, 'npu': abi.uses_npu(symbols)}


def result_geometry(image):
    """The image's fixed result record (ss_result_record): the record a failure publishes, and before that the address
    and size of the published record (published_location)."""
    info = image_info(image)
    table = info['elf'].get_section_by_name('.symtab')
    found = [s for s in table.iter_symbols() if s.name == 'ss_result_record' and s['st_shndx'] != 'SHN_UNDEF'] if table else []
    size = RESULT_FIXED_BYTES
    require(len(found) == 1 and found[0]['st_info']['bind'] == 'STB_GLOBAL' and found[0]['st_size'] == size,
            'Result symbol differs from the fixed record.')
    symbol = found[0]
    index, address = symbol['st_shndx'], int(symbol['st_value'])
    require(symbol['st_info']['type'] == 'STT_OBJECT' and type(index) is int and
            0 < index < info['elf'].num_sections(), 'Result symbol must name a data object.')
    section = info['elf'].get_section(index)
    require(section['sh_type'] in ('SHT_PROGBITS', 'SHT_NOBITS') and section['sh_flags'] & 3 == 3 and
            section['sh_addr'] <= address and address + size <= section['sh_addr'] + section['sh_size'],
            'Result object is outside allocated writable data.')
    require(0x41000000 <= address < address + size <= 0x41f00000,
            'Result object is outside native image RAM.')
    require(any(p['p_type'] == 'PT_LOAD' and p['p_flags'] & 2 and p['p_vaddr'] <= address and
                address + size <= p['p_vaddr'] + p['p_memsz'] for p in info['elf'].iter_segments()),
            'Result object has no writable load segment.')
    return {'address': address, 'bytes': size}


def decode_result(raw, epoch, generation):
    """The payload of a published result record that ss_finish completed (status FINISHED)."""
    raw = bytes(raw)
    require(len(raw) >= RESULT.size, 'Truncated application result.')
    magic, version, capacity, actual, actual_generation, status, used = RESULT.unpack_from(raw)
    require((magic, version, capacity, actual, actual_generation, status) ==
            (RESULT_MAGIC, RESULT_VERSION, len(raw), epoch, generation, RESULT_FINISHED),
            'Application result is incomplete or belongs to another boot.')
    require(used <= len(raw) - RESULT.size, 'Application result payload exceeds capacity.')
    return raw[RESULT.size:RESULT.size + used]


def published_location(raw, epoch, generation, result_bytes=None):
    """(address, bytes) of the published record that the fixed record names (status PUBLISHED), or None when the fixed
    record holds a failure. The record lies below 4 GiB, where the runner's FEL reads reach; with result_bytes (the
    application's ss_result_bytes) its size must be that capacity plus the header."""
    raw = bytes(raw)
    require(len(raw) == RESULT_FIXED_BYTES, 'The fixed result record is %d bytes.' % RESULT_FIXED_BYTES)
    magic, version, capacity, actual, actual_generation, status, used = RESULT.unpack_from(raw)
    if (magic, status) == (RESULT_MAGIC, RESULT_FAILED):
        return None
    require((magic, version, capacity, actual, actual_generation, status, used) ==
            (RESULT_MAGIC, RESULT_VERSION, len(raw), epoch, generation, RESULT_PUBLISHED, 16),
            'The fixed result record publishes no record of this boot.')
    address, size = struct.unpack_from('<2Q', raw, RESULT.size)
    require(RESULT.size <= size and 0x40000000 <= address and address + size <= 1 << 32 and
            (result_bytes is None or size == RESULT.size + result_bytes),
            'The published result record at %#x (%d bytes) is outside DRAM below 4 GiB or of another size.' % (address, size))
    return address, size


def decode_failure(raw, epoch, generation):
    """The record of a failure return: the fixed record with status FAILED and an ss_failure payload.

    The generation is zero when the failure preceded the boot record.
    Returns the decoded fields and the payload bytes."""
    raw = bytes(raw)
    require(len(raw) >= RESULT.size, 'Truncated failure result.')
    magic, version, capacity, actual, actual_generation, status, used = RESULT.unpack_from(raw)
    require((magic, version, capacity, actual, status) == (RESULT_MAGIC, RESULT_VERSION, len(raw), epoch, RESULT_FAILED) and
            actual_generation in (generation, 0), 'Failure result is absent or belongs to another boot.')
    require(used == FAILURE.size and used <= len(raw) - RESULT.size, 'Failure record has the wrong length.')
    payload = raw[RESULT.size:RESULT.size + used]
    magic, version = struct.unpack_from('<QI', payload)
    require(magic == FAILURE_MAGIC and version in (1, FAILURE_VERSION), 'Failure record is malformed.')
    if version == 1:
        _, _, context, site, value, caller, core, reserved, counter = FAILURE_V1.unpack(payload)
        require(reserved == 0, 'Failure record is malformed.')
    else:
        _, _, context, value, caller, core, site, counter = FAILURE.unpack(payload)
    require(context in FAILURE_CONTEXTS and core < 8, 'Failure record is malformed.')
    return {'context': FAILURE_CONTEXTS[context], 'site': site, 'value': value, 'caller': caller, 'core': core,
            'counter': counter, 'generation_bound': actual_generation != 0}, payload


def read_result(exchange, image, epoch, generation):
    """Read one complete OS result over the caller-owned framed transport.

    The OS serves the published record, whose size the first frame gives. Return None when the first frame reports an
    unfinished application. Each exchange runs once; transport errors propagate to the owner without retry.
    """
    total, raw = None, bytearray()
    while total is None or len(raw) < total:
        offset = len(raw)
        count = 1024 if total is None else min(1024, total - offset)
        frame = bytes(exchange(REQUEST.pack(RESULT_OP, 0, count, offset, 0)))
        require(len(frame) >= FRAME.size, 'Truncated result frame.')
        magic, version, state, size, capacity, actual_offset, storage, op, actual_epoch, actual_generation, tag = FRAME.unpack_from(frame)
        if total is None and state:
            require(RESULT.size <= capacity, 'Result frame names no complete record.')
            total, count = capacity, min(count, capacity)
        require((magic, version, actual_offset, storage, op, actual_epoch, actual_generation, tag) ==
                (FRAME_MAGIC, 1, offset, 0, RESULT_OP, epoch, generation, bytes(16)) and (total is None or capacity == total),
                'Result frame identity or geometry differs.')
        require(state in (0, 1) and len(frame) == FRAME.size + size, 'Invalid result frame state or size.')
        if not state:
            require(not raw and not size, 'Result became unavailable during capture.')
            return None
        require(size == count, 'Incomplete result frame payload.')
        raw.extend(frame[FRAME.size:])
    return decode_result(raw, epoch, generation)


WATCHDOG_MARKER, CRUMB_RTC = 0x31544457534f5243, 0x07090000
# The marker's size by version: version 2, another returning image's, holds its compiled lifetime in a fifth word;
# version 4, the OS's, holds none, as an OS run has no length. Version 3, an earlier OS image's, is refused.
WATCHDOG_BYTES = {2: 40, 4: 32}
# The longest compiled lifetime a version 2 marker may hold: the board prefix's 32-bit seconds field.
WATCHDOG_MAX_SECONDS = (1 << 32) - 1


def watchdog_marker(image):
    """{'mode'} of an OS image's watchdog, {'mode', 'session_seconds'} of another returning image's, or None
    (apps/os/cpu-return.c, apps/npu-finite/watchdog.c).

    The host arms that WDT0 mode before launch. The image restarts it while it is live and records breadcrumbs in RTC
    words (include/sunstone_crumb.h). A version 2 marker holds the image's compiled lifetime, which its own EL3 ends.
    A version 4 marker, the OS's, holds none: the runner's own limit bounds the run (docs/board-runner.md)."""
    raw = Path(image).read_bytes() if isinstance(image, (str, Path)) else bytes(image)
    elf = ELFFile(io.BytesIO(raw))
    table = elf.get_section_by_name('.symtab')
    found = [s for s in table.iter_symbols() if s.name == 'os_cpu_return_watchdog' and
             s['st_shndx'] != 'SHN_UNDEF'] if table else []
    if not found:
        return None
    size = found[0]['st_size']
    require(len(found) == 1 and size in WATCHDOG_BYTES.values() and type(found[0]['st_shndx']) is int,
            'Watchdog marker geometry differs.')
    section, address = elf.get_section(found[0]['st_shndx']), int(found[0]['st_value'])
    offset = address - section['sh_addr']
    data = section.data()[offset:offset + size]
    require(section['sh_type'] == 'SHT_PROGBITS' and len(data) == size, 'Watchdog marker has no image bytes.')
    magic, version, mode, rtc = struct.unpack_from('<4Q', data)
    require(version != 3, 'A version 3 watchdog marker belongs to an earlier OS image; rebuild the image.')
    require((magic, rtc) == (WATCHDOG_MARKER, CRUMB_RTC) and WATCHDOG_BYTES.get(version) == size and
            mode & 0xff0f == 1 and 1 <= mode >> 4 <= 11, 'Watchdog marker differs.')
    if version == 4:
        return {'mode': mode}
    seconds, = struct.unpack_from('<Q', data, 32)
    require(1 <= seconds <= WATCHDOG_MAX_SECONDS, 'Watchdog marker differs.')
    return {'mode': mode, 'session_seconds': seconds}


def usb_pool_geometry(elf):
    """Validate the exact linked USB arena; this establishes no physical authority."""
    pool = elf.get_section_by_name('.uncached_pool')
    if pool is not None and pool['sh_size'] and pool['sh_addr'] >= 0x42200000:
        low, size = pool['sh_addr'], pool['sh_size']
        table = elf.get_section_by_name('.symtab')
        bounds = {name: [s for s in table.iter_symbols() if s.name == name and
                        s['st_shndx'] != 'SHN_UNDEF'] if table else []
                  for name in ('__uncached_pool_start', '__uncached_pool_end')}
        require((low, size) == (0x42200000, 0x800000) and pool['sh_type'] == 'SHT_NOBITS' and
                pool['sh_flags'] & 7 == 3 and all(len(found) == 1 and
                found[0]['st_info']['bind'] == 'STB_GLOBAL' and found[0]['st_value'] == expected
                for found, expected in zip(bounds.values(), (low, low + size))) and
                sum(p['p_type'] == 'PT_LOAD' and p['p_flags'] == 6 and not p['p_filesz'] and
                    p['p_vaddr'] == p['p_paddr'] == low and p['p_memsz'] == size
                    for p in elf.iter_segments()) == 1, 'USB backup pool lacks its exact linked allocation.')
        return {'address': low, 'bytes': size}
    return None


def backup_regions(image, uploads=()):
    """Union uploaded spans, and the image's USB pool, that the runner preserves; the image links no other region."""
    info = image_info(image)
    spans = [(r['address'], r['address'] + r['bytes']) for r in uploads if r['bytes']]
    pool = usb_pool_geometry(info['elf'])
    if pool:
        spans.append((pool['address'], pool['address'] + pool['bytes']))
    merged = []
    for low, high in sorted(spans):
        require(0 <= low < high <= 1 << 64, 'Invalid backup region.')
        if merged and low <= merged[-1][1]:
            merged[-1][1] = max(high, merged[-1][1])
        else:
            merged.append([low, high])
    return [{'address': low, 'bytes': high - low} for low, high in merged]
