#!/usr/bin/env python3
"""Generate and decode SunstoneOS application manifests (docs/designs/app-abi.md).

`emit` validates an image's application manifest.json, assigns the addresses
of unpinned regions, and writes a C source that places the binary manifest
in the section "sunstone_manifest", a header with the region indices and the
prototypes of the application's functions, and the packed bytes that the C
compiler must reproduce. `default` writes the manifest of an application that
has none, from its name and DEFAULTS. `decode` reads the bytes of that section,
as host tools do from a linked image, and prints the manifests as JSON.

An image holds one application. cmake/sunstone-application.cmake runs `default`
and `emit` at configure time.
"""
import argparse
import json
from pathlib import Path
import re
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
# The layout record of this tree, whatever another tool of the process imported under the same name: the board runner
# runs the tools of its own tree and loads a host tree's tools beside them.
import importlib.util
_spec = importlib.util.spec_from_file_location('memory_layout_of_' + Path(__file__).resolve().parent.name,
                                               Path(__file__).resolve().parent / 'memory_layout.py')
memory_layout = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(memory_layout)

MAGIC = 0x5453464e4d505041
VERSION = 2
# Version 1: a fixed record of eight regions (head plus 8 region entries). Readers still accept it.
V1_REGIONS = 8
HEAD = struct.Struct('<QII16sIIBBBBIQQQQIBBBB')
AUDIO = struct.Struct('<IHHII')
REGION = struct.Struct('<QQII32s')
assert HEAD.size == 88 and AUDIO.size == 16 and REGION.size == 56
# Version 2: the manifest is this head followed by region_count region entries, so
# its section bytes are MANIFEST_HEAD_BYTES + region_count * REGION.size. Version 1
# held a fixed table of eight entries (552 bytes).
MANIFEST_HEAD_BYTES = HEAD.size + AUDIO.size
assert MANIFEST_HEAD_BYTES == 104

SOURCE = Path(__file__).resolve().parents[1]


def abi_enum(header, prefix):
    """The constants PREFIX_NAME = value of an enum in an SDK header, as {NAME: value}: the ABI numbers stay written once,
    in the header that applications include. A value is a number or 1u << n."""
    values = {}
    for name, value in re.findall(r'\b%s([A-Z0-9_]+)\s*=\s*([^,/}\n]+)' % prefix, (SOURCE / header).read_text()):
        shift = re.fullmatch(r'\(?\s*1u?\s*<<\s*(\d+)\s*\)?', value.strip())
        number = re.fullmatch(r'(0x[0-9a-fA-F]+|\d+)u?', value.strip())
        if shift:
            values[name] = 1 << int(shift.group(1))
        elif number:
            values[name] = int(number.group(1), 0)
    return values


def os_service_rows(name):
    """The rows of one list of apps/os/os-services.h (OS_GRANT_ROWS, OS_RECORD_ROWS, ...): each X(...) as its arguments."""
    text = (SOURCE / 'apps/os/os-services.h').read_text()
    body = re.search(r'#define %s\(X\)((?:[^\n]*\\\n)*[^\n]*)' % name, text).group(1)
    return [[a.strip() for a in row.split(',')] for row in re.findall(r'\bX\(([^()]*(?:\([^()]*\)[^()]*)*)\)', body)]


def c_constant(name, headers=('apps/os/os.h', 'apps/os/npu-session.h', 'include/a733_cpu_clock.h')):
    """The value of a #define of a number in the OS headers, or a number written as such."""
    literal = re.fullmatch(r'(0x[0-9a-fA-F]+|\d+)u?', name)
    if literal:
        return int(literal.group(1), 0)
    for header in headers:
        found = re.search(r'^#define %s\s+(?:UINT64_C\()?(0x[0-9a-fA-F]+|\d+)u?\)?\s*$' % re.escape(name),
                          (SOURCE / header).read_text(), re.M)
        if found:
            return int(found.group(1), 0)
    raise SystemExit('%s: no numeric #define in %s' % (name, ', '.join(headers)))


# The device bits of include/sunstone_app.h (SS_DEVICE_USB_STORAGE is 'usb-storage').
DEVICES = {name.lower().replace('_', '-'): value for name, value in abi_enum('include/sunstone_app.h', 'SS_DEVICE_').items()
           if name != 'ALL'}
CAPTURE = DEVICES['audio-i2s'] | DEVICES['audio-headset']
CLUSTER = {'a55': 0, 'a76': 1, 'a55-any': 2}   # SS_CLUSTER_* in include/sunstone_app.h
KIND = {'input': 1, 'work': 2, 'output': 3}
ACCESS = {'read': 1, 'write': 2, 'gpu-read': 4, 'gpu-write': 8, 'scratch': 16}
# Application regions lie in the EL0 read-write blocks above the OS-owned
# radio and Bluetooth profile reservation and below the loader limit.
WINDOW = tuple(memory_layout.record()['window'])
SLOT1 = tuple(memory_layout.record()['slot1_area'])
UPPER = tuple(memory_layout.record()['upper_area'])
# The last 2 MiB block of the map is the DRAM decode probe's (include/a733_device_memory_layout.h): no region may include it.
UPPER = (UPPER[0], UPPER[1] - 0x200000)
AREAS = (WINDOW, SLOT1, UPPER)
PAGE = 0x1000
BLOCK = 0x200000
# OS host operations: the fault, NPU, thermal and performance reports keep
# 0x05..0x08, and new OS operations start at 0x80.
OS_REPORTS = (0x05, 0x09)
OS_HOST_FIRST = 0x80
# The result record lives in the image's RAM, 0x41000000..0x41f00000 (the host's
# result_geometry check and platform/a733/link.ld), so a record never exceeds
# that window. The ss_finish payload is the manifest's declared output_limit;
# the linker and the host check refuse an image whose record does not fit.
SUPERVISED_SESSION_US = 60000000
IMAGE_RAM_BYTES = 0x41f00000 - 0x41000000
RESULT_HEADER_BYTES = 56
OUTPUT_LIMIT = IMAGE_RAM_BYTES - RESULT_HEADER_BYTES


def failure_record_bytes():
    """The size of struct ss_failure, from the static assertion beside it in include/sunstone_session.h."""
    text = (Path(__file__).resolve().parents[1] / 'include/sunstone_session.h').read_text()
    found = re.search(r'sizeof\(struct ss_failure\)\s*==\s*(\d+)', text)
    if found is None:
        raise SystemExit('include/sunstone_session.h has no size assertion for struct ss_failure')
    return int(found.group(1))


FAILURE_RECORD_BYTES = failure_record_bytes()


def fail(message):
    raise SystemExit('manifest: ' + message)


def require(ok, message):
    if not ok:
        fail(message)


def bits(names, where):
    value = 0
    for name in names:
        require(name in DEVICES, '%s: unknown device %r' % (where, name))
        value |= DEVICES[name]
    return value


def integer(value, where, low=0, high=(1 << 64) - 1):
    if isinstance(value, str):
        require(re.fullmatch(r'0x[0-9a-fA-F]+|[0-9]+', value) is not None, where + ': not an integer')
        value = int(value, 0)
    require(type(value) is int and low <= value <= high, '%s: %r outside %d..%d' % (where, value, low, high))
    return value


# The manifest of an application that has none (docs/designs/application-manifest-removal.md, stage 1, gives the reason
# for each value). It declares no device, region, large region or host operation.
DEFAULTS = {
    'devices': {'required': [], 'optional': []},
    # The main task runs on any Cortex-A55 core, as every task the application creates without an affinity does.
    # priority 2: below the interrupt-driven OS service tasks (3 to 5), level with the storage tasks, above 1.
    # stack_bytes: configMINIMAL_STACK_SIZE, 512 eight-byte words. heap_bytes 0: the image's linked heap serves.
    # clock_grants: the returning lifetime requires a CPU clock grant (os_session_valid, apps/os/admission.c).
    'cpu': {'clock_grants': True, 'cluster': 'a55-any', 'workers': 0, 'priority': 2, 'stack_bytes': 4096, 'heap_bytes': 0},
    'regions': [],
    # run_us 0: the session lifetime bounds the run. return_reserve_us: OS_CPU_RETURN_RESERVE_US (apps/os/cpu-return.h).
    # progress_window_us: the window of every OS service in the supervision table (c_tables).
    'deadlines': {'run_us': 0, 'return_reserve_us': 5000000, 'progress_window_us': 1000000},
    # The smallest limit that holds the failure record (struct ss_failure) a failure return publishes.
    'output_limit': FAILURE_RECORD_BYTES,
}


def default_manifest(name):
    """The manifest.json content of an application without one."""
    return {'name': name, **json.loads(json.dumps(DEFAULTS))}


def load(path, supervised=False):
    """manifest.json -> normalized dict with integer fields."""
    raw = json.loads(Path(path).read_text())
    known = {'name', 'devices', 'cpu', 'regions', 'large_regions', 'audio', 'usb', 'deadlines', 'output_limit', 'host_ops', 'npu', 'gpu',
             'i2c', 'serial', 'rtc', 'abi'}
    require(set(raw) <= known, '%s: unknown keys %s' % (path, sorted(set(raw) - known)))
    name = raw['name']
    require(isinstance(name, str) and re.fullmatch(r'[a-z][a-z0-9-]{0,14}', name) is not None,
            '%s: name must be 1-15 characters [a-z0-9-] starting with a letter' % path)
    abi = raw.get('abi', VERSION)
    require(abi in (1, VERSION), '%s: abi is 1 or %d' % (path, VERSION))
    require(abi == VERSION or len(raw.get('regions', [])) <= V1_REGIONS,
            '%s: abi 1 holds at most %d regions' % (path, V1_REGIONS))
    devices = raw.get('devices', {})
    required = bits(devices.get('required', []), name)
    optional = bits(devices.get('optional', []), name)
    require(not required & optional, name + ': a device is both required and optional')
    # A session grants at most one capture device; listing both is allowed
    # only when both are optional.
    wanted, listed = required & CAPTURE, (required | optional) & CAPTURE
    require(not wanted or (listed == wanted and bin(wanted).count('1') == 1),
            name + ': a required capture device excludes the other')
    cpu = raw['cpu']
    cpu_keys = {'cluster', 'workers', 'priority', 'stack_bytes', 'heap_bytes', 'clock_grants', 'perf'}
    require(set(cpu) <= cpu_keys, name + ': unknown cpu keys %s' % sorted(set(cpu) - cpu_keys))
    for key in ('clock_grants', 'perf'):
        require(isinstance(cpu.get(key, False), bool), name + ': cpu.%s is true or false' % key)
    require(not cpu.get('perf', False) or cpu.get('clock_grants', False), name + ': cpu.perf needs cpu.clock_grants')
    require(cpu.get('cluster', 'a55') in CLUSTER, name + ': cluster is a55, a76 or a55-any')
    # An a55-any main task has no fixed core, so no worker order starts from it and no NPU queue or GPU interrupt
    # route can name its core (apps/os/application.c).
    require(cpu.get('cluster') != 'a55-any' or not (cpu.get('workers', 0) or 'npu' in raw or 'gpu' in raw),
            name + ': an a55-any main task takes no workers, NPU queue or GPU')
    m = {'name': name, 'devices_required': required, 'devices_optional': optional,
         'cluster': CLUSTER[cpu.get('cluster', 'a55')],
         'clock_use': (1 if cpu.get('clock_grants', False) else 0) | (2 if cpu.get('perf', False) else 0),
         # An A55 application's workers stay off the A76 cores: its main task and five workers fill cores 0 to 5
         # (apps/os/grants.c, os_worker_cores). An A76 application may use every core.
         'workers': integer(cpu.get('workers', 0), name + ' workers', 0, 7 if cpu.get('cluster', 'a55') == 'a76' else 5),
         'priority': integer(cpu['priority'], name + ' priority', 1, 30),
         'stack_bytes': integer(cpu['stack_bytes'], name + ' stack_bytes', 1024, 1 << 20),
         'heap_bytes': integer(cpu.get('heap_bytes', 0), name + ' heap_bytes', 0, LARGE_GIB)}
    require(m['stack_bytes'] % 16 == 0 and m['heap_bytes'] % 16 == 0, name + ': stack and heap are 16-byte multiples')
    d = raw['deadlines']
    m['run_deadline_us'] = integer(d.get('run_us', 0), name + ' run_us')
    m['return_reserve_us'] = integer(d['return_reserve_us'], name + ' return_reserve_us')
    # A supervised harness session ends before SUPERVISED_SESSION_US (the board admission refuses a
    # session of 60 s or more), so a longer window supervises nothing there; --supervised applies
    # that bound. Every OS image links both lifetimes and the contract selects one at run time, so
    # the build cannot know it: without the flag the window is bounded only by the 64-bit service
    # table field, and admission refuses a window the session cannot use.
    m['progress_window_us'] = integer(d['progress_window_us'], name + ' progress_window_us', 1,
                                      SUPERVISED_SESSION_US if supervised else (1 << 64) - 1)
    m['output_limit'] = integer(raw.get('output_limit', 0), name + ' output_limit', 0, OUTPUT_LIMIT)
    require(m['output_limit'] >= FAILURE_RECORD_BYTES,
            '%s: output_limit %d is smaller than the %d-byte failure record (struct ss_failure in '
            'include/sunstone_session.h), which the failure return publishes in the output' % (name, m['output_limit'], FAILURE_RECORD_BYTES))
    ops = raw.get('host_ops', {'first': 0, 'count': 0})
    first = m['host_op_first'] = integer(ops['first'], name + ' host_ops.first', 0, OS_HOST_FIRST - 1)
    count = m['host_op_count'] = integer(ops['count'], name + ' host_ops.count', 0, OS_HOST_FIRST)
    require(first + count <= OS_HOST_FIRST, name + ': host operations reach the OS range 0x80..0xff')
    require(not count or first + count <= OS_REPORTS[0] or OS_REPORTS[1] <= first,
            name + ': host operations overlap the OS reports 0x05..0x08')
    require(count or not first, name + ': an empty host range starts at 0')
    # What the application declares of the NPU (docs/designs/npu-resources.md). It is not part of the packed binary:
    # the session record carries it (npu_word, apps/os/host.py), and the operating system admits it against capacity.
    if 'npu' in raw:
        n = raw['npu']
        require(set(n) <= {'slots', 'in_flight', 'graphs', 'links', 'graph_bytes', 'tensor_bytes', 'graph_region', 'observe',
                           'sequences'},
                name + ': unknown npu keys')
        require({'slots', 'in_flight', 'graphs'} <= set(n), name + ': npu declares slots, in_flight and graphs')

        def count(value, label, low):
            return integer(len(value) if isinstance(value, list) else value, name + ' npu ' + label, low, (1 << 32) - 1)
        m['npu'] = {'slots': count(n['slots'], 'slots', 1), 'in_flight': count(n['in_flight'], 'in_flight', 1),
                    'graphs': count(n['graphs'], 'graphs', 1), 'links': count(n.get('links', 0), 'links', 0),
                    'graph_bytes': count(n.get('graph_bytes', 0), 'graph_bytes', 0),
                    'tensor_bytes': count(n.get('tensor_bytes', 0), 'tensor_bytes', 0), 'graph_region': 0,
                    'sequences': count(n.get('sequences', 0), 'sequences', 0)}
        # sequences: the joined command sequences the application registers on its ring (ss_npu_queue_register_sequence); each
        # reserves one command allocation of one hardware fetch. Only the ring (more than one job in flight) runs them.
        require(not m['npu']['sequences'] or m['npu']['in_flight'] > 1,
                name + ': npu sequences run on the ring, which needs in_flight above 1')
        # observe: the application samples its running jobs (ss_npu_observe), a diagnostic that the image build and the
        # admission refuse outside the returning lifetime. It becomes the session's OS_NPU_OBSERVE flag.
        require(n.get('observe', False) in (True, False), name + ': npu observe is true or false')
        m['npu']['flags'] = 1 if n.get('observe', False) else 0
        if 'graph_region' in n:
            require(isinstance(n['graph_region'], str), name + ': npu graph_region is the name of an input region')
            m['npu_graph_region_name'] = n['graph_region']
    m['gpu'] = load_gpu(name, raw.get('gpu'), required)
    m['i2c'] = load_i2c(name, raw.get('i2c', []))
    m['serial'] = load_serial(name, raw.get('serial', []))
    require(raw.get('rtc', False) in (True, False), name + ': rtc is true or false')
    m['rtc'] = bool(raw.get('rtc', False))
    audio = raw.get('audio')
    if audio is not None or (required | optional) & CAPTURE:
        require(audio is not None, name + ': a capture device needs an audio format')
        m['audio'] = {'rate_hz': integer(audio['rate_hz'], name + ' rate_hz', 8000, 192000),
                      'channels': integer(audio['channels'], name + ' channels', 1, 2),
                      'bits': integer(audio['bits'], name + ' bits', 16, 32),
                      'min_frames': integer(audio['min_frames'], name + ' min_frames', 1, 1 << 24),
                      'max_frames': integer(audio['max_frames'], name + ' max_frames', 1, 1 << 24)}
        require(m['audio']['bits'] in (16, 24, 32), name + ': bits is 16, 24 or 32')
        require(m['audio']['min_frames'] <= m['audio']['max_frames'], name + ': min_frames exceeds max_frames')
    else:
        m['audio'] = {'rate_hz': 0, 'channels': 0, 'bits': 0, 'min_frames': 0, 'max_frames': 0}
    # The depth of the USB input queue (apps/os/usb-service.c). It is not part of the packed binary: the generated tables carry
    # it, and admission takes the queue from the ledger. The ring indexes it with free-running 32-bit counters, so the depth is
    # a power of two of at most 2^31. The default, 1,024 events, is the depth the USB input image was built with; no
    # application has measured its report rate.
    usb = raw.get('usb', {})
    require(isinstance(usb, dict) and set(usb) <= {'input_events', 'devices'}, name + ': unknown usb keys')
    host = sum(DEVICES[n] for n in ('usb-storage', 'usb-keyboard', 'usb-mouse', 'usb-serial', 'usb-camera'))
    require('devices' not in usb or (required | optional) & host, name + ': usb devices needs a USB host device')
    # USB 2.0 section 4.1.1 assigns addresses 1 to 127. Existing images use 24 records.
    m['usb_devices'] = integer(usb.get('devices', 24), name + ' usb devices', 1, 127) if (required | optional) & host else 0
    if (required | optional) & (DEVICES['usb-keyboard'] | DEVICES['usb-mouse']):
        events = integer(usb.get('input_events', 1024), name + ' usb input_events', 1, 1 << 31)
        require(events & (events - 1) == 0, name + ': usb input_events is a power of two')
    else:
        require('input_events' not in usb, name + ': usb input_events needs the usb-keyboard or usb-mouse device')
        events = 0
    m['usb_input_events'] = events
    regions, names = [], []
    # region_count is one byte of the manifest head, so a manifest declares at most 255 regions.
    require(len(raw.get('regions', [])) <= 255, name + ': at most 255 regions (the one-byte region_count)')
    for i, r in enumerate(raw.get('regions', [])):
        where = '%s region %d' % (name, i)
        require(re.fullmatch(r'[a-z][a-z0-9_]{0,23}', r.get('name', '')) is not None and r['name'] not in names,
                where + ': distinct name [a-z0-9_] required')
        names.append(r['name'])
        require(r.get('kind') in KIND, where + ': kind is input, work or output')
        kind = KIND[r['kind']]
        access = 0
        for a in r.get('access', []):
            require(a in ACCESS, where + ': unknown access %r' % a)
            access |= ACCESS[a]
        size = integer(r['bytes'], where + ' bytes', 1, SLOT1[1] - SLOT1[0])
        digest = r.get('sha256')
        if digest is not None:
            require(kind == KIND['input'] and re.fullmatch(r'[0-9a-f]{64}', digest) is not None,
                    where + ': only an input pins a 64-digit lowercase SHA-256')
        if kind == KIND['input']:
            require(access & ACCESS['read'] and not access & (ACCESS['write'] | ACCESS['gpu-write']),
                    where + ': an input is read-only')
        else:
            require(size % PAGE == 0, where + ': capacity is a multiple of 4 KiB')
            require(access & ACCESS['read'], where + ': the CPU reads work and output regions')
        require(kind != KIND['input'] or not access & ACCESS['scratch'],
                where + ': scratch excludes a region from the runner\'s backup, and an input is uploaded, not backed up')
        if kind == KIND['output']:
            require(access & ACCESS['write'], where + ': the CPU writes an output region')
        address = r.get('address')
        if address is not None:
            address = integer(address, where + ' address')
            require(address % PAGE == 0, where + ': a pinned address is 4 KiB aligned')
            if access & (ACCESS['gpu-read'] | ACCESS['gpu-write']):
                require(address % BLOCK == 0, where + ': a pinned GPU address is 2 MiB aligned')
        regions.append({'address': address, 'bytes': size, 'kind': kind, 'access': access,
                        'sha256': digest or '0' * 64})
    # The grant lists the run's inputs, then its outputs, then the other regions (apps/os/application.c); the table and the
    # generated region numbers follow that order. Placement (assign) is unaffected: it takes pinned regions first.
    order = sorted(range(len(regions)), key=lambda i: {KIND['input']: 0, KIND['output']: 1}.get(regions[i]['kind'], 2))
    regions, names = [regions[i] for i in order], [names[i] for i in order]
    m['regions'] = regions
    if abi != VERSION:
        m['abi'] = abi      # recorded only for a version 1 record; absent means the current version
    m['region_names'] = names
    # The input region that holds the application's compiled NPU graphs, behind an index (tools/npu-external-pack.py): the
    # session record names it by its place in this list plus one, and admission copies the graphs out of it.
    if 'npu_graph_region_name' in m:
        wanted = m.pop('npu_graph_region_name')
        require(wanted in names and regions[names.index(wanted)]['kind'] == KIND['input'],
                name + ': npu graph_region names an input region of the manifest')
        m['npu']['graph_region'] = names.index(wanted) + 1
        require(m['npu']['graphs'] == m['npu']['slots'], name + ': graphs taken from graph_region fill one slot each')
    m['large_regions'], m['large_names'] = load_large(name, raw.get('large_regions', []))
    add_heap_region(name, m)
    return m


# The header I2C controllers (include/sunstone_i2c.h): bus names in the order of enum a733_i2c_bus_id and the interrupt that
# each owns (SPI number plus 32). The section is not part of the packed binary: the generated tables carry it, and the OS
# grants a declared controller when the board description routes it to the header.
I2C_BUSES = {'twi0': (0, 43, 'twi0'), 'twi1': (1, 44, 'twi1'), 'twi2': (2, 45, 'twi2'), 'twi3': (3, 46, 'twi3'),
             's_twi2': (4, 237, 's_twi2')}


def load_i2c(name, items):
    """The i2c section of manifest.json: a list of {bus, max_rate_hz}."""
    require(isinstance(items, list), name + ': i2c is a list of {bus, max_rate_hz}')
    result, seen = [], set()
    for i, item in enumerate(items):
        where = '%s i2c %d' % (name, i)
        require(isinstance(item, dict) and set(item) == {'bus', 'max_rate_hz'}, where + ': keys are bus and max_rate_hz')
        require(item['bus'] in I2C_BUSES, where + ': bus is one of %s' % ', '.join(sorted(I2C_BUSES)))
        require(item['bus'] not in seen, where + ': bus declared twice')
        seen.add(item['bus'])
        rate = integer(item['max_rate_hz'], where + ' max_rate_hz', 1000, 400000)
        index, intid, symbol = I2C_BUSES[item['bus']]
        result.append({'bus': index, 'max_rate_hz': rate, 'intid': intid, 'symbol': symbol})
    return result


# The serial class (include/sunstone_serial.h): port names with the number in include/a733_uart_bus.h, the interrupt that each owns
# (SPI number plus 32) and the FIFO depth in bytes (manual 18.10; checks/a733-uart.py compares this table with the driver's).
# The console UART0 and the Bluetooth UART1 are not offered. Like the i2c section it is not part of the packed binary.
SERIAL_PORTS = {'uart2': (2, 36, 256), 'uart3': (3, 37, 256), 'uart4': (4, 38, 256), 'uart5': (5, 39, 256),
                'uart6': (6, 40, 256), 's_uart0': (7, 233, 64), 's_uart1': (8, 234, 64)}
SERIAL_KEYS = {'port', 'normal', 'loopback', 'max_baud', 'rx_bytes', 'trace'}


def load_serial(name, items):
    """The serial section of manifest.json: a list of {port, normal, loopback, max_baud, rx_bytes, trace}."""
    require(isinstance(items, list), name + ': serial is a list of {port, normal, loopback, max_baud, rx_bytes, trace}')
    result, seen = [], set()
    for i, item in enumerate(items):
        where = '%s serial %d' % (name, i)
        require(isinstance(item, dict) and {'port', 'max_baud'} <= set(item) <= SERIAL_KEYS,
                where + ': keys are port, max_baud and, optionally, normal, loopback, rx_bytes and trace')
        require(item['port'] in SERIAL_PORTS, where + ': port is one of %s' % ', '.join(sorted(SERIAL_PORTS)))
        require(item['port'] not in seen, where + ': port declared twice')
        seen.add(item['port'])
        for flag in ('normal', 'loopback'):
            require(item.get(flag, False) in (True, False), where + ': %s is true or false' % flag)
        require(item.get('normal', False) or item.get('loopback', False), where + ': declare normal, loopback or both')
        rx_bytes = integer(item.get('rx_bytes', 1024), where + ' rx_bytes', 1, 1 << 24)
        require(not (rx_bytes & (rx_bytes - 1)), where + ': rx_bytes is a power of two')
        port, intid, fifo = SERIAL_PORTS[item['port']]
        result.append({'port': port, 'name': item['port'], 'intid': intid, 'fifo': fifo, 'symbol': item['port'],
                       'flags': (1 if item.get('normal', False) else 0) | (2 if item.get('loopback', False) else 0),
                       'max_baud': integer(item['max_baud'], where + ' max_baud', 300, 4000000),
                       'rx_bytes': rx_bytes,
                       'trace': integer(item.get('trace', 0), where + ' trace', 0, 1 << 16)})
    return result


GPU_KEYS = ('job_us', 'clients', 'depth', 'leases', 'bindings', 'argument_bytes', 'program_bytes')
# The queue's layout bounds (include/gpu_queue.h, include/pvr_compute_fast.h): the program is at most the
# two 4 KiB program pages less one cache line, and the record fields for leases, bindings and arguments are 16 bits.
GPU_PROGRAM_BYTES = 2 * 4096 - 64


def load_gpu(name, gpu, required):
    """The gpu section of manifest.json: what the application needs of the GPU compute queue.

    job_us bounds each job from its kick to its timeline update and is the OS's reply window; the counts are checked
    against the build's capacities (GPU_QUEUE_*) when the image links. It is not part of the packed binary."""
    if gpu is None:
        require(not required & DEVICES['gpu'], name + ': a required gpu device needs a gpu section declaring job_us')
        return None
    require(isinstance(gpu, dict) and set(gpu) <= set(GPU_KEYS), '%s: gpu keys are %s' % (name, ', '.join(GPU_KEYS)))
    require('job_us' in gpu, name + ': gpu declares job_us')
    g = {'job_us': integer(gpu['job_us'], name + ' gpu job_us', 1, (1 << 62) - 1)}
    for key, high in (('clients', 255), ('depth', 255), ('leases', 0xffff), ('bindings', 0xffff), ('argument_bytes', 0xffff)):
        g[key] = integer(gpu.get(key, 0), '%s gpu %s' % (name, key), 0, high)
    g['program_bytes'] = integer(gpu.get('program_bytes', 0), name + ' gpu program_bytes', 0, GPU_PROGRAM_BYTES)
    require(g['argument_bytes'] % 4 == 0, name + ': gpu argument_bytes is a multiple of 4')
    return g

LARGE = struct.Struct('<IIQQQ32s256s')
assert LARGE.size == 320
LARGE_GIB = 11 << 30      # the upper memory; the only bound on the number and total size of large regions
LARGE_PATH_MAX = 255     # FAT32 long names hold 255 characters (FAT32_NAME_MAX); the record field adds a NUL
LARGE_PATH = re.compile(r'/[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)*')


def load_large(name, items):
    """The large_regions of manifest.json: regions of upper memory loaded from the card (sunstone_large.h)."""
    require(isinstance(items, list) and len(items) <= LARGE_GIB // BLOCK, name + ': more large regions than 2 MiB blocks in upper memory')
    records, names = [], []
    for i, r in enumerate(items):
        where = '%s large region %d' % (name, i)
        require(set(r) <= {'name', 'bytes', 'source_bytes', 'access', 'file', 'first_sector', 'sha256'},
                where + ': unknown keys %s' % sorted(set(r) - {'name', 'bytes', 'source_bytes', 'access', 'file', 'first_sector', 'sha256'}))
        require(re.fullmatch(r'[a-z][a-z0-9_]{0,23}', r.get('name', '')) is not None and r['name'] not in names,
                where + ': distinct name [a-z0-9_] required')
        names.append(r['name'])
        size = integer(r['bytes'], where + ' bytes', BLOCK, LARGE_GIB)
        require(size % BLOCK == 0, where + ': capacity is a multiple of 2 MiB')
        access = r.get('access', ['read'])
        require(access in (['read'], ['read', 'write']), where + ': access is [read] or [read, write]')
        if not ({'source_bytes', 'file', 'first_sector', 'sha256'} & set(r)):
            # No source: the region is ready at once with whatever the memory held (SS_LARGE_UNFILLED).
            records.append({'index': i, 'flags': 4 | (1 if 'write' in access else 0), 'bytes': size, 'source_bytes': 0,
                            'first_sector': 0, 'sha256': '0' * 64, 'path': ''})
            continue
        source = integer(r['source_bytes'], where + ' source_bytes', 1, size)
        digest = r.get('sha256', '0' * 64)      # absent: the loader does not hash this region
        require(re.fullmatch(r'[0-9a-f]{64}', digest) is not None,
                where + ': sha256 is 64 lowercase hex digits, or absent for no check')
        file, sector = r.get('file'), r.get('first_sector')
        require((file is None) != (sector is None), where + ': name a file or a first_sector, not both')
        flags = 1 if 'write' in access else 0
        if file is not None:
            require(isinstance(file, str) and len(file) <= LARGE_PATH_MAX and LARGE_PATH.fullmatch(file) is not None,
                    where + ': file is an absolute path of at most 255 characters [A-Za-z0-9._/-]')
            sector = 0
        else:
            flags |= 2
            sector = integer(sector, where + ' first_sector', 1, (1 << 40))
            file = ''
        records.append({'index': i, 'flags': flags, 'bytes': size, 'source_bytes': source, 'first_sector': sector,
                        'sha256': digest, 'path': file})
    require(sum(r['bytes'] for r in records) <= LARGE_GIB, name + ': large regions together exceed the 11 GiB of upper memory')
    return records, names


LARGE_HEAP = 13         # SS_LARGE_HEAP | SS_LARGE_UNFILLED | SS_LARGE_WRITE in include/sunstone_large.h


def add_heap_region(name, m):
    """A heap above the linked limit is a region of the ledger: the last large record, read-write, with no source.

    The image links only the OS's share of the heap then (cmake/sunstone-image.cmake), so the region holds the
    manifest's heap_bytes on top of that share, rounded up to 2 MiB."""
    layout = memory_layout.record()
    if m['heap_bytes'] <= layout['heap_link_max']:
        return
    size = -(-(m['heap_bytes'] + layout['heap_base']) // BLOCK) * BLOCK
    m['large_regions'].append({'index': len(m['large_regions']), 'flags': LARGE_HEAP, 'bytes': size, 'source_bytes': 0,
                               'first_sector': 0, 'sha256': '0' * 64, 'path': ''})
    require(sum(r['bytes'] for r in m['large_regions']) <= LARGE_GIB,
            name + ': large regions and heap together exceed the 11 GiB of upper memory')


def pack_large(m):
    return b''.join(LARGE.pack(r['index'], r['flags'], r['bytes'], r['source_bytes'], r['first_sector'],
                               bytes.fromhex(r['sha256']), r['path'].encode()) for r in m['large_regions'])


def unpack_large(raw):
    require(len(raw) % LARGE.size == 0, 'large section size %d is not a record multiple' % len(raw))
    out = []
    for base in range(0, len(raw), LARGE.size):
        index, flags, size, source, sector, digest, path = LARGE.unpack_from(raw, base)
        heap = flags == LARGE_HEAP
        require(index == base // LARGE.size and not flags & ~15 and size and size % BLOCK == 0 and
                ((flags & 4 and not source and not any(digest)) or (not flags & 4 and 0 < source <= size)) and
                (not flags & 8 or heap),
                'large record at %d is malformed' % base)
        text = path.rstrip(b'\0')
        require(b'\0' not in text and len(path) - len(text) >= 1, 'large record at %d: path has no terminator' % base)
        out.append({'index': index, 'flags': flags, 'bytes': size, 'source_bytes': source, 'first_sector': sector,
                    'sha256': digest.hex(), 'path': text.decode()})
    return out


def span(r):
    # GPU leases and CPU output permissions reserve complete 2 MiB blocks.
    alignment = BLOCK if r['access'] & (ACCESS['gpu-read'] | ACCESS['gpu-write']) or r['address'] >= SLOT1[0] else PAGE
    return r['address'], r['address'] + -(-r['bytes'] // alignment) * alignment


def where_of(m, i):
    return '%s region %s' % (m['name'], m['region_names'][i])


def assign(m):
    """Place unpinned regions at the lowest free 2 MiB boundary in the window.

    A second application per image would pass every manifest of the image
    through this placement, so that regions of different applications are
    checked against each other."""
    taken = []

    def place(i, r):
        where = '%s region %s' % (m['name'], m['region_names'][i])
        low, high = span(r)
        require(any(a <= low and high <= b for a, b in AREAS),
                '%s: [%#x, %#x) outside the application window, the slot 1 area and the upper memory' % (where, low, high))
        require(low < SLOT1[0] or low % BLOCK == 0, '%s: a region in the slot 1 area starts on a 2 MiB boundary' % where)
        for other, (a, b) in taken:
            require(high <= a or b <= low, '%s overlaps region %s' % (where, other))
        taken.append((m['region_names'][i], (low, high)))

    for i, r in enumerate(m['regions']):
        if r['address'] is not None:
            place(i, r)
    for i, r in enumerate(m['regions']):
        if r['address'] is None:
            r['address'] = WINDOW[0]
            while True:
                low, high = span(r)
                if high > WINDOW[1] and low < SLOT1[0]:          # the window is full: continue in the slot 1 area
                    r['address'] = SLOT1[0]
                    continue
                if high > SLOT1[1] and low < UPPER[0]:           # the slot 1 area is full: continue in the upper memory
                    r['address'] = UPPER[0]
                    continue
                require(high <= UPPER[1], '%s: the regions need memory up to %#x and %d MiB is installed above %#x' % (
                    where_of(m, i), high, (UPPER[1] - UPPER[0]) >> 20, UPPER[0]))
                clash = [b for _, (a, b) in taken if not (high <= a or b <= low)]
                if not clash:
                    break
                r['address'] = -(-max(clash) // BLOCK) * BLOCK
            place(i, r)
    return m


def pack(m):
    version = m.get('abi', VERSION)
    slots = V1_REGIONS if version == 1 else len(m['regions'])
    out = HEAD.pack(MAGIC, version, MANIFEST_HEAD_BYTES + REGION.size * slots, m['name'].encode(), m['devices_required'],
                    m['devices_optional'], m['cluster'], m['workers'], m['priority'], 0,
                    m['stack_bytes'], m['heap_bytes'], m['run_deadline_us'], m['return_reserve_us'],
                    m['progress_window_us'], m['output_limit'], m['host_op_first'],
                    m['host_op_count'], len(m['regions']), m['clock_use'])
    a = m['audio']
    out += AUDIO.pack(a['rate_hz'], a['channels'], a['bits'], a['min_frames'], a['max_frames'])
    for r in m['regions']:
        out += REGION.pack(r['address'], r['bytes'], r['kind'], r['access'], bytes.fromhex(r['sha256']))
    out += bytes(REGION.size * (slots - len(m['regions'])))   # version 1 pads the table to eight entries
    assert len(out) == MANIFEST_HEAD_BYTES + REGION.size * slots
    return out


def unpack(raw):
    """Section bytes -> list of manifests; refuses anything pack() cannot produce."""
    require(raw, 'empty manifest section')
    result, base = [], 0
    while base < len(raw):
        require(len(raw) - base >= MANIFEST_HEAD_BYTES, 'manifest at %d: truncated head' % base)
        (magic, version, size, name, required, optional, cluster, workers, priority, reserved0, stack, heap,
         run, reserve, window, output, first, count, regions, reserved1) = HEAD.unpack_from(raw, base)
        slots = V1_REGIONS if version == 1 else regions
        require(magic == MAGIC and version in (1, VERSION) and not reserved0 and reserved1 <= 3 and (reserved1 & 2 == 0 or reserved1 & 1) and
                (version == VERSION or regions <= V1_REGIONS) and
                size == MANIFEST_HEAD_BYTES + REGION.size * slots and base + size <= len(raw),
                'manifest at %d: header differs' % base)
        rate, channels, bits_, low, high = AUDIO.unpack_from(raw, base + HEAD.size)
        m = {'name': name.rstrip(b'\0').decode(), 'devices_required': required, 'devices_optional': optional,
             'cluster': cluster, 'workers': workers, 'priority': priority,
             'stack_bytes': stack, 'heap_bytes': heap, 'run_deadline_us': run, 'return_reserve_us': reserve,
             'progress_window_us': window, 'output_limit': output,
             'host_op_first': first, 'host_op_count': count, 'clock_use': reserved1,
             'audio': {'rate_hz': rate, 'channels': channels, 'bits': bits_, 'min_frames': low, 'max_frames': high},
             'regions': []}
        if version == 1:
            m['abi'] = 1
        for i in range(regions):
            address, length, kind, access, digest = REGION.unpack_from(raw, base + MANIFEST_HEAD_BYTES + i * REGION.size)
            m['regions'].append({'address': address, 'bytes': length, 'kind': kind, 'access': access,
                                 'sha256': digest.hex()})
        require(all(not any(raw[base + MANIFEST_HEAD_BYTES + i * REGION.size:][:REGION.size]) for i in range(regions, slots)),
                'manifest at %d: version 1 padding entries are not zero' % base)
        result.append(m)
        base += size
    return result


def public(m):
    return {k: v for k, v in m.items() if k not in ('region_names', 'large_names')}


def cname(name):
    return name.replace('-', '_')


def c_source(m):
    c = cname(m['name'])
    a = m['audio']
    lines = ['/* Application manifest: %s. */' % m['name'],
             '#include "%s-app.h"' % c,
             '__attribute__((used, retain, section("sunstone_manifest"), aligned(8)))',
             'const struct ss_manifest %s_manifest = {' % c,
             '    .magic = SS_MANIFEST_MAGIC, .version = %s,' % ('SS_MANIFEST_VERSION_1' if m.get('abi') == 1 else 'SS_MANIFEST_VERSION'),
             '    .bytes = SS_MANIFEST_HEAD_BYTES + %du * sizeof(struct ss_region),' % (V1_REGIONS if m.get('abi') == 1 else len(m['regions'])),
             '    .name = "%s",' % m['name'],
             '    .devices_required = %#xu, .devices_optional = %#xu,' % (m['devices_required'], m['devices_optional']),
             '    .cluster = %d, .workers = %d, .priority = %d, .stack_bytes = %du,' % (
                 m['cluster'], m['workers'], m['priority'], m['stack_bytes']),
             '    .heap_bytes = UINT64_C(%d), .run_deadline_us = UINT64_C(%d),' % (m['heap_bytes'], m['run_deadline_us']),
             '    .return_reserve_us = UINT64_C(%d), .progress_window_us = UINT64_C(%d),' % (
                 m['return_reserve_us'], m['progress_window_us']),
             '    .output_limit = %du,' % m['output_limit'],
             '    .host_op_first = %d, .host_op_count = %d, .region_count = %d, .clock_use = %d,' % (
                 m['host_op_first'], m['host_op_count'], len(m['regions']), m['clock_use']),
             '    .audio = {%du, %du, %du, %du, %du},' % (
                 a['rate_hz'], a['channels'], a['bits'], a['min_frames'], a['max_frames']),
             ]
    if m['regions'] or m.get('abi') == 1:
        lines.append('    .regions = {')
    for r in m['regions']:
        digest = ','.join('0x' + r['sha256'][i:i + 2] for i in range(0, 64, 2))
        lines.append('        {UINT64_C(%#x), UINT64_C(%#x), %d, %#xu, {%s}},' % (
            r['address'], r['bytes'], r['kind'], r['access'], digest))
    for _ in range(V1_REGIONS - len(m['regions']) if m.get('abi') == 1 else 0):
        lines.append('        {0, 0, 0, 0u, {0}},')      # version 1 pads the table to eight entries
    if m['regions'] or m.get('abi') == 1:
        lines.append('    },')
    lines += ['};', '']
    if m['large_regions']:
        lines += ['__attribute__((used, retain, section("sunstone_large_regions"), aligned(8)))',
                  'const struct ss_large_region %s_large_regions[] = {' % c]
        for r in m['large_regions']:
            digest = ','.join('0x' + r['sha256'][i:i + 2] for i in range(0, 64, 2))
            lines.append('    {%du, %#xu, UINT64_C(%#x), UINT64_C(%#x), UINT64_C(%d), {%s}, "%s"},' % (
                r['index'], r['flags'], r['bytes'], r['source_bytes'], r['first_sector'], digest, r['path']))
        lines += ['};', '']
    return '\n'.join(lines)


def c_header(m):
    c = cname(m['name'])
    guard = c.upper() + '_APP_H'
    lines = ['/* The %s application\'s functions' % m['name'],
             ' * and its indices into ss_grant()->regions. */',
             '#ifndef ' + guard, '#define ' + guard, '#include "sunstone_app.h"',
             '#ifdef __cplusplus', 'extern "C" {', '#endif',
             'extern const struct ss_manifest %s_manifest;' % c,
             '/* Optional: once, before the scheduler starts. */',
             'void %s_init(void);' % c,
             '/* The main task, at EL0, after input authentication. */',
             'void %s_main(const struct ss_grant *grant);' % c]
    for i, n in enumerate(m['region_names']):
        lines.append('#define %s_REGION_%s %du' % (c.upper(), n.upper(), i))
    for i, n in enumerate(m['large_names']):
        lines.append('#define %s_LARGE_%s %du' % (c.upper(), n.upper(), i))
    lines.append('#define %s_LARGE_COUNT %du' % (c.upper(), len(m['large_names'])))
    if m.get('npu'):
        # The jobs the application keeps in flight: the depth of the ring it opens and of its own fence tables.
        lines.append('#define %s_NPU_IN_FLIGHT %du' % (c.upper(), m['npu']['in_flight']))
        # The joined sequences it may register (ss_npu_queue_register_sequence).
        lines.append('#define %s_NPU_SEQUENCES %du' % (c.upper(), m['npu']['sequences']))
    lines += ['#ifdef __cplusplus', '}', '#endif', '#endif', '']
    return '\n'.join(lines)


def capture_bytes(m):
    """Bytes of the capture buffer: the 64-byte headroom and the declared frames, at least 8,192 bytes of them, in whole
    pages; 0 when the manifest declares no frames."""
    a = m['audio']
    if not a['max_frames']:
        return 0
    return 64 + max(8192, -(-(a['max_frames'] * a['channels'] * (a['bits'] // 8)) // 4096) * 4096)


def owner_extents(m):
    """The device owners' extents that the application's tables map (apps/os/owner-memory.h): the capture buffer, the USB
    input queue, and the headset's state when the manifest lists the headset."""
    return ((1 if capture_bytes(m) else 0) + (1 if m.get('usb_input_events', 0) else 0) +
            (1 if (m['devices_required'] | m['devices_optional']) & DEVICES['audio-headset'] else 0))


def ledger_entries(m):
    """Entries of the application's region view: its large regions and regions, four for the OS's own extents in its
    space (the main stack, the NPU reservation and the published result record among them), and the device owners'
    extents. The run's inputs and outputs in upper memory add up to SS_SESSION_FACTS_MAX more (c_tables)."""
    return len(m.get('large_regions', [])) + len(m.get('regions', [])) + 4 + owner_extents(m)


def serial_tables(items):
    """C lines for the serial declarations: one ring, trace and scratch array for each declared port."""
    lines = []
    for d in items:
        n = d['port']
        lines += ['static uint8_t ss_serial_rx_%d[%du];' % (n, d['rx_bytes']),
                  'static uint8_t ss_serial_scratch_%d[%du];' % (n, 2 * d['fifo'])]
        if d['trace']:
            lines.append('static struct ss_serial_event ss_serial_trace_%d[%du];' % (n, d['trace']))
    rows = ['{%du,%du,%du,%du,%du,ss_serial_rx_%d,%s,ss_serial_scratch_%d}' % (
        d['port'], d['flags'], d['max_baud'], d['rx_bytes'], d['trace'], d['port'],
        'ss_serial_trace_%d' % d['port'] if d['trace'] else '0', d['port']) for d in items]
    lines += ['const struct os_serial_declaration ss_serial_declarations[%d] = {%s};' % (max(1, len(items)), ','.join(rows) or '{0}'),
              'const unsigned ss_serial_declaration_count = %du;' % len(items)]
    return lines


def c_tables(m):
    noapp=m is None
    if noapp:
        m={'name':'os-core','stack_bytes':16,'output_limit':0,'progress_window_us':1,
           'devices_required':0,'devices_optional':0,'audio':{'max_frames':0,'channels':0,'bits':0}}
    c = cname(m['name'])
    gpu = m.get('gpu')
    gpu_us = gpu['job_us'] if gpu else 0
    sd_guard = '#if 1' if any(not (r['flags'] & 8) for r in m.get('large_regions', [])) else '#ifdef SUNSTONE_A733_OS_SD_WRITE'
    declared = m['devices_required'] | m['devices_optional']
    lines = ['/* Fixed image composition from the application manifest. */',
             '#include "os.h"', '#include "application.h"', '#include "irq_table.h"',
             '#include "%s-app.h"' % c,
             'extern void %s_init(void) __attribute__((weak));' % c,
             'static StackType_t app_stack[%d / sizeof(StackType_t)];' % m['stack_bytes'],
             'static StaticTask_t app_task;',
             'const struct ss_application ss_application = {&%s_manifest,%s_init,%s_main,app_stack,&app_task};' % (c,c,c),
             '__attribute__((used,retain,aligned(8))) uint8_t ss_result_record[OS_RESULT_FIXED_BYTES];',
             '/* The grant\'s span table: the most inputs and outputs a session holds, and the manifest\'s other regions. */',
             'struct ss_span ss_grant_spans[SS_SESSION_FACTS_MAX + %du];' % len(m.get('regions', [])),
             '#include "app_large.h"',
             '/* Storage for the large regions this manifest declares: the count is the manifest\'s, not a constant. */',
             'const unsigned os_large_capacity = %du;' % len(m.get('large_regions', [])),
             'struct large_slot os_large_slot_storage[%d];' % max(1, len(m.get('large_regions', []))),
             '/* The ledger also holds the manifest regions that lie in the slot 1 area. */',
             'const unsigned os_ledger_capacity = %du + SS_SESSION_FACTS_MAX;' % ledger_entries(m),
             'struct app_region_entry os_large_entry_storage[%du + SS_SESSION_FACTS_MAX];' % ledger_entries(m),
             '/* A task waits on one region at a time: one entry per task of the application. */',
             'const unsigned os_large_waiter_capacity = %du;' % (m.get('workers', 0) + 1),
             'TaskHandle_t os_large_waiter_task[%d];' % (m.get('workers', 0) + 1),
             'unsigned os_large_waiter_region[%d];' % (m.get('workers', 0) + 1),
             '/* The OS waits of the application\'s tasks that the OS may wake (apps/os/application.c). */',
             'const unsigned os_wake_capacity = %du;' % (m.get('workers', 0) + 1),
             'TaskHandle_t os_wake_task[%d];' % (m.get('workers', 0) + 1),
             'unsigned os_wake_gave[%d];' % (m.get('workers', 0) + 1),
             '/* The start entries and supervised tasks of the OS services (apps/os/os-services.h). */', 'OS_START_PROTOTYPES',
             '/* One deadline slot for each task of the image that can register a deadline owner (apps/os/os-services.h,',
             ' * OS_DEADLINE_OWNERS; runtime/deadline.c). Only these tables see every service the image links. */',
             '#ifdef SUNSTONE_DEADLINE_IMAGE_SLOTS', '#include "sunstone_deadline_slot.h"',
             'struct sunstone_deadline_slot sunstone_deadline_slots[OS_DEADLINE_OWNERS];',
             '/* Bit i is set while slot i waits on CPU0\'s deadline timer (runtime/deadline.c). */',
             'atomic_uint_fast64_t sunstone_deadline_published[(OS_DEADLINE_OWNERS + 63u) / 64u];',
             'const unsigned sunstone_deadline_slot_count = OS_DEADLINE_OWNERS;', '#endif',
             '/* The capture buffer: the 64-byte headroom and the declared frames. Admission takes it from the ledger (apps/os/capture.c). */',
             'const size_t ss_capture_bytes = %du;' % capture_bytes(m),
             'const size_t ss_capture_capacity = %du;' % (capture_bytes(m) - 64 if capture_bytes(m) else 0),
             '/* The USB input queue\'s depth; admission takes the queue from the ledger (apps/os/usb-service.c). */',
             'const unsigned ss_usb_input_events = %du;' % m.get('usb_input_events', 0),
             '/* Controller records; their NC backing is taken from the ledger at boot. */',
             'const unsigned ss_usb_devices = %du;' % m.get('usb_devices', 0),
             '/* The header I2C controllers the manifest declares (apps/os/i2c.c). */',
             'const struct os_i2c_declaration ss_i2c_declarations[%d] = {%s};' % (
                 max(1, len(m.get('i2c', []))), ','.join('{%du,%du}' % (d['bus'], d['max_rate_hz']) for d in m.get('i2c', [])) or '{0,0}'),
             'const unsigned ss_i2c_declaration_count = %du;' % len(m.get('i2c', [])),
             '/* The serial class declarations, with their ring, trace and handler storage (apps/os/serial.c). */',
             ] + serial_tables(m.get('serial', [])) + [
             'const unsigned ss_rtc_declared = %du;' % (1 if m.get('rtc') else 0),
             '__attribute__((used,retain)) const struct os_application os_applications[] = {',
             '    OS_START_TABLE',
             '    {"%s",os_application_task_privileged,os_application_pins,os_application_start},' % m['name'],
             '};', 'const unsigned os_application_count=sizeof(os_applications)/sizeof(os_applications[0]);',
             '__attribute__((used,retain)) const struct os_service os_services[OS_SERVICES] = {',
             '    {"board-pmic",1000000},{"board-usb0",1000000},{"board-typec",1000000},',
             '    {"board-power",1000000},{"board-usb2",1000000},{"%s",UINT64_C(%d)},' % (m['name'],m['progress_window_us']),
             '    OS_SERVICE_TABLE', '};',
             '#ifdef SUNSTONE_BOARD_USB2_IRQ', 'extern void board_host_irq(void);', '#endif',
             '#ifdef SUNSTONE_A733_HW_FACTS', 'extern void os_hw_facts_irq(void);', '#endif',
             '#if defined(SUNSTONE_A733_OS_HEADSET) && defined(SUNSTONE_A733_OS_HEADSET_IRQ)',
             'extern void os_headset_uart_irq(void);', '#endif',
             sd_guard, 'extern void os_sd_irq(void);', '#endif',
             '#ifdef SUNSTONE_A733_RADIO_IRQ', 'extern void os_radio_irq(void);', '#endif',
             'extern void os_g2d_irq(void);', 'extern void os_video_decode_irq(void);', 'extern void os_usb0_irq(void);',
             'extern void os_typec_irq(void);',
             'const struct a733_irq_route a733_irq_routes[] = {', '    {71,0,0xd8,os_thermal_irq},',
             # GPIOL (r_pio GIC_SPI 198), whose one EINT is PL9, the FUSB302 INT_N; the Type-C provider
             # (apps/os/typec-wait.h) enables the line.
             '    {230,0,0xd8,os_typec_irq},',
             '#ifdef SUNSTONE_BOARD_USB2_IRQ', '    {187,0,0xd8,board_host_irq},', '#endif',
             # The NPU's line, in every image; the hardware-facts probe takes it itself.
             '#ifndef SUNSTONE_A733_HW_FACTS', '    {97,OS_NPU_CORE,0xd8,os_npu_irq},', '#endif',
             sd_guard, '    {193,0,0xd8,os_sd_irq},', '#endif',
             '#if defined(SUNSTONE_A733_OS_HEADSET) && defined(SUNSTONE_A733_OS_HEADSET_IRQ)',
             '    {35,0,0xd8,os_headset_uart_irq},', '#endif',
             ] + (
             # The radio module's line, for an application that declares the radio: its owner runs only when the session
             # grants the radio device. A line whose owner never runs has no one to clear it before the CPU return
             # (checks/returning-irq-owners.py).
             ['#ifdef SUNSTONE_A733_RADIO_IRQ', '    {194,0,0xd8,os_radio_irq},', '#endif'] if declared & DEVICES['radio'] else []) + [
             # DMA0's one line: the I2S stream's, or in an image with the RAM-copy service the handler of whichever
             # of the two the session granted. The I2S stream alone owns it only for an application that declares I2S
             # capture. The hardware-facts probe takes the line itself.
             '#ifndef SUNSTONE_A733_HW_FACTS', '#ifdef SUNSTONE_A733_OS_DMA', '    {143,0,0xd8,os_dma0_irq},',
             ] + (['#else', '    {143,0,0xd8,os_audio_irq},'] if declared & DEVICES['audio-i2s'] else []) + [
             '#endif', '#endif',
             '#ifdef SUNSTONE_A733_OS_GPU', ('    {95,A733_SMP_APPLICATION_CORE,0xd8,os_gpu_queue_irq},' if m.get('cluster', 0) == CLUSTER['a76'] else '    {95,2,0xd8,os_gpu_queue_irq},'), '#endif',
             ] + ['    {%d,0,0xd8,os_i2c_irq_%s},' % (d['intid'], d['symbol']) for d in m.get('i2c', [])] + ['    {%d,0,0xd8,os_serial_irq_%s},' % (d['intid'], d['symbol']) for d in m.get('serial', [])] + (['    {228,0,0xd8,os_rtc_irq},'] if m.get('rtc') else []) + (
             # The G2D (GIC_SPI 51) and video decoder (ve@1c0e000, GIC_SPI 49) lines, for an application that declares
             # the device; each service enables its INTID in its own start entry (docs/designs/one-os-image.md).
             ['    {83,0,0xd8,os_g2d_irq},'] if declared & DEVICES['g2d'] else []) + (
             ['    {81,0,0xd8,os_video_decode_irq},'] if declared & DEVICES['video-decode'] else []) + (
             # The USB0 device controller (udc, GIC_SPI 156), for an application that declares the USB device: its owner
             # (apps/os/usb0-wait.h) runs only when the session grants it, which the returning lifetime refuses. Without
             # an owner the MUSB stays as the boot ROM's FEL service left it, its level line can stay asserted, and the
             # CPU return refuses a routed line that it cannot clear (apps/os/cpu-return-spi.c, reason 32).
             ['    {188,0,0xd8,os_usb0_irq},'] if declared & DEVICES['usb-device'] else []) + [
             '#ifdef SUNSTONE_A733_HW_FACTS', '    {97,0,0xd8,os_hw_facts_irq},{143,0,0xd8,os_hw_facts_irq},{95,0,0xd8,os_hw_facts_irq},', '#endif', '};',
             'const unsigned a733_irq_route_count=sizeof(a733_irq_routes)/sizeof(a733_irq_routes[0]);',
             '#include "cpu-return-spi.h"',
             '/* The CPU return saves each routed interrupt\'s distributor state: one record for each route. */',
             'struct os_return_irq os_return_irq_saved[sizeof(a733_irq_routes)/sizeof(a733_irq_routes[0])]',
             '    __attribute__((section(".bss.a733_smp_monitor"),aligned(128)));',
             'const unsigned os_return_irq_capacity=sizeof(os_return_irq_saved)/sizeof(os_return_irq_saved[0]);',
             '#ifdef SUNSTONE_A733_OS_GPU', '#include "gpu-runtime.h"',
             '/* The declared job bound; an image without GPU use replies within the open window. */',
             '__attribute__((used,retain)) const uint64_t os_gpu_job_us=UINT64_C(%d);' % gpu_us,
             '__attribute__((used,retain)) const uint32_t os_gpu_configuration[8]={',
             ('    1,(uint32_t)(2*UINT64_C(%d)),OS_GPU_OPEN_US,OS_GPU_WAIT_TICKS,OS_GPU_PRIORITY,' % gpu_us if gpu_us else
              '    1,(uint32_t)(2*OS_GPU_OPEN_US),OS_GPU_OPEN_US,OS_GPU_WAIT_TICKS,OS_GPU_PRIORITY,'),
             ('    A733_SMP_APPLICATION_CORE,' if m.get('cluster', 0) == CLUSTER['a76'] else '    2,'),
             '    A733_GPU_CORE_HZ,A733_GPU_SUPPLY_UV};', '#endif', '']
    if m.get('npu'):
        # The application's NPU declaration, linked for the host tools that build its session: a session grants the NPU
        # only to an application that declares it (tools/session.py, tools/board_images.py).
        n = m['npu']
        lines += ['__attribute__((used,retain)) const uint32_t ss_application_npu[9]={%du,%du,%du,%du,%du,%du,%du,%du,%du};' % tuple(
            n[k] for k in ('slots', 'in_flight', 'graphs', 'links', 'graph_bytes', 'tensor_bytes', 'graph_region', 'flags',
                           'sequences')), '']
    # Placement is an OS setting; the GPU route uses the same admitted pair.
    if noapp:
        lines=[line for line in lines if not any(key in line for key in ('os_core-app.h','os_core_init','app_stack','app_task','{\"os-core\",os_application'))]
        lines.insert(4,'const struct ss_application ss_application={0};')
    lines.insert(4, '#include "a733_smp_placement.h"')
    if gpu:
        # The application needs no more than the build provides; an omitted value asks for nothing beyond it.
        for key, macro in (('clients', 'CLIENTS'), ('depth', 'DEPTH'), ('leases', 'LEASES'), ('bindings', 'BINDINGS'),
                           ('argument_bytes', 'ARGUMENT_BYTES'), ('program_bytes', 'PROGRAM_BYTES')):
            if gpu[key]:
                lines.append('_Static_assert(%du <= GPU_QUEUE_%s, "%s declares gpu %s above the build capacity '
                             '(SUNSTONE_GPU_QUEUE_%s)");' % (gpu[key], macro, m['name'], key, macro))
        lines.append('_Static_assert(%du <= GPU_QUEUE_TABLE_PAGES, "%s maps GPU regions that need more translation-table pages '
                     'than the build capacity (SUNSTONE_GPU_QUEUE_TABLE_PAGES)");' % (gpu_table_pages(m), m['name']))
    return '\n'.join(lines)


GPU_TABLE_FIXED_PAGES = 7   # the root, a directory and a leaf table for each of the PDS, USC and general heaps


def gpu_table_pages(m):
    """Most GPU translation-table pages the queue's mappings can need (pvr_gpu_vm_require): one leaf table for each 2 MiB
    of a GPU-accessible region and, for each, the 1 GiB directory pages it spans plus one for a boundary."""
    pages = GPU_TABLE_FIXED_PAGES
    for r in m.get('regions', []):
        if r['access'] & (ACCESS['gpu-read'] | ACCESS['gpu-write']):
            size = -(-r['bytes'] // BLOCK) * BLOCK
            pages += size // BLOCK + (size >> 30) + 2
    return pages


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='command', required=True)
    e = sub.add_parser('emit')
    e.add_argument('--manifest', type=Path)
    e.add_argument('--no-application', action='store_true')
    e.add_argument('--supervised', action='store_true', help='supervised harness session: bound progress_window_us by the 60 s session limit')
    e.add_argument('--output', type=Path, required=True)
    d = sub.add_parser('decode')
    d.add_argument('section', type=Path)
    df = sub.add_parser('default', help='write the manifest of an application that has none')
    df.add_argument('--name', required=True)
    df.add_argument('--output', type=Path, required=True)
    dl = sub.add_parser('decode-large')
    dl.add_argument('section', type=Path)
    a = p.parse_args()
    if a.command == 'decode':
        json.dump(unpack(a.section.read_bytes()), sys.stdout, indent=2)
        print()
        return
    if a.command == 'default':
        a.output.parent.mkdir(parents=True, exist_ok=True)
        text = json.dumps(default_manifest(a.name), indent=2) + '\n'
        if not a.output.exists() or a.output.read_text() != text:   # an unchanged file keeps CMake from rebuilding
            a.output.write_text(text)
        load(a.output)
        return
    if a.command == 'decode-large':
        json.dump(unpack_large(a.section.read_bytes()), sys.stdout, indent=2)
        print()
        return
    require(bool(a.manifest) != a.no_application, 'select --manifest or --no-application')
    if a.no_application:
        a.output.mkdir(parents=True,exist_ok=True)
        (a.output/'sunstone-tables.c').write_text(c_tables(None))
        (a.output/'manifest.bin').write_bytes(b'')
        (a.output/'manifest.json').write_text('[]\n')
        return
    m = assign(load(a.manifest, a.supervised))
    a.output.mkdir(parents=True, exist_ok=True)
    c = cname(m['name'])
    (a.output / (c + '-manifest.c')).write_text(c_source(m))
    (a.output / (c + '-app.h')).write_text(c_header(m))
    (a.output / 'sunstone-tables.c').write_text(c_tables(m))
    (a.output / 'manifest.bin').write_bytes(pack(m))
    (a.output / 'large.bin').write_bytes(pack_large(m))
    (a.output / 'manifest.json').write_text(json.dumps([public(m)], indent=2) + '\n')


if __name__ == '__main__':
    main()
