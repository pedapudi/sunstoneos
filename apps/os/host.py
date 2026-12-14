#!/usr/bin/env python3
"""Offline SunstoneOS typed-session and result records.

Application payloads remain opaque. Device evidence and transport ownership
are validated by the caller before it uses these records for a board launch.
"""
import hashlib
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
session_lifetime = module('ss_host_session_lifetime', ROOT / 'tools/session_lifetime.py')
PREFIX_BYTES = 592
LAYOUT = memory_layout.record()
STAGING_BYTES = LAYOUT['monitor']['range'][0] - LAYOUT['image']['session']
SESSION_MAGIC, SESSION_VERSION = 0x324e4f4953534553, 1
BIND_SID = 1
HEADER = struct.Struct('<QQIIII32s')
EXTENT = struct.Struct('<II')
# The run description (include/sunstone_session.h): struct ss_input_fact, ss_output_fact and ss_run_fact.
INPUT = struct.Struct('<QQ32s')
OUTPUT = struct.Struct('<QQ')
RUN = struct.Struct('<3Q')
# The extent types of include/sunstone_session.h, and the records of the OS services as apps/os/os-services.h declares them.
EXTENTS = abi.abi_enum('include/sunstone_session.h', 'SS_EXTENT_')
THERMAL, AUDIO, NPU, CPU_GRANT, JPEG, USB_MEMORY, INPUTS, DMA, OUTPUTS, RUN_FACT = (EXTENTS[n] for n in (
    'THERMAL', 'AUDIO', 'NPU', 'CPU_GRANT', 'JPEG', 'USB_MEMORY', 'INPUTS', 'DMA', 'OUTPUTS', 'RUN'))
LARGE = EXTENTS['LARGE']     # struct ss_large_region per large region (tools/sunstone_abi.py large_records)
TIME = EXTENTS['TIME']       # struct ss_time_server_fact: the time client's declared server
RECORDS = {EXTENTS[extent[len('SS_EXTENT_'):]]: {'grant': grant, 'bytes': abi.c_constant(size),
                                                  'magic': abi.c_constant(magic), 'version': abi.c_constant(version)}
           for grant, extent, _field, size, magic, version, _need in abi.os_service_rows('OS_RECORD_ROWS')}
SERVICE_BYTES = {THERMAL: 216, **{kind: r['bytes'] for kind, r in RECORDS.items()}}
# The NPU record is version 4 (apps/os/npu-session.h): the declaration, the bounds of its run-time graphs and the input region
# that holds the graphs admission copies.
SERVICE_VERSION = {kind: r['version'] for kind, r in RECORDS.items()}
NPU_DECLARATION_OFFSET = 240  # slots, in_flight, graphs, links: four u32
SERVICE_MAGIC = {THERMAL: 0x415337334f534131, **{kind: r['magic'] for kind, r in RECORDS.items()}}
RESULT_MAGIC, RESULT_VERSION, RESULT_FINISHED = 0x31544c5553455241, 1, 1
RESULT_FAILED, RESULT_PUBLISHED = 2, 3
# include/sunstone_session.h struct ss_failure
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


def session_capacity(symbols):
    """Bytes that fit both the upload range and the linked sealed buffer."""
    if '__os_sealed_payload' in symbols:
        capacity = symbols['__os_sealed_end'][0] - symbols['__os_sealed_payload'][0]
    elif 'os_sealed' in symbols and 'os_crumb_lifetime' in symbols:
        # Legacy images place ready and lifetime after the payload.
        capacity = symbols['os_crumb_lifetime'][0] - symbols['os_sealed'][0] - 4
    else:
        return STAGING_BYTES
    require(capacity >= PREFIX_BYTES + HEADER.size, 'The linked image has no typed session buffer.')
    return min(STAGING_BYTES, capacity)


NPU_POOL_REQUEST_OFFSET = 64  # pool_base, pool_bytes: two u64 after the owner words and the four u32 (apps/os/npu-session.h)


def set_npu_pool_request(services, base=0, size=0):
    """The services with the NPU record's placement request set to (base, size), zero when nobody asks.

    A request exists only when someone asks for one: whatever a template holds in those two words is replaced, so a session
    made from an older template or another run's session never carries a stale request. A session without an NPU record is
    unchanged."""
    require(type(base) is int and type(size) is int and base >= 0 and size >= 0 and (base == 0) == (size == 0),
            'An NPU pool request names both a base and a size, or neither.')
    if NPU not in services:
        return services
    services = dict(services)
    npu = bytearray(services[NPU])
    struct.pack_into('<QQ', npu, NPU_POOL_REQUEST_OFFSET, base, size)
    services[NPU] = bytes(npu)
    return services


def parse_npu_pool(text):
    """(base, size) from 'BASE:BYTES' (decimal or 0x), (0, 0) for an empty or zero request."""
    base, size = (int(part, 0) for part in str(text or '0:0').split(':'))
    require(base >= 0 and size >= 0 and (base == 0) == (size == 0), 'An NPU pool request names both a base and a size, or neither.')
    return base, size


def run_description(inputs=(), outputs=(), run_us=0, return_reserve_us=5000000, result_bytes=None, taken=()):
    """The run description of a session (docs/designs/application-manifest-removal.md, "The harness separates from the
    application"): {'inputs': [(address, data)], 'outputs': [(address, bytes)], 'run_us', 'return_reserve_us',
    'result_bytes'}.

    The host places the inputs, then the outputs (their sizes in outputs), from the start of the application window, then
    the slot 1 area, then upper memory (tools/sunstone_abi.py place). run_us 0 lets the session lifetime bound the run; the
    return reserve defaults to OS_CPU_RETURN_RESERVE_US (apps/os/cpu-return.h); the result size defaults to the failure
    record (struct ss_failure), the least a failure return publishes. taken is the memory the image itself occupies in those
    areas, (address, bytes) pairs: its application image area (tools/memory_layout.py app_extents)."""
    values = [bytes(data) for data in inputs]
    sizes = [int(n) for n in outputs]
    require(all(n > 0 for n in sizes), 'An output has at least one byte.')
    addresses = abi.place([max(1, len(v)) for v in values] + sizes, taken)
    run = {'inputs': list(zip(addresses[:len(values)], values)), 'outputs': list(zip(addresses[len(values):], sizes)),
           'run_us': run_us, 'return_reserve_us': return_reserve_us,
           'result_bytes': FAILURE.size if result_bytes is None else result_bytes}
    require(all(type(run[k]) is int and 0 <= run[k] < 1 << 64 for k in ('run_us', 'return_reserve_us', 'result_bytes')),
            'Run deadlines and result size are unsigned 64-bit integers.')
    return run


def input_facts(run):
    """The INPUTS extent of a run description and its upload plan."""
    facts, uploads = bytearray(), []
    for index, (address, data) in enumerate(run['inputs']):
        digest = hashlib.sha256(data).digest()
        facts.extend(INPUT.pack(address, len(data), digest))
        uploads.append({'index': index, 'address': address, 'bytes': len(data), 'sha256': digest.hex()})
    return bytes(facts), uploads


def run_extents(run):
    """The INPUTS, OUTPUTS and RUN extents of a run description, the absent lists left out."""
    facts, _ = input_facts(run)
    records = {INPUTS: facts} if facts else {}
    if run['outputs']:
        records[OUTPUTS] = b''.join(OUTPUT.pack(a, n) for a, n in run['outputs'])
    records[RUN_FACT] = RUN.pack(run['run_us'], run['return_reserve_us'], run['result_bytes'])
    return records


def decode_run(extents):
    """The run description that a decoded session carries, inputs as (address, bytes, sha256 hex)."""
    facts, outputs, run = extents.get(INPUTS, b''), extents.get(OUTPUTS, b''), extents.get(RUN_FACT)
    require(len(facts) % INPUT.size == 0 and len(outputs) % OUTPUT.size == 0 and run is not None and len(run) == RUN.size,
            'Malformed run description extents.')
    run_us, reserve, result = RUN.unpack(run)
    return {'inputs': [(a, n, d.hex()) for a, n, d in INPUT.iter_unpack(facts)], 'outputs': list(OUTPUT.iter_unpack(outputs)),
            'run_us': run_us, 'return_reserve_us': reserve, 'result_bytes': result}


def run_placed(run):
    """The placement rule of the OS (apps/os/session.c run_placed): every input and output in an area, upper memory on
    2 MiB blocks, and none overlapping another."""
    spans = []
    for address, size in [(a, n) for a, n, *_ in run['inputs']] + list(run['outputs']):
        area = next((i for i, (low, high) in enumerate(abi.AREAS) if low <= address and address + size <= high), None)
        require(area is not None and (area == 0 or address % abi.BLOCK == 0),
                'Input or output at %#x (%d bytes) is outside the window and upper memory.' % (address, size))
        end = address + size if area == 0 else -(-(address + size) // abi.BLOCK) * abi.BLOCK
        spans.append((address, end))
    spans.sort()
    require(all(a[1] <= b[0] for a, b in zip(spans, spans[1:])), 'Inputs or outputs overlap.')


def session_decode(raw, identity=None, admit=False, *, capacity=STAGING_BYTES):
    """Decode a typed session. With identity (the image's build ID, hex) the session must name that build; with identity or
    admit the admission rules of apps/os/session.c apply."""
    raw = bytes(raw)
    require(PREFIX_BYTES + HEADER.size <= len(raw) <= min(capacity, STAGING_BYTES),
            'Typed session size is outside the staging or sealed extent.')
    magic, version, size, count, devices, flags, digest = HEADER.unpack_from(raw, PREFIX_BYTES)
    require((magic, version, size) == (SESSION_MAGIC, SESSION_VERSION, len(raw)), 'Invalid typed session header.')
    require(not flags & ~BIND_SID and not devices & ~sum(abi.DEVICES.values()), 'Unknown session devices or flags.')
    extents, offsets, offset = {}, {}, PREFIX_BYTES + HEADER.size
    for _ in range(count):
        require(offset + EXTENT.size <= len(raw), 'Truncated session extent header.')
        kind, size = EXTENT.unpack_from(raw, offset)
        offset += EXTENT.size
        require(kind < 32 and kind not in extents, 'Duplicate or invalid session extent type.')
        padded = (size + 7) & ~7
        require(offset + padded <= len(raw), 'Truncated session extent payload.')
        require(not any(raw[offset + size:offset + padded]), 'Nonzero session extent padding.')
        offsets[kind], extents[kind] = offset, raw[offset:offset + size]
        offset += padded
    require(offset == len(raw), 'Unconsumed typed session bytes.')
    sizes = dict(SERVICE_BYTES)
    versions = {kind: SERVICE_VERSION.get(kind, 1) for kind in SERVICE_BYTES}
    for kind, size in sizes.items():
        require(kind not in extents or len(extents[kind]) == size, 'Invalid service extent size.')
    require(THERMAL in extents, 'Missing thermal service extent.')
    legacy_bytes = PREFIX_BYTES + sum(sizes[kind] for kind in extents if kind in sizes)
    for kind in sizes:
        if kind in extents:
            size = legacy_bytes if kind == THERMAL else sizes[kind]
            require(struct.unpack_from('<3Q', extents[kind]) == (SERVICE_MAGIC[kind], versions[kind], size),
                    'Invalid service record header.')
    if NPU in extents:
        declaration = struct.unpack_from('<6I', extents[NPU], NPU_DECLARATION_OFFSET)
        require(declaration[0] and declaration[1] and declaration[2],
                'The NPU record declares no slots, in-flight depth or graphs.')
    if LARGE in extents:
        require(len(extents[LARGE]) % abi.LARGE.size == 0 and
                all(abi.LARGE.unpack_from(extents[LARGE], i)[0] == i // abi.LARGE.size
                    for i in range(0, len(extents[LARGE]), abi.LARGE.size)), 'Malformed large-region records.')
    # apps/os/session.c: DMA0 is the OS's from startup (apps/os/dma-open.c); a session cannot describe it.
    require(DMA not in extents, 'A session cannot carry a DMA0 extent: the OS owns DMA0.')
    if USB_MEMORY in extents:
        value=extents[USB_MEMORY]
        require(len(value)==64 and struct.unpack_from('<4Q',value)==(1,0x42200000,0x800000,0x7a000000),
                'Invalid USB memory profile geometry.')
    if JPEG in extents:
        value=extents[JPEG]
        require(len(value)==856 and value[:PREFIX_BYTES]==raw[:PREFIX_BYTES], 'JPEG extent prefix differs.')
        require(struct.unpack_from('<3Q',value,PREFIX_BYTES)==(0x415337334a504132,4,856), 'Invalid camera JPEG extent header.')
        require(not any(value[768:832]), 'Camera JPEG extent must not fabricate fixture or reference identity.')
    if TIME in extents:
        # apps/os/session.c time_server_valid: a unicast address, a port, zero padding, and the radio granted.
        value = extents[TIME]
        require(len(value) == 8, 'Invalid time server extent size.')
        address, (port, reserved) = value[:4], struct.unpack_from('<HH', value, 4)
        require(port and not reserved and any(address) and address != b'\xff' * 4 and address[0] != 127 and
                not 224 <= address[0] <= 239, 'The time server extent names no unicast address and port.')
        require(devices & abi.DEVICES['radio'], 'A time server extent needs the radio device.')
    # apps/os/session.c: the card-write grant names its bounds, the session's first input.
    require(not devices & abi.DEVICES['card-write'] or INPUTS in extents,
            'The card-write device needs the card\'s write bounds as the first input.')
    if identity is not None:
        require(digest.hex() == identity, 'Session image identity differs from the image build ID.')
    run = None
    if admit or identity is not None:
        # The image routes every linked service's interrupt; the EL3 admission bounds the grant by the services it links.
        # The headset device (bit 3) is retired: a headset is a Hands-Free peer of the bluetooth device (apps/os/session.c).
        require(not devices & abi.DEVICES['audio-headset'], 'The headset device is retired; use the bluetooth device.')
        capture = devices & abi.DEVICES['audio-i2s']
        # A session without USB storage binds to the board's SID; I2S capture needs no storage (apps/os/session.c).
        require(devices & 1 or flags & BIND_SID, 'A session without storage requires SID binding.')
        workload = struct.unpack_from('<I', raw, 400)[0]
        expected = 0 if devices & 0xe2 else 0 if devices & 1 else 2
        if devices & (abi.DEVICES['radio'] | abi.DEVICES['bluetooth']):
            # The radio owner, the module's one owner, for the Wi-Fi station (radio) or the Bluetooth controller
            # (bluetooth), adds the radio bit to the USB host's task set: 1 with the USB host, 3 without. Without the
            # radio device the station stays off (board_radio_station, apps/os/radio.c).
            require(workload == expected | 1, 'Board workload differs from the radio owner grant.')
        else:
            require(workload == expected, 'Board workload differs from device grant.')
        run = decode_run(extents)
        run_placed(run)
        if capture == abi.DEVICES['audio-i2s']:
            require(AUDIO in extents, 'Capture grant requires audio service extent.')
            # The open checks the length against its format's frame bounds (ss_capture_open); admission has no format.
            require(struct.unpack_from('<I', extents[AUDIO], 164)[0], 'Capture length is zero.')
    return {'devices': devices, 'flags': flags, 'identity': digest.hex(), 'run': run,
            'extents': extents, 'offsets': offsets}


def session_bytes(prefix, services, run, devices, flags=0, *, capacity=STAGING_BYTES):
    """Build a typed session from existing board and service record producers and a run description (run_description).
    The header names the image's build ID, which the prefix carries (its image field)."""
    require(len(prefix) == PREFIX_BYTES, 'Board prefix size differs.')
    records = dict(services)
    require(not {INPUTS, OUTPUTS, RUN_FACT} & set(records), 'The run description supplies the INPUTS, OUTPUTS and RUN extents.')
    records.update(run_extents(run))
    body = bytearray()
    for kind, data in records.items():
        data = bytes(data)
        body.extend(EXTENT.pack(kind, len(data)))
        body.extend(data)
        body.extend(bytes((-len(data)) % 8))
    raw = bytes(prefix) + HEADER.pack(SESSION_MAGIC, SESSION_VERSION, PREFIX_BYTES + HEADER.size + len(body),
                                    len(records), devices, flags, bytes(prefix[48:80])) + body
    session_decode(raw, bytes(prefix[48:80]).hex(), capacity=capacity)
    return raw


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
            'Application result is incomplete or belongs to another session.')
    require(used <= len(raw) - RESULT.size, 'Application result payload exceeds capacity.')
    return raw[RESULT.size:RESULT.size + used]


def published_location(raw, epoch, generation, result_bytes=None):
    """(address, bytes) of the published record that the fixed record names (status PUBLISHED), or None when the fixed
    record holds a failure. The record lies below 4 GiB, where the runner's FEL reads reach; with result_bytes (the
    session's) its size must be that capacity plus the header."""
    raw = bytes(raw)
    require(len(raw) == RESULT_FIXED_BYTES, 'The fixed result record is %d bytes.' % RESULT_FIXED_BYTES)
    magic, version, capacity, actual, actual_generation, status, used = RESULT.unpack_from(raw)
    if (magic, status) == (RESULT_MAGIC, RESULT_FAILED):
        return None
    require((magic, version, capacity, actual, actual_generation, status, used) ==
            (RESULT_MAGIC, RESULT_VERSION, len(raw), epoch, generation, RESULT_PUBLISHED, 16),
            'The fixed result record publishes no record of this session.')
    address, size = struct.unpack_from('<2Q', raw, RESULT.size)
    require(RESULT.size <= size and 0x40000000 <= address and address + size <= 1 << 32 and
            (result_bytes is None or size == RESULT.size + result_bytes),
            'The published result record at %#x (%d bytes) is outside DRAM below 4 GiB or of another size.' % (address, size))
    return address, size


def decode_failure(raw, epoch, generation):
    """The record of a failure return: the fixed record with status FAILED and an ss_failure payload.

    The generation is zero when the failure preceded the sealed session.
    Returns the decoded fields and the payload bytes."""
    raw = bytes(raw)
    require(len(raw) >= RESULT.size, 'Truncated failure result.')
    magic, version, capacity, actual, actual_generation, status, used = RESULT.unpack_from(raw)
    require((magic, version, capacity, actual, status) == (RESULT_MAGIC, RESULT_VERSION, len(raw), epoch, RESULT_FAILED) and
            actual_generation in (generation, 0), 'Failure result is absent or belongs to another session.')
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


WATCHDOG_MARKER, WATCHDOG_VERSIONS, CRUMB_RTC = 0x31544457534f5243, (2, 3), 0x07090000
# The board prefix's lifetime_seconds (struct a733_board_session in include/a733_board_application.h).
LIFETIME_OFFSET = 156


def watchdog_marker(image):
    """{'mode', 'session_seconds'} of a returning image's watchdog, or None (apps/os/cpu-return.c).

    The host arms that WDT0 mode before launch. The image restarts it while its
    session is live, disarms it on its only normal return and records
    breadcrumbs in RTC words (include/sunstone_crumb.h). A version 2 marker
    holds the image's compiled session lifetime. A version 3 marker holds none,
    because the session carries it (session_seconds below); session_seconds is
    then the lifetime tools/session.py writes by default for a run without
    deadlines, and a runner that holds the session takes the session's."""
    raw = Path(image).read_bytes() if isinstance(image, (str, Path)) else bytes(image)
    elf = ELFFile(io.BytesIO(raw))
    table = elf.get_section_by_name('.symtab')
    found = [s for s in table.iter_symbols() if s.name == 'os_cpu_return_watchdog' and
             s['st_shndx'] != 'SHN_UNDEF'] if table else []
    if not found:
        return None
    require(len(found) == 1 and found[0]['st_size'] == 40 and type(found[0]['st_shndx']) is int,
            'Watchdog marker geometry differs.')
    section, address = elf.get_section(found[0]['st_shndx']), int(found[0]['st_value'])
    offset = address - section['sh_addr']
    data = section.data()[offset:offset + 40]
    require(section['sh_type'] == 'SHT_PROGBITS' and len(data) == 40, 'Watchdog marker has no image bytes.')
    magic, version, mode, rtc, seconds = struct.unpack('<5Q', data)
    if version == 3:
        require(not seconds, 'A version 3 watchdog marker carries no lifetime.')
        seconds = session_lifetime.derive(0, 5000000)
    require((magic, rtc) == (WATCHDOG_MARKER, CRUMB_RTC) and version in WATCHDOG_VERSIONS and mode & 0xff0f == 1 and
            1 <= mode >> 4 <= 11 and 1 <= seconds <= session_lifetime.MAX_SECONDS, 'Watchdog marker differs.')
    return {'mode': mode, 'session_seconds': seconds}


def session_seconds(raw):
    """The lifetime a session carries (the board prefix's lifetime_seconds); zero in a session written before it did."""
    return struct.unpack_from('<I', raw, LIFETIME_OFFSET)[0]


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
