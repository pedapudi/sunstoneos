#!/usr/bin/env python3
"""Execute the linked application launcher and empty-port diagnostic.

The scheduler, clock and board liveness are modeled. The image's main_entry,
ss_live, grant/readiness checks, run fact, checkpoint predicate,
application grant check, the launcher's one-second owner wake measurement and
its attached-port report execute. The model's owners wake a fixed number of
times during the window; the failure value must carry exactly those counts,
saturated, and the detail the FUSB302 Device ID. With an attachment, the
launcher must finish with the host task's port report exactly, or fail 0x792
with the host state once three seconds pass without a mount. No USB device or
register is accessed.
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
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP
from inventory import decode, failures

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--image', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
args = parser.parse_args()
SESSION_END_US = 60000000 - 10000   # the launcher's limit: the model's session deadline less 10 ms (apps/os/application.c)
args.output.mkdir(parents=True, exist_ok=False)
image = Image(args.image, {'board_application', 'a733_board_session', 'ss_grant', 'ss_span', 'a733_typec_native', 'a733_typec',
                           'a733_usb2_device_report'})
rows = []
cases = ['ready', 'no-checkpoints', 'host-only', 'typec-only', 'extra-checkpoint',
         'unprepared', 'usb-device-not-ready', 'usb-device-ready', 'ready-after-wake', 'expired-wait',
         'board-dead', 'deadline-registration-failed', 'expired-checkpoint-pending',
         'expired-checkpoint-ready', 'board-lost-checkpoint-ready', 'tick-polling', 'window-board-lost',
         'attached-mounted', 'attached-mounts-later', 'attached-no-mount', 'cc-rd-ra', 'attached-in-window',
         'inventory-empty', 'inventory-attached', 'inventory-over-budget']
ATTACHED = ('attached-mounted', 'attached-mounts-later', 'attached-no-mount')
INVENTORY_RESULTS = {
    'inventory-empty': struct.pack('<14I', 1, 0, 0, 0, 0, 0, 0, 0, 0, 127, 31, 508, 128, 0),
    'inventory-attached': struct.pack('<15I8B', 1, 3, 0x31a, 64, 2, 64, 1, 3, 641, 127, 31, 508, 128, 1,
                                     0, 1, 1, 1, 0, 0x40, 0x30, 0x3a, 0x10),
}
HOST_STATE = 0x00812361
# One ESP32-S3 USB-Serial/JTAG record: full speed, CDC comm (2), CDC data (10) and vendor (255) interfaces.
ESP32 = (bytes([1, 1, 0, 3]) + (7).to_bytes(4, 'little') + bytes.fromhex('120100020ef0014040303a1001010001020301') +
         bytes([2, 10, 255, 0, 0, 0, 0, 0]))
# Owner wakes the model adds during the window (Type-C, power, host), and the failure value they must produce.
WAKES = {'ready': (0, 0, 0), 'tick-polling': (1000, 1000, 20000), 'window-board-lost': (0, 0, 0), 'cc-rd-ra': (0, 0, 0),
         'attached-in-window': (0, 0, 0)}
# The provider's last classification as the launcher must report it in detail bits 29:24: CC1 Rd, CC2 Ra, no candidate.
CC = {'cc-rd-ra': (1, 2, 0)}
PACKED = {'ready': 0, 'cc-rd-ra': 0, 'tick-polling': 255 | 255 << 8 | 20000 << 16}
DEVICE_ID = 0x81
for case in cases:
    u = machine()
    u.mem_map(0x41000000, 0x1200000)
    u.mem_map(0x80000000, 0x20000)
    for address, data in image.parts:
        if data:
            u.mem_write(address, data)

    def put(address, value, size=4):
        u.mem_write(address, int(value).to_bytes(size, 'little'))

    def get(address, size=4):
        return int.from_bytes(u.mem_read(address, size), 'little')

    def local(name):
        return image.address(name, '/apps/os/application.c')

    grant = local('grant')
    board = image.address('board')
    session = board + image.layouts['board_application']['session']
    # The OS's session deadline lies beyond every counter value; the model's 60 s stands for it, so that the launcher's
    # waits bounded by it (less 10 ms, SESSION_END_US) can be driven past it.
    put(session + image.layouts['a733_board_session']['deadline_us'], 60000000, 8)
    usb_device = case in ('usb-device-not-ready', 'usb-device-ready', 'ready-after-wake', 'expired-wait')
    put(grant + image.layouts['ss_grant']['devices'], (1 << 1) | ((1 << 9) if usb_device else 0))
    put(local('prepared'), case != 'unprepared')
    # Keyboard-only sessions omit USB0, so readiness stays zero throughout.
    # Synthetic USB-device grants test the helper, then fail the app's exact grant check.
    put(local('usb_ready'), case == 'usb-device-ready')
    checkpoints = {'no-checkpoints': 0, 'host-only': 1, 'typec-only': 2, 'extra-checkpoint': 7,
                   'expired-checkpoint-pending': 0, 'attached-mounted': 13, 'attached-mounts-later': 5,
                   'attached-no-mount': 5}.get(case, 3)
    if case == 'extra-checkpoint':
        checkpoints = 9  # a mount bit without a started controller is not ready
    checkpoint_address = image.address('usb_failure_checkpoints', '/apps/os/client.c')
    report = image.address('port_report', '/apps/os/client.c')
    record = ESP32[8:]
    put(report, 1, 1)
    put(report + 1, 1, 1)
    put(report + 2, DEVICE_ID, 1)
    put(report + 4, 0x31a, 4)
    u.mem_write(report + 8, record)
    run_fact = 0x80010000
    put(run_fact, 256, 8)                       # struct ss_run_fact: the result's size
    put(checkpoint_address, checkpoints)
    input_fact = 0
    if case.startswith('inventory-'):
        spans, data, input_fact = 0x80010100, 0x80010140, 0x80010180
        payload = struct.pack('<I', SESSION_END_US if case == 'inventory-over-budget' else 2000000)
        u.mem_write(data, payload)
        u.mem_write(input_fact, struct.pack('<QQ', data, len(payload)) + hashlib.sha256(payload).digest())
        put(spans + image.layouts['ss_span']['base'], data, 8)
        put(spans + image.layouts['ss_span']['bytes'], len(payload), 8)
        put(grant + image.layouts['ss_grant']['regions'], spans, 8)
        put(grant + image.layouts['ss_grant']['region_count'], 1)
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
    names = ['board_service_deadline_register', 'board_live', 'ss_progress', 'a733_smp_counter',
             'os_session_inputs', 'os_session_run', 'application_wait_event', 'vTaskDelay', 'ss_fail',
             'ss_fail_value', 'ss_finish', 'os_usb_host_state', 'sunstone_crumb']
    # sunstone_crumb is inline in some builds (include/sunstone_crumb.h), with no symbol to hook.
    hooks = {image.address(name): name for name in names if name in image.symbols}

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
        elif name == 'board_live':
            state['board_checks'] += 1
            ret(case != 'board-dead' and not state.get('board_lost') and
                not (case == 'board-lost-checkpoint-ready' and state['board_checks'] >= 2))
        elif name in ('ss_progress', 'sunstone_crumb'):
            ret()
        elif name == 'a733_smp_counter':
            state['counter_reads'] += 1
            # A ready checkpoint does not read the clock (application_wait_for); the window that would end past the
            # session's deadline fails before it starts (usb_empty_measure).
            if case == 'expired-checkpoint-ready':
                state['clock_us'] = SESSION_END_US
            ret(state['clock_us'] * 24)
        elif name == 'os_session_inputs':
            put(arg, bool(input_fact))
            ret(input_fact)
        elif name == 'os_session_run':
            ret(run_fact)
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
            elif case == 'expired-checkpoint-pending':
                # The checkpoint wait (application_wait_for) returns after the session's deadline has passed.
                state['clock_us'] = SESSION_END_US
                ret(1)
            elif case == 'ready-after-wake':
                put(local('usb_ready'), 1)
                ret()
            elif case == 'expired-wait':
                state['clock_us'] = SESSION_END_US
                ret()
            else:
                stop('readiness-wait')
        elif name == 'vTaskDelay':
            assert arg == 1
            state['delays'] += 1
            if case == 'expired-checkpoint-pending':
                ret()
            else:
                stop('checkpoint-wait')
        elif name == 'ss_fail':
            stop(f'failure-{arg:x}')
        elif name == 'ss_fail_value':
            state['detail'] = arg
            state['value'] = uc.reg_read(UC_ARM64_REG_X1)
            stop('injected')

    hook_addresses(u, hooks, hook)
    u.reg_write(UC_ARM64_REG_SP, 0x8001f000)
    u.reg_write(UC_ARM64_REG_LR, 0x80000000)
    u.emu_start(local('main_entry'), 0x80000000, count=100000)
    expected = ('readiness-wait' if case in ('unprepared', 'usb-device-not-ready') else
                'checkpoint-wait' if case in ('no-checkpoints', 'host-only', 'typec-only', 'extra-checkpoint') else
                'failure-750' if case in ('board-dead', 'expired-wait', 'expired-checkpoint-pending',
                                        'expired-checkpoint-ready', 'board-lost-checkpoint-ready', 'window-board-lost') else
                'failure-756' if case == 'deadline-registration-failed' else
                'failure-791' if case in ('usb-device-ready', 'ready-after-wake') else
                'failure-795' if case == 'inventory-over-budget' else
                'finished' if case in ('attached-mounted', 'attached-mounts-later', 'attached-in-window') or
                case in INVENTORY_RESULTS else 'injected')
    assert state['registered'] == 1 and state['terminal'] == expected, (case, state)
    if case in INVENTORY_RESULTS:
        assert state['waits'] == 2 and state['finished'] == INVENTORY_RESULTS[case].hex(), (case, state)
        inventory = decode(bytes.fromhex(state['finished']))
        assert not failures(inventory), (case, inventory)
        if case == 'inventory-attached':
            assert inventory['devices'][0]['product_id'] == 0x103a
            assert failures({**inventory, 'max_ports': 3})
            assert failures({**inventory, 'max_slots': 63})
    elif expected == 'finished':
        # The record ends with six 6-byte endpoint entries, padded to the structure's 4-byte alignment.
        size = (image.layouts['a733_usb2_device_report']['endpoint'] + 36 + 3) & ~3
        header = bytes([1, 1, DEVICE_ID, 0]) + (0x31a).to_bytes(4, 'little')
        assert state['finished'] == (header + record + bytes(size - len(record))).hex(), (case, state)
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
