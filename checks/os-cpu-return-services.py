#!/usr/bin/env python3
"""Check that thermal shutdown follows device and CPU retirement, even during halt.

The linked supervisor handles a critical sample while halt waits for DMA.
The remaining cases step the registry directly through thermal and PMIC
shutdown. The model supplies DMA and clock completion, watchdog service,
the converter stop result, RTOS wake-ups and task-local pointers.
"""
import argparse
import hashlib
import importlib.util
from pathlib import Path
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP
from elf_image import Image
from harness import save
from quiesce import quiesce_class, halt_ceiling

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['{elf:ret-gpu}', '--out', '{output}']]
spec = importlib.util.spec_from_file_location('return_services_prior', ROOT / 'checks/cpu-runtime-qualification.py')
prior = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prior)


class Model(prior.Model):
    def __init__(self, image, layout):
        super().__init__(image)
        self.layout = layout
        for c in range(8):
            self.core = c
            self.reg[c].update(currentel=4, scr_el3=0x531, daif=0)
            self.set('tpidr_el1', c)
        self.core = 0
        self.events = []
        self.handles = []
        self.stop_result = 1
        self.thermal_context = None
        self.thermal_running = False
        self.mutex_held = False
        self.hooks = {}
        for name in ('vTaskEnterCritical', 'vTaskExitCritical', 'os_cpu_clock_step'):
            self.hooks[layout.address(name)] = lambda: 1
        self.hooks[layout.address('xQueueGetMutexHolder')] = lambda: int(self.mutex_held)
        self.hooks[layout.address('xTaskGetCurrentTaskHandle')] = lambda: 0x3000
        # Task handles stand in for scheduler TCBs. Native mutexes still acquire
        # and release their queue token, using these per-task ownership counts.
        self.mutex_counts = {}
        self.hooks[layout.address('pvTaskIncrementMutexHeldCount')] = self.take_mutex
        self.hooks[layout.address('xTaskPriorityDisinherit')] = self.give_mutex
        # Each modeled task's task-local pointers (the deadline runtime keeps its slot in one), keyed by the handle that
        # the model's xTaskGetCurrentTaskHandle returns at the time of the call.
        self.task_local = {}
        self.hooks[layout.address('pvTaskGetThreadLocalStoragePointer')] = self.task_local_get
        self.hooks[layout.address('vTaskSetThreadLocalStoragePointer')] = self.task_local_set
        self.hooks[layout.address('ths_stop', 'apps/os/thermal.c')] = self.thermal_stop
        self.hooks[layout.address('xTaskGenericNotify')] = self.notify
        self.hooks[layout.address('os_task_create_static_affinity_set')] = self.create
        self.hooks[layout.address('os_guarded_task_stack')] = self.task_stack
        self.stack_end = 0x500000000
        self.last_stack = 0
        self.hooks[layout.address('vTaskDelay')] = self.delay
        # The thermal owner blocks on its precise deadline (apps/os/thermal.c);
        # the modeled wait returns as a notification and yields like a delay.
        self.hooks[layout.address('sunstone_deadline_wait_until')] = self.deadline_wait
        self.board = layout.address('board', 'apps/os/main.c')
        self.shared = layout.address('providers') + layout.layouts['board_provider']['shared']
        self.pmic = self.shared + layout.layouts['a733_native_usb']['pmic']
        self.thermal = layout.address('thermal', 'apps/os/thermal.c')
        self.stop_target = layout.address('target', 'cpu-return.c')
        self.quiesce = {name: layout.address(name + '_quiesce') for name in ('clock', 'thermal', 'pmic', 'npu')}
        self.put32(layout.address('return_done', 'apps/os/cpu.c'), 1)
        board_fields = layout.layouts['board_application']
        self.put64(self.board + board_fields['handles'] + 8 * layout.enums['BOARD_SLOT_PMIC'], 0x1000)
        self.put32(self.pmic + layout.layouts['a733_pmic']['active'], 8)
        tf = layout.layouts['os_thermal_service']
        self.put64(self.thermal + tf['handle'], 0x3000)
        self.put32(self.thermal + tf['active'], 1)
        self.put64(self.thermal + tf['next_read'], 100000000)
        self.put64(self.thermal + tf['irq'], 0x03400000)
        self.put32(self.thermal + tf['irq'] + 8, 71)

    def task_stack(self):
        # This model starts after ledger admission. Supply the constructor
        # with new stack backing and leave the page below it unmapped.
        words = self.uc.reg_read(prior.fault.REGS[0])
        assert words > 0
        size = (words * 8 + 0xfff) & ~0xfff
        self.last_stack = self.stack_end + 0x1000
        self.uc.mem_map(self.last_stack, size)
        self.stack_end = self.last_stack + size
        return self.last_stack

    def create(self):
        # Model admission at the OS wrapper, which also takes a space tag.
        assert self.uc.reg_read(prior.fault.REGS[0]) == 0
        core = self.uc.reg_read(prior.fault.REGS[4])
        assert core == len(self.handles) + 1    # the terminals that park cores 1-7 at a stop's end
        assert self.u32(self.uc.reg_read(UC_ARM64_REG_SP)) == 1 << core
        assert self.uc.reg_read(prior.fault.REGS[6]) == self.last_stack
        self.handles.append(0x2000 + core)
        return self.handles[-1]

    def take_mutex(self):
        task = self.hooks[self.layout.address('xTaskGetCurrentTaskHandle')]()
        self.mutex_counts[task] = self.mutex_counts.get(task, 0) + 1
        return task

    def give_mutex(self):
        holder = self.uc.reg_read(prior.fault.REGS[0])
        if holder:  # the first give during static mutex creation has no holder
            assert holder == self.hooks[self.layout.address('xTaskGetCurrentTaskHandle')]()
            self.mutex_counts[holder] -= 1
            if not self.mutex_counts[holder]:
                del self.mutex_counts[holder]
        return 0  # no waiter inherited priority in this owner sequence

    def task_local_key(self):
        task = self.uc.reg_read(prior.fault.REGS[0]) or self.hooks[self.layout.address('xTaskGetCurrentTaskHandle')]()
        return task, self.uc.reg_read(prior.fault.REGS[1])

    def task_local_get(self):
        return self.task_local.get(self.task_local_key(), 0)

    def task_local_set(self):
        self.task_local[self.task_local_key()] = self.uc.reg_read(prior.fault.REGS[2])
        return 0

    def notify(self):
        self.events.append(('notify', self.uc.reg_read(prior.fault.REGS[0])))
        return 1

    def delay(self):
        self.time += 2400
        self.stop = 'yield'
        self.uc.emu_stop()
        return 0

    def deadline_wait(self):
        self.delay()
        return 0  # SUNSTONE_DEADLINE_NOTIFIED

    def q(self, name, field):
        return self.u32(self.quiesce[name] + self.layout.layouts['os_quiesce'][field])

    def register(self):
        # Every boot's start registers the PMIC owner and creates the terminals (os_cpu_return_start); the modeled
        # completed clock, the constructed thermal owner and the NPU, which registers its step at boot in every image
        # (os_npu_start), register their actual descriptors before any stop request.
        assert self.call(0, 'os_cpu_return_start') == 1 and self.stop == 'return'
        for name in ('thermal', 'clock', 'npu'):
            assert self.call(0, 'os_quiesce_register', (self.quiesce[name],)) == 1

    def start_policy(self):
        counter = self.shared + self.layout.layouts['a733_native_usb']['counter']
        assert self.call(0, 'a733_counter_clock_init', (counter, 24000000)) == 1
        policy = self.thermal + self.layout.layouts['os_thermal_service']['policy']
        notify = self.layout.address('policy', 'apps/os/thermal.c')
        assert self.call(0, 'a733_thermal_policy_init', (policy, 0, notify, self.thermal)) == 1
        self.put32(self.layout.address('window', 'apps/os/thermal.c') + self.layout.layouts['os_thermal_window']['ready'], 1)

    def thermal_pass(self):
        # Resume the actual owner after its modeled scheduler delay. Its stack
        # stays separate from calls made by the supervisor and PMIC task.
        self.core = 0
        self.stop = None
        if self.thermal_context is None:
            self.uc.reg_write(UC_ARM64_REG_SP, 0x41f80000)
            self.uc.reg_write(UC_ARM64_REG_LR, prior.fault.SENTINEL)
            self.uc.reg_write(UC_ARM64_REG_PC, self.layout.address('os_thermal_task'))
            self.uc.reg_write(prior.fault.REGS[0], 0)
        else:
            self.uc.context_restore(self.thermal_context)
        for _ in range(200000 // 64):
            self.thermal_running = True
            self.uc.emu_start(self.uc.reg_read(UC_ARM64_REG_PC), 0, count=64)
            self.thermal_running = False
            self.apply_side_effects()
            if self.stop:
                self.thermal_context = self.uc.context_save()
                return self.stop
        raise AssertionError(('thermal owner did not yield', hex(self.uc.reg_read(UC_ARM64_REG_PC))))

    def close_thermal(self):
        assert self.thermal_pass() == 'yield'  # masks the SPI in one bounded pass
        assert self.thermal_pass() == 'suspended'
        assert self.q('thermal', 'result') == 1

    def thermal_stop(self):
        # SPI disable must precede converter/local-source shutdown.
        assert any(address == 0x03400188 and value == 1 << 7 for _, address, _, value in self.writes)
        assert self.q('clock', 'result') == 1
        assert self.q('thermal', 'result') == 0 and not self.q('pmic', 'requested')
        self.events.append(('thermal-stop', self.stop_result))
        return self.stop_result

    def code(self, uc, address, size, unused):
        if address == self.layout.address('platform_exit'):
            self.stop = 'failure'
            self.events.append(('failure', self.uc.reg_read(prior.fault.REGS[0])))
            uc.emu_stop()
        elif address == self.layout.address('vTaskSuspend'):
            self.stop = 'suspended'
            self.events.append(('suspend', self.core))
            uc.emu_stop()
        elif address in self.hooks:
            uc.reg_write(prior.fault.REGS[0], self.hooks[address]())
            uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))
        elif self.image.insn(uc, address).mnemonic == 'eret':
            # Unlike the terminal-only model, coordination resumes after the
            # real port's SVC109 core query. Its ELR is modeled with the other
            # architectural registers, rather than Unicorn's unrelated bank.
            uc.reg_write(UC_ARM64_REG_PC, self.get('elr_el1'))
        else:
            super().code(uc, address, size, unused)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    names = {'os_thermal_window', 'board_application', 'board_provider', 'a733_native_usb', 'os_owner',
             'a733_pmic', 'a733_pmic_slot', 'a733_platform_locks', 'os_thermal_service', 'os_quiesce'}
    layout = Image(args.elf, names)
    image = prior.fault.Image(args.elf)
    rows = []
    pending, done, fault = 0, 1, 2
    reset_usb = layout.enums['OS_STOP_REBOOT_USB']
    halt, critical = layout.enums['OS_STOP_HALT'], layout.enums['OS_STOP_THERMAL']
    pmic = quiesce_class('OS_QUIESCE_PMIC')

    def stop(model):
        """`reboot usb`: the stop starts; each call is one supervisor pass of its owner steps."""
        assert model.call(0, 'os_stop_request', (reset_usb,)) == 1 and model.u32(model.stop_target) == reset_usb
        return lambda: model.call(0, 'os_quiesce_step_to', (0, pmic, 0)) & 0xffffffff

    # The order: thermal is woken first, and the PMIC owner only once thermal has stopped.
    model = Model(image, layout)
    model.register()
    assert model.handles == [0x2000 + core for core in range(1, 8)]
    step = stop(model)
    assert step() == pending and model.events == [('notify', 0x3000)] and not model.q('pmic', 'requested')
    model.events.clear()
    model.close_thermal()
    assert model.events == [('thermal-stop', 1), ('suspend', 0)]
    model.events.clear()
    assert step() == pending and model.events == [('notify', 0x1000)] and model.q('pmic', 'requested')
    model.events.clear()
    model.call(0, 'os_cpu_return_pmic')
    assert model.stop == 'suspended' and model.q('pmic', 'result') == done
    assert step() == done
    rows.append({'name': 'thermal-then-pmic-order', 'passed': True})
    # A halt stops before thermal: neither owner is asked to stop.
    model = Model(image, layout)
    model.register()
    assert model.call(0, 'os_stop_request', (halt,)) == 1
    assert model.call(0, 'os_quiesce_step_to', (0, halt_ceiling(), 0)) & 0xffffffff == done
    assert not model.q('thermal', 'requested') and not model.q('pmic', 'requested') and not model.events
    rows.append({'name': 'halt-leaves-thermal-and-pmic-running', 'passed': True})
    # Hold off the next conversion past the loss deadline during halt. The CPU close is already done.
    model.start_policy()
    model.time = 6 * 24000000
    outcome = model.thermal_pass()
    assert model.u32(model.stop_target) == critical
    assert not model.u32(model.board + layout.layouts['board_application']['fatal'])
    assert outcome == 'yield', (outcome, model.events)
    assert model.u32(0x0709011c) == 0xc0000000  # CRITICAL, stale, first channel
    assert model.thermal_pass() == 'yield' and model.q('thermal', 'result') == pending
    assert model.call(0, 'os_quiesce_step_to', (0, pmic, 0)) == pending
    model.close_thermal()
    rows.append({'name': 'critical-after-halt-closes-thermal', 'passed': True})
    # Halt is still waiting for DMA0 when CPU-L reports 110.035 C. The same
    # thermal task must advance the CPU close before it can stop the sensors.
    model = Model(image, layout)
    model.register()
    model.start_policy()
    model.hooks[layout.address('os_task_create_static_affinity_set')] = lambda: 0x4000
    for name in ('os_watchdog_policy', 'os_watchdog_reload'):
        model.hooks[layout.address(name)] = lambda: 1
    assert model.call(0, 'os_dma_start') == 1
    assert model.call(0, 'os_service_open', (layout.enums['OS_SERVICE_DMA'],)) == 0
    dma = layout.address('os_dma_owner') + layout.layouts['os_owner']['quiesce']
    clock_done = layout.address('return_done', 'apps/os/cpu.c')
    model.put32(clock_done, 0)

    def clock_step():
        if model.q('clock', 'requested'):
            model.put32(clock_done, 1)
        return 1

    def supervise():
        assert model.call(0, 'os_stop_supervise', (0,)) == 1 and model.stop == 'return'

    model.hooks[layout.address('os_cpu_clock_step')] = clock_step
    assert model.call(0, 'os_stop_request', (halt,)) == 1
    assert not model.call(0, 'os_quiesce_register', (layout.address('audio_quiesce'),))
    supervise()
    assert ('notify', 0x4000) in model.events and not model.q('clock', 'requested')
    model.uc.mem_map(0x02522000, 4096)
    model.put32(0x02522004, 31)  # five enabled channels
    model.put32(0x02522020, 1 << 3)
    model.put32(0x025220cc, 970)
    model.put64(model.thermal + layout.layouts['os_thermal_service']['next_read'], 0)
    assert model.thermal_pass() == 'yield' and model.u32(0x0709011c) == (0x83000000 | 110035)
    assert model.u32(model.stop_target) == critical
    assert not model.call(0, 'os_stop_request', (reset_usb,))
    supervise()
    assert not model.q('clock', 'requested') and not model.q('thermal', 'requested')
    assert model.thermal_pass() == 'yield' and not model.u32(clock_done)
    model.call(0, 'os_quiesce_complete', (dma,))
    supervise()
    assert model.q('clock', 'requested') and not model.q('thermal', 'requested')
    assert model.thermal_pass() == 'yield' and model.u32(clock_done)
    supervise()
    assert model.q('clock', 'result') == done and model.q('thermal', 'requested')
    model.close_thermal()
    supervise()
    assert model.q('pmic', 'requested')
    rows.append({'name': 'critical-during-halt-waits-for-dma-and-clock', 'passed': True})
    # An owner that cannot stop faults its class; the stop goes on to the next class (apps/os/quiesce.c) and ends FAULT.
    for case in ('pmic-retained', 'pmic-slot-owned', 'mutex-held', 'thermal-stop-failed', 'ths-rwp-deadline'):
        model = Model(image, layout)
        model.register()
        step = stop(model)
        assert step() == pending
        model.events.clear()
        if case in ('thermal-stop-failed', 'ths-rwp-deadline'):
            if case == 'thermal-stop-failed':
                model.stop_result = 0
            else:
                model.put32(0x03400000, 1 << 31)
            assert model.thermal_pass() == 'yield'
            assert model.thermal_pass() == 'yield'
            assert not model.q('pmic', 'requested')
            if case == 'thermal-stop-failed':
                assert model.q('thermal', 'result') == fault and step() == pending
                assert model.events[-1] == ('notify', 0x1000) and model.q('pmic', 'requested')
                model.call(0, 'os_cpu_return_pmic')
                assert model.q('pmic', 'result') == done and step() == fault
                assert not model.u32(model.board + layout.layouts['board_application']['fatal'])
            else:
                # Still stopping: the class stays pending until the stop's class bound (os_stop_supervise).
                assert model.q('thermal', 'result') == pending and step() == pending
        else:
            model.close_thermal()
            assert step() == pending
            if case == 'pmic-retained':
                model.put32(model.pmic + layout.layouts['a733_pmic']['retained'], 1)
            elif case == 'pmic-slot-owned':
                slot = model.pmic + layout.layouts['a733_pmic']['slots']
                model.put32(slot + layout.layouts['a733_pmic_slot']['state'], 1)
            else:
                model.mutex_held = True
            model.call(0, 'os_cpu_return_pmic')
            assert model.stop == 'suspended' and model.q('pmic', 'result') == fault
            assert not model.u32(model.board + layout.layouts['board_application']['fatal'])
            assert step() == fault
        rows.append({'name': case, 'passed': True, 'events': model.events})
    save(args.out / 'results.json', {
        'physical_access': False,
        'image_sha256': hashlib.sha256(args.elf.read_bytes()).hexdigest(),
        'checker_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        'model_boundary': 'DMA and clock completion, watchdog service, thermal driver stop and RTOS wake-ups are inputs; '
                          'registration, the stop request, the class steps, owner callbacks, thermal stop passes '
                          'and PMIC idle checks run from the ELF.',
        'cases': rows,
    })
    print('PASS linked stop classes, thermal then PMIC:', len(rows), 'cases')


if __name__ == '__main__':
    main()
