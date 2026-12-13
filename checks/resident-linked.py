#!/usr/bin/env python3
"""Execute resident completion through the linked supervisor, stop routine, exit hook and vectors.

Service timestamps, the admitted session, PMIC replies and Type-C cleanup are
modeled inputs. USB0 startup, application success, supervision, the DEADLINE
stop (power-plan D2), failure recording and EL3 stop code execute. The other
tasks do not run, so the stop's owners and secondary cores meet their bounds
rather than finish.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import struct

from elftools.elf.elffile import ELFFile
from harness import Image

ROOT = Path(__file__).resolve().parents[1]
# The DEADLINE stop's LAST word, stage 0x0111 and status 6 in bits 31:12, target 4 in bits 2:0 (apps/os/cpu-return.h).
STOP_LAST, DEADLINE, UNPARKED = 0x01116, 4, 0x20
# Supervisor passes for a stop: six classes and the park at the shared 3 s bound, the reply drain's 2 s, at PASS_US each,
# with margin; and the instruction budget they take.
STOP_PASSES, STOP_BUDGET = 80, 40000000
GATE_RUNS = [['{elf:resident-stop}', '--out', '{output}']]
CHECK_INPUTS = ['apps/os/application.c', 'apps/os/main.patch', 'apps/os/services.c',
                'apps/os/boot.patch', 'apps/os/vectors.patch', 'apps/os/sealed-lifetime.h',
                'apps/os/usb0.c', 'apps/board/usb0_service.h', 'platform/a733/native_usb.c',
                'include/sunstone_usb0_stop.h', 'tools/a733-crumbs.py']
spec = importlib.util.spec_from_file_location('resident_trace', ROOT / 'checks/el3-stop-trace.py')
trace = importlib.util.module_from_spec(spec)
spec.loader.exec_module(trace)
prior = trace.prior
spec = importlib.util.spec_from_file_location('resident_crumbs', ROOT / 'tools/a733-crumbs.py')
crumbs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(crumbs)


class Model(trace.Trace):
    def __init__(self, image, layout):
        super().__init__(image)
        self.layout = layout
        self.lifetime(2, None, 2)
        self.el3_ready(True)
        self.reg[0]['currentel'] = 4
        board = layout.address('board', 'os-image/main.c')
        bf, sf = layout.layouts['board_application'], layout.layouts['a733_board_session']
        self.put64(board + bf['live_until'], ((1 << 64) - 1) // 24)
        self.put64(board + bf['session'] + sf['deadline_us'], ((1 << 64) - 1) // 24)
        self.put32(board + bf['session'] + sf['workload'], 2)
        self.session = self.s['__os_sealed_payload']
        self.put32(self.session + layout.layouts['os_session']['board'] + sf['workload'], 2)
        self.put32(self.session + layout.layouts['os_session']['granted'], 0)
        self.put32(layout.address('granted_word', 'apps/os/grants.c'), 0x80000000)
        seen = layout.address('seen', 'apps/os/services.c')
        with image.path.open('rb') as stream:
            count = next(s['st_size'] // 8 for s in ELFFile(stream).get_section_by_name('.symtab').iter_symbols()
                         if s.name == 'seen' and s['st_value'] == seen)
        self.uc.mem_write(seen, struct.pack('<%dQ' % count, *([1] * count)))
        self.finished = layout.address('finished', 'apps/os/application.c')
        self.put32(self.finished, 1)
        self.passes = 0     # supervisor passes to run on past the first; each advances the counter by PASS_US
        # The record admission publishes (os_result_memory, apps/os/application.c); the model places it on the fixed record.
        self.put64(layout.address('published', 'apps/os/application.c'), self.s['ss_result_record'])
        self.put64(self.s['ss_result_record'] + 40, 1)
        self.put32(0x02050014, 0x41)
        self.hooks = {self.s['os_session_admitted']: lambda: self.session,
                      self.s['a733_typec_revoke']: lambda: 1,
                      # The supervisor's precise observation deadline (apps/os/supervisor-wait.c) is
                      # outside this model; each case decides on its first pass.
                      self.s['os_supervisor_wait_init']: lambda: 1,
                      # WDT0's restart (apps/os/watchdog.c) needs the maintenance task and the platform lock, which
                      # this model does not run; renewal's other conditions execute.
                      self.s['os_watchdog_reload']: lambda: 1}

    PASS_US = 500000

    def code(self, uc, address, size, unused):
        if address == self.s['os_supervisor_wait_next']:
            # A pass that does not stop renewal waits for its next observation: the case ends there, or the model
            # returns from the wait PASS_US later for the next pass.
            if self.passes > 0:
                self.passes -= 1
                self.time += self.PASS_US * 24
                uc.reg_write(prior.fault.REGS[0], 0)
                uc.reg_write(prior.UC_ARM64_REG_PC, uc.reg_read(prior.UC_ARM64_REG_LR))
                return
            self.stop = 'observation-wait'
            uc.emu_stop()
            return
        if address in self.hooks:
            uc.reg_write(prior.fault.REGS[0], self.hooks[address]())
            uc.reg_write(prior.UC_ARM64_REG_PC, uc.reg_read(prior.UC_ARM64_REG_LR))
            return
        instruction = self.image.insn(uc, address).mnemonic
        if instruction == 'svc':
            super().code(uc, address, size, unused)
            mode = getattr(self, 'svc_mode', 5)
            self.set('spsr_el1', mode)
            uc.reg_write(prior.UC_ARM64_REG_PC,
                         self.s['a733_cached_el1_vectors'] + (4 if mode == 5 else 0) * 128)
            return
        if instruction == 'smc':
            self.reg[self.core]['currentel'] = 12
        super().code(uc, address, size, unused)


class USBModel(Model):
    """Execute the owner with a modeled PMIC result, before USB MMIO starts.

    The two replies deliberately fail different predicates of native_usb_step.
    They establish what the retained record distinguishes, not which physical
    predicate failed in entry 1794468954726206112-8d88da24.
    """

    def __init__(self, image, layout, result):
        super().__init__(image, layout)
        nf = layout.layouts['a733_native_usb']
        provider = layout.address('providers') + layout.layouts['board_provider']['shared']
        self.put64(provider + nf['live'], self.s['board_live'])
        self.put32(provider + nf['pmic_ready'], 1)
        self.put32(provider + nf['usb_step'], 3)
        self.put32(self.finished, 0)
        self.put32(self.session + layout.layouts['os_session']['granted'], 1 << 6)
        self.put32(layout.address('granted_word', 'apps/os/grants.c'), 0x80000040)
        self.reg[1]['currentel'] = 4
        self.svc_mode = 4  # The retained physical owner runs at EL1t, using SP_EL0.
        self.hooks[self.s['a733_pmic_result']] = lambda: result
        # The owner registers its precise-wait slot before startup (apps/os/usb0-wait.h); the kernel slots are not modeled.
        self.hooks[self.s['board_service_deadline_register']] = lambda: 1

    def code(self, uc, address, size, unused):
        if address == self.s['vTaskSuspend']:
            self.stop = 'usb-suspended'
            uc.emu_stop()
            return
        super().code(uc, address, size, unused)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    layout = Image(args.elf, {'board_application', 'a733_board_session', 'os_session',
                              'board_provider', 'a733_native_usb'})
    image = prior.fault.Image(args.elf)
    rows = []
    for status in (1, 2):
        m = Model(image, layout)
        m.put64(m.s['ss_result_record'] + 40, status)
        assert m.call(0, 'os_application_succeeded') == (status == 1)
        m.put32(m.finished, 0)
        assert m.call(0, 'os_application_succeeded') == 0
        rows.append('application-result-%d' % status)
    supervisor = layout.address('supervise', 'os-image/main.c')
    for kind in ('completion', 'board-failure-before', 'board-failure-after', 'fault'):
        m = Model(image, layout)
        if kind == 'board-failure-before':
            m.call(0, 'board_fail_at', (0x5123, 9, 0x41001234))
        if kind == 'fault':
            m.put64(m.s['a733_fault_pending'], 1)
        if kind == 'board-failure-after':
            # The completion requests the DEADLINE stop; a failure after it ends the session as a failure.
            assert m.call(0, 'board_resident_renew', (0, 4 * 24000000)) == 1
            assert m.call(0, 'os_stop_requested') and m.u32(layout.address('target', 'apps/os/cpu-return.c')) == DEADLINE
            m.call(0, 'board_fail_at', (0x5123, 9, 0x41001234))
        m.s['resident_supervisor'] = supervisor
        m.passes = STOP_PASSES
        m.call(0, 'resident_supervisor', budget=STOP_BUDGET)
        last, fault = m.u32(0x07090104), m.u32(0x07090110)
        if kind == 'completion':
            # The completed application's session ends through the DEADLINE stop: EL3 writes LAST, GP2 and resets.
            assert m.stop == 'system-reset' and not fault, (m.stop, hex(last), hex(fault))
            # No owner overran or faulted; cores 1-7 do not run in this model, so the record flags them unparked.
            assert last >> 12 == STOP_LAST and last & 0xfff == DEADLINE | UNPARKED, hex(last)
            assert m.u32(0x07090108) == 0x5aa5a55a
            rows.append('completion-deadline-stop-detail-%x' % (last & 0xfff))
            continue
        assert m.stop == 'park', (kind, m.stop)
        assert last >> 12 != STOP_LAST or fault, (kind, hex(last), hex(fault))
        assert not any(0x02050000 <= a < 0x02051000 for _, a, _, _ in m.writes)
        rows.append(kind)
    build = args.elf.resolve().parent
    generated = (build / 'os-image/main.c').read_text()
    # Every board task but USB2 with its interrupt, the supervisor (index 7) among them, is moved to core 0 before the start;
    # the radio owner (index 5), the network owner, goes to its interrupt's core, A733_SMP_NETWORK_CORE, which is core 0 unless
    # the build dedicates a core to it (include/a733_smp_placement.h).
    assert ('#ifdef SUNSTONE_BOARD_USB2_IRQ\n        if(i!=4)\n#endif\n'
            '        vTaskCoreAffinitySet(board.handles[i],i==5?1u<<A733_SMP_NETWORK_CORE:1u);') in generated
    rows.append('generated-supervisor-core-zero')
    for seconds in (13.8148, 17, 67):
        m = Model(image, layout)
        m.time = int(seconds * 24000000)
        assert m.call(1, 'board_live') == 1
        rows.append('resident-live-at-%gs' % seconds)
    usb_records = []
    for cause, result in (('pmic-invalid', 5), ('snapshot-invalid', 2)):
        m = USBModel(image, layout, result)
        m.time = int(13.8148 * 24000000)
        assert m.call(1, 'board_usb0_task') == 0
        assert m.stop == 'usb-suspended'
        assert m.u64(m.s['a733_fault_pending']) == 0
        # The reason and underlying provider result survive the common stop.
        record = {key: m.u32(address) for key, address in
                  (('fault', 0x07090110), ('esr', 0x07090114),
                   ('elr', 0x07090118), ('far', 0x0709011c))}
        assert record['fault'] == 0xfa1b0400 and record['far'] == result
        assert record['esr'] & 0xffff == 0xb007 and record['esr'] >> 16 & 0x7fff == 3
        m.call(0, 'resident_supervisor')
        assert m.stop == 'park' and m.u32(0x07090104) == 0x01115fff
        usb_records.append({'cause': cause, 'record': record, 'stop': '0x01115fff'})
        rows.append(cause)
    assert usb_records[0]['record'] != usb_records[1]['record']
    reason_records = []
    for entry, arguments, reason, result in (
            ('a733_usb_poll_enable', (0,), 2, 0),
            ('a733_usb_prepare', (), 1, 0xffffffff),
            ('board_usb0_provider_fail', (0,), 23, 0)):
        m = USBModel(image, layout, 2)
        if entry == 'a733_usb_poll_enable':
            m.put32(layout.address('board', 'os-image/main.c') + layout.layouts['board_application']['fatal'], 1)
        if entry == 'a733_usb_prepare':
            m.hooks[m.s['a733_native_usb_health']] = lambda: 0xffffffff
        m.call(1, entry, arguments)
        assert m.stop == 'usb-suspended'
        site = m.u32(0x07090114)
        assert site & 0xffff == 0xb000 | reason and m.u32(0x0709011c) == result
        record = {key: m.u32(0x07090000 + offset) for key, offset in crumbs.WORDS.items()}
        decoded = crumbs.board_failure(record, crumbs.header()[0], None)
        assert decoded['usb0_guard'] == crumbs.USB0_REASONS[reason]
        assert decoded['provider_result'] == (result if result < 0x80000000 else result - (1 << 32))
        reason_records.append(site & 0xfff)
        rows.append('guard-refusal-' + entry)
    assert len(set(reason_records)) == 3
    # A device-stack assertion follows a request the host can send (an invalid request type, endpoint or configuration
    # index, TinyUSB device/usbd.c): the call fails, TinyUSB stalls the request, and the OS serves on (apps/os/usb0.c).
    m = USBModel(image, layout, 2)
    m.call(1, 'a733_usb_assert')
    assert m.stop == 'return' and not m.u32(0x07090110) and not m.u32(0x07090114), (m.stop, hex(m.u32(0x07090114)))
    assert m.u64(m.s['a733_fault_pending']) == 0
    rows.append('device-stack-assertion-serves-on')
    (args.out / 'results.json').write_text(json.dumps(
        {'physical_access': False, 'cases': rows, 'usb_provider_records': usb_records,
         'forced_guard_codes': reason_records}, indent=2) + '\n')
    print('PASS %d linked resident cases; no device access' % len(rows))


if __name__ == '__main__':
    main()
