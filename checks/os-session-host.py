#!/usr/bin/env python3
"""Check generic host records against a compiled application and C result producer."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
from harness import CLANG, LLD, environment, refused

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('session_host', ROOT / 'apps/os/host.py')
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)
spec = importlib.util.spec_from_file_location('session_prepare', ROOT / 'apps/os/prepare.py')
prepare = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare)
spec = importlib.util.spec_from_file_location('session_card', ROOT / 'apps/os/card.py')
card = importlib.util.module_from_spec(spec)
spec.loader.exec_module(card)
spec = importlib.util.spec_from_file_location('session_slots', ROOT / 'tools/boot-slots.py')
slots = importlib.util.module_from_spec(spec)
spec.loader.exec_module(slots)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--image', type=Path, help='Also check a native ELF with monitor and session reservations.')
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    def run(*argv):
        done = subprocess.run(list(map(str, argv)), capture_output=True, text=True, env=environment())
        with (out / 'commands.log').open('a') as log:
            log.write(repr(list(map(str, argv))) + '\n' + done.stdout + done.stderr)
        assert done.returncode == 0, done.stderr
    # This existing C call model uses the public header to produce the result.
    image = out / 'hello-compute'
    layout = out / 'result-layout.c'
    layout.write_text('#include "sunstone_session.h"\n'
                      'unsigned char ss_result_record[sizeof(struct ss_result) + sizeof(struct ss_failure)];\n')
    run(CLANG, '-std=c11', '-O2', '-no-pie', '-Wl,-Ttext-segment=0x41000000', '-I', ROOT / 'include',
        ROOT / 'checks/sunstone-app-abi.c', ROOT / 'apps/hello-compute/main.c', layout, '-o', image)
    info = host.image_info(image)
    assert 'ss_result_record' in info['symbols'] and not info['npu']
    data = b'Wikipedia'
    source = out / 'input.bin'
    source.write_bytes(data)
    result = out / 'result.bin'
    run(image, source, result)
    # The model writes the published record, as ss_finish fills it (apps/os/application.c).
    payload = host.decode_result(result.read_bytes(), 0, 0)
    assert struct.unpack('<IIQ', payload) == (0x11e60398, 0, len(data))
    assert host.result_geometry(image)['bytes'] == host.RESULT_FIXED_BYTES
    def exchange(request, state=1):
        op, flags, count, offset, argument = struct.unpack('<BBHIQ', request)
        assert (op, flags, argument) == (0x80, 0, 0)
        part = result.read_bytes()[offset:offset + count] if state else b''
        return struct.pack('<8I2Q16s', 0x424d494d, 1, state, len(part), len(result.read_bytes()),
                           offset, 0, op, 0, 0, bytes(16)) + part
    assert host.read_result(exchange, image, 0, 0) == payload
    assert host.read_result(lambda request: exchange(request, 0), image, 0, 0) is None
    refused(lambda: host.read_result(lambda request: exchange(request)[:-1], image, 0, 0), 'frame state or size')
    prefix = bytearray(host.PREFIX_BYTES)
    struct.pack_into('<3Q', prefix, 0, 0x4153373342535332, 2, host.PREFIX_BYTES)
    struct.pack_into('<I', prefix, 400, 2)
    # Board/service validation is outside this framing model. The extent bytes
    # are opaque and retain their native record lengths.
    thermal = bytearray(host.SERVICE_BYTES[host.THERMAL])
    struct.pack_into('<3Q', thermal, 0, host.SERVICE_MAGIC[host.THERMAL], 1,
                     host.PREFIX_BYTES + len(thermal))
    services = {host.THERMAL: bytes(thermal)}
    identity = bytes(prefix[48:80]).hex()
    run_desc = host.run_description([data], run_us=2000000, result_bytes=64)
    wire = host.session_bytes(prefix, services, run_desc, 0, host.BIND_SID)
    bound = slots.os_session_generation(wire, 37)
    assert struct.unpack_from('<2Q', bound, 24) == (0, 37)
    assert bound[host.PREFIX_BYTES:] == wire[host.PREFIX_BYTES:]
    assert host.session_decode(bound, identity)['identity'] == identity
    refused(lambda: slots.os_session_generation(bound, 38), 'unassigned zero-epoch')
    cpu_thermal = bytearray(services[host.THERMAL])
    struct.pack_into('<Q', cpu_thermal, 16, host.PREFIX_BYTES + len(cpu_thermal) + host.SERVICE_BYTES[host.CPU_GRANT])
    cpu_grant = struct.pack('<6Q4I32s', host.SERVICE_MAGIC[host.CPU_GRANT], 1, 96, 0x99, 0, 0,
                            3, 2016, 2002, 32, bytes([1]) * 32)
    cpu_wire = host.session_bytes(prefix, {host.THERMAL: cpu_thermal, host.CPU_GRANT: cpu_grant},
                                  run_desc, 0, host.BIND_SID)
    cpu_bound = slots.os_session_generation(cpu_wire, 38)
    expected_grant = bytearray(cpu_grant)
    struct.pack_into('<Q', expected_grant, 40, 38)
    assert host.session_decode(cpu_bound)['extents'][host.CPU_GRANT] == expected_grant
    no_cluster = struct.pack('<6Q4I32s', host.SERVICE_MAGIC[host.CPU_GRANT], 1, 96, 0x99, 0, 0,
                             0, 0, 0, 0, bytes(32))
    no_cluster_wire = host.session_bytes(prefix, {host.THERMAL: cpu_thermal, host.CPU_GRANT: no_cluster},
                                         run_desc, 0, host.BIND_SID)
    assert host.session_decode(slots.os_session_generation(no_cluster_wire, 39))['extents'][host.CPU_GRANT] == no_cluster
    decoded = host.session_decode(wire, identity)
    assert decoded['extents'][host.THERMAL] == services[host.THERMAL]
    facts, uploads = host.input_facts(run_desc)
    assert decoded['extents'][host.INPUTS] == facts
    assert uploads == [{'index': 0, 'address': 0x44000000, 'bytes': len(data),
                        'sha256': hashlib.sha256(data).hexdigest()}]
    # The run fact carries the run description's run time, return reserve and result size.
    assert (decoded['run']['run_us'], decoded['run']['return_reserve_us'], decoded['run']['result_bytes']) == (2000000, 5000000, 64)
    # The host places the inputs and outputs from the window's start, each on a 2 MiB boundary, and a description without
    # options carries the defaults.
    placed = host.run_description([data, bytes(3 << 20)], [4096])
    assert [a for a, _ in placed['inputs']] == [0x44000000, 0x44200000] and placed['outputs'] == [(0x44600000, 4096)]
    assert (placed['run_us'], placed['return_reserve_us'], placed['result_bytes']) == (0, 5000000, 48)
    placed_wire = host.session_bytes(prefix, services, placed, 0, host.BIND_SID)
    assert host.session_decode(placed_wire, identity)['run']['outputs'] == [(0x44600000, 4096)]
    many = host.run_description(outputs=[1] * 224)
    large_wire = host.session_bytes(prefix, services, many, 0, host.BIND_SID)
    assert len(large_wire) > 4096
    assert host.session_decode(large_wire, identity)['run']['outputs'] == many['outputs']
    refused(lambda: host.session_decode(large_wire, identity, capacity=len(large_wire) - 1), 'staging or sealed extent')
    # The headset device (bit 3) is retired: a session that names it is refused.
    storage_prefix = bytearray(prefix)
    struct.pack_into('<I', storage_prefix, 400, 0)
    refused(lambda: host.session_decode(host.session_bytes(storage_prefix, services, run_desc, 1 | 8), identity),
            'headset device is retired')
    # An I2S session's capture length must name some frames; ss_capture_open checks it against the format's bounds.
    i2s_thermal = bytearray(services[host.THERMAL])
    struct.pack_into('<Q', i2s_thermal, 16, host.PREFIX_BYTES + len(i2s_thermal) + host.SERVICE_BYTES[host.AUDIO])

    def i2s_session(samples):
        audio = bytearray(host.SERVICE_BYTES[host.AUDIO])
        struct.pack_into('<3Q', audio, 0, host.SERVICE_MAGIC[host.AUDIO], host.SERVICE_VERSION[host.AUDIO], len(audio))
        struct.pack_into('<I', audio, 164, samples)
        return host.session_bytes(storage_prefix, {host.THERMAL: bytes(i2s_thermal), host.AUDIO: bytes(audio)}, run_desc,
                                  1 | 4)
    for samples in (1, 16000, 1 << 24):
        assert struct.unpack_from('<I', host.session_decode(i2s_session(samples), identity)['extents'][host.AUDIO],
                                  164)[0] == samples
    refused(lambda: i2s_session(0), 'Capture length is zero')
    bundle = out / 'bundle'
    frozen = prepare.prepare(image, prefix, services, [data], bundle, devices=0, flags=host.BIND_SID, run=run_desc)
    assert frozen['uploads'][0]['address'] == 0x44000000
    assert (bundle / 'session.bin').read_bytes() == wire
    empty_bundle = out / 'empty-bundle'
    prepare.prepare(image, prefix, services, [b''], empty_bundle, devices=0, flags=host.BIND_SID)
    assert (empty_bundle / 'input-0.bin').read_bytes() == b''
    source.write_bytes(b'')
    run(image, source, result)
    assert struct.unpack('<IIQ', host.decode_result(result.read_bytes(), 0, 0)) == (1, 0, 0)
    source.write_bytes(data)
    run(image, source, result)
    (bundle / 'input-0.bin').write_bytes(b'changed')
    refused(lambda: prepare.validate_bundle(bundle), 'input changed')
    (bundle / 'input-0.bin').write_bytes(data)
    prepare.validate_bundle(bundle)
    cases = ['compiled-application', 'C-result-producer', 'result-symbol-fixed-record', 'run-fact-from-description',
             'host-placed-inputs-and-outputs', 'typed-session-with-224-outputs',
             'framed-result', 'framed-result-not-ready', 'truncated-result-frame', 'typed-session-producer',
             'input-upload', 'retired-headset-device-refused', 'I2S-capture-length-nonzero', 'actual-bundle-producer',
             'actual-empty-input-bundle-and-result', 'changed-frozen-input',
             'actual-slot-generation-binder', 'assigned-slot-refused',
             'slot-binder-CPU-generation', 'slot-binder-no-cluster-preserved']
    # The staging decoder accepts the larger framing and still enforces an
    # individual image's sealed capacity when the producer supplies it.
    old_capacity = 4096
    large_records = b''.join(host.abi.LARGE.pack(index, 0, 0, 0, 0, b'', b'') for index in range(16))
    large_wire = bytearray(wire + host.EXTENT.pack(host.LARGE, len(large_records)) + large_records)
    count, = struct.unpack_from('<I', large_wire, host.PREFIX_BYTES + 20)
    struct.pack_into('<II', large_wire, host.PREFIX_BYTES + 16, len(large_wire), count + 1)
    assert len(large_wire) > old_capacity
    assert host.session_decode(large_wire, identity)['extents'][host.LARGE] == large_records
    refused(lambda: host.session_decode(large_wire + bytes(host.STAGING_BYTES + 1 - len(large_wire))),
            'outside the staging or sealed extent')
    large_wire[-host.abi.LARGE.size] = 0
    refused(lambda: host.session_decode(large_wire, identity), 'Malformed large-region records.')
    large_services = {**services, host.LARGE: large_records}
    rebuilt = host.session_bytes(prefix, large_services, run_desc, 0, host.BIND_SID)
    assert host.session_decode(rebuilt, identity)['extents'][host.LARGE] == large_records
    refused(lambda: host.session_bytes(prefix, large_services, run_desc, 0, host.BIND_SID, capacity=old_capacity),
            'outside the staging or sealed extent')
    cases += ['policy-session-above-4KiB', 'policy-staging-overflow-refused',
              'policy-large-record-index-checked', 'linked-session-producer-bound']
    image_raw = image.read_bytes()
    elf = host.image_info(image)['elf']
    table = elf.get_section_by_name('.symtab')
    result_index = next(index for index, symbol in enumerate(table.iter_symbols()) if symbol.name == 'ss_result_record')
    result_offset = table['sh_offset'] + result_index * table['sh_entsize']
    for name, offset, form, value, reason in [
            ('absolute-result-symbol', 6, '<H', 0xfff1, 'data object'),
            ('function-result-symbol', 4, '<B', 0x12, 'data object'),
            ('result-outside-section', 8, '<Q', 0x03006000, 'allocated writable data')]:
        altered = bytearray(image_raw)
        struct.pack_into(form, altered, result_offset + offset, value)
        refused(lambda: host.result_geometry(altered), reason)
        cases.append(name)
    refused(lambda: card.flat_runtime(image_raw), 'AArch64 executable at the slot entry')
    cases.append('host-executable-is-not-a-card-runtime')
    # A real AArch64 executable supplies the runtime geometry fixture; the
    # host executable above exists only to run the application's C producer.
    runtime_source = out / 'runtime.S'
    runtime_source.write_text('.global _start\n.text\n_start: b .\n.bss\n.space 64\n')
    runtime_object, runtime_image = out / 'runtime.o', out / 'runtime.elf'
    runtime_link = out / 'runtime.ld'
    runtime_link.write_text('ENTRY(_start)\nPHDRS {code PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6);}\n'
                            'SECTIONS {. = 0x41000000; .text : {*(.text*)} :code '
                            '. = 0x41001000; .bss (NOLOAD) : {*(.bss*)} :data}\n')
    run(CLANG, '--target=aarch64-none-elf', '-c', runtime_source, '-o', runtime_object)
    run(LLD, '-T', runtime_link, runtime_object, '-o', runtime_image)
    runtime_raw = runtime_image.read_bytes()
    runtime_elf = host.image_info(runtime_raw)['elf']
    card.flat_runtime(runtime_raw)
    assert card.flat_area(runtime_raw) is None
    # An application image area: text at its base and data two blocks up with bss after it. The runtime keeps only
    # the core's bytes; the area extent holds the text, a zero gap and the data's file bytes, not its bss.
    area_source = out / 'area.S'
    area_source.write_text('.global _start\n.text\n_start: b .\n.section .app_text,"ax"\nb .\n'
                           '.section .app_data,"aw"\n.quad 0x1122334455667788\n.section .app_bss,"aw",@nobits\n.space 4096\n')
    area_link = out / 'area.ld'
    area_link.write_text('ENTRY(_start)\nPHDRS {code PT_LOAD FLAGS(5); app PT_LOAD FLAGS(5); appdata PT_LOAD FLAGS(6);}\n'
                         'SECTIONS {. = 0x41000000; .text : {*(.text*)} :code '
                         '. = 0x80000000; .app_text : {*(.app_text)} :app '
                         '. = 0x80400000; .app_data : {*(.app_data)} :appdata .app_bss (NOLOAD) : {*(.app_bss)} :appdata}\n')
    area_object, area_image = out / 'area.o', out / 'area.elf'
    run(CLANG, '--target=aarch64-none-elf', '-c', area_source, '-o', area_object)
    run(LLD, '-T', area_link, area_object, '-o', area_image)
    area_raw = area_image.read_bytes()
    assert card.flat_runtime(area_raw) == card.flat_runtime(runtime_raw)
    load, area_bytes = card.flat_area(area_raw)
    assert load == 0x80000000 and len(area_bytes) == (4 << 20) + 8, (hex(load), len(area_bytes))
    assert area_bytes[:4] == struct.pack('<I', 0x14000000) and not any(area_bytes[4:4 << 20])
    assert area_bytes[4 << 20:] == struct.pack('<Q', 0x1122334455667788)
    # A data part that does not start on a 2 MiB block is refused, as tools/memory_layout.py app_extents refuses it.
    area_link.write_text(area_link.read_text().replace('0x80400000', '0x80401000'))
    run(LLD, '-T', area_link, area_object, '-o', area_image)
    refused(lambda: card.flat_area(area_image.read_bytes()), '2 MiB blocks')
    cases.append('application-area-is-its-own-extent')
    # Mutate an actual load segment into a BSS-only reserved-memory collision.
    load_index = next(index for index, segment in enumerate(runtime_elf.iter_segments())
                      if segment['p_type'] == 'PT_LOAD' and not segment['p_filesz'])
    altered = bytearray(runtime_raw)
    offset = runtime_elf['e_phoff'] + load_index * runtime_elf['e_phentsize']
    struct.pack_into('<Q', altered, offset + 16, 0x41eff000)
    struct.pack_into('<2Q', altered, offset + 32, 0, 0x2000)
    refused(lambda: card.flat_runtime(altered), 'no load segment')
    cases.append('BSS-only-reserved-memory-collision')
    native_identity = None
    if args.image:
        native = args.image.read_bytes()
        native_elf = host.image_info(native)['elf']
        flat = card.flat_runtime(native)
        # The application image area's segments are the slot's area extent (card.flat_area), not part of the runtime.
        initialized = [p for p in native_elf.iter_segments() if p['p_type'] == 'PT_LOAD' and p['p_filesz']
                       and p['p_paddr'] < host.memory_layout.record()['app_area'][0]]
        assert len(flat) == max(p['p_vaddr'] + p['p_filesz'] for p in initialized) - 0x41000000
        for segment in initialized:
            start = segment['p_vaddr'] - 0x41000000
            assert flat[start:start + segment['p_filesz']] == segment.data()
        cases.append('actual-native-reservations-and-initialized-payload')
        sections = {s.name: (index, s) for index, s in enumerate(native_elf.iter_sections())}
        assert '.storage_session' in sections and '.monitor_bss' in sections
        for name, section_name, member, fmt, value, reason in [
                ('arbitrary-BSS-at-session', '.storage_session', 0, '<I', sections['.bss'][1]['sh_name'], 'Allocated section'),
                ('initialized-session-section', '.storage_session', 4, '<I', 1, 'fixed runtime reservation'),
                ('misplaced-session-reservation', '.storage_session', 16, '<Q', 0x41eff000, 'fixed runtime reservation'),
                ('arbitrary-monitor-section', '.monitor_bss', 0, '<I', sections['.bss'][1]['sh_name'], 'Allocated section'),
                ('initialized-monitor-section', '.result', 4, '<I', 1, 'fixed runtime reservation')]:
            changed = bytearray(native)
            offset = native_elf['e_shoff'] + sections[section_name][0] * native_elf['e_shentsize'] + member
            struct.pack_into(fmt, changed, offset, value)
            refused(lambda: card.flat_runtime(changed), reason)
            cases.append(name)
        session_base = sections['.storage_session'][1]['sh_addr']
        session_load = next(p['p_vaddr'] for p in native_elf.iter_segments()
                            if p['p_type'] == 'PT_LOAD' and p['p_vaddr'] <= session_base < p['p_vaddr'] + p['p_memsz'])
        for name, base, reason in [('initialized-monitor-load', 0x42000000, 'Runtime load overlaps reserved memory'),
                                   ('initialized-staging-load', session_load, 'Initialized runtime bytes')]:
            changed = bytearray(native)
            index, segment = next((i, p) for i, p in enumerate(native_elf.iter_segments())
                                  if p['p_type'] == 'PT_LOAD' and p['p_vaddr'] == base)
            offset = native_elf['e_phoff'] + index * native_elf['e_phentsize']
            struct.pack_into('<Q', changed, offset + 32, segment['p_memsz'])
            refused(lambda: card.flat_runtime(changed), reason)
            cases.append(name)
        native_identity = {'path': str(args.image.resolve()), 'sha256': hashlib.sha256(native).hexdigest(),
                           'runtime_bytes': len(flat)}
    def bad(name, raw, reason):
        refused(lambda: host.session_decode(raw, identity), reason)
        cases.append(name)
    bad('truncated-header', wire[:655], 'session size')
    altered = bytearray(wire)
    altered[624] ^= 1
    bad('image-identity', altered, 'image identity')
    # The image routes every linked service's interrupt, so a session may grant USB storage with its workload.
    altered = bytearray(wire)
    struct.pack_into('<I', altered, 616, 1)
    struct.pack_into('<I', altered, 400, 0)
    assert host.session_decode(bytes(altered), identity)['devices'] == 1
    cases.append('storage-grant-accepted')
    altered = bytearray(wire)
    struct.pack_into('<I', altered, 620, 0)
    bad('unbound-storage-free', altered, 'SID binding')
    altered = bytearray(wire)
    struct.pack_into('<I', altered, 656 + 8 + 216, host.THERMAL)
    bad('duplicate-extent', altered, 'Duplicate')
    altered = bytearray(wire)
    struct.pack_into('<Q', altered, decoded['offsets'][host.THERMAL] + 16, 999)
    bad('service-record-size', altered, 'service record header')
    altered = bytearray(wire)
    struct.pack_into('<Q', altered, decoded['offsets'][host.INPUTS], 0x41000000)
    bad('input-outside-areas', altered, 'outside the window')
    refused(lambda: host.session_bytes(prefix, services, dict(run_desc, inputs=run_desc['inputs'] * 2), 0, host.BIND_SID),
            'overlap')
    cases.append('overlapping-inputs')
    upper = dict(run_desc, inputs=[(0x48001000, data)])
    refused(lambda: host.session_bytes(prefix, services, upper, 0, host.BIND_SID), 'outside the window')
    cases.append('upper-input-off-block')
    altered = bytearray(wire)
    struct.pack_into('<I', altered, decoded['offsets'][host.RUN_FACT] - 8, 29)  # a kind no extent uses
    refused(lambda: host.session_decode(bytes(altered), identity), 'run description')
    cases.append('missing-run-fact')
    # An unknown extension is allowed, but its alignment and uniqueness still apply.
    extended = host.session_bytes(prefix, {**services, 29: b'x'}, run_desc, 0, host.BIND_SID)
    altered = bytearray(extended)
    altered[host.session_decode(extended)['offsets'][29] + 1] = 1
    bad('nonzero-padding', altered, 'padding')
    for name, offset, value, reason in [('result-status', 40, 0, 'incomplete'),
                                         ('result-overflow', 48, 49, 'capacity'),
                                         ('result-session', 24, 99, 'another session')]:
        altered = bytearray(result.read_bytes())
        struct.pack_into('<Q', altered, offset, value)
        refused(lambda: host.decode_result(altered, 0, 0), reason)
        cases.append(name)
    # The fixed record names the published one (apps/os/application.c os_result_memory) or holds a failure.
    fixed = host.RESULT.pack(host.RESULT_MAGIC, 1, host.RESULT_FIXED_BYTES, 5, 6, host.RESULT_PUBLISHED, 16)
    assert host.published_location(fixed + struct.pack('<2Q', 0x50000000, 120) + bytes(32), 5, 6, 64) == (0x50000000, 120)
    refused(lambda: host.published_location(fixed + struct.pack('<2Q', 0xffffff80, 0x100) + bytes(32), 5, 6), 'below 4 GiB')
    refused(lambda: host.published_location(fixed + struct.pack('<2Q', 0x50000000, 120) + bytes(32), 5, 7), 'publishes no record')
    failure = host.RESULT.pack(host.RESULT_MAGIC, 1, host.RESULT_FIXED_BYTES, 5, 6, host.RESULT_FAILED, 48) + bytes(48)
    assert host.published_location(failure, 5, 6) is None
    cases += ['published-location', 'published-above-4GiB', 'published-other-session', 'fixed-record-failure']
    # The linked image supplies backup regions; the input-only image
    # contributes no private spans, and uploaded adjacent ranges are merged.
    assert host.backup_regions(image, [{'address': 0x41000000, 'bytes': 0x1000},
                                       {'address': 0x41001000, 'bytes': 0x1000}]) == [
                                           {'address': 0x41000000, 'bytes': 0x2000}]
    (out / 'session.bin').write_bytes(wire)
    summary = {'passed': True, 'physical_access': False, 'cases': cases,
               'image_sha256': hashlib.sha256(image.read_bytes()).hexdigest(),
               'native_image': native_identity,
               'scope': 'Real compiled application and C result producer; board and services are modeled opaque records.'}
    (out / 'result.json').write_text(json.dumps(summary, indent=2) + '\n')
    print('PASS', len(cases), 'generic host record cases')


if __name__ == '__main__':
    main()
