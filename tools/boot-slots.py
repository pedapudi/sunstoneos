#!/usr/bin/env python3
"""Plan and check A/B boot slots on ordinary card image files (docs/boot-slots.md).

No command opens a block device. `apply` writes only an existing regular file,
such as a working copy of a card backup; it never writes a card.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import stat
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from card_ddr_layout import PAIRED_SECTORS, RECORD_SECTORS
import memory_layout
import storage_bounds

SECTOR = 512
HEADER_SECTORS = {'A': 8192, 'B': 16384}
BOOT_AREA_SECTORS = 40960
LEGACY_ALLOCATION_UNIT = 8192  # Historical schema 1 extent granularity.
# SD Physical Layer Simplified Specification 9.10, sections 4.10.2.4 and
# 4.10.2.9 (SD Status AU_SIZE and UHS_AU_SIZE).
SD_ALLOCATION_UNITS = (32, 64, 128, 256, 512, 1024, 2048, 4096, 8192,
                       16384, 24576, 32768, 49152, 65536, 131072)
SLOT_MAGIC = int.from_bytes(b'AS73SLOT', 'big')
# Six extents fill the 512-byte header up to its last 32 reserved bytes (boot/a733/stage2/loader.c, SLOT_EXTENTS); a
# header written for four extents reads the same.
VERSION, EXTENTS, IMAGE, ASSET = 1, 6, 1, 2
RESERVED = 480 - 64 - 64 * EXTENTS
# The application image area's extent: the image's load segments from app_area[0], copied as one span
# (docs/designs/application-memory-layout.md). A header holds at most one, after extent 0.
AREA = 3
# Header flag: stage 2 enters the slot on any cold boot of the card gate, not only a boot-once boot (rule 3 of
# docs/designs/card-boot.md). Every slot carries it (power-plan D3): the host reclaims a serving OS with `reboot usb`
# over USB0 (tools/board.py reclaim_os), a bounded session ends by itself, and a hang before the OS serves enters FEL.
# Stage 2 still reads the bit; it goes at the next stage-2 rewrite.
AUTONOMOUS = 1
LOAD_BASE, LOAD_LIMIT = memory_layout.record()['boot_slot_load']
AREA_BASE, AREA_LIMIT = memory_layout.record()['app_area']
HEADER = struct.Struct('<QIIQQIIQ16x')
EXTENT = struct.Struct('<QQQII32s')
ALLOCATION_KIND = 'a733-boot-slot-allocation'
PLAN_KIND = 'a733-boot-slot-plan'
MASK64 = (1 << 64) - 1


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
    data = os.pread(fd, count * SECTOR, sector * SECTOR)
    if len(data) != count * SECTOR:
        raise ValueError('Short card image read')
    return data


def pack_header(slot, generation, entry, extents, flags=0):
    body = HEADER.pack(SLOT_MAGIC, VERSION, 'AB'.index(slot), generation,
                       ~generation & MASK64, len(extents), flags, entry)
    for e in extents:
        body += EXTENT.pack(e['first_sector'], e['bytes'], e['load'], e['kind'], 0,
                            bytes.fromhex(e['sha256']))
    body += bytes(EXTENT.size * (EXTENTS - len(extents)) + RESERVED)
    return body + hashlib.sha256(body).digest()


def check_header(raw, slot, card_sectors):
    """Mirror boot/a733/stage2/loader.c header_check; return (state, header)."""
    magic, version, index, generation, inverse, count, flags, entry = HEADER.unpack_from(raw)
    if magic != SLOT_MAGIC:
        return 'absent', None
    if hashlib.sha256(raw[:480]).digest() != raw[480:512]:
        return 'digest', None
    if (version != VERSION or index != 'AB'.index(slot) or not generation
            or inverse != ~generation & MASK64 or not 1 <= count <= EXTENTS or flags & ~AUTONOMOUS
            or any(raw[48:64]) or any(raw[480 - RESERVED:480])):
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
                or first > card_sectors or size > card_sectors - first
                or load < base or load > limit or length > limit - load):
            return 'fields', None
        for other in extents:
            if (area and other['kind'] == AREA) or not (
                    load + length <= other['load'] or other['load'] + other['bytes'] <= load) or not (
                    first + size <= other['first_sector']
                    or other['first_sector'] + sectors(other['bytes']) <= first):
                return 'fields', None
        extents.append({'first_sector': first, 'bytes': length, 'load': load,
                        'kind': kind, 'sha256': digest.hex()})
    image = extents[0]
    if entry & 3 or entry < image['load'] or entry - image['load'] >= image['bytes']:
        return 'fields', None
    return 'valid', {'slot': slot, 'generation': generation, 'entry': entry, 'extents': extents,
                     'autonomous': bool(flags & AUTONOMOUS)}


def inspect(fd, card_sectors):
    """Select a slot exactly as the loader does, using image bytes for card reads."""
    slots = {}
    for slot, sector in HEADER_SECTORS.items():
        state, header = check_header(read_at(fd, sector, 1), slot, card_sectors)
        slots[slot] = {'header': state, 'generation': header['generation'] if header else 0,
                       'load': 'none', 'extent': 0, 'parsed': header}
    valid = [s for s in 'AB' if slots[s]['header'] == 'valid']
    # Newest generation first; equal generations try slot A first.
    order = sorted(valid, key=lambda s: (-slots[s]['generation'], s))
    selected = None
    for slot in order:
        result = slots[slot]
        result['load'] = 'done'
        for index, extent in enumerate(result['parsed']['extents']):
            data = read_at(fd, extent['first_sector'], sectors(extent['bytes']))[:extent['bytes']]
            if sha(data) != extent['sha256']:
                result['load'], result['extent'] = 'digest', index
                break
        if result['load'] == 'done':
            selected = slot
            break
    return {'selected': selected, 'slots': slots}


def public(report):
    return {'selected': report['selected'],
            'slots': {s: {k: v for k, v in r.items() if k != 'parsed'}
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


def overlaps(a_first, a_blocks, b_first, b_blocks):
    return a_first < b_first + b_blocks and b_first < a_first + a_blocks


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


def check_allocation(allocation, card_sectors, sector0):
    schema = allocation.get('schema')
    if (type(schema) is not int or schema not in (1, 2) or allocation.get('kind') != ALLOCATION_KIND
            or allocation.get('owner') != 'SunstoneOS'
            or allocation.get('headers') != HEADER_SECTORS
            or allocation.get('card_sectors') != card_sectors):
        raise ValueError('Allocation does not describe this card image layout')
    if sha(sector0) != allocation.get('mbr_sha256'):
        raise ValueError('Partition sector changed since allocation')
    if schema == 2:
        unit = allocation.get('allocation_unit_sectors')
        if type(unit) is not int or unit not in SD_ALLOCATION_UNITS:
            raise ValueError('Schema 2 requires a valid SD Status allocation unit')
        if unit > HEADER_SECTORS['A']:
            raise ValueError('Slot A header shares the reported allocation unit with boot0')
    else:
        if 'allocation_unit_sectors' in allocation:
            raise ValueError('Schema 1 uses legacy alignment without an SD Status allocation unit')
        unit = 1  # Schema 1 checks extent overlap in sectors after validating 4 MiB ownership.

    def valid_extent(extent, minimum):
        return (isinstance(extent, dict) and set(extent) == {'first', 'blocks'}
                and type(extent['first']) is int and type(extent['blocks']) is int
                and BOOT_AREA_SECTORS <= extent['first']
                and minimum <= extent['blocks'] <= card_sectors - extent['first'])

    def shared_unit(a, b):
        return (a['first'] // unit <= (b['first'] + b['blocks'] - 1) // unit
                and b['first'] // unit <= (a['first'] + a['blocks'] - 1) // unit)

    slots = allocation.get('slots', {})
    if set(slots) != {'A', 'B'}:
        raise ValueError('Allocation must assign exactly slots A and B')
    for name, s in slots.items():
        if not valid_extent(s, 1):
            raise ValueError('Slot %s is outside the card payload area' % name)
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
        if shared_unit(p, {'first': 0, 'blocks': BOOT_AREA_SECTORS}) or any(shared_unit(p, s) for s in owned):
            raise ValueError('Partition %#x at sector %d overlaps the boot area or a slot'
                             % (p['type'], p['first']))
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
    fd, card_sectors = open_image(args.backup)
    try:
        sector0 = read_at(fd, 0, 1)
        digest = hashlib.sha256()
        for offset in range(0, card_sectors * SECTOR, 1 << 24):
            digest.update(os.pread(fd, 1 << 24, offset))
        for slot, sector in HEADER_SECTORS.items():
            raw = read_at(fd, sector, 1)
            if any(raw) and HEADER.unpack_from(raw)[0] != SLOT_MAGIC:
                raise ValueError('Header sector %d holds data that is not a slot header' % sector)
    finally:
        os.close(fd)
    allocation = {'schema': 2, 'kind': ALLOCATION_KIND, 'owner': 'SunstoneOS',
                  'card_sectors': card_sectors, 'headers': HEADER_SECTORS,
                  'allocation_unit_sectors': args.allocation_unit_sectors,
                  'slots': {'A': parse_extent(args.slot_a), 'B': parse_extent(args.slot_b)},
                  **({'training_record': parse_extent(args.training_record)} if args.training_record else {}),
                  **({'training_records': {'A': parse_extent(pair_a), 'B': parse_extent(pair_b)}} if pair_a else {}),
                  'backup': {'bytes': card_sectors * SECTOR, 'sha256': digest.hexdigest()},
                  'mbr_sha256': sha(sector0),
                  'partition_table': 'mbr' if mbr_partitions(sector0) is not None else 'none'}
    check_allocation(allocation, card_sectors, sector0)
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


def session_host():
    spec = importlib.util.spec_from_file_location('boot_slot_session', Path(__file__).resolve().parents[1] / 'apps/os/host.py')
    host = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(host)
    return host


def card_write_check(raw, assets, read):
    """A slot session that grants card-write writes the card's files inside its first input, the write bounds
    (apps/os/sd_owner.c write_granted). One slot asset must hold that input, and its range must lie inside the FAT32
    volume of the card image the slot is planned on (tools/storage_bounds.py volume), read through read(sector)."""
    host = session_host()
    decoded = host.session_decode(raw)
    if not decoded['devices'] & host.abi.DEVICES['card-write']:
        return None
    address, length, digest = host.INPUT.unpack_from(decoded['extents'][host.INPUTS])
    held = [data[address - load:address - load + length] for load, data in assets
            if load <= address and address + length <= load + len(data)]
    if len(held) != 1 or hashlib.sha256(held[0]).digest() != digest:
        raise ValueError('No one slot asset holds the session\'s card write bounds')
    return storage_bounds.admit_card_input(held[0], storage_bounds.volume(read))


def os_session_generation(raw, generation, *, legacy=False):
    """Bind a cold session and its requested CPU grant to the selected slot."""
    if type(generation) is not int or not 0 < generation <= MASK64:
        raise ValueError('Slot generation must be a nonzero unsigned 64-bit integer')
    if not legacy:
        host = session_host()
        decoded = host.session_decode(raw)
        if (struct.unpack_from('<3Q', raw) != (0x4153373342535332, 2, host.PREFIX_BYTES) or
                struct.unpack_from('<2Q', raw, 24) != (0, 0)):
            raise ValueError('Expected an unassigned zero-epoch typed OS template')
        # Every slot boots on a power-up (AUTONOMOUS). Nobody can replug the bench, so an image with no end of its own
        # must be one the host can stop: a session with no run time must grant usb-device, for `reboot usb` over USB0
        # (docs/designs/card-boot.md, rule 3, failure mode F6).
        if not host.decode_run(decoded['extents'])['run_us'] and not decoded['devices'] & host.abi.DEVICES['usb-device']:
            raise ValueError('A slot session with no run time must grant usb-device, so the host can stop it')
        grant = decoded['extents'].get(host.CPU_GRANT)
        if grant is not None and struct.unpack_from('<2Q', grant, 32) != (0, 0):
            raise ValueError('Expected an unassigned typed CPU grant')
        result = bytearray(raw)
        struct.pack_into('<Q', result, 32, generation)
        if grant is not None and struct.unpack_from('<I', grant, 48)[0]:
            struct.pack_into('<Q', result, decoded['offsets'][host.CPU_GRANT] + 40, generation)
        return bytes(result)
    # Historical launch profiles explicitly select their fixed layout.
    if (len(raw) not in (808, 904, 1080, 1176) or struct.unpack_from('<3Q', raw) !=
            (0x4153373342535332, 2, 592) or struct.unpack_from('<2Q', raw, 24) != (0, 0) or
            struct.unpack_from('<I', raw, 400)[0] != 2 or
            struct.unpack_from('<3Q', raw, 592) != (0x415337334f534131, 1, len(raw))):
        raise ValueError('Expected an unassigned zero-epoch recorded OS template')
    result = bytearray(raw)
    struct.pack_into('<Q', result, 32, generation)
    if len(raw) in (904, 1176):
        base = len(raw) - 96
        if (struct.unpack_from('<3Q', raw, base) != (0x4153373343505531, 1, 96) or
                struct.unpack_from('<2Q', raw, base + 32) != (0, 0) or
                struct.unpack_from('<I', raw, base + 48)[0] != 3):
            raise ValueError('Expected an unassigned recorded-card CPU grant')
        struct.pack_into('<Q', result, base + 40, generation)
    return bytes(result)


def plan(args):
    allocation_raw = Path(args.allocation).read_bytes()
    allocation = json.loads(allocation_raw)
    fd, card_sectors = open_image(args.card_image)
    try:
        sector0 = read_at(fd, 0, 1)
        slots = check_allocation(allocation, card_sectors, sector0)
        current = inspect(fd, card_sectors)
        generation = max([r['generation'] for r in current['slots'].values()
                          if r['header'] == 'valid'] + [0]) + 1
        if generation > MASK64:
            raise ValueError('A valid header holds the last generation number')
        slot = 'B' if current['selected'] == 'A' else 'A'
        region = slots[slot]
        # A valid header from another tool may place its extents anywhere
        # beyond the boot area; writing such a region would destroy that slot.
        for name, result in current['slots'].items():
            if name == slot:
                continue
            for extent in (result['parsed'] or {'extents': []})['extents']:
                if overlaps(extent['first_sector'], sectors(extent['bytes']),
                            region['first'], region['blocks']):
                    raise ValueError('Valid slot %s header has an extent in the slot %s region'
                                     % (name, slot))
        session_path = getattr(args, 'os_session', None)
        bound_session = os_session_generation(Path(session_path).read_bytes(), generation,
                                              legacy=getattr(args, 'legacy_os_session', False)) if session_path else None
        loads = [(parse_load(args.image), IMAGE)]
        if session_path:
            loads.append(((Path(session_path), 0x41f00000), ASSET))
        loads += [(parse_load(a), ASSET) for a in args.asset]
        if getattr(args, 'area', None):
            loads.append((parse_load(args.area), AREA))
        if bound_session is not None and not getattr(args, 'legacy_os_session', False):
            card_write_check(bound_session, [(load, Path(path).read_bytes()) for (path, load), kind in loads[2:] if kind == ASSET],
                             lambda first: read_at(fd, first, 1))
        if len(loads) > EXTENTS:
            raise ValueError('A slot holds one image and at most %d assets or area extents' % (EXTENTS - 1))
        payload, extents, sector = bytearray(), [], region['first']
        for (path, load), kind in loads:
            data = bound_session if session_path and load == 0x41f00000 and Path(path) == Path(session_path) else Path(path).read_bytes()
            sector = region['first'] + (len(payload) // SECTOR + 7) // 8 * 8
            payload += bytes((sector - region['first']) * SECTOR - len(payload))
            payload += data + bytes(sectors(len(data)) * SECTOR - len(data))
            extents.append({'name': Path(path).name, 'first_sector': sector, 'bytes': len(data),
                            'load': load, 'kind': kind, 'sha256': sha(data)})
        if len(payload) > region['blocks'] * SECTOR:
            raise ValueError('Payload exceeds slot %s' % slot)
        flags = AUTONOMOUS
        header = pack_header(slot, generation, args.entry, extents, flags)
        if check_header(header, slot, card_sectors)[0] != 'valid':
            raise ValueError('Slot contents violate the loader admission rules')
        # After an interrupted apply that wrote its header, the new slot is
        # selected and a fresh plan would overwrite the previous image.
        active = current['slots'][current['selected']]['parsed'] if current['selected'] else None
        same = lambda e: (e['bytes'], e['load'], e['kind'], e['sha256'])
        if active and active['entry'] == args.entry and active['autonomous'] == bool(flags) and \
                [same(e) for e in active['extents']] == [same(e) for e in extents]:
            raise ValueError('Selected slot %s already holds these contents; if an earlier plan '
                             'stopped, resume it with apply' % current['selected'])
        # The payload precedes its header; a new monitor follows a valid slot.
        writes = [('payload', region['first'], bytes(payload)),
                  ('header', HEADER_SECTORS[slot], header)]
        if args.container:
            writes += container_writes(args.container)
        records = []
        for name, first, data in writes:
            previous = read_at(fd, first, len(data) // SECTOR)
            records.append({'name': name, 'file': name + '.bin', 'first_sector': first,
                            'sectors': len(data) // SECTOR, 'sha256': sha(data),
                            'previous_sha256': sha(previous), 'unchanged': previous == data})
    finally:
        os.close(fd)
    for i, a in enumerate(records):
        for b in records[i + 1:]:
            if overlaps(a['first_sector'], a['sectors'], b['first_sector'], b['sectors']):
                raise ValueError('Planned writes overlap')
    output = new_directory(args.output)
    if bound_session is not None:
        write_new(output / 'os-session.bin', bound_session)
    for (name, _, data), record in zip(writes, records):
        write_new(output / record['file'], data)
    result = {'schema': 1, 'kind': PLAN_KIND, 'card_sectors': card_sectors,
              'allocation_sha256': sha(allocation_raw), 'slot': slot, 'generation': generation,
              'entry': args.entry, 'autonomous': bool(flags), 'extents': extents, 'before': public(current),
              'writes': records,
              'output_directory': str(output)}
    write_new(output / 'plan.json', (json.dumps(result, indent=2) + '\n').encode())
    return result


def apply(args):
    plan_path = Path(args.plan)
    plan_data = json.loads(plan_path.read_text())
    if plan_data.get('kind') != PLAN_KIND:
        raise ValueError('Not a boot-slot plan')
    payloads = []
    for record in plan_data['writes']:
        data = (plan_path.parent / record['file']).read_bytes()
        if sha(data) != record['sha256'] or len(data) != record['sectors'] * SECTOR:
            raise ValueError('Plan file identity mismatch: ' + record['file'])
        payloads.append(data)
    fd, card_sectors = open_image(args.card_image, writable=True)
    try:
        if card_sectors != plan_data['card_sectors']:
            raise ValueError('Card image size differs from the plan')
        # Compare every extent before the first write; a changed image stops here.
        for record, data in zip(plan_data['writes'], payloads):
            current = read_at(fd, record['first_sector'], record['sectors'])
            if current != data and sha(current) != record['previous_sha256']:
                raise ValueError('Card image changed since planning: ' + record['name'])
        written = []
        for record, data in zip(plan_data['writes'], payloads):
            if read_at(fd, record['first_sector'], record['sectors']) == data:
                continue
            if os.pwrite(fd, data, record['first_sector'] * SECTOR) != len(data):
                raise ValueError('Short card image write: ' + record['name'])
            os.fsync(fd)
            written.append(record['name'])
            if record['name'] == args.stop_after:
                break
    finally:
        os.close(fd)
    return written


def rollback(args):
    fd, card_sectors = open_image(args.card_image)
    try:
        current = inspect(fd, card_sectors)
        active = current['selected']
        if not active:
            raise ValueError('No slot is selected; restore the card backup instead')
        other = 'B' if active == 'A' else 'A'
        result = current['slots'][other]
        if result['header'] != 'valid':
            raise ValueError('Slot %s is not valid; restore the card backup instead' % other)
        for extent in result['parsed']['extents']:
            data = read_at(fd, extent['first_sector'], sectors(extent['bytes']))[:extent['bytes']]
            if sha(data) != extent['sha256']:
                raise ValueError('Slot %s payload differs from its header; restore the backup' % other)
        previous = read_at(fd, HEADER_SECTORS[active], 1)
    finally:
        os.close(fd)
    output = new_directory(args.output)
    name = 'invalidate-' + active
    write_new(output / (name + '.bin'), bytes(SECTOR))
    result = {'schema': 1, 'kind': PLAN_KIND, 'card_sectors': card_sectors,
              'slot': other, 'generation': result['generation'], 'before': public(current),
              'output_directory': str(output),
              'writes': [{'name': name, 'file': name + '.bin', 'first_sector': HEADER_SECTORS[active],
                          'sectors': 1, 'sha256': sha(bytes(SECTOR)),
                          'previous_sha256': sha(previous), 'unchanged': False}]}
    write_new(output / 'plan.json', (json.dumps(result, indent=2) + '\n').encode())
    return result


def verify(args):
    fd, card_sectors = open_image(args.card_image)
    try:
        return public(inspect(fd, card_sectors))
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
    p = sub.add_parser('plan', help='Prepare the standby slot without writing the image')
    p.add_argument('--allocation', required=True)
    p.add_argument('--card-image', required=True)
    p.add_argument('--image', required=True, metavar='PATH@LOAD')
    p.add_argument('--entry', required=True, type=address)
    p.add_argument('--asset', action='append', default=[], metavar='PATH@LOAD')
    p.add_argument('--area', metavar='PATH@LOAD',
                   help='The application image area: the bytes of the image\'s load segments from LOAD, gaps zero')
    p.add_argument('--os-session', help='Unassigned zero-epoch typed OS session; bind its slot generation')
    p.add_argument('--legacy-os-session', action='store_true', help='Use the historical fixed recorded OS session layout')
    p.add_argument('--container', help='prepare-microsd-boot.py manifest to install after the slot')
    p.add_argument('--output', required=True, help='New plan directory')
    p = sub.add_parser('apply', help='Apply a plan to an ordinary card image file')
    p.add_argument('--plan', required=True)
    p.add_argument('--card-image', required=True)
    p.add_argument('--stop-after', help='Stop after this write, modeling an interrupted update')
    p = sub.add_parser('verify', help='Report slot states and the slot the loader selects')
    p.add_argument('--card-image', required=True)
    p = sub.add_parser('rollback', help='Plan invalidation of the active slot header')
    p.add_argument('--card-image', required=True)
    p.add_argument('--output', required=True, help='New plan directory')
    args = parser.parse_args(argv)
    try:
        result = {'allocate': allocate, 'plan': plan, 'apply': apply,
                  'verify': verify, 'rollback': rollback}[args.command](args)
    except (ValueError, OSError, KeyError, json.JSONDecodeError, struct.error) as error:
        parser.exit(1, 'boot-slots: %s\n' % error)
    print(json.dumps(result, indent=2))
    if args.command == 'verify' and not result['selected']:
        sys.exit(1)


if __name__ == '__main__':
    main()
