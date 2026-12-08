#!/usr/bin/env python3
"""Offline SunstoneOS manifest, typed-session and result records.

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


manifest_tool = module('ss_host_manifest', ROOT / 'tools/sunstone-manifest.py')
memory_layout = module('ss_host_memory_layout', ROOT / 'tools/memory_layout.py')
session_lifetime = module('ss_host_session_lifetime', ROOT / 'tools/session_lifetime.py')
PREFIX_BYTES, MAX_BYTES = 592, 4096
SESSION_MAGIC, SESSION_VERSION = 0x324e4f4953534553, 1
BIND_SID = 1
HEADER = struct.Struct('<QQIIII32s')
EXTENT = struct.Struct('<II')
# The run description (include/sunstone_session.h): struct ss_input_fact, ss_output_fact and ss_run_fact.
INPUT = struct.Struct('<QQ32s')
OUTPUT = struct.Struct('<QQ')
RUN = struct.Struct('<3Q')
# The extent types of include/sunstone_session.h, and the records of the OS services as apps/os/os-services.h declares them.
EXTENTS = manifest_tool.abi_enum('include/sunstone_session.h', 'SS_EXTENT_')
THERMAL, AUDIO, NPU, CPU_GRANT, JPEG, USB_MEMORY, INPUTS, DMA, OUTPUTS, RUN_FACT = (EXTENTS[n] for n in (
    'THERMAL', 'AUDIO', 'NPU', 'CPU_GRANT', 'JPEG', 'USB_MEMORY', 'INPUTS', 'DMA', 'OUTPUTS', 'RUN'))
RECORDS = {EXTENTS[extent[len('SS_EXTENT_'):]]: {'grant': grant, 'bytes': manifest_tool.c_constant(size),
                                                  'magic': manifest_tool.c_constant(magic), 'version': manifest_tool.c_constant(version)}
           for grant, extent, _field, size, magic, version, _need in manifest_tool.os_service_rows('OS_RECORD_ROWS')}
SERVICE_BYTES = {THERMAL: 216, **{kind: r['bytes'] for kind, r in RECORDS.items()}}
# The NPU record is version 4 (apps/os/npu-session.h): the declaration, the bounds of its run-time graphs and the input region
# that holds the graphs admission copies.
SERVICE_VERSION = {kind: r['version'] for kind, r in RECORDS.items()}
NPU_DECLARATION_OFFSET = 240  # slots, in_flight, graphs, links: four u32
SERVICE_MAGIC = {THERMAL: 0x415337334f534131, **{kind: r['magic'] for kind, r in RECORDS.items()}}
RESULT_MAGIC, RESULT_VERSION, RESULT_FINISHED = 0x31544c5553455241, 1, 1
RESULT_FAILED, RESULT_PUBLISHED = 2, 3
# include/sunstone_session.h struct ss_failure
FAILURE = struct.Struct('<Q4IQ2IQ')
FAILURE_MAGIC, FAILURE_VERSION = 0x3130454c49414653, 1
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


def image_manifest(image):
    """Read the linked section; JSON supplied beside an image is not authority."""
    raw = Path(image).read_bytes() if isinstance(image, (str, Path)) else bytes(image)
    elf = ELFFile(io.BytesIO(raw))
    sections = [s for s in elf.iter_sections() if s.name == 'sunstone_manifest']
    require(len(sections) <= 1, 'Ambiguous application manifest section.')
    section = sections[0] if sections else None
    packed = section.data() if section else b''
    require(not section or section['sh_type'] == 'SHT_PROGBITS' and section['sh_flags'] & 2 and not section['sh_flags'] & 1,
            'Application manifest must be immutable allocated data.')
    manifests = manifest_tool.unpack(packed) if packed else []
    require(len(manifests) <= 1, 'One application per image required.')
    return {'sha256': hashlib.sha256(packed).hexdigest(), 'manifest': manifests[0] if manifests else None,
            'section': packed, 'elf': elf}


def regions(manifest, kinds):
    return [dict(r) for r in (manifest or {}).get('regions', []) if r['kind'] in kinds]


def npu_graph_region(manifest_path):
    """The place plus one of the input region that holds the application's NPU graphs, or 0 when the application registers them."""
    m = manifest_tool.load(manifest_path)
    return m.get('npu', {}).get('graph_region', 0)


def npu_declaration(manifest_path):
    """The declaration of the manifest's npu section (tools/sunstone-manifest.py): slots, in_flight, graphs, links."""
    m = manifest_tool.load(manifest_path)
    require('npu' in m, 'The manifest declares no NPU resources.')
    n = m['npu']
    return (n['slots'], n['in_flight'], n['graphs'], n['links'], n.get('graph_bytes', 0), n.get('tensor_bytes', 0))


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


def run_description(manifest, inputs=(), outputs=(), run_us=None, return_reserve_us=None, result_bytes=None):
    """The run description of a session (docs/designs/application-manifest-removal.md, "The harness separates from the
    application"): {'inputs': [(address, data)], 'outputs': [(address, bytes)], 'run_us', 'return_reserve_us',
    'result_bytes'}.

    For a manifest that declares input or output regions, each input goes at its region's address, in the manifest's
    order, and a pinned digest must match; outputs are the declared regions. Otherwise the host places the inputs and
    outputs (output sizes in outputs) as the generator places regions (tools/sunstone-manifest.py assign): from the start
    of the application window, then the slot 1 area, then upper memory, clear of the manifest's other regions. The
    deadlines and the result size default to the manifest's, which the generator fills for an application without one.

    The grant lists the inputs, then the outputs, then the manifest's other regions, whose generated indexes
    (<NAME>_REGION_<REGION>) count the declared inputs and outputs; a manifest with other regions therefore takes no
    host-placed inputs or outputs."""
    m = manifest or {}
    values = [bytes(data) for data in inputs]
    declared = regions(m, (manifest_tool.KIND['input'],))
    declared_outputs = regions(m, (manifest_tool.KIND['output'],))
    others = [r for r in m.get('regions', []) if r['kind'] not in (manifest_tool.KIND['input'], manifest_tool.KIND['output'])]
    require(declared or not (values and others),
            'The manifest declares regions whose grant indexes host-placed inputs would shift; it takes no inputs.')
    require(declared_outputs or not (outputs and others),
            'The manifest declares regions whose grant indexes host-placed outputs would shift; it takes no outputs.')
    if declared:
        require(len(values) == len(declared), 'Input count differs from manifest.')
        for region, data in zip(declared, values):
            pinned = bytes.fromhex(region['sha256'])
            require(len(data) <= region['bytes'], 'Input length exceeds manifest region.')
            require(not any(pinned) or len(data) == region['bytes'] and hashlib.sha256(data).digest() == pinned,
                    'Input differs from pinned manifest digest or length.')
        placed_inputs = [(r['address'], data) for r, data in zip(declared, values)]
    else:
        placed_inputs = list(zip(place([max(1, len(v)) for v in values], m), values))
    if declared_outputs:
        require(not outputs, 'The manifest declares the outputs.')
        placed_outputs = [(r['address'], r['bytes']) for r in declared_outputs]
    else:
        sizes = [int(n) for n in outputs]
        require(all(n > 0 for n in sizes), 'An output has at least one byte.')
        placed_outputs = list(zip(place(sizes, m, [len(v) for v in values], [a for a, _ in placed_inputs]), sizes))
    run = {'inputs': placed_inputs, 'outputs': placed_outputs,
           'run_us': m.get('run_deadline_us', 0) if run_us is None else run_us,
           'return_reserve_us': m.get('return_reserve_us', 5000000) if return_reserve_us is None else return_reserve_us,
           'result_bytes': m.get('output_limit', FAILURE.size) if result_bytes is None else result_bytes}
    require(all(type(run[k]) is int and 0 <= run[k] < 1 << 64 for k in ('run_us', 'return_reserve_us', 'result_bytes')),
            'Run deadlines and result size are unsigned 64-bit integers.')
    return run


def place(sizes, manifest, taken_sizes=(), taken_addresses=()):
    """Addresses for spans of the given sizes, placed by the generator's rule around the manifest's other regions and the
    spans already placed (taken_addresses with taken_sizes)."""
    others = [r for r in (manifest or {}).get('regions', []) if r['kind'] not in (1, 3)]
    pinned = [dict(r) for r in others] + [{'address': a, 'bytes': max(1, n), 'kind': 1, 'access': 1, 'sha256': '0' * 64}
                                          for a, n in zip(taken_addresses, taken_sizes)]
    fresh = [{'address': None, 'bytes': n, 'kind': 1, 'access': 1, 'sha256': '0' * 64} for n in sizes]
    m = {'name': (manifest or {}).get('name', 'run'), 'regions': pinned + fresh,
         'region_names': ['r%d' % i for i in range(len(pinned) + len(fresh))]}
    manifest_tool.assign(m)
    return [r['address'] for r in m['regions'][len(pinned):]]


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


def run_placed(run, manifest=None):
    """The placement rule of the OS (apps/os/session.c run_placed): every input and output in an area, upper memory on
    2 MiB blocks, and none overlapping another or one of the manifest's other regions."""
    spans = []
    for address, size in [(a, n) for a, n, *_ in run['inputs']] + list(run['outputs']):
        area = next((i for i, (low, high) in enumerate(manifest_tool.AREAS) if low <= address and address + size <= high), None)
        require(area is not None and (area == 0 or address % manifest_tool.BLOCK == 0),
                'Input or output at %#x (%d bytes) is outside the window and upper memory.' % (address, size))
        end = address + size if area == 0 else -(-(address + size) // manifest_tool.BLOCK) * manifest_tool.BLOCK
        spans.append((address, end))
    others = [(r['address'], r['address'] + r['bytes']) for r in (manifest or {}).get('regions', []) if r['kind'] not in (1, 3)]
    for i, (low, high) in enumerate(spans):
        require(all(high <= a or b <= low for a, b in spans[:i] + others), 'Inputs or outputs overlap.')


def session_decode(raw, manifest=None, identity=None):
    """Decode a typed session. With identity (the image's build ID, hex) the session must name that build; with identity or
    a manifest the admission rules of apps/os/session.c apply (the manifest only supplies its audio bounds and the
    regions the run must not overlap)."""
    raw = bytes(raw)
    require(PREFIX_BYTES + HEADER.size <= len(raw) <= MAX_BYTES, 'Invalid typed session size.')
    magic, version, size, count, devices, flags, digest = HEADER.unpack_from(raw, PREFIX_BYTES)
    require((magic, version, size) == (SESSION_MAGIC, SESSION_VERSION, len(raw)), 'Invalid typed session header.')
    require(not flags & ~BIND_SID and not devices & ~sum(manifest_tool.DEVICES.values()), 'Unknown session devices or flags.')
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
    if USB_MEMORY in extents:
        require(not (manifest is not None and 'usb_devices' in manifest),
                'Ledger USB memory cannot carry a linked-reservation extent.')
        value=extents[USB_MEMORY]
        require(len(value)==64 and struct.unpack_from('<4Q',value)==(1,0x42200000,0x800000,0x7a000000),
                'Invalid USB memory profile geometry.')
    if JPEG in extents:
        value=extents[JPEG]
        require(len(value)==856 and value[:PREFIX_BYTES]==raw[:PREFIX_BYTES], 'JPEG extent prefix differs.')
        require(struct.unpack_from('<3Q',value,PREFIX_BYTES)==(0x415337334a504132,4,856), 'Invalid camera JPEG extent header.')
        require(not any(value[768:832]), 'Camera JPEG extent must not fabricate fixture or reference identity.')
    if identity is not None:
        require(digest.hex() == identity, 'Session image identity differs from the image build ID.')
    run = None
    if manifest is not None or identity is not None:
        m = manifest or {}
        # The build routes a device's interrupt only for a declared device (apps/os/session.c).
        require(manifest is None or not devices & ~(m.get('devices_required', 0) | m.get('devices_optional', 0)),
                'Session grants a device the manifest does not declare, whose interrupt the image does not route.')
        capture = devices & 12
        require(capture in (0, 4, 8), 'Multiple capture devices granted.')

        require(devices & 1 or not capture and flags & BIND_SID,
                'Session without storage requires SID binding and no capture.')
        workload = struct.unpack_from('<I', raw, 400)[0]
        expected = 0 if devices & 0xe2 else 0 if devices & 1 else 2
        if devices & manifest_tool.DEVICES['radio']:
            # The radio station: the full station (1) with USB storage, the scanning station (3) without the USB host.
            require(workload == (1 if devices & 1 else 3), 'Board workload differs from the radio grant.')
        else:
            require(workload == expected or workload == 4 and devices & 3 == 3, 'Board workload differs from device grant.')
        run = decode_run(extents)
        run_placed(run, m)
        if capture == manifest_tool.DEVICES['audio-i2s']:
            require(AUDIO in extents, 'Capture grant requires audio service extent.')
            samples = struct.unpack_from('<I', extents[AUDIO], 164)[0]
            require(m['audio']['min_frames'] <= samples <= m['audio']['max_frames'],
                    'Capture length differs from manifest.')
    return {'devices': devices, 'flags': flags, 'identity': digest.hex(), 'run': run,
            'extents': extents, 'offsets': offsets}


def session_bytes(prefix, services, run, devices, flags=0, manifest=None):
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
    session_decode(raw, manifest or {}, bytes(prefix[48:80]).hex())
    return raw


def result_geometry(image):
    """The image's fixed result record (ss_result_record): the record a failure publishes, and before that the address
    and size of the published record (published_location)."""
    info = image_manifest(image)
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
    magic, version, context, site, value, caller, core, reserved, counter = FAILURE.unpack(payload)
    require((magic, version, reserved) == (FAILURE_MAGIC, FAILURE_VERSION, 0) and context in FAILURE_CONTEXTS and core < 8,
            'Failure record is malformed.')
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
    then the lifetime tools/session.py writes by default, derived from the
    image's manifest, and a runner that holds the session takes the session's."""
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
        seconds = session_lifetime.derive(image_manifest(raw)['manifest'] or {'run_deadline_us': 0, 'return_reserve_us': 0})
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


def backup_regions(image, uploads=(), scratch=False):
    """Union uploaded spans with the manifest WORK and OUTPUT regions that the runner preserves.

    A region the manifest marks scratch is left out; scratch=True keeps it, for the ranges that the CPU-return
    terminal cleans, which does not depend on what the runner saves."""
    info = image_manifest(image)
    spans = [(r['address'], r['address'] + r['bytes']) for r in
             regions(info['manifest'], (manifest_tool.KIND['work'], manifest_tool.KIND['output']))
             if scratch or not r['access'] & manifest_tool.ACCESS['scratch']]
    spans.extend((r['address'], r['address'] + r['bytes']) for r in uploads if r['bytes'])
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
