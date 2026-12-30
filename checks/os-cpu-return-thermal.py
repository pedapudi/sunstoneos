#!/usr/bin/env python3
"""Exercise returned thermal capture against the exact native writer in an ELF.

Time, board identity and policy values are modeled. The linked record emitter,
window publication, object geometry and host decoder execute their actual code.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct

from elf_image import Image
from harness import machine as harness_machine, refused
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_X0, UC_ARM64_REG_X1

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--image', '{elf:ret-npu-load}', '--output', '{output}']]
spec = importlib.util.spec_from_file_location('return_thermal', ROOT / 'apps/os/cpu-return-thermal.py')
thermal = importlib.util.module_from_spec(spec)
spec.loader.exec_module(thermal)
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--image', type=Path, required=True)
p.add_argument('--output', type=Path, required=True)
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=False)
layout = thermal.geometry(a.image)
period_us = thermal.report.PERIOD_US if layout['window']['members']['first'] == thermal.report.HEADER_BYTES else 100000
image = Image(a.image, {'os_thermal_service', 'a733_thermal_policy', 'os_boot'})
m = harness_machine()
m.mem_map(0x41000000, 0x1200000)
for address, data in image.parts:
    if 0x41000000 <= address and address + len(data) <= 0x42200000:
        m.mem_write(address, data)
m.mem_map(0x60000000, 0x10000)
time_us = 100000
stop = 0x6000fff0
counter = image.address('a733_smp_counter')
generation = image.address('os_application_activity_generation')


def hook(cpu, address, size, unused):
    if address == stop:
        cpu.emu_stop()
    elif address in (counter, generation):
        cpu.reg_write(UC_ARM64_REG_X0, time_us * 24 if address == counter else 7)
        cpu.reg_write(UC_ARM64_REG_PC, cpu.reg_read(UC_ARM64_REG_LR))


m.hook_add(UC_HOOK_CODE, hook)


def call(name, x0=0, x1=0):
    m.reg_write(UC_ARM64_REG_SP, 0x6000f000)
    m.reg_write(UC_ARM64_REG_LR, stop)
    m.reg_write(UC_ARM64_REG_X0, x0)
    m.reg_write(UC_ARM64_REG_X1, x1)
    m.emu_start(image.address(name), stop, count=100000)
    assert m.reg_read(UC_ARM64_REG_PC) == stop, name


def put(address, fmt, *values):
    m.mem_write(address, struct.pack(fmt, *values))


# The table's rows, which os_thermal_start takes from the ledger below 4 GiB: the reading ring's OS_THERMAL_ROWS.
ROWS, CAPACITY = 0x60100000, thermal.report.RING_ROWS
m.mem_map(ROWS, 0x10000)
readings = layout['readings']
put(readings['address'] + readings['members']['rows'], '<Q', ROWS)
put(readings['address'] + readings['members']['capacity'], '<I', CAPACITY)


def capture():
    """The runner's two reads: the objects, then the rows that the copied table head names."""
    copied = {name: bytes(m.mem_read(address, size)) for name, address, size in thermal.captures(layout)}
    name, address, size = thermal.rows_capture(layout, copied)
    copied[name] = bytes(m.mem_read(address, size))
    return copied


# The boot record EL3 admission published (apps/os/admission.c): the header names its epoch and generation.
record = image.address('record', 'apps/os/admission.c')
for key, value in (('epoch', 11), ('generation', 12)):
    put(record + image.layouts['os_boot'][key], '<Q', value)
policy = image.address('thermal', 'apps/os/thermal.c') + image.layouts['os_thermal_service']['policy']
fields = image.layouts['a733_thermal_policy']
put(policy + fields['seen'], '<B', 31)
put(policy + fields['cpu_critical_millicelsius'], '<I', 110000)
for i in range(5):
    put(policy + fields['millicelsius'] + i * 4, '<i', 40000 + i * 1000)
    put(policy + fields['seen_us'] + i * 8, '<Q', time_us)
call('record_reading', time_us, 0)
call('os_thermal_record_begin')
for n in range(1, 4):
    time_us += period_us
    put(policy + fields['sequence'], '<I', n)
    for i in range(5):
        put(policy + fields['seen_us'] + i * 8, '<Q', time_us)
    call('record_reading', time_us, 0)
call('os_thermal_record_end', 1)
copied = capture()
result = thermal.decode(layout, copied, 11, 12)
assert result['classification'] == 'complete' and result['rows'] == 4
assert result['recognition_generation'] == 7 and result['end_us'] - result['begin_us'] == 3 * period_us
assert result['readings'][0]['millicelsius'] == [40000, 41000, 42000, 43000, 44000]
cases = ['actual-native-emitter-and-published-window']
# The producer continues recording, while the first recognition stays immutable.
time_us += period_us
call('record_reading', time_us, 0)
call('os_thermal_record_begin')
call('os_thermal_record_end', 0)
later = capture()
assert thermal.decode(layout, later, 11, 12) == result
cases.append('later-samples-and-recognition-preserve-first-window')
# Replay the same four samples across a wrap after a long warmup.
first = 2 * CAPACITY - 2
put(readings['address'] + readings['members']['count'], '<I', first + 4)
put(layout['window']['address'] + layout['window']['members']['first'], '<I', first)
m.mem_write(ROWS + (first % CAPACITY) * thermal.report.ROW_BYTES, copied['thermal-rows'][:2 * thermal.report.ROW_BYTES])
m.mem_write(ROWS, copied['thermal-rows'][2 * thermal.report.ROW_BYTES:])
assert thermal.decode(layout, capture(), 11, 12) == result
put(readings['address'] + readings['members']['count'], '<I', first + CAPACITY + 1)
refused(lambda: thermal.decode(layout, capture(), 11, 12), 'bounds differ')
cases.append('wrapped-window-and-overwrite-refusal')
for field, value, message in [('ready', 0, 'not published'), ('first', 603, 'bounds differ')]:
    bad = dict(copied)
    raw = bytearray(bad['thermal-window'])
    struct.pack_into('<I', raw, layout['window']['members'][field], value)
    bad['thermal-window'] = bytes(raw)
    refused(lambda: thermal.decode(layout, bad, 11, 12), message)
    cases.append('reject-' + field)
refused(lambda: thermal.decode(layout, copied, 99, 12), 'another boot')
refused(lambda: thermal.decode(layout, {**copied, 'thermal-readings': b''}, 11, 12), 'Short thermal')
cases += ['reject-boot-mismatch', 'reject-short-capture']
for value, field in ((0x41300000, 'rows'), (ROWS + 8, 'rows'), (11, 'capacity')):
    bad = bytearray(copied['thermal-readings'])
    struct.pack_into('<Q' if field == 'rows' else '<I', bad, readings['members'][field], value)
    refused(lambda: thermal.rows_capture(layout, {**copied, 'thermal-readings': bytes(bad)}), 'extent differs')
    cases.append('reject-table-%s-%#x' % (field, value))
refused(lambda: thermal.decode(layout, {**copied, 'thermal-rows': copied['thermal-rows'][:-1]}, 11, 12), 'Short thermal row')
cases.append('reject-short-rows')
for name, raw in copied.items():
    (a.output / (name + '.bin')).write_bytes(raw)
(a.output / 'result.json').write_text(json.dumps(dict(status='PASS', cases=cases, geometry=layout,
    image_sha256=hashlib.sha256(a.image.read_bytes()).hexdigest(), report=result,
    limits='Actual native writer with modeled time, identity and policy; no physical thermal qualification.'), indent=2) + '\n')
print('PASS returned thermal window: actual native emitter, immutable publication and malformed capture refusal')
