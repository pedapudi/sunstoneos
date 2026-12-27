#!/usr/bin/env python3
"""Plan and check A/B boot slots on ordinary card image files (docs/boot-slots.md).

No command opens a block device. `apply` and `stage` write only an existing regular file,
such as a working copy of a card backup.
"""
import argparse
from dataclasses import dataclass
import fcntl
import hashlib
import json
import os
from pathlib import Path
import secrets
import stat
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from card_ddr_layout import PAIRED_SECTORS, RECORD_SECTORS
import memory_layout

SECTOR = 512
HEADER_SECTORS = {'A': 8192, 'B': 16384}
WIDE_UNIT = 16384
WIDE_SLOTS = {'A': (65536, 98304), 'B': (98304, 131072)}
BOOT_AREA_SECTORS = 40960
LEGACY_ALLOCATION_UNIT = 8192  # Historical schema 1 extent granularity.
# SD Physical Layer Simplified Specification 9.10, sections 4.10.2.4 and
# 4.10.2.9 (SD Status AU_SIZE and UHS_AU_SIZE).
SD_ALLOCATION_UNITS = (32, 64, 128, 256, 512, 1024, 2048, 4096, 8192,
                       16384, 24576, 32768, 49152, 65536, 131072)
SLOT_MAGIC = int.from_bytes(b'AS73SLOT', 'big')
# Six extents fill the 512-byte header up to the image's build ID (boot/a733/stage2/loader.c, SLOT_EXTENTS).
VERSION, EXTENTS, IMAGE, ASSET = 1, 6, 1, 2
# The image's a733_smp_build_id, at bytes 448..479. Stage 2 copies it into the OS contract, and the image's EL3 admission
# requires the contract to name its own build ID, so a header without one is not a valid slot.
BUILD_ID = slice(64 + 64 * EXTENTS, 480)
BUILD_ID_SYMBOL = 'a733_smp_build_id'
# The application image area's extents: runs of the image's load segments inside app_area, each copied as one span
# (docs/designs/application-memory-layout.md). Each follows extent 0.
AREA = 3
# How many extents of kind 3 a header may hold: every one after extent 0, as stage 2 admits
# (boot/a733/stage2/loader.c extent_valid). apps/os/card.py slot_extents gives the area one extent per run of segments,
# up to this many. A stage 2 built before it admitted several refuses a slot with two (docs/boot-slots.md, "Sparse slots").
AREA_EXTENTS = EXTENTS - 1
# Header flag: stage 2 enters the slot on any cold boot of the card gate, not only a boot-once boot (rule 3 of
# docs/designs/card-boot.md). Every slot carries it: the OS serves USB0 on every boot, so the host reclaims a serving OS
# with `reboot usb` (tools/board.py reclaim_os), and a hang before the OS serves enters FEL.
# Stage 2 still reads the bit; it goes at the next stage-2 rewrite.
AUTONOMOUS = 1
PENDING = 2  # Eligible only for an explicit one-shot trial alongside AUTONOMOUS.
LOAD_BASE, LOAD_LIMIT = memory_layout.record()['boot_slot_load']
AREA_BASE, AREA_LIMIT = memory_layout.record()['app_area']
HEADER = struct.Struct('<QIIQQIIQ16x')
EXTENT = struct.Struct('<QQQII32s')
ALLOCATION_KIND = 'a733-boot-slot-allocation'
PLAN_KIND = 'a733-boot-slot-plan'
MASK64 = (1 << 64) - 1


def check_monitor(package, unit):
    # The single TOC1 monitor begins at byte 1024. Its 0x108-byte boot0
    # header is followed by eight bytes of padding before the aligned entry.
    if unit == WIDE_UNIT and package[1024 + 0x108:1024 + 0x110] != b'SSAU0001':
        raise ValueError('The monitor does not support the 8 MiB boot layout')


def header_sectors(unit):
    """Mirror a733_card_layout.h for both bus modes, including high-speed boot."""
    if type(unit) is not int or unit not in SD_ALLOCATION_UNITS or unit > WIDE_UNIT:
        raise ValueError('No boot layout for this SD allocation unit')
    return {'A': 49152, 'B': 16384} if unit == WIDE_UNIT else HEADER_SECTORS


def wide_extent(slot, first, count):
    low, high = WIDE_SLOTS[slot]
    return low <= first and first + count <= high


def sha(data):
    return hashlib.sha256(data).hexdigest()


def sectors(length):
    return (length + SECTOR - 1) // SECTOR


def open_image(path, writable=False):
    """Open an existing regular file without following a final symlink."""
    fd = os.open(path, (os.O_RDWR if writable else os.O_RDONLY) | os.O_NOFOLLOW)
    info = os.fstat(fd)
    if not stat.S_ISREG(info.st_mode) or info.st_size % SECTOR or not info.st_size:
        os.close(fd)
        raise ValueError('Card image must be a nonempty regular file of whole sectors: ' + str(path))
    return fd, info.st_size // SECTOR


def read_at(fd, sector, count):
    # A scratch plan must never interpret an uncaptured sector as a sparse zero.
    if isinstance(fd, dict):
        try:
            return b''.join(fd[i] for i in range(sector, sector + count))
        except KeyError as missing:
            raise ValueError('Missing captured sector %d' % missing.args[0]) from None
    data = os.pread(fd, count * SECTOR, sector * SECTOR)
    if len(data) != count * SECTOR:
        raise ValueError('Short card image read')
    return data


def pack_header(slot, generation, entry, extents, build_id, flags=0):
    body = HEADER.pack(SLOT_MAGIC, VERSION, 'AB'.index(slot), generation,
                       ~generation & MASK64, len(extents), flags, entry)
    for e in extents:
        body += EXTENT.pack(e['first_sector'], e['bytes'], e['load'], e['kind'], 0,
                            bytes.fromhex(e['sha256']))
    body += bytes(EXTENT.size * (EXTENTS - len(extents))) + build_id
    return body + hashlib.sha256(body).digest()


def check_header(raw, slot, card_sectors, area_extents=None, *, unit=LEGACY_ALLOCATION_UNIT):
    """Mirror boot/a733/stage2/loader.c header_check; return (state, header). area_extents: how many kind 3 extents
    the header may hold (AREA_EXTENTS, what stage 2 admits)."""
    area_extents = AREA_EXTENTS if area_extents is None else area_extents
    magic, version, index, generation, inverse, count, flags, entry = HEADER.unpack_from(raw)
    if magic != SLOT_MAGIC:
        return 'absent', None
    if hashlib.sha256(raw[:480]).digest() != raw[480:512]:
        return 'digest', None
    pending = flags == (AUTONOMOUS | PENDING)
    if (version != VERSION or index != 'AB'.index(slot) or not generation
            or inverse != ~generation & MASK64 or not 1 <= count <= EXTENTS or (flags & ~AUTONOMOUS and not pending)
            or any(raw[48:64]) or not any(raw[BUILD_ID])):
        return 'fields', None
    extents = []
    for i in range(EXTENTS):
        first, length, load, kind, reserved, digest = EXTENT.unpack_from(raw, 64 + i * EXTENT.size)
        if i >= count:
            if any(raw[64 + i * EXTENT.size:128 + i * EXTENT.size]):
                return 'fields', None
            continue
        size = sectors(length)
        area = i and kind == AREA
        base, limit = (AREA_BASE, AREA_LIMIT) if area else (LOAD_BASE, LOAD_LIMIT)
        if ((not area and kind != (ASSET if i else IMAGE)) or reserved or not length
                or first < BOOT_AREA_SECTORS
                or (unit == WIDE_UNIT and not wide_extent(slot, first, size))
                or first > card_sectors or size > card_sectors - first
                or load < base or load > limit or length > limit - load):
            return 'fields', None
        if area and sum(other['kind'] == AREA for other in extents) >= area_extents:
            return 'fields', None
        for other in extents:
            if not (
                    load + length <= other['load'] or other['load'] + other['bytes'] <= load) or not (
                    first + size <= other['first_sector']
                    or other['first_sector'] + sectors(other['bytes']) <= first):
                return 'fields', None
        extents.append({'first_sector': first, 'bytes': length, 'load': load,
                        'kind': kind, 'sha256': digest.hex()})
    image = extents[0]
    if entry & 3 or entry < image['load'] or entry - image['load'] >= image['bytes']:
        return 'fields', None
    return ('pending' if pending else 'valid'), {
        'slot': slot, 'generation': generation, 'entry': entry, 'extents': extents,
        'autonomous': bool(flags & AUTONOMOUS), 'build_id': raw[BUILD_ID].hex(), 'header_sha256': sha(raw[:SECTOR])}


def read_slots(fd, card_sectors, unit, regions=None):
    slots = {}
    for slot, sector in header_sectors(unit).items():
        # When planning, enforce the measured regions below. This refuses
        # a misplaced extent even if the wide layout would hide its header.
        raw = read_at(fd, sector, 1)
        state, header = check_header(raw, slot, card_sectors,
                                     unit=unit if regions is None else None)
        if regions is not None and header:
            region = regions[slot]
            for e in header['extents']:
                if (e['first_sector'] < region['first'] or
                        e['first_sector'] + sectors(e['bytes']) > region['first'] + region['blocks']):
                    raise ValueError('Slot extent outside its allocation')
        slots[slot] = {'header': state, 'generation': header['generation'] if header else 0,
                       'load': 'none', 'extent': 0, 'parsed': header, 'header_sha256': sha(raw)}
    return slots


def inspect(fd, card_sectors, unit=LEGACY_ALLOCATION_UNIT):
    """Select a slot exactly as the loader does, using image bytes for card reads."""
    return select(fd, read_slots(fd, card_sectors, unit))


def bad_extent(fd, header):
    for index, extent in enumerate(header['extents']):
        data = read_at(fd, extent['first_sector'], sectors(extent['bytes']))[:extent['bytes']]
        if sha(data) != extent['sha256']:
            return index
    return None


def select(fd, slots):
    valid = [s for s in 'AB' if slots[s]['header'] == 'valid']
    # Newest generation first; equal generations try slot A first.
    order = sorted(valid, key=lambda s: (-slots[s]['generation'], s))
    selected = None
    for slot in order:
        result = slots[slot]
        index = bad_extent(fd, result['parsed'])
        if index is None:
            result['load'] = 'done'
            selected = slot
            break
        result['load'], result['extent'] = 'digest', index
    return {'selected': selected, 'slots': slots}


def public(report):
    return {'selected': report['selected'],
            'slots': {s: {k: v for k, v in r.items() if k not in ('parsed', 'header_sha256')}
                      for s, r in report['slots'].items()}}


def mbr_partitions(sector0):
    """Return primary MBR ranges, or None when the sector has no MBR signature."""
    if sector0[510:512] != b'\x55\xaa':
        return None
    ranges = []
    for i in range(4):
        kind, first, count = struct.unpack_from('<4xB3xII', sector0, 446 + i * 16)
        if kind == 0xee:
            raise ValueError('GPT protective MBR: boot0 at sector 16 conflicts with GPT entries')
        if kind and count:
            ranges.append({'type': kind, 'first': first, 'blocks': count})
    return ranges


def overlaps(a_first, a_blocks, b_first, b_blocks, unit=1):
    return (a_first // unit <= (b_first + b_blocks - 1) // unit and
            b_first // unit <= (a_first + a_blocks - 1) // unit)


def parse_extent(text):
    first, blocks = (int(v, 0) for v in text.split(':'))
    return {'first': first, 'blocks': blocks}


def training_units(allocation):
    """Return legacy or paired record ownership without guessing absent units."""
    single, pair = allocation.get('training_record'), allocation.get('training_records')
    if single is not None and pair is not None:
        raise ValueError('Single and paired training-record allocations are mutually exclusive')
    if pair is not None:
        if not isinstance(pair, dict) or set(pair) != {'A', 'B'}:
            raise ValueError('Training records must assign exactly copies A and B')
        return pair
    return {'single': single} if single is not None else {}


def check_allocation(allocation, card_sectors, sector0, fd=None):
    schema = allocation.get('schema')
    if (type(schema) is not int or schema not in (1, 2) or allocation.get('kind') != ALLOCATION_KIND
            or allocation.get('owner') != 'SunstoneOS'
            or allocation.get('card_sectors') != card_sectors):
        raise ValueError('Allocation does not describe this card image layout')
    if sha(sector0) != allocation.get('mbr_sha256'):
        raise ValueError('Partition sector changed since allocation')
    if schema == 2:
        unit = allocation.get('allocation_unit_sectors')
        headers = header_sectors(unit)
    else:
        if 'allocation_unit_sectors' in allocation:
            raise ValueError('Schema 1 uses legacy alignment without an SD Status allocation unit')
        headers = HEADER_SECTORS
        unit = 1  # Schema 1 checks extent overlap in sectors after validating 4 MiB ownership.

    if allocation.get('headers') != headers:
        raise ValueError('Slot headers disagree with the SD allocation unit')
    boot_end = 65536 if unit == WIDE_UNIT else BOOT_AREA_SECTORS

    def valid_extent(extent, minimum):
        return (isinstance(extent, dict) and set(extent) == {'first', 'blocks'}
                and type(extent['first']) is int and type(extent['blocks']) is int
                and boot_end <= extent['first']
                and minimum <= extent['blocks'] <= card_sectors - extent['first'])

    def shared_unit(a, b):
        return overlaps(a['first'], a['blocks'], b['first'], b['blocks'], unit)

    slots = allocation.get('slots', {})
    if set(slots) != {'A', 'B'}:
        raise ValueError('Allocation must assign exactly slots A and B')
    for name, s in slots.items():
        if not valid_extent(s, 1):
            raise ValueError('Slot %s is outside the card payload area' % name)
        if unit == WIDE_UNIT and not wide_extent(name, s['first'], s['blocks']):
            raise ValueError('Slot %s is outside its 8 MiB allocation-unit layout' % name)
        if schema == 1 and (s['first'] % LEGACY_ALLOCATION_UNIT or s['blocks'] % LEGACY_ALLOCATION_UNIT):
            raise ValueError('Legacy slot %s is not composed of whole 4 MiB units' % name)
    if shared_unit(slots['A'], slots['B']):
        raise ValueError('Slots overlap in sectors or in the reported allocation unit')
    owned = list(slots.values())
    for copy, record in training_units(allocation).items():
        minimum = RECORD_SECTORS if copy == 'single' else PAIRED_SECTORS
        if not valid_extent(record, minimum):
            raise ValueError('Training record %s needs at least %d sectors beyond the boot area' % (copy, minimum))
        if schema == 1 and (record['first'] % LEGACY_ALLOCATION_UNIT or record['blocks'] != LEGACY_ALLOCATION_UNIT):
            raise ValueError('Legacy training record %s is not one 4 MiB unit' % copy)
        if any(shared_unit(record, s) for s in owned):
            raise ValueError('The training record overlaps a slot or another record in sectors or in the reported allocation unit')
        owned.append(record)
    for p in mbr_partitions(sector0) or []:
        if shared_unit(p, {'first': 0, 'blocks': boot_end}) or any(shared_unit(p, s) for s in owned):
            raise ValueError('Partition %#x at sector %d overlaps the boot area or a slot'
                             % (p['type'], p['first']))
    if fd is not None:
        records = training_units(allocation)
        for name, header_sector in headers.items():
            state, header = check_header(read_at(fd, header_sector, 1), name, card_sectors)
            if header is None:
                continue
            region = slots[name]
            for extent in header['extents']:
                ext = {'first': extent['first_sector'], 'blocks': sectors(extent['bytes'])}
                if (ext['first'] < region['first']
                        or ext['first'] + ext['blocks'] > region['first'] + region['blocks']):
                    raise ValueError('Valid slot %s header has an extent outside the allocated slot %s region'
                                     % (name, name))
                for other_name, other_region in slots.items():
                    if other_name != name and shared_unit(ext, other_region):
                        raise ValueError('Valid slot %s header has an extent in the slot %s region'
                                         % (name, other_name))
                for copy, record in records.items():
                    if shared_unit(ext, record):
                        raise ValueError('Training record %s overlaps valid slot %s extent in sectors or in the reported allocation unit'
                                         % (copy, name))
    return slots


def new_directory(path):
    if Path(path).is_symlink():raise ValueError('Output directory must not be a symlink')
    import importlib.util
    spec = importlib.util.spec_from_file_location('boot_slots_output', Path(__file__).with_name('host_evidence.py'))
    helper = importlib.util.module_from_spec(spec); spec.loader.exec_module(helper)
    path = helper.new_directory(path)
    os.chmod(path, 0o700)
    return path


def write_new(path, data):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    with os.fdopen(fd, 'wb') as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())


def allocate(args):
    pair_a, pair_b = args.training_record_a, args.training_record_b
    if bool(pair_a) != bool(pair_b) or (args.training_record and pair_a):
        raise ValueError('Supply both training-record copies, or one legacy unit')
    headers = header_sectors(args.allocation_unit_sectors)
    fd, card_sectors = open_image(args.backup)
    try:
        sector0 = read_at(fd, 0, 1)
        digest = hashlib.sha256()
        for offset in range(0, card_sectors * SECTOR, 1 << 24):
            digest.update(os.pread(fd, 1 << 24, offset))
        for slot, sector in headers.items():
            raw = read_at(fd, sector, 1)
            if any(raw) and HEADER.unpack_from(raw)[0] != SLOT_MAGIC:
                raise ValueError('Header sector %d holds data that is not a slot header' % sector)
        allocation = {'schema': 2, 'kind': ALLOCATION_KIND, 'owner': 'SunstoneOS',
                      'card_sectors': card_sectors, 'headers': headers,
                      'allocation_unit_sectors': args.allocation_unit_sectors,
                      'slots': {'A': parse_extent(args.slot_a), 'B': parse_extent(args.slot_b)},
                      **({'training_record': parse_extent(args.training_record)} if args.training_record else {}),
                      **({'training_records': {'A': parse_extent(pair_a), 'B': parse_extent(pair_b)}} if pair_a else {}),
                      'backup': {'bytes': card_sectors * SECTOR, 'sha256': digest.hexdigest()},
                      'mbr_sha256': sha(sector0),
                      'partition_table': 'mbr' if mbr_partitions(sector0) is not None else 'none'}
        check_allocation(allocation, card_sectors, sector0, fd=fd)
    finally:
        os.close(fd)
    write_new(args.output, (json.dumps(allocation, indent=2) + '\n').encode())
    return allocation


def address(text):
    value = int(text, 0)
    if not 0 <= value <= MASK64:
        raise ValueError('Address does not fit in 64 bits: ' + text)
    return value


def parse_load(text):
    path, load = text.rsplit('@', 1)
    return Path(path), address(load)


def container_writes(manifest_path):
    """Return the boot0 and monitor-package extents named by a container manifest."""
    manifest_path = Path(manifest_path)
    manifest = json.loads(manifest_path.read_text())
    if manifest.get('kind') != 'a733-microsd-monitor-container' or not manifest_path.name.endswith('.manifest.json'):
        raise ValueError('Expected a prepare-microsd-boot.py manifest')
    prefix = manifest_path.name[:-len('manifest.json')]
    image = (manifest_path.parent / (prefix + 'microsd-monitor-container.bin')).read_bytes()
    identity = manifest['files']['microsd-monitor-container.bin']
    if len(image) != identity['bytes'] or sha(image) != identity['sha256']:
        raise ValueError('Container identity mismatch')
    writes = []
    for item in manifest['card_writes']:
        data = image[item['offset']:item['offset'] + item['bytes']]
        if item['offset'] % SECTOR or len(data) != item['bytes'] or sha(data) != item['sha256']:
            raise ValueError('Container extent mismatch: ' + item['name'])
        writes.append((item['name'], item['offset'] // SECTOR,
                       data + bytes(sectors(len(data)) * SECTOR - len(data))))
    return writes


def elf_build_id(elf_path, image, load=None):
    """The 32 bytes of the ELF's a733_smp_build_id, which the image bytes loaded at `load` must hold at that symbol's
    address: the header then names the build ID of the image the slot boots. `image` may also be a list of
    (bytes, load) pieces, the extents of a sparse image; the symbol must lie wholly inside one of them."""
    from elftools.elf.elffile import ELFFile
    with open(elf_path, 'rb') as stream:
        symbols = ELFFile(stream).get_section_by_name('.symtab')
        found = [s for s in symbols.iter_symbols() if s.name == BUILD_ID_SYMBOL and s['st_shndx'] != 'SHN_UNDEF'] if symbols else []
    if len(found) != 1 or found[0]['st_size'] != 32:
        raise ValueError('The ELF does not define one 32-byte %s' % BUILD_ID_SYMBOL)
    address = found[0]['st_value']
    for data, base in (image if isinstance(image, list) else [(image, load)]):
        offset = address - base
        if 0 <= offset <= len(data) - 32:
            return bytes(data[offset:offset + 32])
    raise ValueError('%s lies outside the slot image' % BUILD_ID_SYMBOL)


def parse_build_id(text):
    value = bytes.fromhex(text)
    if len(value) != 32:
        raise ValueError('A build ID is 32 bytes, 64 hexadecimal digits')
    return value


def scratch_plan_inputs(args):
    """Plan from decoded sd-backup-probe captures of an owner-released card."""
    from storage_bounds import parse_backup, scratch_mbr
    unit, capacity = args.allocation_unit_sectors, args.scratch_sectors
    if unit is None or not args.capture:
        raise ValueError('Scratch planning needs --allocation-unit-sectors and --capture')
    headers = header_sectors(unit)
    mbr = scratch_mbr(capacity)
    captured, hashes = {}, []
    for path in args.capture:
        digest = sha(Path(path).read_bytes())
        hashes.append(digest)
        for sector, data in parse_backup(path, digest).items():
            if sector >= capacity or captured.setdefault(sector, data) != data:
                raise ValueError('Out-of-range or conflicting captured sector %d' % sector)
    if read_at(captured, 0, 1) != mbr:
        raise ValueError('Captured MBR differs from the scratch layout for this capacity')
    # On the smaller layout leave the two DRAM training units unallocated.
    bounds = WIDE_SLOTS if unit == WIDE_UNIT else {'A': (40960, 81920), 'B': (90112, 131072)}
    allocation = {'schema': 2, 'kind': ALLOCATION_KIND, 'owner': 'SunstoneOS',
                  'card_sectors': capacity, 'headers': headers, 'allocation_unit_sectors': unit,
                  'slots': {name: {'first': low, 'blocks': high - low} for name, (low, high) in bounds.items()},
                  'mbr_sha256': sha(mbr), 'capture_sha256': hashes}
    return captured, allocation


def write_extent(fd, first, data, name='trial'):
    if os.pwrite(fd, data, first * SECTOR) != len(data):
        raise ValueError('Short card image write: ' + name)
    os.fsync(fd)


def publish(fd, sector, header):
    write_extent(fd, sector, header)
    if read_at(fd, sector, 1) != header:
        raise ValueError('Trial header readback failed')


def trial_slots(fd, count, allocation):
    # A sparse install model loses the distinction between a captured zero
    # sector and an absent one. Only the original capture map can answer reads.
    if not isinstance(fd, dict):
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if 'capture_sha256' in allocation:
            raise ValueError('Use the original sector captures for a scratch trial plan')
    if allocation['schema'] != 2:
        raise ValueError('Trials require a measured allocation')
    regions = check_allocation(allocation, count, read_at(fd, 0, 1))
    return read_slots(fd, count, allocation['allocation_unit_sectors'], regions)


@dataclass(frozen=True)
class TrialReport:
    identity: tuple[str, int, int]  # running slot, generation and attempt
    progress: bool   # the application completed useful work
    healthy: bool    # supervisor allowed renewal at that point
    worker: int = 0  # token from a retained worker stop, if available


@dataclass
class TrialState:
    """Offline model of one-shot and retained records. Power loss clears all of them."""
    once: tuple[str, int] | None = None  # requested slot and generation
    running: tuple[str, int, int] | None = None
    report: TrialReport | None = None
    previous_worker: tuple[str, int, int, int] | None = None

    def reset(self):
        report = self.report
        self.previous_worker = None
        if (self.running and report and report.identity == self.running
                and not report.healthy and report.worker):
            self.previous_worker = (*self.running, report.worker)
        # Model the gate consuming the request even if admission or loading fails.
        request, self.once = self.once, None
        self.running = self.report = None
        return request


def trial_boot(image, allocation, rtc, run=None):
    """Model read-only selection, handoff, then confirmation by the running OS."""
    request = rtc.reset()
    fd, count = open_image(image)
    try:
        slots = trial_slots(fd, count, allocation)
        pending = next((s for s in slots if slots[s]['header'] == 'pending'), None)
        if not pending or request != (pending, slots[pending]['generation']):
            # A pending header is invisible to the normal loader.
            return select(fd, slots)['selected']
        fallback = 'B' if pending == 'A' else 'A'
        other = slots[fallback]
        candidate = slots[pending]['parsed']
        if (other['header'] != 'valid' or not other['parsed']['autonomous']
                or other['generation'] >= candidate['generation']):
            raise ValueError('Trial requires an older autonomous fallback')
        if bad_extent(fd, other['parsed']) is not None:
            raise ValueError('Trial fallback payload differs from its header')
        if bad_extent(fd, candidate) is not None:
            return fallback

        # Worker tokens can repeat across resets, even for the same image.
        identity = (*request, secrets.randbits(64))
        rtc.running = identity
        report = run(identity) if run else None
        if rtc.running != identity or not report or report.identity != identity:
            return pending
        rtc.report = report
        if report.progress and report.healthy and not report.worker:
            # Keep the exclusive lock across handoff. Only the confirming OS
            # needs write access, and only to this same working copy.
            writer, _ = open_image(image, writable=True)
            try:
                if not os.path.sameopenfile(fd, writer):
                    raise ValueError('Trial image changed during handoff')
                publish(writer, allocation['headers'][pending],
                        pack_header(*request, candidate['entry'], candidate['extents'],
                                    bytes.fromhex(candidate['build_id']), AUTONOMOUS))
            finally:
                os.close(writer)
        return pending
    finally:
        os.close(fd)


def slot_identity(header):
    # The full header sector binds all extent locations, lengths and digests.
    return {key: header[key] for key in ('slot', 'generation', 'header_sha256')}


def plan(args):
    compatible = getattr(args, 'compatible_with', None)
    replace = getattr(args, 'replace_pending', None)
    stage = getattr(args, 'command', None) == 'stage'
    scratch = getattr(args, 'scratch_sectors', None) is not None
    if stage and (scratch or compatible is None):
        raise ValueError('Stage only a trial on a complete working copy')
    if compatible is not None and args.container:
        raise ValueError('A trial cannot replace the boot container')
    if replace is not None and (stage or compatible is None):
        raise ValueError('--replace-pending requires plan --compatible-with')
    if scratch:
        fd, allocation = scratch_plan_inputs(args)
        allocation_raw = json.dumps(allocation, indent=2).encode()
        card_sectors = args.scratch_sectors
    else:
        if getattr(args, 'capture', None) or getattr(args, 'allocation_unit_sectors', None) is not None:
            raise ValueError('Use --capture and --allocation-unit-sectors only with --scratch-sectors')
        allocation_raw = Path(args.allocation).read_bytes()
        allocation = json.loads(allocation_raw)
        fd, card_sectors = open_image(args.card_image, writable=stage)
    try:
        unit = allocation.get('allocation_unit_sectors', LEGACY_ALLOCATION_UNIT)
        if compatible is not None:
            headers = trial_slots(fd, card_sectors, allocation)
        else:
            regions = check_allocation(allocation, card_sectors, read_at(fd, 0, 1))
            headers = read_slots(fd, card_sectors, unit, regions)
        pending = next(('%s:%d' % (s, h['generation']) for s, h in headers.items()
                        if h['header'] == 'pending'), None)
        if pending != replace:
            raise ValueError('--replace-pending must match the existing pending slot and generation')
        current = select(fd, headers)
        active = headers[current['selected']]['parsed'] if current['selected'] else None
        if not active and any(h['generation'] for h in headers.values()):
            raise ValueError('No slot payload verified. Recover the card before updating it.')
        if compatible is not None:
            if not active or not active['autonomous'] or compatible != '%s:%d' % (active['slot'], active['generation']):
                raise ValueError('Identify the serving fallback by slot and generation')
            # Restoring the payload of a damaged higher-priority header could
            # activate it before publication of the pending header.
            if any(h['load'] == 'digest' for h in headers.values()):
                raise ValueError('A higher-priority header could revive during staging')
        # Never reuse a generation named by a previous one-shot request.
        # Unusable headers have generation zero.
        generation = max(h['generation'] for h in headers.values()) + 1
        if generation > MASK64:
            raise ValueError('A slot holds the last generation number')
        slot = 'B' if current['selected'] == 'A' else 'A'
        # read_slots checked every live extent against its own region.
        # check_allocation keeps the regions in separate allocation units.
        region = allocation['slots'][slot]
        loads = [(parse_load(args.image), IMAGE)]
        loads += [(parse_load(a), ASSET) for a in args.asset]
        areas = getattr(args, 'area', None) or []
        areas = [areas] if isinstance(areas, str) else areas
        if len(areas) > AREA_EXTENTS:
            raise ValueError('Stage 2 admits %d application area extent(s), not %d' % (AREA_EXTENTS, len(areas)))
        loads += [(parse_load(a), AREA) for a in areas]
        elf, build_id = getattr(args, 'elf', None), getattr(args, 'build_id', None)
        if (elf is None) == (build_id is None):
            raise ValueError('Name the image\'s build ID with exactly one of --elf and --build-id')
        if elf is not None:
            build_id = elf_build_id(elf, [(Path(path).read_bytes(), load) for (path, load), kind in loads
                                          if kind != AREA])
        if len(build_id) != 32 or not any(build_id):
            raise ValueError('The image\'s build ID is 32 bytes and not all zero')
        if len(loads) > EXTENTS:
            raise ValueError('A slot holds one image and at most %d assets or area extents' % (EXTENTS - 1))
        payload, extents, sector = bytearray(), [], region['first']
        for (path, load), kind in loads:
            data = Path(path).read_bytes()
            sector = region['first'] + (len(payload) // SECTOR + 7) // 8 * 8
            payload += bytes((sector - region['first']) * SECTOR - len(payload))
            payload += data + bytes(sectors(len(data)) * SECTOR - len(data))
            extents.append({'name': Path(path).name, 'first_sector': sector, 'bytes': len(data),
                            'load': load, 'kind': kind, 'sha256': sha(data)})
        if len(payload) > region['blocks'] * SECTOR:
            raise ValueError('Payload exceeds slot %s' % slot)
        flags = AUTONOMOUS | (PENDING if compatible is not None else 0)
        header = pack_header(slot, generation, args.entry, extents, build_id, flags)
        if check_header(header, slot, card_sectors, unit=unit)[1] is None:
            raise ValueError('Slot contents violate the loader admission rules')
        # After an interrupted apply that wrote its header, the new slot is
        # selected and a fresh plan would overwrite the previous image.
        same = lambda e: (e['bytes'], e['load'], e['kind'], e['sha256'])
        if active and active['entry'] == args.entry and active['autonomous'] == bool(flags) and \
                active['build_id'] == build_id.hex() and \
                [same(e) for e in active['extents']] == [same(e) for e in extents]:
            raise ValueError('Selected slot %s already holds these contents; if an earlier plan '
                             'stopped, resume it with apply' % current['selected'])
        if stage:
            if unit == WIDE_UNIT:
                check_monitor(read_at(fd, 32800, 3), unit)
            write_extent(fd, region['first'], payload)
            publish(fd, allocation['headers'][slot], header)
            return {'pending': slot, 'generation': generation}
        # The payload precedes its header; a new monitor follows a valid slot.
        writes = [('payload', region['first'], bytes(payload)),
                  ('header', allocation['headers'][slot], header)]
        if args.container:
            writes += container_writes(args.container)
        if unit == WIDE_UNIT:
            # A slot-only update must also be discoverable by the installed loader.
            monitor = next((data for name, _, data in writes if name == 'monitor-package'), None)
            check_monitor(monitor if monitor is not None else read_at(fd, 32800, 3), unit)
        records = []
        for name, first, data in writes:
            previous = read_at(fd, first, len(data) // SECTOR)
            records.append({'name': name, 'file': name + '.bin', 'first_sector': first,
                            'sectors': len(data) // SECTOR, 'sha256': sha(data),
                            'previous_sha256': sha(previous), 'unchanged': previous == data})
    finally:
        if not scratch:
            os.close(fd)
    for i, a in enumerate(records):
        for b in records[i + 1:]:
            if overlaps(a['first_sector'], a['sectors'], b['first_sector'], b['sectors']):
                raise ValueError('Planned writes overlap')
    output = new_directory(args.output)
    if scratch:
        # card.py install needs random access to the preimages checked above.
        model_fd = os.open(args.card_image, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(model_fd, 'wb') as model:
            model.truncate(card_sectors * SECTOR)
            for sector in sorted(fd):
                model.seek(sector * SECTOR)
                model.write(fd[sector])
    for (name, _, data), record in zip(writes, records):
        write_new(output / record['file'], data)
    result = {'schema': 1, 'kind': PLAN_KIND, 'card_sectors': card_sectors,
              'allocation_unit_sectors': allocation.get('allocation_unit_sectors'),
              'allocation_sha256': sha(allocation_raw), 'slot': slot, 'generation': generation,
              'entry': args.entry, 'autonomous': bool(flags), 'build_id': build_id.hex(), 'extents': extents,
              'before': public(current),
              'writes': records,
              'output_directory': str(output)}
    if compatible is not None:
        result['fallback'] = slot_identity(active)
    elif active:
        result['fallback_sha256'] = active['header_sha256']
    else:
        # First install always writes A. B may contain arbitrary scratch data.
        result['provision_sha256'] = headers['B']['header_sha256']
    if scratch:
        # Record provenance without issuing a reusable full-backup allocation.
        result['scratch'] = allocation
    write_new(output / 'plan.json', (json.dumps(result, indent=2) + '\n').encode())
    return result


def fallback_binding(fd, card_sectors, unit, slot, *, autonomous=True, window=None):
    raw = read_at(fd, header_sectors(unit)[slot], 1)
    state, header = check_header(raw, slot, card_sectors, unit=unit)
    if state != 'valid' or (autonomous and not header['autonomous']) or bad_extent(fd, header) is not None:
        raise ValueError('Slot %s failed fallback verification' % slot)
    if window and any(overlaps(*window, e['first_sector'], sectors(e['bytes']), unit)
                      for e in header['extents']):
        raise ValueError('Write window shares an allocation unit with the fallback')
    return slot_identity(header)


def slot_binding(fd, plan, payload, header):
    """Verify the candidate and return the original peer digest for apply or installation."""
    (first, data), (at, raw) = payload, header
    count, slot = plan['card_sectors'], plan['slot']
    unit = plan['allocation_unit_sectors']
    if unit is None:  # Historical schema 1 allocation, offline only.
        unit = LEGACY_ALLOCATION_UNIT
    headers = header_sectors(unit)
    size = sectors(len(data))
    if (os.fstat(fd).st_size != count * SECTOR or at != headers[slot] or len(raw) != SECTOR
            or first < BOOT_AREA_SECTORS or first + size > count
            or (unit == WIDE_UNIT and not wide_extent(slot, first, size))):
        raise ValueError('Slot plan disagrees with the card layout')
    trial = 'fallback' in plan
    state, candidate = check_header(raw, slot, count, unit=unit)
    if state != ('pending' if trial else 'valid') or candidate['generation'] != plan['generation']:
        raise ValueError('Slot header differs from the planned state or generation')
    for e in candidate['extents']:
        start = (e['first_sector'] - first) * SECTOR
        end = start + e['bytes']
        if not 0 <= start < end <= len(data) or sha(memoryview(data)[start:end]) != e['sha256']:
            raise ValueError('Slot payload differs from its header')

    peer = 'B' if slot == 'A' else 'A'
    if 'provision_sha256' in plan:
        if (trial or slot != 'A' or candidate['generation'] != 1 or plan['before']['selected'] is not None
                or sha(read_at(fd, headers[peer], 1)) != plan['provision_sha256']):
            raise ValueError('First installation requires the original peer header')
        return plan['provision_sha256']
    if plan['before']['selected'] != peer or (not trial and 'fallback_sha256' not in plan):
        raise ValueError('Regenerate this slot plan to identify the fallback')
    binding = fallback_binding(fd, count, unit, peer, autonomous=trial, window=(first, size))
    matched = binding == plan['fallback'] if trial else binding['header_sha256'] == plan['fallback_sha256']
    if not matched or binding['generation'] >= candidate['generation']:
        raise ValueError('The earlier fallback changed since planning')
    return binding['header_sha256']


def rollback_digest(fd, card_sectors, unit, slot):
    return fallback_binding(fd, card_sectors, unit, slot, autonomous=False)['header_sha256']


def apply(args):
    plan_path = Path(args.plan)
    plan_data = json.loads(plan_path.read_text())
    if plan_data.get('kind') != PLAN_KIND:
        raise ValueError('Not a boot-slot plan')
    if 'fallback' in plan_data:
        raise ValueError('Use the trial installer or stage on a working copy')
    payloads = []
    names = [record['name'] for record in plan_data['writes']]
    peer = 'B' if plan_data['slot'] == 'A' else 'A'
    undo = names == ['invalidate-' + peer]
    if not undo and names not in (['payload', 'header'], ['payload', 'header', 'boot0', 'monitor-package']):
        raise ValueError('Expected one slot update or one rollback')
    for record in plan_data['writes']:
        data = (plan_path.parent / record['file']).read_bytes()
        if sha(data) != record['sha256'] or len(data) != record['sectors'] * SECTOR:
            raise ValueError('Plan file identity mismatch: ' + record['file'])
        payloads.append(data)
    fd, card_sectors = open_image(args.card_image, writable=True)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if card_sectors != plan_data['card_sectors']:
            raise ValueError('Card image size differs from the plan')
        writes = plan_data['writes']
        if undo:
            unit = plan_data['allocation_unit_sectors']
            if writes[0]['first_sector'] != header_sectors(unit)[peer] or payloads[0] != bytes(SECTOR):
                raise ValueError('Rollback must invalidate the active slot header')
            if 'fallback_sha256' not in plan_data:
                raise ValueError('Regenerate this rollback plan to identify the fallback')
            if rollback_digest(fd, card_sectors, unit, plan_data['slot']) != plan_data['fallback_sha256']:
                raise ValueError('Fallback changed since planning')
        else:
            slot_binding(fd, plan_data, (writes[0]['first_sector'], payloads[0]), (writes[1]['first_sector'], payloads[1]))
            if len(writes) == 4 and (writes[2]['first_sector'] != 16 or writes[2]['sectors'] > 8192 - 16
                                     or writes[3]['first_sector'] != 32800 or writes[3]['sectors'] > BOOT_AREA_SECTORS - 32800):
                raise ValueError('Container writes outside the boot area')
        # Compare every extent before the first write; a changed image stops here.
        for record, data in zip(writes, payloads):
            current = read_at(fd, record['first_sector'], record['sectors'])
            if current != data and sha(current) != record['previous_sha256']:
                raise ValueError('Card image changed since planning: ' + record['name'])
        written = []
        for record, data in zip(writes, payloads):
            if read_at(fd, record['first_sector'], record['sectors']) == data:
                continue
            write_extent(fd, record['first_sector'], data, record['name'])
            written.append(record['name'])
            if record['name'] == args.stop_after:
                break
    finally:
        os.close(fd)
    return written


def rollback(args):
    fd, card_sectors = open_image(args.card_image)
    try:
        fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        allocation = json.loads(Path(args.allocation).read_bytes())
        check_allocation(allocation, card_sectors, read_at(fd, 0, 1), fd=fd)
        unit = allocation.get('allocation_unit_sectors', LEGACY_ALLOCATION_UNIT)
        current = inspect(fd, card_sectors, unit)
        active = current['selected']
        if not active:
            raise ValueError('No slot is selected; restore the card backup instead')
        other = 'B' if active == 'A' else 'A'
        result = current['slots'][other]
        fallback = rollback_digest(fd, card_sectors, unit, other)
        previous = read_at(fd, allocation['headers'][active], 1)
    finally:
        os.close(fd)
    output = new_directory(args.output)
    name = 'invalidate-' + active
    write_new(output / (name + '.bin'), bytes(SECTOR))
    result = {'schema': 1, 'kind': PLAN_KIND, 'card_sectors': card_sectors,
              'allocation_unit_sectors': unit, 'fallback_sha256': fallback,
              'slot': other, 'generation': result['generation'], 'before': public(current),
              'output_directory': str(output),
              'writes': [{'name': name, 'file': name + '.bin', 'first_sector': allocation['headers'][active],
                          'sectors': 1, 'sha256': sha(bytes(SECTOR)),
                          'previous_sha256': sha(previous), 'unchanged': False}]}
    write_new(output / 'plan.json', (json.dumps(result, indent=2) + '\n').encode())
    return result


def verify(args):
    fd, card_sectors = open_image(args.card_image)
    try:
        return public(inspect(fd, card_sectors, args.allocation_unit_sectors))
    finally:
        os.close(fd)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('allocate', help='Record slot ownership checked against a full card backup')
    p.add_argument('--backup', required=True)
    p.add_argument('--slot-a', required=True, metavar='FIRST:BLOCKS')
    p.add_argument('--slot-b', required=True, metavar='FIRST:BLOCKS')
    p.add_argument('--allocation-unit-sectors', type=address, required=True,
                   help='allocation unit reported by this card in SD Status, in 512-byte sectors')
    p.add_argument('--training-record', metavar='FIRST:BLOCKS',
                   help='extent for the DRAM training record')
    p.add_argument('--training-record-a', metavar='FIRST:BLOCKS', help='paired record copy A')
    p.add_argument('--training-record-b', metavar='FIRST:BLOCKS', help='paired record copy B')
    p.add_argument('--output', required=True)
    p = argparse.ArgumentParser(add_help=False)
    p.add_argument('--image', required=True, metavar='PATH@LOAD')
    p.add_argument('--entry', required=True, type=address)
    p.add_argument('--asset', action='append', default=[], metavar='PATH@LOAD')
    p.add_argument('--area', action='append', default=[], metavar='PATH@LOAD',
                   help='An extent of the application image area: the bytes of a run of the image\'s load segments '
                   'from LOAD. Repeatable up to AREA_EXTENTS, which is what stage 2 admits')
    p.add_argument('--elf', help='The image\'s ELF: the header takes the bytes that the flat image holds at its '
                   'a733_smp_build_id')
    p.add_argument('--build-id', type=parse_build_id, metavar='HEX', help='The image\'s build ID, in place of --elf')
    inputs = [p]
    p = sub.add_parser('stage', parents=inputs, help='Write one offline trial to an exclusive working copy')
    p.add_argument('--allocation', required=True)
    p.add_argument('--card-image', required=True)
    p.add_argument('--compatible-with', required=True, metavar='SLOT:GENERATION',
                   help='Attest this slot serves and both images use the unchanged installed files')
    p.set_defaults(container=None)
    p = sub.add_parser('plan', parents=inputs, help='Prepare the standby slot from an image or scratch captures')
    source = p.add_mutually_exclusive_group(required=True)
    source.add_argument('--allocation')
    source.add_argument('--scratch-sectors', type=address, help='Capacity of a card released for erasure')
    p.add_argument('--capture', action='append', help='Decoded scratch sector records from sd-backup-probe (repeatable)')
    p.add_argument('--allocation-unit-sectors', type=address, help='Larger of AU_SIZE and UHS_AU_SIZE for scratch')
    p.add_argument('--card-image', required=True, help='Existing image, or a NEW sparse install model for scratch')
    p.add_argument('--container', help='prepare-microsd-boot.py manifest to install after the slot')
    p.add_argument('--compatible-with', metavar='SLOT:GENERATION',
                   help='Plan a pending slot that shares installed files with this serving fallback')
    p.add_argument('--replace-pending', metavar='SLOT:GENERATION',
                   help='Replace this pending trial with a newer trial, retaining the named fallback')
    p.add_argument('--output', required=True, help='New plan directory')
    p = sub.add_parser('apply', help='Apply a plan to an ordinary card image file')
    p.add_argument('--plan', required=True)
    p.add_argument('--card-image', required=True)
    p.add_argument('--stop-after', help='Stop after this write, modeling an interrupted update')
    p = sub.add_parser('verify', help='Report slot states and the slot the loader selects')
    p.add_argument('--card-image', required=True)
    p.add_argument('--allocation-unit-sectors', type=address, required=True,
                   help='larger of AU_SIZE and UHS_AU_SIZE in sectors')
    p = sub.add_parser('rollback', help='Plan invalidation of the active slot header')
    p.add_argument('--card-image', required=True)
    p.add_argument('--allocation', required=True)
    p.add_argument('--output', required=True, help='New plan directory')
    args = parser.parse_args(argv)
    try:
        result = {'allocate': allocate, 'plan': plan, 'stage': plan, 'apply': apply,
                  'verify': verify, 'rollback': rollback}[args.command](args)
    except (ValueError, OSError, KeyError, json.JSONDecodeError, struct.error) as error:
        parser.exit(1, 'boot-slots: %s\n' % error)
    print(json.dumps(result, indent=2))
    if args.command == 'verify' and not result['selected']:
        sys.exit(1)


if __name__ == '__main__':
    main()
