#!/usr/bin/env python3
"""Execute grant-controlled USB0 task creation and application readiness.

Session admission, scheduler storage and task allocation, pins, PMIC/GPU binding and power-domain
construction are modeled. The linked board start, native provider binding,
application readiness and service health selection execute. No hardware access.
"""
import argparse
import importlib.util
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

from elftools.elf.elffile import ELFFile
from unicorn.arm64_const import UC_ARM64_REG_SP
from harness import Image

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['{elf:resident-stop}', '--out', '{output}']]
CHECK_INPUTS = ['apps/os/main.patch', 'apps/os/application.c', 'apps/os/session.c',
                'apps/os/services.c', 'apps/os/os-services.h', 'apps/os/image-tables.c', 'platform/a733/native_usb.c',
                'include/sunstone_app.h', 'include/a733_native_usb.h', 'apps/os/grants.c',
                'tools/session.py', 'checks/resident-linked.py', 'apps/board/main.c',
                'apps/board/application.h', 'apps/os/start.c', 'apps/os/large.c']
spec = importlib.util.spec_from_file_location('resident_linked', ROOT / 'checks/resident-linked.py')
linked = importlib.util.module_from_spec(spec)
spec.loader.exec_module(linked)
USB0_GRANT, USB_DEVICE = 1 << 6, 1 << 9


def provider_capacities(path):
    declarations = {'board_rail_holders': 'os-image/main.c', 'board_clock_holders': 'os-image/main.c',
                    'pck_clients': 'apps/os/image-tables.c'}
    capacities = {}
    with path.open('rb') as stream:
        for unit in ELFFile(stream).get_dwarf_info().iter_CUs():
            source = unit.get_top_DIE().attributes['DW_AT_name'].value.decode()
            if not source.endswith(tuple(declarations.values())):
                continue
            for die in unit.iter_DIEs():
                name = die.attributes.get('DW_AT_name')
                if die.tag != 'DW_TAG_variable' or not name or name.value.decode() not in declarations:
                    continue
                name = name.value.decode()
                if source.endswith(declarations[name]):
                    array = die.get_DIE_from_attribute('DW_AT_type')
                    (extent,) = array.iter_children()
                    capacities[name] = int(extent.attributes['DW_AT_count'].value)
    assert set(capacities) == set(declarations), capacities
    return capacities


class Boot(linked.Model):
    def __init__(self, image, layout, grant, lifetime, capacities):
        super().__init__(image, layout)
        self.lifetime(lifetime, None, lifetime)
        self.created, self.usb_initializations, self.binds = [], 0, []
        self.capacities, self.provider_initializations = capacities, 0
        self.stack_top = self.u64(layout.address('system_stack_top', 'apps/os/large.c'))
        self.pending_stack = None
        self.put32(layout.address('granted_word', 'apps/os/grants.c'), 0x80000000 | grant)
        self.put32(self.session + layout.layouts['os_session']['granted'], grant)
        runtime = self.s['a733_cached_runtime']
        self.put64(runtime + layout.layouts['a733_cached_runtime']['startup_deadline'], 24000000)
        self.put64(runtime + layout.layouts['a733_cached_runtime']['diagnostic_deadline'], (1 << 64) - 1)
        self.hooks.update({self.s[name]: lambda: 1 for name in
                          ('a733_smp_device_preparation_admitted', 'a733_board_session_valid',
                           'board_application_pins', 'a733_pmic_native_init', 'a733_pmic_init',
                           'a733_gpu_resources_native_use_pmic', 'a733_power_domains_native_init',
                           'a733_power_domains_init', 'os_scheduler_tasks_prepare', 'board_application_start')})
        self.hooks[self.s['board_session_snapshot']] = lambda: self.session
        self.hooks[self.s['vTaskCoreAffinitySet']] = lambda: 0
        self.hooks[self.s['a733_native_usb_init_clients']] = self.native_init
        self.hooks[self.s['a733_usb_platform_init']] = self.usb_init
        self.hooks[self.s['os_guarded_task_stack']] = self.stack
        self.hooks[self.s['xTaskCreateStatic']] = self.create

    def arg(self, n):
        return self.uc.reg_read(linked.prior.fault.REGS[n])

    def stack(self):
        words = self.arg(0)
        assert words and self.pending_stack is None
        # AArch64 stacks use 64-bit words and a 4 KiB guard below the mapped extent.
        size = (words * 8 + 4095) & ~4095
        base = self.stack_top - size
        self.uc.mem_map(base, size)
        self.stack_top = base - 4096
        self.pending_stack = (words, base)
        return base

    def create(self):
        assert self.pending_stack == (self.arg(2), self.arg(5))
        self.pending_stack = None
        p = self.arg(1)
        name = bytes(self.uc.mem_read(p, 32)).split(b'\0')[0].decode()
        self.created.append(name)
        return 0x41e00000 + 256 * len(self.created)

    def native_init(self):
        layouts = self.layout.layouts
        shared = self.layout.address('providers') + layouts['board_provider']['shared']
        rails = self.layout.address('board_rail_holders', 'os-image/main.c')
        clocks = self.layout.address('board_clock_holders', 'os-image/main.c')
        assert self.arg(0) == shared
        assert (self.arg(5), self.arg(6)) == (rails, self.capacities['board_rail_holders'])
        assert self.arg(7) == clocks
        # AAPCS64 puts arguments nine onward on the stack. With no USB2 or
        # NPU grant, the resident composition registers two PCK clients: the
        # GPU queue's (OS_GPU_CLIENT, in every image) and G2D's, which takes
        # the lowest free id.
        stack = self.uc.reg_read(UC_ARM64_REG_SP)
        assert self.u32(stack) == self.capacities['board_clock_holders']
        clients = self.layout.address('pck_clients', 'apps/os/image-tables.c')
        assert self.u64(stack + 8) == clients
        assert self.u64(stack + 16) == 2 <= self.capacities['pck_clients']
        record = layouts['a733_gpu_resource_client']
        assert self.u32(clients + record['id']) == 7
        assert self.u32(clients + self.layout.sizes['a733_gpu_resource_client'] + record['id']) == 0
        self.provider_initializations += 1
        self.put32(shared + layouts['a733_native_usb']['used'], 1)
        return 1

    def usb_init(self):
        self.usb_initializations += 1
        return 1

    def code(self, uc, address, size, unused):
        if address == self.s['platform_panic']:
            raise AssertionError(('unexpected startup panic', self.arg(1)))
        if address == self.s['a733_native_usb_bind']:
            self.binds.append((self.arg(1), self.arg(2)))
        if address == self.s['vTaskStartScheduler']:
            self.stop = 'scheduler-start'
            uc.emu_stop()
            return
        super().code(uc, address, size, unused)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    names = {'board_application', 'a733_board_session', 'os_session', 'board_provider',
             'a733_native_usb', 'a733_gpu_resource_client', 'a733_cached_runtime', 'ss_grant', 'ss_application'}
    layout, rows = Image(args.elf, names), []
    image = linked.prior.fault.Image(args.elf)
    capacities = provider_capacities(args.elf)
    # Use the real producer for framing, facts, input records and CPU grant.
    # A resident image routes the USB0 interrupt (apps/os/image-tables.c), so admission grants the USB device without any
    # application setting (apps/os/session.c); the grant bit is the only mutation.
    produced = args.out / ('produced-session-' + hashlib.sha256(args.elf.read_bytes()).hexdigest()[:16])
    if not produced.exists():
        data = args.out / 'input.bin'
        data.write_bytes(b'USB0 grant fixture\n')
        done = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/session.py'), 'build',
                               str(args.elf), '--out', str(produced), '--clock-grant',
                               '--input', str(data)], capture_output=True, text=True)
        assert done.returncode == 0, done.stderr
    raw = (produced / 'template/session.bin').read_bytes()
    for granted in (False, True):
        m = linked.Model(image, layout)
        wire = bytearray(raw)
        struct.pack_into('<I', wire, 592 + 24, USB_DEVICE if granted else 0)
        m.uc.mem_write(0x41f00000, bytes(wire))
        admitted = m.call(0, 'os_session_decode_why',
                          (0x41f00000, len(wire), 0x42100000, 0x42101000), budget=500000)
        assert admitted, (granted, m.u32(0x42101000))
        actual = m.u32(0x42100000 + layout.layouts['os_session']['granted'])
        # USB0 serves on every boot (apps/os/session.c); the USB device bit grants only the application's requests.
        assert actual & USB0_GRANT
        rows.append({'case': 'native-session-decode', 'granted': granted, 'admitted': bool(admitted)})
    m = linked.Model(image, layout)
    # The returning lifetime serves USB0 too: its stop resets the board, so no shutdown of the owner is needed.
    assert m.call(0, 'os_composition_refused', (USB0_GRANT, 3)) == 0
    assert m.call(0, 'os_composition_refused', (USB0_GRANT, 2)) == 0
    rows.append({'case': 'usb0-in-every-lifetime'})
    for lifetime in (2, 3):
        for grant in (0, USB0_GRANT):
            m = Boot(image, layout, grant, lifetime, capacities)
            m.call(0, 'a733_smp_diagnostic_start', budget=500000)
            assert m.stop == 'scheduler-start'
            assert m.pending_stack is None
            assert ('board-usb0' in m.created) == bool(grant), (lifetime, grant, m.created)
            assert {'board-pmic', 'board-watchdog'} <= set(m.created)
            assert m.provider_initializations == 1
            assert m.usb_initializations == bool(grant), (grant, m.usb_initializations)
            assert len(m.binds) == 1 and bool(m.binds[0][1]) == bool(grant)
            # The real binding stays one-shot even without a USB owner.
            assert m.call(0, 'a733_native_usb_bind',
                          (layout.address('providers'), m.binds[0][0], m.binds[0][1])) == 0
            assert not any(0x04100000 <= a < 0x04200000 for _, a, _ in m.loads)
            assert not any(0x04100000 <= a < 0x04200000 or 0x02003300 <= a < 0x02003344
                           for _, a, _, _ in m.writes)
            rows.append({'case': 'task-selection', 'lifetime': lifetime, 'grant': bool(grant),
                         'tasks': m.created, 'usb_initializations': m.usb_initializations})
    # Exercise actual ss_live with an admitted application and no USB-ready
    # publication. Only the USB0 device grant requires that publication.
    for device in (0, USB_DEVICE):
        m = linked.Model(image, layout)
        m.put32(m.finished, 0)
        m.put32(layout.address('prepared', 'apps/os/application.c'), 1)
        grant = layout.address('grant', 'apps/os/application.c')
        m.put32(grant + layout.layouts['ss_grant']['devices'], device)
        board = layout.address('board', 'os-image/main.c')
        m.put32(board + layout.layouts['board_application']['result'], 3)
        assert m.call(0, 'ss_live') == (0 if device else 1)
        m.call(0, 'os_application_usb_ready')
        assert m.call(0, 'ss_live') == 1
        rows.append({'case': 'readiness', 'usb_device': bool(device)})
    # A silent absent USB0 owner must not prevent resident renewal.
    m = linked.Model(image, layout)
    seen = layout.address('seen', 'apps/os/services.c')
    m.put64(seen + 8, 0)
    # Renewal goes on, and the finished application's completion requests the DEADLINE stop (power-plan D2).
    assert m.call(0, 'board_resident_renew', (0, 4 * 24000000)) == 1
    assert m.call(0, 'os_stop_requested') and m.u32(layout.address('target', 'apps/os/cpu-return.c')) == linked.DEADLINE
    rows.append({'case': 'ungranted-usb0-not-supervised'})
    (args.out / 'results.json').write_text(json.dumps({'physical_access': False, 'provider_capacities': capacities,
                                                        'cases': rows}, indent=2) + '\n')
    print('PASS %d linked USB0 grant cases; no device access' % len(rows))


if __name__ == '__main__':
    main()
