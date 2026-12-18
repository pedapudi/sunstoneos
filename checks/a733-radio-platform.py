#!/usr/bin/env python3
"""Run the new radio resource composition once and preserve exact inputs."""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess
GATE_RUNS = [['--evidence', '{output}']]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--sources', type=pathlib.Path, default=pathlib.Path.home()/'.cache/sunstoneos/sources')
parser.add_argument('--evidence', type=pathlib.Path, required=True)
args = parser.parse_args()
root = pathlib.Path(__file__).resolve().parents[1]
args.evidence.mkdir(parents=True, exist_ok=False)
references = {
    'board-kernel/sun60i-a733-orangepi-zero3w.dts': '31145367f604fd756f2c6a67447e5134e4be0ad5fae87672cfaa9b7c6d055a39',
    'board-kernel/sun60iw2p1.dtsi': '1c7313f655bdc4d018201664adcb1fa1d100280388b8975e193ebbfc6ad4ddfa',
    'board-kernel/pinctrl-sun60iw2.c': 'ab05ddccecd152edf3fafd238ade22299aebe3448646f02f0551edef0c6e1ec7',
    'board-kernel/pinctrl-sun60iw2-r.c': '431fac7b767f5be39015cdf67fdd3dec230cbc1ebeb2fa0c0de08ca0f6e223a1',
    'dma-platform/ccu-sun60iw2.c': '1d32bb8555f8ff205d35210f638f9d42cc28aa9295c46963aa1c810d47b06d77',
    'board-kernel/ccu-sun60iw2-r.c': '9285e1b35bfae975e2c1257d477d843ad277916b9c555c12c5f88e1c7ea02554',
    'camera-research/A733_User_Manual_V1.00.pdf': 'cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d',
    'board-documents/schematic-v1.2.pdf': '4e0e92afbb1cca97a9c8593b8f2679178d9738f242ea431ed3650e893fe28ed0',
    'radio-platform/sunxi-wlan.c': 'b167e148db2e9e55d9eb782c569c0eed8fe3604b4d8a3d7ec9a25e1617156110',
    'u-boot-orangepi-b791be842935b27268ae3d00e943a9075495f30a/include/sunxi_power/pmu_axp8191.h': '7f8e6b5742b2906da8f448caedbd0de99f0300fa22814515cfed09612f19738f',
    'u-boot-orangepi-b791be842935b27268ae3d00e943a9075495f30a/drivers/sunxi_power/pmu_axp8191.c': 'e6faa518a123c374b8f9148327f5e4aeeb2d89eb2bc3e91dae9a35e06d964c59',
    'radio/kernel/drivers/net/wireless/aic8800/aic8800_bsp/aicsdio.c': 'f08bcfa63f9b7226f4b26832ee9b6088c057fd5ee06389f3ad872f13f9246f0c',
    'u-boot-orangepi-b791be842935b27268ae3d00e943a9075495f30a/include/mmc.h': 'dc0ce3a0e3054e9077aecdd52ec0c961a4dc81bc5232a2262eb0bad2427b89b9',
}
for name, digest in references.items():
    assert hashlib.sha256((args.sources/name).read_bytes()).hexdigest() == digest, name
commands = []
outputs = []
compiler = shutil.which('clang-21') or shutil.which('clang')
assert compiler

def run(command):
    command = [str(v) for v in command]
    commands.append(command)
    result = subprocess.run(command, cwd=root, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    with (args.evidence/'run.log').open('a') as f:
        f.write(result.stdout)
    (args.evidence/'commands.json').write_text(json.dumps(commands, indent=2)+'\n')
    print(result.stdout, end='')
    outputs.append(result.stdout)
    if result.returncode:
        raise SystemExit(result.returncode)

host_sources = ['drivers/net/a733_radio_platform.c', 'drivers/net/a733_radio_result.c', 'drivers/storage/sunxi_sdio.c',
                'drivers/storage/sdio_card.c', 'drivers/clock/a733_clock_leases.c',
                'drivers/power/a733_rail_leases.c', 'drivers/power/a733_pmic.c',
                'drivers/gpu/a733_gpu_resources.c', 'drivers/pinctrl/a733_pins.c',
                'drivers/pinctrl/a733_pin_tables.c', 'checks/a733-radio-platform.c']
flags = [compiler, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
         '-fsanitize=address,undefined', '-Iinclude', '-Ichecks']
objects = []
for source in host_sources:
    obj = args.evidence/(pathlib.Path(source).stem+'-host.o')
    run(flags+['-MD', '-MF', obj.with_suffix('.d'), '-c', source, '-o', obj])
    objects.append(obj)
binary = args.evidence/'composed-radio'
run(flags+objects+['-o', binary])
run([binary])
# The host decoder reads the records that the composition emitted.
import sys
sys.path.insert(0, str(root/'tools'))
import radio_result
records = {}
for line in ''.join(outputs).splitlines():
    if line.startswith('RESULT '):
        _, name, hexdata = line.split()
        records[name] = radio_result.decode(bytes.fromhex(hexdata))
ready, scanned = records['ready'], records['ready-scanned']
assert ready['stage'] == 'enumerated' and not ready['failed'] and ready['card']['function_count'] == 2
assert ready['card']['rca'] == 0x1234 and ready['card']['ocr'] and ready['card']['functions']
assert [r['rail'] for r in ready['rails']] == ['dcdc1', 'bldo5', 'cldo1'] and all(r['enabled'] for r in ready['rails'])
assert scanned['stage'] == 'scanned' and scanned['scan']['listed'] == 2 and scanned['scan']['reported'] == 3
# Three sightings of two BSSIDs: one merge, the firmware's count of 3, nothing set aside, so listed = sightings - merges.
assert {k: scanned['scan'][k] for k in ('sightings', 'firmware_reported', 'merges', 'set_aside')} == \
    {'sightings': 3, 'firmware_reported': 3, 'merges': 1, 'set_aside': 0}, scanned['scan']
assert [a['bssid'] for a in scanned['scan']['aps']] == ['02:aa:bb:cc:dd:ee', '02:11:22:33:44:55'] and scanned['scan']['aps'][0]['channel'] == 36
assert scanned['scan']['aps'][1]['rssi_dbm'] == -55 and scanned['scan']['aps'][1]['channel'] == 6
assert scanned['identity']['chip_word'] == 0x00080001
many = records['ready-many']
assert many['scan']['listed'] == 302 and many['scan']['reported'] == 303 and many['scan']['dropped'] == 0
assert many['scan']['sightings'] == 303 and many['scan']['merges'] == 1 and many['scan']['firmware_reported'] == 303
assert 'sightings' not in ready['scan'] # no scan ran, so the record has no counts tail
assert len(many['scan']['aps']) == 302 and many['stage'] == 'scanned'
for name in ('ready', 'ready-scanned', 'ready-many'): # The decoder reads the length from the head.
    raw = [bytes.fromhex(l.split()[2]) for l in ''.join(outputs).splitlines() if l.startswith('RESULT ' + name + ' ')][0]
    assert radio_result.record_length(raw[:radio_result.HEAD_BYTES]) == len(raw)
# The bus decision: 200 MHz SDR104 after the 25 MHz reference, the window 20..45 swept, both checks passed.
bus = records['sdr104']['bus']
assert bus == {'settled_mhz': 200, 'checks_work': True, 'tried_mhz': [25, 200], 'passed_mhz': [25, 200],
               'window_200': {'start': 20, 'width': 26}, 'window_150': {'start': 0, 'width': 0},
               'first_failed_check': None}, bus
assert records['sdr104']['card']['cccr_bus_speed'] == 7 and records['sdr104']['card']['card_hz'] == 200000000
guard = records['guard-ready']
assert guard['guard']['asked'] and guard['pad_power']['pg'] == 'invalid' and guard['pad_power']['pm'] == '1.8V'
assert [r['rail'] for r in guard['rails']] == ['dcdc1', 'dcdc8', 'bldo5', 'cldo1'] and guard['rails'][1]['selector'] == 100
v18 = records['guard-pg-1v8']
assert not v18['failed'] and v18['pad_power']['pg'] == '1.8V' and v18['bldo5_needs_power_on'] and not v18['guard']['refused']
on = records['already-on']
assert on['bldo5_already_on'] and on['orderly_shutdown']['matched'] and not on['bldo5_needs_power_on']
shut = records['failure-shutdown']   # the last of the failure cases: a failing PM1 write after power-on
assert shut['failed'] and shut['failure_shutdown']['ran'] and not shut['failure_shutdown']['matched']
refused = records['guard-pg-supplied']
assert refused['failed'] and refused['stage'] == 'rails-observed' and refused['failed_at'] == 'guard'
assert refused['pad_power']['pg'] == '3.3V' and refused['guard']['observed']
assert refused['guard']['refused'] and refused['platform_failure']['guard_refusal'] == {'code': 0x421, 'pg_bits': 2, 'unmet': ['pg']}
assert refused['platform_failure'] and refused['platform_failure']['line'] > 0 and records['ready']['platform_failure'] is None

kernel = args.sources/'FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2'
smp_port = args.evidence/'smp-port'
smp_port.mkdir()
run(['patch', '--silent', '--fuzz=0', '-o', smp_port/'portmacro.h',
     kernel/'portable/GCC/ARM_CR82/portmacro.h', root/'patches/freertos-smp-macro.patch'])
native = [compiler, '--target=aarch64-none-elf', '-std=c11', '-O2', '-ffreestanding',
          '-fno-builtin', '-Wall', '-Wextra', '-Werror']
for source in ['drivers/net/a733_radio_platform.c', 'drivers/net/a733_radio_platform_native.c', 'drivers/net/a733_radio_result.c']:
    variants = ['single', 'smp'] if source.endswith('_native.c') else ['single']
    for variant in variants:
        obj = args.evidence/(pathlib.Path(source).stem+'-'+variant+'.o')
        config = ['-Iplatform/qemu-smp'] if variant == 'smp' else []
        run(native+config+['-Iinclude', '-Iruntime/include', '-I'+str(kernel/'include'),
            '-I'+str(smp_port if variant == 'smp' else kernel/'portable/GCC/ARM_AARCH64_SRE'),
            '-DINCLUDE_xSemaphoreGetMutexHolder=1', '-DINCLUDE_xTaskGetSchedulerState=1',
            '-DINCLUDE_xTaskGetCurrentTaskHandle=1', '-MD', '-MF', obj.with_suffix('.d'),
            '-c', source, '-o', obj])
paths = {args.sources/name for name in references}
paths.update(root/name for name in host_sources+['checks/a733-radio-platform.py'])
paths.update([pathlib.Path(compiler).resolve(), kernel/'portable/GCC/ARM_CR82/portmacro.h',
              root/'patches/freertos-smp-macro.patch'])
for dep in args.evidence.glob('*.d'):
    names = dep.read_text().replace('\\\n', ' ').split(':', 1)[1].split()
    paths.update((root/name).resolve() for name in names)
records = []
for path in sorted(paths):
    data = path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    target = args.evidence/'inputs'/digest
    target.parent.mkdir(exist_ok=True)
    if not target.exists():
        target.write_bytes(data)
    records.append({'path': str(path), 'sha256': digest, 'snapshot': str(target.relative_to(args.evidence))})
(args.evidence/'inputs.json').write_text(json.dumps(records, indent=2)+'\n')
artifacts = [{'path': str(p), 'sha256': hashlib.sha256(p.read_bytes()).hexdigest()}
             for p in args.evidence.iterdir() if p.is_file() and p.name != 'artifacts.json']
(args.evidence/'artifacts.json').write_text(json.dumps(artifacts, indent=2)+'\n')
print('New radio resource composition and native single-core/SMP compilation passed.')
