#!/usr/bin/env python3
"""Execute each standalone decoder's compiled startup and first owner step.

The fixture supplies admitted session identity and stubs scheduler and storage
startup. It stops the owner at its first rail acquisition, before any access
to hardware. The actual startup must have registered a domain-2 row with the
power owner, and the actual cold configuration must carry that row.
"""
import argparse
from pathlib import Path

from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

from harness import Image, hook_addresses, machine, map_segments

GATE_RUNS = [['--jpeg', '{elf:standalone-jpeg}', '--h264', '{elf:standalone-h264}',
              '--hevc', '{elf:standalone-hevc}']]
SCRATCH = 0x90000000
SOURCE = SCRATCH + 0x1000
STOP = SCRATCH + 0x100


def check(codec, elf):
    app_type = codec + '_application'
    session_type = f'a733_{codec}_session'
    layouts = {app_type, session_type, 'a733_board_session', 'board_provider', 'board_application',
               'a733_power_domains', 'a733_native_usb', 'a733_video_platform_config',
               'a733_power_domain_row', 'hevc_storage'}
    image = Image(elf, layouts)
    fields = image.layouts
    uc = machine()
    map_segments(uc, image.segments)
    uc.mem_map(SCRATCH, 0x10000)

    def put(address, value, size=8):
        uc.mem_write(address, value.to_bytes(size, 'little'))

    def get(address, size=8):
        return int.from_bytes(uc.mem_read(address, size), 'little')

    def reply(value):
        uc.reg_write(UC_ARM64_REG_X0, value)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    def add(symbol, callback):
        hook_addresses(uc, {image.address(symbol)}, lambda *_: callback())

    def call(symbol):
        uc.reg_write(UC_ARM64_REG_SP, SCRATCH + 0x10000)
        uc.reg_write(UC_ARM64_REG_LR, STOP)
        uc.reg_write(UC_ARM64_REG_X0, 0)
        uc.emu_start(image.address(symbol), STOP, count=1_000_000)
        return uc.reg_read(UC_ARM64_REG_X0)

    app = image.address(codec)
    a = fields[app_type]
    board = image.address('board')
    board_session = fields['a733_board_session']
    admitted = board + fields['board_application']['admitted_session']
    providers = image.address('providers')
    domains = providers + fields['board_provider']['domains']
    shared = providers + fields['board_provider']['shared']
    owner = 0x1234
    digest = bytes(uc.mem_read(image.address('a733_smp_build_id'), 32))
    for base in (SOURCE + fields[session_type]['board'], admitted):
        uc.mem_write(base + board_session['image'], digest)
    put(SOURCE + fields[session_type]['owner'], owner)
    put(domains + fields['a733_power_domains']['self'], domains)
    put(shared + fields['a733_native_usb']['pmic_ready'], 1, 4)

    def stop_at_rail():
        rail_calls.append(1)
        uc.emu_stop()

    rail_calls = []
    add(codec + '_admitted_session', lambda: reply(SOURCE))
    add('a733_' + codec + '_session_valid', lambda: reply(1))
    add('xTaskCreateStatic', lambda: reply(SCRATCH + 8))
    add('board_live', lambda: reply(1))
    ready = 'a733_h264_input_ready' if codec == 'h264' else codec + '_input_ready'
    add(ready, lambda: reply(1))
    add('a733_rail_acquire', stop_at_rail)
    add('vTaskDelay', uc.emu_stop)
    if codec == 'h264':
        add('h264_stream_storage_init', lambda: reply(1))
    if codec == 'hevc':
        for name in ('hevc_storage_init', 'hevc_input_bind',
                     'a733_memory_reservations_init', 'a733_memory_uncached_init'):
            add(name, lambda: reply(1))
        put(app + a['storage'] + fields['hevc_storage']['published'], 1, 4)

    assert call('board_application_start') == 1, f'{codec}: standalone startup refused'
    call(codec + '_task')
    assert len(rail_calls) == 1, f'{codec}: owner did not reach cold setup'
    config = fields['a733_video_platform_config']
    row = get(app + a['config'] + config['row'])
    assert row and row == get(domains + fields['a733_power_domains']['rows']), \
        f'{codec}: cold configuration has no registered power row: {row:#x}'
    r = fields['a733_power_domain_row']
    assert get(row + r['domains']) == domains
    assert get(row + r['rail']) == app + a['rail']
    assert get(row + r['owner']) == owner
    assert get(row + r['domain'], 4) == 2
    print(f'PASS {codec} standalone cold setup uses its registered domain-2 row')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for codec in ('jpeg', 'h264', 'hevc'):
        parser.add_argument('--' + codec, type=Path, required=True)
    args = parser.parse_args()
    failed = False
    for codec, elf in vars(args).items():
        try:
            check(codec, elf)
        except AssertionError as error:
            print(f'FAIL {error}')
            failed = True
    if failed:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
