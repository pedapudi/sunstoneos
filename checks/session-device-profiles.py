#!/usr/bin/env python3
"""Build a passive radio scan session from its reviewed producer and reject missing device facts.

The image's native EL3 admission checks the resulting session. The existing
radio-scan-profile check covers the profile producer against native layouts and
firmware initialization. This check covers builder selection, provenance and
upload binding; it performs no device access.
"""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys

import harness

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--radio-elf', '{elf:ret-radio-scan}', '--output', '{output}']]
CHECK_INPUTS = ['tools/session.py', 'tools/session-facts.json', 'tools/radio_scan_prepare.py',
                'docs/designs/radio-vendor-power-sequence.md', 'apps/os/session.c', 'apps/board/admission.c']


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--radio-elf', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    session = load('session_device_profiles', ROOT / 'tools/session.py')
    names = load('session_devices', ROOT / 'tools/sunstone_abi.py').DEVICES
    passed = []

    def refusal(label, function, *words):
        try:
            function()
        except session.SessionError as error:
            assert all(word in str(error) for word in words), str(error)
            passed.append(label)
            return
        raise AssertionError('accepted ' + label)

    out = args.output / 'radio'
    record = session.build(args.radio_elf, out, clock_grant=True, device_profile='radio-scan', devices=('radio',))
    raw = (out / 'template/session.bin').read_bytes()
    report = session.inspect(raw, args.radio_elf)
    assert not report['problems'] and report['devices'] == names['radio']
    assert report['prefix']['workload'] == 3 and record['device_profile'] == 'radio-scan'
    assert record['profile'] == 'control' and record['services'] == ['thermal', 'cpu_grant']
    assert 'RADIO' in record['quiesce_actors'] and 'HEADSET' not in record['quiesce_actors']
    verdict = session.admit(args.radio_elf, raw)
    assert verdict['admitted'], verdict
    passed.append('scan session accepted by image EL3 admission')

    scan = session.load('session_scan_producer', ROOT / 'tools/radio_scan_prepare.py')
    uploads = record['uploads']
    assert len(uploads) == 5
    for item in uploads:
        data = (out / item['file']).read_bytes()
        assert len(data) == item['bytes'] and hashlib.sha256(data).hexdigest() == item['sha256']
    profile = (out / uploads[0]['file']).read_bytes()
    assert uploads[0]['address'] == scan.PROFILE_ADDRESS
    assert struct.unpack_from('<QQ', raw, 352) == (uploads[0]['address'], len(profile))
    assert raw[368:400] == hashlib.sha256(profile).digest()
    assert profile[scan.STAGE_LIMIT_OFFSET] == profile[scan.ENTROPY_UNQUALIFIED_OFFSET] == 0
    for index, (_, size, digest) in enumerate(scan.FIRMWARE):
        item = uploads[index + 1]
        assert (item['bytes'], item['sha256']) == (size, digest)
        assert item['address'] == struct.unpack_from('<Q', profile, scan.PROFILE['firmware_address'] + 8 * index)[0]
        assert size == struct.unpack_from('<Q', profile, scan.PROFILE['firmware_bytes'] + 8 * index)[0]
    expected = bytearray(raw[:592])
    expected_profile, expected_uploads = scan.apply(expected, bytes.fromhex(record['device_profile_sources'][session.RADIO_SCAN_SOURCES[1]]), stage_limit=0)
    assert expected == raw[:592] and expected_profile == profile
    assert [(item['address'], (out / item['file']).read_bytes()) for item in uploads] == [(address, data) for address, _, data in expected_uploads]
    passed.append('profile and four firmware uploads match existing runner producer and session digest')

    refusal('a named radio has no implicit scan grant', lambda: session.describe(args.radio_elf, devices=('radio',)), 'radio')

    # The radio owner for the Bluetooth controller alone: the same profile and producer, and no radio device (the OS keeps
    # the station off then, apps/os/radio.c).
    out = args.output / 'bluetooth'
    record = session.build(args.radio_elf, out, clock_grant=True, device_profile='radio-scan', devices=('bluetooth',))
    raw = (out / 'template/session.bin').read_bytes()
    report = session.inspect(raw, args.radio_elf)
    assert not report['problems'] and report['devices'] == names['bluetooth'], report
    assert report['prefix']['workload'] == 3 and 'RADIO' in record['quiesce_actors']
    profile = (out / record['uploads'][0]['file']).read_bytes()
    assert profile == (args.output / 'radio' / uploads[0]['file']).read_bytes()
    verdict = session.admit(args.radio_elf, raw)
    assert verdict['admitted'], verdict
    passed.append('Bluetooth-only session: radio owner with the station off, accepted by image EL3 admission')
    refusal('bluetooth needs the radio owner\'s profile', lambda: session.describe(args.radio_elf, devices=('bluetooth',)),
            'radio-scan')
    data = session.facts()
    mutations = [('missing profile facts', lambda d: d['device_profiles'].pop('radio-scan'), 'no reviewed facts'),
                 ('wrong board profile', lambda d: d['device_profiles']['radio-scan'].update(board_profile='npu'), 'board profile control'),
                 ('missing source hash', lambda d: d['device_profiles']['radio-scan']['sources'].pop(session.RADIO_SCAN_SOURCES[0]), 'source hashes'),
                 ('changed producer', lambda d: d['device_profiles']['radio-scan']['sources'].update({session.RADIO_SCAN_SOURCES[0]: '00' * 32}), 'source hash differs'),
                 ('changed reference', lambda d: d['device_profiles']['radio-scan']['sources'].update({session.RADIO_SCAN_SOURCES[1]: '00' * 32}), 'source hash differs'),
                 ('missing thermal fact', lambda d: d['profiles']['control']['thermal'].pop('apb1'), 'apb1')]
    for number, (label, mutate, word) in enumerate(mutations):
        variant = copy.deepcopy(data)
        mutate(variant)
        path = args.output / ('facts-%d.json' % number)
        path.write_text(json.dumps(variant))
        refusal(label, lambda path=path: session.build(args.radio_elf, args.output / 'refused', fact_file=path,
                                                      clock_grant=True, device_profile='radio-scan', devices=('radio',)), word)

    for profile_name, (device, symbols) in session.DEVICE_PROFILES.items():
        linked = dict.fromkeys(symbols, (0, 0))
        bit = names[device]
        assert session.devices_for((device,), linked, names, profile_name) == bit
        if device not in session.USB_HOST_CLASSES:   # a USB host class needs no profile (below)
            refusal(profile_name + ' device without its profile', lambda: session.devices_for((device,), linked, names), 'devices', device)
        for symbol in symbols:
            absent = {key: value for key, value in linked.items() if key != symbol}
            refusal(profile_name + ' missing ' + symbol,
                    lambda absent=absent: session.devices_for((device,), absent, names, profile_name), 'service', symbol)
        refusal(profile_name + ' without its device', lambda: session.devices_for((), linked, names, profile_name), '--device', device)
        refusal(profile_name + ' with a class the image does not link',
                lambda: session.devices_for((device, 'usb-storage'), linked, names, profile_name), 'usb-storage', 'ss_storage_read')
        passed.append(profile_name + ' service selection')
    # Every USB host class is granted without a profile when the image links the host service and the class's entry point,
    # beside the radio owner's profile too, and puts the usb-host prefix facts over the control or NPU records.
    hosts = dict.fromkeys((*session.USB_HOST_SERVICE, *(s for e in session.USB_HOST_CLASSES.values() for s in e),
                           *session.DEVICE_PROFILES['radio-scan'][1]), (0, 0))
    every = sum(names[c] for c in session.USB_HOST_CLASSES)
    assert session.devices_for(tuple(session.USB_HOST_CLASSES), hosts, names) == every
    assert session.devices_for((*session.USB_HOST_CLASSES, 'radio'), hosts, names, 'radio-scan') == every | names['radio']
    for symbol in hosts:
        if symbol in session.DEVICE_PROFILES['radio-scan'][1]:
            continue
        absent = {k: v for k, v in hosts.items() if k != symbol}
        refusal('host classes missing ' + symbol,
                lambda absent=absent: session.devices_for(tuple(session.USB_HOST_CLASSES), absent, names), 'service', symbol)
    for services, expected in (((), 'usb-host'), (('npu',), 'npu+usb-host')):
        plan = {'usb_host': True, 'services': list(services), 'device_profile': 'radio-scan'}
        session.device_profile_facts(plan, data)
        assert plan['profile'] == expected, plan
    layered, npu = session.layered_profile(data, 'npu+usb-host'), data['profiles']['npu']
    assert all(layered[kind] == {**npu[kind], **data['profiles']['usb-host'].get(kind, {})} for kind in npu)
    assert layered['prefix']['workload'] == 0
    passed.append('USB host classes without a profile, beside radio-scan, and the usb-host prefix over the NPU records')
    # The USB host profiles select the usb-host board profile, the control profile plus the host facts that
    # tools/session-facts.json cites; a profile whose base is missing or itself has a base is refused.
    for profile_name in ('usb-host', 'usb-camera'):
        plan = {'device_profile': profile_name}
        assert session.device_profile_facts(plan, data)['board_profile'] == 'usb-host' and plan['profile'] == 'usb-host'
    resolved, control = session.resolved_profile(data, 'usb-host'), data['profiles']['control']
    assert resolved['prefix']['workload'] == 0 and set(control['prefix']) <= set(resolved['prefix'])
    assert all(resolved[kind] == {**control[kind], **data['profiles']['usb-host'].get(kind, {})} for kind in control)
    passed.append('usb-host and usb-camera select the usb-host board profile over control')
    for label, base in (('missing base', 'absent'), ('chained base', 'usb-host')):
        variant = copy.deepcopy(data)
        variant['profiles']['chained'] = {'base': base, 'prefix': {}}
        refusal('profile with a ' + label, lambda variant=variant: session.resolved_profile(variant, 'chained'),
                'not a profile without a base')
    del data['device_profiles']['usb-host']
    refusal('USB profile without reviewed facts',
            lambda: session.device_profile_facts({'device_profile': 'usb-host'}, data), 'no reviewed facts', 'usb-host')
    refusal('unsupported device profile', lambda: session.devices_for((), {}, names, 'association'), 'unsupported')
    (args.output / 'result.json').write_text(json.dumps({'passed': True, 'physical_access': False, 'cases': passed,
                                                       'image_sha256': record['image_sha256']}, indent=2) + '\n')
    print('PASS %d session device-profile cases; native EL3 admission accepted' % len(passed))


if __name__ == '__main__':
    main()
