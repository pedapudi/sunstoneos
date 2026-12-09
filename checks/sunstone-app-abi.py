#!/usr/bin/env python3
"""Check the application ABI without an external application checkout.

Compile hello-compute and a synthetic manifest of twelve regions, more than the
fixed table of manifest version 1 held, with every
device bit and access bit, for the host and AArch64. Compare each
section with the generator's packing, run hello-compute at input boundaries,
and check malformed-manifest refusals. Generate the default manifest of an
application without one and check its fields and layout the same way. Repeat
--manifest to include external application manifests in the same
compiler-layout checks. With --reference REV, every manifest in apps/ and
checks/qemu-os/ and each --manifest must generate the same files with the
generator of revision REV as with this tree's.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{output}', '--cc', '/usr/bin/clang', '--clang', '/usr/bin/clang']]
p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('--build', type=Path, required=True, help='empty or absent scratch directory')
p.add_argument('--manifest', type=Path, action='append', default=[], help='additional application manifest (repeatable)')
p.add_argument('--reference', help='git revision whose generator must produce identical files')
p.add_argument('--cc', default='cc')
p.add_argument('--clang', default='clang')
p.add_argument('--objcopy', default=shutil.which('llvm-objcopy') or '/usr/lib/llvm-21/bin/llvm-objcopy')
a = p.parse_args()
a.build.mkdir(parents=True, exist_ok=True)
assert not any(a.build.iterdir()), '%s is not empty' % a.build

spec = importlib.util.spec_from_file_location('sunstone_manifest', ROOT / 'tools/sunstone-manifest.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
TOOL = [sys.executable, '-I', str(ROOT / 'tools/sunstone-manifest.py')]
HELLO = ROOT / 'checks/qemu-os/hello-manifest.json'
# This fixture belongs to the ABI check and contains no application inputs.
RICH = {
    'name': 'abi-fixture',
    'devices': {'required': ['usb-storage'],
                'optional': ['usb-keyboard', 'audio-i2s', 'audio-headset', 'gpu']},
    'gpu': {'job_us': 250000, 'clients': 2, 'depth': 4, 'leases': 4, 'bindings': 3, 'argument_bytes': 16},
    'cpu': {'cluster': 'a76', 'workers': 7, 'priority': 7,
            'stack_bytes': 65536},
    'regions': [
        {'name': 'pinned_content', 'kind': 'input', 'access': ['read', 'gpu-read'],
         'bytes': 17, 'sha256': hashlib.sha256(b'ABI fixture input').hexdigest()},
        {'name': 'fixed_input', 'kind': 'input', 'access': ['read'], 'address': '0x44800000',
         'bytes': 8192, 'sha256': hashlib.sha256(bytes(8192)).hexdigest()},
        {'name': 'scratch', 'kind': 'output', 'access': ['read', 'write'], 'bytes': 4096},
        {'name': 'result', 'kind': 'output', 'access': ['read', 'write', 'gpu-read', 'gpu-write'], 'bytes': 4096},
        {'name': 'gpu_output', 'kind': 'output', 'access': ['read', 'write', 'gpu-read'],
         'address': '0x46c00000', 'bytes': 4096},
        {'name': 'gpu_input', 'kind': 'input', 'access': ['read', 'gpu-read'], 'bytes': 4096},
        {'name': 'variable_input', 'kind': 'input', 'access': ['read'], 'bytes': 31},
        {'name': 'fixed_scratch', 'kind': 'output', 'access': ['read', 'write'],
         'address': '0x46e00000', 'bytes': 8192},
    ] + [
        # More regions than the version 1 table held (eight), to show that the table follows the declaration.
        {'name': 'extra_%d' % i, 'kind': 'output', 'access': ['read', 'write'], 'bytes': 4096} for i in range(4)
    ],
    'large_regions': [
        {'name': 'weights', 'bytes': 1 << 30, 'source_bytes': 536870912, 'access': ['read'],
         'file': '/sunstone-test/sunstone-region-test.bin',
         'sha256': 'a0ab21dca50740b257c495faa888058cb757ec5165d27afb0c13cc5bef48eabd'},
        {'name': 'cache', 'bytes': 4 << 20, 'source_bytes': 4 << 20, 'access': ['read', 'write'],
         'first_sector': 1 << 33, 'sha256': hashlib.sha256(b'extent').hexdigest()},
    ],
    'audio': {'rate_hz': 32000, 'channels': 2, 'bits': 32, 'min_frames': 32, 'max_frames': 1024},
    'deadlines': {'run_us': 1234567, 'return_reserve_us': 7654321, 'progress_window_us': 2345678},
    'output_limit': 64512,
    'host_ops': {'first': 0x11, 'count': 3},
}
RICH_PATH = a.build / 'generic-manifest.json'
RICH_PATH.write_text(json.dumps(RICH, indent=2) + '\n')


def run(*argv, **kw):
    return subprocess.run([str(x) for x in argv], check=True, capture_output=True, text=True, **kw)


# 1. Emit each application as its own image.
generated = {}
# A version 1 manifest: the hello-compute declaration with "abi": 1 (a fixed record of eight region entries).
V1_PATH = a.build / 'v1-manifest.json'
V1_PATH.write_text(json.dumps(dict(json.loads(HELLO.read_text()), name='abi-v1', abi=1), indent=2) + '\n')
# The default manifest of an application without one (DEFAULTS in tools/sunstone-manifest.py).
DEFAULT_PATH = a.build / 'default-manifest.json'
run(*TOOL, 'default', '--name', 'abi-default', '--output', DEFAULT_PATH)
applications = [('hello_compute', HELLO), ('abi_fixture', RICH_PATH), ('abi_v1', V1_PATH), ('abi_default', DEFAULT_PATH)]
for path in a.manifest:
    name = json.loads(path.read_text())['name'].replace('-', '_')
    assert name not in {n for n, _ in applications}, 'duplicate application name: ' + name
    applications.append((name, path))
for name, path in applications:
    out = a.build / ('generated-' + name)
    run(*TOOL, 'emit', '--manifest', path, '--output', out)
    generated[name] = out
hello = json.loads((generated['hello_compute'] / 'manifest.json').read_text())[0]
rich = json.loads((generated['abi_fixture'] / 'manifest.json').read_text())[0]
assert (rich['devices_required'], rich['devices_optional'], rich['cluster'], rich['workers'], rich['priority']) == (1, 30, 1, 7, 7)
assert len(rich['regions']) == 12 and rich['regions'][5]['access'] == 15
large = rich['large_regions']
assert [r['index'] for r in large] == [0, 1] and large[0]['flags'] == 0 and large[1]['flags'] == 3
assert large[0]['path'] == '/sunstone-test/sunstone-region-test.bin' and large[1]['first_sector'] == 1 << 33
assert (generated['hello_compute'] / 'large.bin').read_bytes() == b''
assert '#define ABI_FIXTURE_LARGE_WEIGHTS 0u' in (generated['abi_fixture'] / 'abi_fixture-app.h').read_text()
assert json.loads(run(*TOOL, 'decode-large', generated['abi_fixture'] / 'large.bin').stdout) == large
assert rich['regions'][0]['address'] == 0x44000000 and rich['regions'][2]['address'] == 0x44200000
assert rich['regions'][3]['sha256'] == '0' * 64
assert rich['audio'] == RICH['audio']
assert (rich['run_deadline_us'], rich['return_reserve_us'], rich['progress_window_us']) == (1234567, 7654321, 2345678)
assert (rich['host_op_first'], rich['host_op_count'], rich['output_limit']) == (0x11, 3, 64512)
assert hello['regions'][0]['address'] == 0x44000000, hex(hello['regions'][0]['address'])
default = json.loads((generated['abi_default'] / 'manifest.json').read_text())[0]
assert (default['name'], default['devices_required'], default['devices_optional'], default['regions']) == ('abi-default', 0, 0, [])
assert (default['cluster'], default['workers'], default['priority'], default['stack_bytes'], default['heap_bytes']) == (2, 0, 2, 4096, 0)
assert (default['run_deadline_us'], default['return_reserve_us'], default['progress_window_us']) == (0, 5000000, 1000000)
assert (default['output_limit'], default['clock_use'], default['host_op_count']) == (tool.FAILURE_RECORD_BYTES, 1, 0) == (48, 1, 0)
tables = (generated['abi_default'] / 'sunstone-tables.c').read_text()
assert '{"abi-default",UINT64_C(1000000)}' in tables and '{95,2,0xd8,os_gpu_queue_irq}' in tables

# 2. Compile for both targets and compare the section bytes. The generated
# header must carry the prototypes: -Wmissing-prototypes refuses
# hello_compute_main without one.
warn = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-Wpadded', '-Wmissing-prototypes']
for target, compiler, flags in [('host', a.cc, []),
                                ('aarch64', a.clang, ['--target=aarch64-none-elf', '-ffreestanding', '-mgeneral-regs-only'])]:
    out = a.build / target
    out.mkdir()
    # The session header is for the OS, the loader and host tools; its
    # layout assertions must hold on both targets too.
    run(compiler, *warn, *flags, '-I', ROOT / 'include', '-fsyntax-only', '-x', 'c',
        '-include', 'sunstone_session.h', '/dev/null')
    for name, gen in generated.items():
        include = ['-I', ROOT / 'include', '-I', gen]
        packed = (gen / 'manifest.bin').read_bytes()
        described_one = json.loads((gen / 'manifest.json').read_text())[0]
        slots = tool.V1_REGIONS if described_one.get('abi') == 1 else len(described_one['regions'])
        assert len(packed) == tool.MANIFEST_HEAD_BYTES + 56 * slots
        obj = out / (name + '-manifest.o')
        run(compiler, *warn, *flags, *include, '-O2', '-c', gen / (name + '-manifest.c'), '-o', obj)
        section = out / (name + '-manifest.bin')
        run(a.objcopy, '-O', 'binary', '--only-section=sunstone_manifest', obj, section)
        assert section.read_bytes() == packed, '%s %s compiler layout differs from the tool' % (target, name)
        packed_large = (gen / 'large.bin').read_bytes()
        section_large = out / (name + '-large.bin')
        run(a.objcopy, '-O', 'binary', '--only-section=sunstone_large_regions', obj, section_large)
        assert section_large.read_bytes() == packed_large, '%s %s large section differs from the tool' % (target, name)
        decoded = json.loads(run(*TOOL, 'decode', gen / 'manifest.bin').stdout)
        described = json.loads((gen / 'manifest.json').read_text())
        for entry in described:
            entry.pop('large_regions')      # the manifest section does not carry them; decode-large does
            entry.pop('gpu')                # the gpu declaration goes to the image tables, not the packed manifest
            entry.pop('usb_input_events')   # the USB input depth goes to the image tables, not the packed manifest
            entry.pop('usb_devices')        # the USB controller count goes to the image tables
            entry.pop('i2c')                # the header I2C declarations go to the image tables
            entry.pop('rtc')                # the RTC declaration goes to the image tables
            entry.pop('serial')             # the serial declarations go to the image tables
            entry.pop('npu', None)          # the NPU declaration goes to the session record and the image tables
        assert decoded == described, name + ' decoder differs'
    include = ['-I', ROOT / 'include', '-I', generated['hello_compute']]
    main = out / 'main.o'
    run(compiler, *warn, *flags, *include, '-O2', '-c', ROOT / 'apps/hello-compute/main.c', '-o', main)
    if target == 'host':
        model = out / 'model'
        run(a.cc, *warn, *include, '-O2', ROOT / 'checks/sunstone-app-abi.c', main, out / 'hello_compute-manifest.o',
            '-o', model)
        linked = out / 'linked.bin'
        run(a.objcopy, '-O', 'binary', '--only-section=sunstone_manifest', model, linked)
        assert linked.read_bytes() == (generated['hello_compute'] / 'manifest.bin').read_bytes(), 'linked section differs'

# 2b. Version 1 stays readable. The record is the old fixed 552 bytes with version 1; the tool decodes it with
# its region count, and the OS size test (ss_manifest_size_valid, used by apps/os/session.c and gpu-share.c)
# accepts it and refuses a version 2 size under version 1, a ninth region and a nonzero padding entry.
v1_packed = (generated['abi_v1'] / 'manifest.bin').read_bytes()
assert len(v1_packed) == 552 and struct.unpack_from('<QII', v1_packed)[1:] == (1, 552)
v1_decoded = json.loads(run(*TOOL, 'decode', generated['abi_v1'] / 'manifest.bin').stdout)[0]
assert v1_decoded['abi'] == 1 and v1_decoded['regions'] == hello['regions'] and 'abi' not in hello
for bad, why in [(v1_packed[:8] + struct.pack('<II', 1, 104 + 56) + v1_packed[16:104 + 56], 'short version 1 record'),
                 (v1_packed[:86] + bytes([9]) + v1_packed[87:], 'nine regions'),
                 (v1_packed[:-1] + b'\x01', 'nonzero padding')]:
    try:
        tool.unpack(bad)
    except SystemExit:
        continue
    raise AssertionError('tool accepted a bad version 1 record: ' + why)
v1_test = a.build / 'v1-reader.c'
v1_test.write_text('''#include "abi_v1-app.h"
#include <string.h>
int main(void)
{
    struct ss_manifest copy;
    memcpy(&copy, &abi_v1_manifest, sizeof(copy));
    if (abi_v1_manifest.version != SS_MANIFEST_VERSION_1 || abi_v1_manifest.bytes != SS_MANIFEST_V1_BYTES ||
        !ss_manifest_size_valid(&abi_v1_manifest) || abi_v1_manifest.region_count != 1 ||
        abi_v1_manifest.regions[0].kind != SS_REGION_INPUT) return 1;
    copy.region_count = 9;
    if (ss_manifest_size_valid(&copy)) return 2;
    copy.region_count = 1; copy.version = SS_MANIFEST_VERSION;
    if (ss_manifest_size_valid(&copy)) return 3;
    copy.bytes = SS_MANIFEST_HEAD_BYTES + 56u;
    if (!ss_manifest_size_valid(&copy)) return 4;
    return 0;
}
''')
reader = a.build / 'v1-reader'
run(a.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'include', '-I', generated['abi_v1'],
    v1_test, a.build / 'host' / 'abi_v1-manifest.o', '-o', reader)
assert subprocess.run([str(reader)]).returncode == 0, 'OS size test refused the version 1 manifest'

# 3. Run hello-compute on inputs at block and region boundaries.
def stream(n):
    out, counter = bytearray(), 0
    while len(out) < n:
        out += hashlib.sha256(counter.to_bytes(8, 'little')).digest()
        counter += 1
    return bytes(out[:n])


limit = hello['regions'][0]['bytes']
cases = [b'', b'Wikipedia', stream(5552), stream(5553), stream(limit)]
for i, data in enumerate(cases):
    source, result = a.build / ('input-%d.bin' % i), a.build / ('result-%d.bin' % i)
    source.write_bytes(data)
    done = run(model, source, result)
    record = result.read_bytes()
    magic, version, size, epoch, generation, status, payload = struct.unpack_from('<7Q', record)
    assert (magic, version, size, status, payload) == (
        0x31544c5553455241, 1, 56 + hello['output_limit'], 1, 16) and len(record) == size
    adler, reserved, length = struct.unpack_from('<IIQ', record, 56)
    assert (adler, reserved, length) == (zlib.adler32(data), 0, len(data)), (i, hex(adler))
    reports = int(re.fullmatch(r'progress (\d+)\n', done.stderr).group(1))
    assert reports == -(-len(data) // (5552 * 12)), (i, reports)
assert zlib.adler32(b'Wikipedia') == 0x11e60398
source = a.build / 'input-oversize.bin'
source.write_bytes(stream(limit + 1))
assert subprocess.run([str(model), str(source), str(a.build / 'result-oversize.bin')]).returncode == 5

# 5. Refusals.
def refused(change, message):
    value = json.loads(HELLO.read_text())
    change(value)
    path = a.build / 'refused.json'
    path.write_text(json.dumps(value))
    r = subprocess.run(TOOL + ['emit', '--manifest', str(path), '--output', str(a.build / 'refused')],
                       capture_output=True, text=True)
    assert r.returncode and message in r.stderr, (message, r.stderr)


def large_refused(change, message):
    value = json.loads(RICH_PATH.read_text())
    change(value['large_regions'])
    path = a.build / 'large-refused.json'
    path.write_text(json.dumps(value))
    r = subprocess.run(TOOL + ['emit', '--manifest', str(path), '--output', str(a.build / 'large-refused')],
                       capture_output=True, text=True)
    assert r.returncode and message in r.stderr, (message, r.stderr)


large_refused(lambda v: v[0].update(bytes=(1 << 30) + 4096), 'multiple of 2 MiB')
large_refused(lambda v: v[0].update(source_bytes=(1 << 30) + 1), 'outside 1..')
large_refused(lambda v: v[0].update(sha256='A' * 64), 'sha256 is 64 lowercase hex digits')
large_refused(lambda v: v[0].update(file='relative/path.bin'), 'absolute path')
large_refused(lambda v: v[0].update(file='/' + 'a' * 255), 'at most 255 characters')
large_refused(lambda v: v[0].update(file='/bad name.bin'), 'absolute path')
large_refused(lambda v: v[0].update(first_sector=5), 'not both')
large_refused(lambda v: v[0].pop('file'), 'not both')
large_refused(lambda v: v[1].update(first_sector=0), 'first_sector')
large_refused(lambda v: v[1].update(access=['write']), 'access is [read]')
large_refused(lambda v: v[1].update(name='weights'), 'distinct name')
large_refused(lambda v: v.extend([dict(v[0], name='c%d' % i, bytes=4 << 30, source_bytes=1 << 20) for i in range(3)]), 'together exceed the 11 GiB')
large_refused(lambda v: v[0].update(unknown=1), 'unknown keys')
large_refused(lambda v: v[0].update(bytes=12 << 30), 'outside')

capture = {'rate_hz': 16000, 'channels': 1, 'bits': 16, 'min_frames': 16000, 'max_frames': 80000}
refused(lambda v: v['regions'][0].update(access=['read', 'write']), 'an input is read-only')
# Work memory and the heap are taken while the application runs (ss_memory_acquire, the C library's sbrk); the manifest sizes neither.
refused(lambda v: v['regions'].append({'name': 'work', 'kind': 'work', 'access': ['read', 'write'], 'bytes': 4096}),
        'a work region is memory the application takes with ss_memory_acquire')
refused(lambda v: v['cpu'].update(heap_bytes=1 << 20), 'cpu.heap_bytes is gone')
refused(lambda v: v['regions'].append({'name': 'scratch', 'kind': 'output', 'access': ['read', 'write'],
                                       'bytes': 4096, 'address': '0x44000000'}) or
        v['regions'][0].update(address='0x44000000'), 'overlaps region')
refused(lambda v: v['regions'][0].update(address='0x43000000'), 'outside the application window')
refused(lambda v: v.update(host_ops={'first': 4, 'count': 2}), 'overlap the OS reports 0x05..0x08')
refused(lambda v: v.update(host_ops={'first': 0x7f, 'count': 2}), 'reach the OS range')
refused(lambda v: v.update(devices={'required': ['audio-i2s'], 'optional': ['audio-headset']}, audio=capture),
        'a required capture device excludes the other')
refused(lambda v: v.update(devices={'required': ['audio-i2s']}), 'a capture device needs an audio format')
refused(lambda v: v.update(devices={'required': ['audio-i2s']}, audio=dict(capture, min_frames=90000)),
        'min_frames exceeds max_frames')
refused(lambda v: v.update(devices={'required': ['lidar']}), "unknown device 'lidar'")
# The radio station is a device (SS_DEVICE_RADIO, bit 8).
radio = json.loads(HELLO.read_text())
radio['devices'] = {'required': ['radio'], 'optional': []}
(a.build / 'radio.json').write_text(json.dumps(radio))
run(*TOOL, 'emit', '--manifest', a.build / 'radio.json', '--output', a.build / 'radio')
assert json.loads((a.build / 'radio' / 'manifest.json').read_text())[0]['devices_required'] == 1 << 8
refused(lambda v: v['cpu'].update(privilege='el1'), 'unknown cpu keys')
# An a55-any main task has no fixed core to start a worker order, an NPU queue or a GPU route from.
refused(lambda v: v['cpu'].update(cluster='a55-any', workers=1), 'an a55-any main task takes no workers')
refused(lambda v: v['cpu'].update(cluster='a55-any') or v.update(npu={'slots': 1, 'in_flight': 1, 'graphs': 1}),
        'an a55-any main task takes no workers')
refused(lambda v: v['cpu'].update(cluster='a55-any') or v.update(gpu={'job_us': 1000}), 'an a55-any main task takes no workers')
refused(lambda v: v.update(output_limit=tool.OUTPUT_LIMIT + 1), 'output_limit')
assert tool.OUTPUT_LIMIT + tool.RESULT_HEADER_BYTES == 0xf00000
# A supervised harness session ends within 60 s and the flag bounds the window there; without it
# the window is bounded only by the 64-bit service table field.
_long = json.loads(HELLO.read_text())
_long['deadlines']['progress_window_us'] = tool.SUPERVISED_SESSION_US + 1
(a.build / 'long-window.json').write_text(json.dumps(_long))
assert tool.load(a.build / 'long-window.json')['progress_window_us'] == tool.SUPERVISED_SESSION_US + 1
try:
    tool.load(a.build / 'long-window.json', supervised=True)
    raise AssertionError('a supervised window above 60 s was accepted')
except SystemExit:
    pass
refused(lambda v: v['regions'].append({'name': 'scratch', 'kind': 'output', 'access': ['read', 'write'], 'bytes': 100}),
        'capacity is a multiple of 4 KiB')
# GPU leases cover whole 2 MiB CPU blocks, including bytes beyond an input's
# exact content length. Pinned neighbours cannot occupy that rounded tail.
for access,kind,size in ((['read','gpu-read'],'input',17),
                         (['read','write','gpu-read'],'output',4096)):
    def gpu_tail(v,access=access,kind=kind,size=size):
        v['regions'][0].update(address='0x44000000',access=access,kind=kind,bytes=size)
        v['regions'].append({'name':'neighbour','kind':'output','access':['read','write'],
                             'bytes':4096,'address':'0x44001000'})
    refused(gpu_tail,'overlaps region')
refused(lambda v:v['regions'][0].update(address='0x44001000',access=['read','gpu-read']),
        'a pinned GPU address is 2 MiB aligned')
refused(lambda v:v['regions'][0].update(address='0x46e00000',bytes=0x200001,access=['read','gpu-read']),
        'outside the application window')


# Automatic GPU placement skips a CPU region inside its candidate's rounded
# tail; the exact boundary remains available to another pinned region.
placement_paths=[]
for name,gpu_address,neighbour_address,expected in (
        ('automatic-gpu',None,0x44001000,0x44200000),
        ('rounded-boundary',0x44000000,0x44200000,0x44000000)):
    value=json.loads(HELLO.read_text())
    value['regions'][0].update(bytes=17,access=['read','gpu-read'])
    if gpu_address is not None:value['regions'][0]['address']=gpu_address
    value['regions'].append({'name':'neighbour','kind':'output','access':['read','write'],
                             'bytes':4096,'address':neighbour_address})
    source=a.build/(name+'.json');source.write_text(json.dumps(value))
    manifest=tool.assign(tool.load(source))
    assert manifest['regions'][0]['address']==expected
    assert tool.span(manifest['regions'][0])==(expected,expected+tool.BLOCK)
    placement_paths.append(name)
# 6. With --reference, the generator of that revision and this one write the same files for every manifest.
reference_count = 0
if a.reference:
    old = a.build / 'reference'
    old.mkdir()
    archive = subprocess.run(['git', '-C', str(ROOT), 'archive', a.reference, 'tools', 'include', 'apps/os/os-services.h'],
                             check=True, capture_output=True).stdout
    subprocess.run(['tar', '-x', '-C', str(old)], input=archive, check=True)
    manifests = sorted(set(ROOT.glob('apps/**/*manifest*.json')) | set(ROOT.glob('checks/qemu-os/*.json')) | set(a.manifest))
    for i, path in enumerate(manifests):
        outputs = []
        for generator in (ROOT, old):
            out = a.build / ('compare-%d-%s' % (i, 'new' if generator == ROOT else 'old'))
            # A manifest that is a fragment of another build's input is refused by both generators alike.
            done = subprocess.run([sys.executable, '-I', str(generator / 'tools/sunstone-manifest.py'), 'emit', '--manifest',
                                   str(path), '--output', str(out)], capture_output=True, text=True)
            outputs.append({'exit': done.returncode, 'stderr': done.stderr.encode(),
                            **({f.name: f.read_bytes() for f in out.iterdir()} if out.exists() else {})})
        assert outputs[0] == outputs[1], '%s: the generated files differ from %s: %s' % (
            path, a.reference, sorted(k for k in outputs[0].keys() | outputs[1].keys() if outputs[0].get(k) != outputs[1].get(k)))
        reference_count += 1
result = {'passed': True, 'manifest_head_bytes': tool.MANIFEST_HEAD_BYTES,
          'hello_sha256': hashlib.sha256((generated['hello_compute'] / 'manifest.bin').read_bytes()).hexdigest(),
          'generic_sha256': hashlib.sha256((generated['abi_fixture'] / 'manifest.bin').read_bytes()).hexdigest()}
result['gpu_rounded_span_cases']={'refusals':6,'accepted':placement_paths}
result['default_sha256'] = hashlib.sha256((generated['abi_default'] / 'manifest.bin').read_bytes()).hexdigest()
result['reference_identical'] = reference_count
result['external_sha256'] = {name: hashlib.sha256((generated[name] / 'manifest.bin').read_bytes()).hexdigest()
                             for name, _ in applications[4:]}
print(json.dumps(result))
