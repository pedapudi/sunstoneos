#!/usr/bin/env python3
"""Execute the linked application launcher and empty-port diagnostic.

The model supplies scheduling, clock readings, board liveness, storage
and the USB owner's reports. The linked launcher opens the USB service,
waits for readiness, reads /input/observation and returns the inventory
after the requested interval. Without an observation it measures owner
wake counts for one second or returns the attached-port report. No USB
device or register is accessed.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'checks'))
from harness import Image, hook_addresses, machine
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP
from inventory import decode, failures

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--image', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=False)
image = Image(args.image, {'board_application', 'a733_typec_native', 'a733_typec', 'a733_usb2_device_report'})
rows = []
cases = ['ready', 'no-checkpoints', 'host-only', 'typec-only', 'extra-checkpoint',
         'storage-unsettled', 'board-dead', 'deadline-registration-failed',
         'board-lost-checkpoint-ready', 'tick-polling', 'window-board-lost',
         'attached-mounted', 'attached-mounts-later', 'attached-no-mount', 'cc-rd-ra', 'attached-in-window',
         'inventory-empty', 'inventory-attached', 'inventory-zero', 'observation-short']
ATTACHED = ('attached-mounted', 'attached-mounts-later', 'attached-no-mount')
# Fixed array with a high-speed hub, keyboard and serial device.
INVENTORY_RESULTS = {
    'inventory-empty': struct.pack('<14I', 5, 0x190, 0, 0, 0, 0, 0, 0, 0, 127, 31, 508, 254, 0),
    'inventory-attached': (struct.pack('<14I', 5, 0x8007, 0x31a, 64, 2, 64, 1, 3, 767, 127, 31, 508, 254, 3) +
                           struct.pack('<IBBBBHH', 0, 1, 127, 3, 9, 0x1234, 1) +
                           struct.pack('<IBBBBHH', 2, 2, 1, 1, 0, 0x1234, 2) +
                           struct.pack('<IBBBBHH', 3, 3, 2, 2, 0xef, 0x303a, 0x1001)).ljust(1580, b'\0') +
                          struct.pack('<7I8s', 4, 4, 3, 2, 1, 1, 2, b'') +
                          struct.pack('<II32s32sB256s', 500, 380, b'\x0e', b'\x02', 80,
                                      bytes([25, 255, 0, 50]).ljust(256, b'\xff')),
}
HOST_STATE = 0x00812361
# One ESP32-S3 USB-Serial/JTAG record: full speed, CDC comm (2), CDC data (10) and vendor (255) interfaces.
ESP32 = (bytes([1, 1, 0, 3]) + (7).to_bytes(4, 'little') + bytes.fromhex('12010002ef02014040303a10010101020301') +
         bytes([2, 10, 255, 0, 0, 0, 0, 0]))
# Owner wakes the model adds during the window (Type-C, power, host), and the failure value they must produce.
WAKES = {'ready': (0, 0, 0), 'tick-polling': (1000, 1000, 20000), 'window-board-lost': (0, 0, 0), 'cc-rd-ra': (0, 0, 0),
         'attached-in-window': (0, 0, 0)}
# The provider's last classification as the launcher must report it in detail bits 29:24: CC1 Rd, CC2 Ra, no candidate.
CC = {'cc-rd-ra': (1, 2, 0)}
PACKED = {'ready': 0, 'cc-rd-ra': 0, 'tick-polling': 255 | 255 << 8 | 20000 << 16}
DEVICE_ID = 0x81
SENTINEL = 0x80580000          # main_entry's return address: mapped, never code
for case in cases:
    u = machine()
    u.mem_map(0x41000000, 0x1200000)
    # The application's text at 0x80000000 and read-only data at 0x80200000 (the image's EL0 window), and the model's
    # stack and return sentinel above them.
    u.mem_map(0x80000000, 0x600000)
    for address, data in image.parts:
        if data:
            u.mem_write(address, data)

    def put(address, value, size=4):
        u.mem_write(address, int(value).to_bytes(size, 'little'))

    def get(address, size=4):
        return int.from_bytes(u.mem_read(address, size), 'little')

    def local(name):
        return image.address(name, '/apps/os/application.c')

    board = image.address('board')
    checkpoints = {'no-checkpoints': 0, 'host-only': 1, 'typec-only': 2, 'extra-checkpoint': 9,
                   'attached-mounted': 13, 'attached-mounts-later': 5, 'attached-no-mount': 5}.get(case, 3)
    checkpoint_address = image.address('usb_failure_checkpoints', '/apps/os/client.c')
    report = image.address('port_report', '/apps/os/client.c')
    put(report, 1, 1)
    put(report + 1, 1, 1)
    put(report + 2, DEVICE_ID, 1)
    put(report + 4, 0x31a, 4)
    u.mem_write(report + 8, ESP32)
    put(checkpoint_address, checkpoints)
    # /input/observation: the observation's length in microseconds, four little-endian bytes (absent: no inventory).
    observation = (struct.pack('<I', 0) if case == 'inventory-zero' else b'\x40\x42' if case == 'observation-short' else
                   struct.pack('<I', 2000000) if case.startswith('inventory-') else None)
    if case == 'inventory-attached':
        # Run the linked owner hook before the model publishes its snapshot. The first refusal on each port survives.
        for port, units in ((1, 75), (4, 255), (1, 99)):
            u.reg_write(UC_ARM64_REG_X0, port)
            u.reg_write(UC_ARM64_REG_X1, units)
            u.reg_write(UC_ARM64_REG_LR, SENTINEL)
            u.reg_write(UC_ARM64_REG_SP, 0x8057f000)
            u.emu_start(image.address('os_usb_power_refused'), SENTINEL, count=100)
    wakes = image.address('os_usb_owner_wakes')
    for index, start in enumerate((7, 11, 13)):
        put(wakes + 8 * index, start, 8)
    provider = image.address('board') + image.layouts['board_application']['typec'] + image.layouts['a733_typec_native']['provider']
    put(provider + image.layouts['a733_typec']['device_id'], DEVICE_ID, 1)
    cc = CC.get(case, (0, 0, 0))
    put(provider + image.layouts['a733_typec']['cc'], cc[0])
    put(provider + image.layouts['a733_typec']['cc'] + 4, cc[1])
    put(provider + image.layouts['a733_typec']['candidate'], cc[2])
    state = {'clock_us': 1000000, 'registered': 0, 'waits': 0, 'delays': 0,
             'board_checks': 0, 'counter_reads': 0, 'terminal': None}
    names = ['os_service_open', 'board_service_deadline_register', 'board_live', 'ss_progress', 'a733_smp_counter', 'os_storage_settled',
             'ss_file_open', 'ss_file_read', 'ss_file_close', 'application_wait_event', 'ss_fail', 'ss_fail_value',
             'ss_finish', 'os_usb_host_state']
    hooks = {image.address(name): name for name in names}

    def ret(value=0):
        u.reg_write(UC_ARM64_REG_X0, value)
        u.reg_write(UC_ARM64_REG_PC, u.reg_read(UC_ARM64_REG_LR))

    def stop(terminal):
        state['terminal'] = terminal
        u.emu_stop()

    def hook(uc, address, size, unused):
        name = hooks[address]
        arg = uc.reg_read(UC_ARM64_REG_X0)
        if name == 'board_service_deadline_register':
            state['registered'] += 1
            ret(case != 'deadline-registration-failed')
        elif name == 'os_service_open':
            assert arg == image.enums['OS_SERVICE_USB_HOST'], (case, arg)
            ret()
        elif name == 'board_live':
            state['board_checks'] += 1
            ret(case != 'board-dead' and not state.get('board_lost') and
                not (case == 'board-lost-checkpoint-ready' and state['board_checks'] >= 2))
        elif name == 'ss_progress':
            ret()
        elif name == 'a733_smp_counter':
            state['counter_reads'] += 1
            ret(state['clock_us'] * 24)
        elif name == 'os_storage_settled':
            ret(case != 'storage-unsettled')
        elif name == 'ss_file_open':
            path = bytes(uc.mem_read(arg, 64)).split(b'\0')[0]
            assert path == b'/input/observation' and uc.reg_read(UC_ARM64_REG_X1) == 1, (case, path)
            state['opened'] = observation is not None
            ret(3 if observation is not None else (1 << 64) - 2)   # a descriptor, or -ENOENT
        elif name == 'ss_file_read':
            assert arg == 3 and uc.reg_read(UC_ARM64_REG_X1) == 0 and uc.reg_read(UC_ARM64_REG_X3) == 4, (case, state)
            uc.mem_write(uc.reg_read(UC_ARM64_REG_X2), observation)
            ret(len(observation))
        elif name == 'ss_file_close':
            assert arg == 3
            ret()
        elif name == 'os_usb_host_state':
            ret(HOST_STATE)
        elif name == 'ss_finish':
            state['finished'] = bytes(uc.mem_read(arg, uc.reg_read(UC_ARM64_REG_X1))).hex()
            stop('finished')
        elif name == 'application_wait_event':
            state['waits'] += 1
            if case in INVENTORY_RESULTS:
                if state['waits'] == 1:
                    assert arg - state['clock_us'] == 2000000
                    state['clock_us'] = arg
                    ret(1)
                else:
                    # Model the host owner sealing and publishing its snapshot after the request.
                    inventory_state = image.address('inventory_state', '/apps/os/client.c')
                    assert get(inventory_state) == 1
                    u.mem_write(image.address('inventory', '/apps/os/client.c'), INVENTORY_RESULTS[case])
                    put(inventory_state, 2)
                    ret()
            elif case in WAKES and state.get('window') is None:
                # The measurement window: the owners wake, then the deadline passes.
                state['window'] = arg - state['clock_us']
                for index, count in enumerate(WAKES[case]):
                    put(wakes + 8 * index, get(wakes + 8 * index, 8) + count, 8)
                if case == 'attached-in-window':
                    # The provider published an attachment and the host started and mounted during the window.
                    put(checkpoint_address, 15)
                if case == 'window-board-lost':
                    state['board_lost'] = True
                    ret(0)
                else:
                    state['clock_us'] = arg
                    ret(1)
            elif case in ATTACHED:
                # The report wait: its limit is three seconds after the launcher read the clock.
                state['report_limit'] = arg
                if case == 'attached-mounts-later':
                    put(checkpoint_address, 13)
                    state['clock_us'] += 1000
                else:
                    state['clock_us'] = arg
                ret(1)
            elif case in ('no-checkpoints', 'host-only', 'typec-only', 'extra-checkpoint'):
                stop('checkpoint-wait')
            else:
                stop('readiness-wait')
        elif name == 'ss_fail':
            stop(f'failure-{arg:x}')
        elif name == 'ss_fail_value':
            state['detail'] = arg
            state['value'] = uc.reg_read(UC_ARM64_REG_X1)
            stop('injected')

    hook_addresses(u, hooks, hook)
    u.reg_write(UC_ARM64_REG_SP, 0x8057f000)
    u.reg_write(UC_ARM64_REG_LR, SENTINEL)
    u.emu_start(local('main_entry'), SENTINEL, count=100000)
    expected = ('readiness-wait' if case == 'storage-unsettled' else
                'checkpoint-wait' if case in ('no-checkpoints', 'host-only', 'typec-only', 'extra-checkpoint') else
                'failure-750' if case in ('board-dead', 'board-lost-checkpoint-ready', 'window-board-lost') else
                'failure-756' if case == 'deadline-registration-failed' else
                'failure-795' if case in ('inventory-zero', 'observation-short') else
                'finished' if case in ('attached-mounted', 'attached-mounts-later', 'attached-in-window') or
                case in INVENTORY_RESULTS else 'injected')
    assert state['registered'] == 1 and state['terminal'] == expected, (case, state)
    if expected in ('injected', 'finished') and case not in INVENTORY_RESULTS:
        assert state.get('opened') is False, (case, 'the launcher did not look for /input/observation')
    if case in INVENTORY_RESULTS:
        assert state['waits'] == 2 and bytes.fromhex(state['finished']).startswith(INVENTORY_RESULTS[case]), (case, state)
        inventory = decode(bytes.fromhex(state['finished']))
        assert not failures(inventory), (case, inventory)
        if case == 'inventory-attached':
            hub, keyboard, serial = inventory['devices']
            assert serial['route'] == 3 and inventory['serial_mounted']
            assert inventory['first_power_refusals'] == [dict(port=1, declared_ma=150), dict(port=4, declared_ma=510)]
            root = inventory['root_hub']
            assert root['last_connected'] == keyboard['route']
            assert root['connected_ports'] == [1, 2, 3] and root['fixed_ports'] == [1]
            assert root['port_declared_ma'] == [None, 0, 100, None]
            assert root['declared_ma'] == 50 and root['controller_ma'] == 80
            assert root['reserved_ma'] == 380 and root['root_ma'] == 500
            assert hub['device_class'] == 9 and hub['route'] == 0
            assert keyboard['route'] == 2 and keyboard['product_id'] == 2 and inventory['keyboard_mounted']
            assert failures({**inventory, 'max_ports': 3})
            assert failures({**inventory, 'max_slots': 63})
        else:
            assert not inventory['devices'] and not inventory['keyboard_mounted'] and not inventory['serial_mounted']
            assert inventory['last_cc'] == ['Rd', 'Ra'] and inventory['typec_restarts'] == ['classification']
    elif expected == 'finished':
        size = image.sizes['a733_usb2_device_report']
        header = bytes([1, 1, DEVICE_ID, 0]) + (0x31a).to_bytes(4, 'little')
        assert state['finished'] == (header + ESP32.ljust(size, b'\0')).hex(), (case, state)
    if case == 'attached-no-mount':
        assert state['report_limit'] == 4000000, state
        assert state['detail'] == 0x792 | DEVICE_ID << 16 and state['value'] == HOST_STATE, (case, state)
    elif expected == 'injected':
        assert state['window'] == 1000000, (case, state)
        cc_bits = cc[0] | cc[1] << 2 | cc[2] << 4
        assert state['detail'] == 0x790 | DEVICE_ID << 16 | cc_bits << 24 and state['value'] == PACKED[case], (case, state)
    assert get(board + image.layouts['board_application']['result']) == 0, 'No fabricated attachment'
    rows.append({'case': case, 'passed': True, **state})

result = {'image': str(args.image), 'sha256': hashlib.sha256(args.image.read_bytes()).hexdigest(),
          'physical_access': False, 'scope': __doc__, 'cases': rows, 'passed': True}
(args.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
print(f'PASS linked empty-port application entry: {len(rows)} cases')
