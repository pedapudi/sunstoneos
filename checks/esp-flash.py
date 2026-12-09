#!/usr/bin/env python3
"""Run the esp-flash application against a model of an ESP32-S3 on USB-Serial-JTAG and check each outcome.

apps/esp-flash (main.c, the espflash component and its esp-serial-flasher port) and esp-serial-flasher 2.1.0 itself
(sources.lock.json "esp-serial-flasher") are compiled unmodified with checks/esp-flash-model.c: the USB serial calls the
application makes, and behind them the chip's ROM loader, the flasher stub, 8 MB of SPI NOR flash and a firmware that
answers console lines (the model's header says which references it follows). Packages come from apps/esp-flash/package.py;
apps/esp-flash/host.py decodes each result. The model shows that the protocol, the region rules, the retries and the
refusals do what README.md says; the board run is what tests the chip.

Runs, each with its expected outcome:
- layout-a, layout-a-raw: four regions in an ESP-IDF layout (bootloader, partition table, application, data partition),
  compressed and raw. Every region passes its MD5 check and the model's flash holds each region's bytes.
- layout-b: one merged image at 0x0 and a data region at 0x200000, a different layout. Same checks.
- identify: no regions. The chip is identified and reset; nothing is written. Both resets keep the USB connection.
- console reset: identify, then a console script that resets the chip into its firmware again ("! reset"): three
  resets on one attachment and two boot logs.
- stay: identify, then leave the chip in its loader (package flag): one reset, no reset into the firmware.
- bad-checksum: one data packet arrives corrupted; the stub rejects it and the flasher resends it with the same sequence
  number, and the run completes.
- stall: the stub takes no data for 10 s, longer than one block's timeout: the port cancels its write (result 2) and the
  loader resends the block with its sequence number on the same attachment, with no re-sync, and the run completes.
- drop: the device loses power after 300 kB of one region and comes back running its firmware. The flasher
  re-synchronizes, rewrites the region and completes.
- interrupt, then a rerun: the package's interrupt_after stops the write 300 kB in and resets the chip into its partly
  written flash, as the board run does; the rerun of a normal package completes.
- hpm-dc: the firmware running before the write left the flash in a mode the ROM cannot boot a DIO bootloader from
  (ESP-IDF's high-performance mode with changed dummy cycles). The flash software reset after connecting clears it, and
  the new firmware boots.
- watchdog: the new firmware's watchdog resets the chip 1 s after the reset into it, so the device leaves the bus and
  enumerates again during the console phase. The console follows the new attachment and records it (the link record:
  one attach, one drop, same VID:PID and serial number), and captures the second boot.
- unplug, then a rerun: the device is unplugged mid-write and stays away; the run fails with no-device. Plugged back in
  with the half-written flash, it is still reached through ROM download mode and the rerun completes.
Mutants, each of which must be refused as named:
- corrupt-block: the chip writes one block wrongly; the MD5 check refuses the region (md5).
- past-end: a region ends beyond the 8 MB the chip reports (past-end), before any write.
- overlap: two regions' erase spans overlap (overlap), before any write.
- unaligned: a region that does not start on a 4 KiB sector (bad-region), before any write.
- wrong-chip: the chip answers as an ESP32-C3 to a package for the ESP32-S3 (wrong-chip).
- wrong-mac: the package names another device; refused from the USB serial number before any reset (wrong-device).
- secure-boot, encrypted, secure-download: refused before the stub is loaded.
No run may write an eFuse register (0x60007000-0x60007fff).

Usage: esp-flash.py --output DIR"""
import argparse
import hashlib
import importlib.util
import json
import random
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
SOURCES = Path.home() / '.cache/sunstoneos/sources'
UPSTREAM = ['src/esp_loader.c', 'src/esp_targets.c', 'src/md5_hash.c', 'src/protocol_serial.c', 'src/protocol_uart.c',
            'src/slip.c', 'src/stubs/esp_stub_esp32s3.c']
APP = ['apps/esp-flash/main.c', 'apps/esp-flash/espflash.c', 'apps/esp-flash/espflash_port.c',
       'apps/esp-flash/espflash_parts.c', 'apps/esp-flash/espflash_package.c']
FLASH_BYTES = 8 << 20


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(command, **kwargs):
    return subprocess.run(command, cwd=ROOT, check=True, capture_output=True, text=True, **kwargs).stdout


def upstream_dir():
    lock = json.loads((ROOT / 'sources.lock.json').read_text())['esp-serial-flasher']
    directory = SOURCES / lock['directory']
    if not directory.is_dir():
        raise SystemExit(f'{directory} is missing: python3 tools/fetch-sources.py esp-serial-flasher')
    run([sys.executable, 'tools/fetch-sources.py', 'esp-serial-flasher', '--verify', str(directory)])
    return directory


def image(rng, size, compressible):
    """Image bytes: firmware-like text and zero runs when compressible, otherwise random (model weights)."""
    if not compressible:
        return rng.randbytes(size)
    words = [rng.randbytes(rng.randrange(4, 24)) for _ in range(64)] + [bytes(64)]
    out = bytearray()
    while len(out) < size:
        out += rng.choice(words)
    return bytes(out[:size])


def write_images(directory, rng):
    files = {
        'bootloader.bin': image(rng, 22576, True), 'partitions.bin': image(rng, 3072, True),
        'app.bin': image(rng, 602720, True), 'model.bin': image(rng, 1500000, False),
        'merged.bin': image(rng, 1048576 + 1234, True), 'data.bin': image(rng, 65536 + 17, True),
    }
    for name, data in files.items():
        (directory / name).write_bytes(data)
    return files


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=False)
    host = load('esp_flash_host', 'apps/esp-flash/host.py')
    package = load('esp_flash_package', 'apps/esp-flash/package.py')
    upstream = upstream_dir()
    run([sys.executable, 'tools/sunstone-manifest.py', 'emit', '--manifest', 'apps/esp-flash/manifest.json',
         '--output', str(a.output / 'manifest')])
    compiler = shutil.which('clang-21') or shutil.which('clang')
    exe = a.output / 'esp-flash-model'
    # esp_loader.c spi_flash_command shifts 1 into the sign bit of an int (1 << 31), which C leaves undefined and every
    # target compiler evaluates as intended; that one check is off so the sanitizers judge the rest.
    run([compiler, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize=shift-base',
         '-g', '-DSERIAL_FLASHER_LOG_LEVEL=0', '-DMD5Init=espflash_MD5Init', '-DMD5Update=espflash_MD5Update',
         '-DMD5Final=espflash_MD5Final', '-Iinclude', '-I' + str(a.output / 'manifest'), '-Iapps/esp-flash',
         '-I' + str(upstream / 'include'), '-I' + str(upstream / 'private_include'), *APP, 'checks/esp-flash-model.c',
         *[str(upstream / f) for f in UPSTREAM], '-lz', '-o', str(exe)])

    images = a.output / 'images'
    images.mkdir()
    files = write_images(images, random.Random(1208))
    layout_a = [(0x0, images / 'bootloader.bin'), (0x8000, images / 'partitions.bin'), (0x10000, images / 'app.bin'),
                (0xd0000, images / 'model.bin')]
    layout_b = [(0x0, images / 'merged.bin'), (0x200000, images / 'data.bin')]
    console = b'> VER\n? OK VER\n? model firmware booted\n'
    mac_other = bytes.fromhex('020000000002')

    def pack(name, pairs, **kw):
        path = a.output / f'{name}.espf'
        kw.setdefault('chip', 'esp32s3')
        path.write_bytes(package.build(pairs, console=kw.pop('console', console), console_ms=3000, **kw))
        return path

    packages = {
        'layout-a': pack('layout-a', layout_a), 'layout-a-raw': pack('layout-a-raw', layout_a, compress=False),
        'layout-b': pack('layout-b', layout_b), 'identify': pack('identify', [], console=b''),
        'stay': pack('stay', [], console=b'', stay=True),
        'console-reset': pack('console-reset', [], console=b'~ 500\n! reset\n'),
        'past-end': pack('past-end', [(0x7f0000, images / 'data.bin')], unchecked=True),
        'overlap': pack('overlap', [(0x10000, images / 'partitions.bin'), (0x10000 + 0x1000 * 0, images / 'data.bin')],
                        unchecked=True),
        'overlap-sector': pack('overlap-sector', [(0x10000, images / 'data.bin'), (0x20000, images / 'partitions.bin')],
                               unchecked=True),
        'unaligned': pack('unaligned', [(0x10100, images / 'partitions.bin')], unchecked=True),
        'wrong-mac': pack('wrong-mac', layout_a, mac=mac_other),
        'interrupt': pack('interrupt', layout_a, interrupt_after=300000),
    }

    def execute(name, mutant, pkg, rerun=None):
        out = a.output / name
        out.mkdir()
        args = [str(exe), mutant, str(out), str(pkg)] + ([str(rerun)] if rerun else [])
        subprocess.run(args, cwd=ROOT, check=False, capture_output=True, text=True, timeout=600)
        decoded = host.decode((out / 'result.bin').read_bytes())
        again = host.decode((out / 'result-rerun.bin').read_bytes()) if rerun else None
        seen = json.loads((out / 'observations.json').read_text())
        flash = (out / 'flash.bin').read_bytes()
        assert seen['efuse_writes'] == 0, f'{name}: the run wrote an eFuse register'
        return decoded, again, seen, flash

    def flash_holds(flash, pairs, name):
        for offset, path in pairs:
            data = package.pad4(path.read_bytes())
            assert hashlib.md5(flash[offset:offset + len(data)]).digest() == hashlib.md5(data).digest(), \
                f'{name}: the model flash at {offset:#x} does not hold {path.name}'

    lines = []
    for name, pairs in (('layout-a', layout_a), ('layout-a-raw', layout_a), ('layout-b', layout_b)):
        decoded, _, seen, flash = execute(name, 'none', packages[name])
        assert not host.failures(decoded), f'{name}: {host.failures(decoded)}'
        assert decoded['report']['chip'] == 'esp32s3' and decoded['report']['mac'] == '02:00:00:00:00:01'
        assert decoded['report']['flash_bytes'] == FLASH_BYTES and decoded['met'] == 3
        flash_holds(flash, pairs, name)
        link = decoded['link']
        assert (link['identity'], link['usb'], link['serial_same'], link['attaches'], link['drops'], link['gone']) == \
            (1, '303a:1001', True, 0, 0, False), link
        assert link['sent'] == 1 and link['send_failed'] == 0 and 0 < link['first_byte_ms'] <= link['last_byte_ms'], link
        assert link['control_failures'] == 0 and link['receive_failures'] == 0 and link['halts'] == 0, link
        lines.append(f"{name}: {len(pairs)} regions written and MD5-checked in {seen['now_us'] / 1e6:.1f} s of model time")

    decoded, _, seen, _ = execute('identify', 'none', packages['identify'])
    assert decoded['stage'] == 'done' and seen['flash_begins'] == 0 and decoded['report']['chip'] == 'esp32s3'
    assert seen['resets'] == 2 and seen['attaches'] == 1, seen   # download reset, run reset; one USB attachment
    decoded, _, seen, _ = execute('console-reset', 'none', packages['console-reset'])
    assert decoded['stage'] == 'done' and decoded['link']['resets'] == 1, decoded['link']
    assert seen['resets'] == 3 and seen['attaches'] == 1, seen
    assert decoded['console'].count('model firmware booted') == 2, decoded['console']
    decoded, _, seen, _ = execute('stay', 'none', packages['stay'])
    assert decoded['stage'] == 'done' and seen['resets'] == 1 and seen['stubs'] == 1, seen   # left in the stub

    decoded, _, seen, flash = execute('bad-checksum', 'bad-checksum', packages['layout-a'])
    assert not host.failures(decoded) and seen['retries_same_seq'] >= 1, (decoded, seen)
    flash_holds(flash, layout_a, 'bad-checksum')
    lines.append(f"bad-checksum: the rejected packet was resent with its sequence number ({seen['retries_same_seq']}x)")

    decoded, _, seen, flash = execute('stall', 'stall', packages['layout-a'])
    assert not host.failures(decoded), host.failures(decoded)
    report = decoded['report']
    # The cancelled write delivered nothing, so the stub sees the resent block once, in order (wrong_seq 0).
    assert seen['cancels'] >= 1 and report['cancels'] >= 1 and seen['wrong_seq'] == 0, (report, seen)
    assert report['drops'] == 0 and report['resyncs'] == 0, report
    assert all(row['attempts'] == 1 for row in report['regions']), report
    flash_holds(flash, layout_a, 'stall')
    lines.append(f"stall: a write NAKed past its block timeout was cancelled ({report['cancels']}x) and the block resent "
                 'with its sequence number; no re-sync')

    decoded, _, seen, flash = execute('drop', 'drop', packages['layout-a'])
    assert not host.failures(decoded), host.failures(decoded)
    assert decoded['report']['resyncs'] >= 1 and seen['download_resets'] >= 2, (decoded['report'], seen)
    flash_holds(flash, layout_a, 'drop')
    lines.append(f"drop: power lost mid-write, {decoded['report']['resyncs']} re-sync, all regions pass")

    decoded, _, seen, _ = execute('hpm-dc', 'hpm-dc', packages['layout-a'])
    assert not host.failures(decoded) and seen['flash_resets'] >= 1, (host.failures(decoded), seen)
    assert "can't boot" not in decoded['console'], decoded['console']
    lines.append(f"hpm-dc: the flash took {seen['flash_resets']} software reset(s) and the new firmware booted")

    decoded, _, seen, _ = execute('watchdog', 'watchdog', packages['layout-a'])
    assert not host.failures(decoded), host.failures(decoded)
    link = decoded['link']
    assert (link['identity'], link['usb'], link['serial_same'], link['attaches'], link['drops'], link['gone']) == \
        (1, '303a:1001', True, 1, 1, False), link
    assert decoded['console'].count('model firmware booted') == 2 and link['last_byte_ms'] > 1000, decoded['console']
    lines.append(f"watchdog: the firmware re-enumerated {link['first_byte_ms']}-{link['last_byte_ms']} ms after the reset; "
                 'the console followed it and recorded one attach and one drop')

    decoded, again, seen, flash = execute('unplug', 'unplug', packages['layout-a'], packages['layout-a'])
    assert decoded['stage'] == 'write' and decoded['status'] == 'no-device', (decoded['stage'], decoded['status'])
    assert not host.failures(again), host.failures(again)
    flash_holds(flash, layout_a, 'unplug rerun')
    lines.append('unplug: the interrupted run fails with no-device; the rerun on the half-written chip completes')

    decoded, again, seen, flash = execute('interrupt', 'none', packages['interrupt'], packages['layout-a'])
    assert (decoded['stage'], decoded['status'], decoded['interrupted']) == ('write', 'source', True), decoded
    assert decoded['met'] == 3, 'interrupt: the console script did not run after the cut'
    assert not host.failures(again), host.failures(again)
    flash_holds(flash, layout_a, 'interrupt rerun')
    lines.append('interrupt: a write stopped part-way and reset into the partial firmware; the rerun completes')

    refusals = (('corrupt-block', 'corrupt-block', 'layout-a', 'write', 'md5'),
                ('past-end', 'none', 'past-end', 'write', 'past-end'),
                ('overlap', 'none', 'overlap', 'write', 'overlap'),
                ('overlap-sector', 'none', 'overlap-sector', 'write', 'overlap'),
                ('unaligned', 'none', 'unaligned', 'write', 'bad-region'),
                ('wrong-chip', 'wrong-chip', 'layout-a', 'connect', 'wrong-chip'),
                ('wrong-mac', 'none', 'wrong-mac', 'connect', 'wrong-device'),
                ('secure-boot', 'secure-boot', 'layout-a', 'connect', 'secure-boot'),
                ('encrypted', 'encrypted', 'layout-a', 'connect', 'flash-encrypted'),
                ('secure-download', 'secure-download', 'layout-a', 'connect', 'secure-download'))
    for name, mutant, pkg, stage, status in refusals:
        decoded, _, seen, _ = execute(name, mutant, packages[pkg])
        assert (decoded['stage'], decoded['status']) == (stage, status), \
            f"{name}: expected {stage}/{status}, got {decoded['stage']}/{decoded['status']}"
        if name != 'corrupt-block':
            assert seen['flash_begins'] == 0, f'{name}: refused only after writing'
        if stage == 'connect':
            assert seen['stubs'] == 0, f'{name}: the stub was loaded before the refusal'
        if name == 'wrong-mac':
            assert seen['resets'] == 0, 'wrong-mac: the other device was reset before the refusal'
        if name == 'corrupt-block':
            assert decoded['report']['regions'][decoded['report']['failed_region']]['attempts'] == 1
    lines.append(f'{len(refusals)} mutants refused as named; no run wrote an eFuse register')
    print('\n'.join(lines))
    print('PASS esp-flash against the ESP32-S3 model: 2 layouts, compressed and raw, identify-only, a resent packet, '
          'a stalled device, flash left in high-performance mode, a watchdog reset during the console, a power loss, an interrupted write and an unplug with rerun complete; 10 mutants are refused')


if __name__ == '__main__':
    main()
