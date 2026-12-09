#!/usr/bin/env python3
"""Host side of esp-flash: decode the result record.

The record (apps/esp-flash/main.c struct result) is a 40-byte header, the espflash report (apps/esp-flash/espflash.h
struct espflash_report, 600 bytes), the USB link as the console phase left it (main.c struct link, 80 bytes) and the
console text captured after the reset into the new firmware. decode() returns
the fields with names; failures() lists what makes the run a failure: a stage short of the end, a status other than OK, a
region that did not pass its MD5 check, or a console expectation that was not met.
"""
import struct

MAGIC = 0x31485346505345
HEADER = struct.Struct('<QIIIIIIII')
REPORT = struct.Struct('<IIIIIIIIHH6sH16s4xQQII')
REGION = struct.Struct('<IIIIQQ')
REGIONS = 16
REPORT_BYTES = REPORT.size + REGIONS * REGION.size
LINK = struct.Struct('<iHHIIIIIIIIIIIIIIIIII')
assert HEADER.size == 40 and REPORT_BYTES == 600 and LINK.size == 80
HEAD_BYTES = HEADER.size + REPORT_BYTES + LINK.size
STAGES = {1: 'package', 2: 'connect', 3: 'write', 4: 'run', 5: 'console', 6: 'done'}
STATUS = ('ok', 'no-device', 'wrong-device', 'no-sync', 'wrong-chip', 'unsupported-chip', 'secure-download',
          'secure-boot', 'flash-encrypted', 'bad-region', 'overlap', 'past-end', 'source', 'write', 'md5', 'reset',
          'state')
CHIPS = ('esp8266', 'esp32', 'esp32s2', 'esp32c3', 'esp32s3', 'esp32c2', 'esp32c5', 'esp32h2', 'esp32c6', 'esp32p4',
         'esp32c61', 'esp32s31', 'esp32h21', 'esp32h4', 'unknown')


def status_name(value):
    return STATUS[value] if value < len(STATUS) else f'status-{value}'


def decode(payload):
    if len(payload) < HEAD_BYTES:
        raise ValueError(f'esp-flash record is {len(payload)} bytes, shorter than its {HEAD_BYTES}-byte head')
    magic, version, stage, status, expected, met, console_bytes, console_lost, interrupted = HEADER.unpack_from(payload)
    if magic != MAGIC or version != 2:
        raise ValueError(f'not an esp-flash record (magic {magic:#x}, version {version})')
    (r_status, loader_error, failed_region, resyncs, chip_id, revision, flash_bytes, stub, vid, pid, mac, cancels, part,
     connect_us, reset_us, regions, drops) = REPORT.unpack_from(payload, HEADER.size)
    rows = []
    for i in range(min(regions, REGIONS)):
        offset, size, rstatus, attempts, write_us, verify_us = REGION.unpack_from(
            payload, HEADER.size + REPORT.size + i * REGION.size)
        rows.append(dict(offset=offset, size=size, status=status_name(rstatus), attempts=attempts, write_us=write_us,
                         verify_us=verify_us))
    (identity, l_vid, l_pid, serial_same, attaches, l_drops, l_cancels, gone, sent, send_failed, first_ms, last_ms,
     resets, control_failures, receive_failures, halts, halts_before, halt_code, halt_endpoint, halt_state,
     clears) = LINK.unpack_from(payload, HEADER.size + REPORT_BYTES)
    link = dict(identity=identity, usb=f'{l_vid:04x}:{l_pid:04x}', serial_same=bool(serial_same), attaches=attaches,
                drops=l_drops, cancels=l_cancels, gone=bool(gone), sent=sent, send_failed=send_failed,
                first_byte_ms=first_ms, last_byte_ms=last_ms, resets=resets, control_failures=control_failures,
                receive_failures=receive_failures, halts=halts, halts_before=halts_before, halt_code=halt_code,
                halt_endpoint=f'{halt_endpoint:#04x}', halt_state=halt_state, clears=clears)
    text = payload[HEAD_BYTES:HEAD_BYTES + console_bytes]
    if len(text) != console_bytes:
        raise ValueError(f'console text is {len(text)} bytes, the record says {console_bytes}')
    return dict(stage=STAGES.get(stage, stage), status=status_name(status), expected=expected, met=met,
                interrupted=bool(interrupted), link=link,
                console=text.decode('utf-8', 'replace'), console_lost=console_lost,
                report=dict(status=status_name(r_status), loader_error=loader_error, failed_region=failed_region,
                            resyncs=resyncs, chip=CHIPS[chip_id] if chip_id < len(CHIPS) else chip_id,
                            revision=revision, flash_bytes=flash_bytes, stub=bool(stub), usb=f'{vid:04x}:{pid:04x}',
                            mac=':'.join(f'{b:02x}' for b in mac), part=part.rstrip(b'\0').decode(),
                            connect_us=connect_us, reset_us=reset_us, drops=drops, cancels=cancels, regions=rows))


def failures(decoded):
    found = []
    if decoded['interrupted']:
        found.append(f"interrupted on purpose after the package's interrupt_after bytes: {decoded['status']}")
    elif decoded['stage'] != 'done':
        found.append(f"stopped at the {decoded['stage']} stage: {decoded['status']} "
                     f"(region {decoded['report']['failed_region']}, loader error {decoded['report']['loader_error']})")
    for i, row in enumerate(decoded['report']['regions']):
        if row['status'] != 'ok':
            found.append(f"region {i} at {row['offset']:#x}: {row['status']} after {row['attempts']} attempts")
    missing = [i for i in range(decoded['expected']) if not decoded['met'] >> i & 1]
    if missing:
        found.append(f'console expectations not met: {missing}')
    return found


def summary(decoded):
    r = decoded['report']
    lines = [f"{decoded['stage']} {decoded['status']}: {r['part'] or r['chip']} rev {r['revision']} mac {r['mac']} "
             f"flash {r['flash_bytes'] >> 20} MB usb {r['usb']} stub {r['stub']} connect {r['connect_us'] / 1e6:.2f} s "
             f"drops {r['drops']} resyncs {r['resyncs']} cancels {r['cancels']}"]
    for row in r['regions']:
        lines.append(f"  {row['offset']:#09x} {row['size']} B {row['status']} attempts {row['attempts']} "
                     f"write {row['write_us'] / 1e6:.2f} s verify {row['verify_us'] / 1e6:.2f} s")
    k = decoded['link']
    if k['sent'] or decoded['console']:
        lines.append(f"link after the console: identity {k['identity']} usb {k['usb']} same serial {k['serial_same']} "
                     f"attaches {k['attaches']} drops {k['drops']} cancels {k['cancels']} gone {k['gone']} "
                     f"lines sent {k['sent']} not taken {k['send_failed']} resets {k['resets']} "
                     f"failed control {k['control_failures']} receive {k['receive_failures']} "
                     f"halts {k['halts']} (before the console {k['halts_before']}, last: code {k['halt_code']} "
                     f"endpoint {k['halt_endpoint']} state {k['halt_state']}) clears {k['clears']} "
                     f"bytes from {k['first_byte_ms']} "
                     f"to {k['last_byte_ms']} ms after the reset")
    if decoded['console']:
        lines.append(f"console ({decoded['met']:#x} of {decoded['expected']} expectations):")
        lines.extend('  | ' + line for line in decoded['console'].splitlines())
    return lines


if __name__ == '__main__':
    import sys
    print('\n'.join(summary(decode(open(sys.argv[1], 'rb').read()))))
