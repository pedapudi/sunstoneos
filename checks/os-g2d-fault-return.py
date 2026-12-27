#!/usr/bin/env python3
"""Execute the linked return of a faulted G2D service (apps/os/g2d.c) through the production quiesce registry.

The image's own os_owner_register, os_quiesce_step_to over every class and the G2D owner task run under AArch64
emulation, with the owner task run between supervisor passes as its task would be: its os_owner_next returns the stop,
the task closes the device from the state a fault left and reports it (os_owner_closed). The CCU, PCK1 and G2D
registers are modeled as plain registers. The distributor calls that mask INTID 83 (gicv3_spi_mask, gicv3_spi_masked)
report the line masked. Time advances 10 ms per supervisor pass; the supervisor's shared bound is 3 s
(OS_FAILURE_RETURN_US, apps/os/cpu-return.c), after which the image stops at site 0x742 and the watchdog reset ends
the boot.

Cases, each starting from a service that failed during its open (open and faulted set, the first fault recorded):
- fault-after-engine-open: the fault came after the engine's bus clock and reset opened (step G2D_STEP_TOP). The
  owner runs the vendor-order close, which closes 0x20's update and interrupt bits, gates the module and bus clocks
  and asserts both resets; the registry reaches DONE within the bound with no fault note, and the fault record keeps
  the first failure.
- fault-before-bus-gate: the fault came before the bus clock opened (step G2D_STEP_BUS_GATE, G2D reset deasserted).
  The close touches no G2D register, and the registry reaches DONE.
- close-step-fails: the CCU bus-gate word does not hold its write. The close fails, the quiesce step reports FAULT
  with site 0x931 once, with value the failing close step << 24 | the word read, and the registry never reaches DONE: the return fails at the bound.
- run-after-failed-close: as close-step-fails, then the application's run reaches the owner. The owner refuses it
  (result -1) with nothing recorded: the fault step and value, which ss_g2d_fault returns and the reported 0x931 note
  carries as step << 24 | value, stay those of the close that failed.
- close-retried: as close-step-fails, then the word holds again and the application's close runs: it closes the
  device (result 1, the service closed) with the first fault kept. A failed close keeps what the engine may still use,
  and a later close finishes the work.
- shared-de-sys: as fault-after-engine-open with another DE_SYS user (the display or the DI) holding a use: the close
  returns the G2D's use and leaves the shared DE_SYS reset released and the users' lease held. In every other case
  that closes, the G2D is the last user: its put asserts the shared reset and returns the lease (apps/os/de-sys.c).
- interrupt-wakes-owner: the interrupt handler with nothing armed gives the owner task its notification, which ends
  the owner's waits (os_owner_notify_from_isr).
The order of calls and a stop (a call queued while the stop closes is answered -1, the device closes once after the
call that runs) is the shared owner's and is checked in checks/device-owner.py.
An image built before the close of a faulted service (the stage-2 board run 1794711214889069759-0a9ae5d4, the
stage-1 image) fails the first two cases: its registry reports FAULT on every pass until the bound.

Usage: os-g2d-fault-return.py --image ELF --output DIR"""
import argparse
import hashlib
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn.arm64_const import (UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP, UC_ARM64_REG_X0,
                                 UC_ARM64_REG_X1, UC_ARM64_REG_X2)
from elf_image import flat_members, Image
from harness import machine as harness_machine, hook_addresses, save, skip_crumbs, map_segments

CHECK_INPUTS = ('apps/os/device-owner.c',)
GATE_RUNS = [['--image', '{elf:ret-g2d}', '--output', '{output}']]
UNIT = '/apps/os/g2d.c'
DE_SYS_LEASE = 0x5eed                                 # the DE_SYS users' lease token id, any nonzero
CCU, PCK1, G2D = 0x02002000, 0x07061000, 0x05440000
STACKS, SENTINEL, NOTE = 0x60000000, 0x60100000, 0x60100100
BOUND_US, PASS_US = 3_000_000, 10_000
QUIESCE = {'PENDING': 0, 'DONE': 1, 'FAULT': 2}
SITE_G2D = 0x931
FAKE_TASK = 0x60200000                                                    # the owner's handle; gives to it are counted


class Registers:
    """Plain 32-bit registers per page, with optional words that keep a fixed value."""
    def __init__(self, base, words, stuck=None):
        self.base, self.words, self.stuck, self.writes, self.reads = base, dict(words), stuck or {}, [], []

    def read(self, uc, offset, size, data):
        self.reads.append(offset)
        return self.words.get(offset, 0)

    def write(self, uc, offset, size, value, data):
        self.writes.append((offset, value))
        self.words[offset] = self.stuck.get(offset, value)


def run_case(image, layout, steps, name, fault_step, ccu_words, stuck=None, run_after=False, retry=False,
             irq=False, de_sys_users=1):
    uc = harness_machine()
    map_segments(uc, image.segments)
    uc.mem_map(STACKS, 0x100000)
    uc.mem_map(SENTINEL, 0x1000)
    uc.mem_write(NOTE, (0xd65f03c0).to_bytes(4, 'little'))             # ret
    skip_crumbs(uc, image)
    ccu = Registers(CCU, ccu_words, stuck)
    pck = Registers(PCK1, {0x8: 8})
    g2d_regs = Registers(G2D, {0x20: 0x50})
    for regs in (ccu, pck, g2d_regs):
        uc.mmio_map(regs.base, 0x1000, regs.read, None, regs.write, None)
    state = {'time': 1000, 'requested': 0, 'notes': [], 'slice_done': False, 'gives': []}
    g2d = image.address('g2d', UNIT)
    owner = image.address('owner', UNIT)

    def put(address, value, n=4): uc.mem_write(address, int(value).to_bytes(n, 'little'))
    def get(address, n=4): return int.from_bytes(uc.mem_read(address, n), 'little')
    def field(name): return g2d + layout[name]

    # The failed open: the engine may have been written (open), the fault ended the device (faulted) and the first
    # failure is the record. It had taken its use of DE_SYS (apps/os/de-sys.c) before its row request; de_sys_users
    # counts it with any other user's. The users' lease is held; its token's id is its first member.
    put(field('open'), 1); put(field('faulted'), 1); put(field('fault'), fault_step << 32, 8)
    put(field('de_sys'), 1)
    users = image.address('users', '/apps/os/de-sys.c')
    put(users, de_sys_users)
    put(image.address('lease', '/apps/os/de-sys.c'), DE_SYS_LEASE, 8)
    state['de_sys_released'] = 0

    def de_sys_release(m):
        assert get(m.reg_read(UC_ARM64_REG_X1), 8) == DE_SYS_LEASE, 'only the DE_SYS users\' lease is released here'
        assert state.get('mutex') == 1, 'the lease is returned under the users\' mutex'
        state['de_sys_released'] += 1
        ret(m, 0)                                       # A733_CLOCK_OK
    put(owner, FAKE_TASK, 8)                            # struct os_owner: the task handle first

    def ret(m, value=None):
        if value is not None:
            m.reg_write(UC_ARM64_REG_X0, value & 0xffffffffffffffff)
        m.reg_write(UC_ARM64_REG_PC, m.reg_read(UC_ARM64_REG_LR))

    def now(m):
        state['time'] += 1
        ret(m, state['time'])

    def counter_now(m):
        state['time'] += 1
        put(m.reg_read(UC_ARM64_REG_X1), state['time'], 8)
        ret(m, 1)

    def wait(m):
        # The owner's wait for a call or the stop: the slice ends, and the next supervisor pass runs the task again.
        state['slice_done'] = True
        m.emu_stop()

    def give(m):
        if m.reg_read(UC_ARM64_REG_X0) == FAKE_TASK:
            state['gives'].append(m.reg_read(UC_ARM64_REG_X1))
        ret(m, 1)

    def note(m):
        state['notes'].append((m.reg_read(UC_ARM64_REG_X0), m.reg_read(UC_ARM64_REG_X1)))
        ret(m)

    def critical(m, entering):
        assert entering != state.get('owner_critical', False)
        state['owner_critical'] = entering
        ret(m)

    hooks = {
        'sunstone_deadline_register': lambda m: ret(m, 1),
        'sunstone_deadline_now_us': now,
        'sunstone_deadline_wait_until': wait,
        'xTaskGenericNotify': give,
        'vTaskGenericNotifyGiveFromISR': give,
        'vTaskEnterCritical': lambda m: critical(m, True),
        'vTaskExitCritical': lambda m: critical(m, False),
        'a733_counter_clock_now': counter_now,
        'ss_counter_ticks': lambda m: ret(m, state['time'] * 24),
        # The register lock every driver shares (platform/a733/shared_locks.c): its holder cannot take it again.
        'a733_platform_lock_enter': lambda m: ret(m, 0 if state.get('lock') else state.__setitem__('lock', 1) or 1),
        'a733_platform_lock_leave': lambda m: (state.__setitem__('lock', 0), ret(m)),
        'a733_clock_release': de_sys_release,
        # The DE_SYS users' mutex (apps/os/de-sys.c): created on first use, taken and given by the one owner task.
        'os_space_lock_count': ret,
        'xQueueCreateMutexStatic': lambda m: ret(m, m.reg_read(UC_ARM64_REG_X1)),
        'xQueueSemaphoreTake': lambda m: (state.__setitem__('mutex', state.get('mutex', 0) + 1), ret(m, 1)),
        'xQueueGenericSend': lambda m: (state.__setitem__('mutex', state.get('mutex', 0) - 1), ret(m, 1)),
        'os_stop_requested': lambda m: ret(m, state['requested']),
        'os_service_started': lambda m: ret(m, 1),      # the application opened the service
        'gicv3_spi_mask': lambda m: ret(m, 1),
        'gicv3_spi_masked': lambda m: ret(m, 1),
    }
    for symbol, callback in hooks.items():
        hook_addresses(uc, {image.address(symbol)}, lambda m, a, s, u, c=callback: c(m))
    hook_addresses(uc, {NOTE}, lambda m, a, s, u: note(m))
    hook_addresses(uc, {SENTINEL}, lambda m, a, s, u: m.emu_stop())

    def enter(function, *args, stack=STACKS + 0x80000):
        for register, value in zip((UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2), args):
            uc.reg_write(register, value)
        uc.reg_write(UC_ARM64_REG_SP, stack)
        uc.reg_write(UC_ARM64_REG_LR, SENTINEL)
        uc.reg_write(UC_ARM64_REG_PC, function)

    def call(function, *args, stack=STACKS + 0x80000):
        enter(function, *args, stack=stack)
        uc.emu_start(function, SENTINEL, count=5_000_000)
        return uc.reg_read(UC_ARM64_REG_X0)

    # The service's start entry registers its owner (os_g2d_start, without the task).
    assert call(image.address('os_owner_register'), owner, image.enums['OS_QUIESCE_G2D'],
                image.enums['OS_SERVICE_G2D']) == 1, (name, 'registration refused')
    state['requested'] = 1
    task = image.address('g2d_task', UNIT)
    if irq:
        # The handler with nothing armed: the owner is notified, at the index its waits take.
        call(image.address('os_g2d_irq'))
        return {'gives': state['gives']}

    def owner_pass():
        call(task, 0, stack=STACKS + 0x40000)

    start, results = state['time'], []
    while state['time'] - start < BOUND_US:
        result = call(image.address('os_quiesce_step_to'), NOTE, image.enums['OS_QUIESCE_PMIC'], 0) & 0xffffffff
        results.append(result)
        if result == QUIESCE['DONE']:
            break
        state['slice_done'] = False
        owner_pass()
        assert state['slice_done'], (name, 'the owner task did not reach its wait')
        state['time'] += PASS_US
    fault_word = lambda: get(field('fault'), 8)
    dispatch = image.address('dispatch', UNIT)
    run = retried = None
    if run_after:
        # The application's run reaches the owner after the failed close.
        before = (fault_word(), get(field('faulted')), get(field('open')))
        result = call(dispatch, steps['CALL_RUN'], SENTINEL + 0x800) & 0xffffffff
        results.append(call(image.address('os_quiesce_step_to'), NOTE, image.enums['OS_QUIESCE_PMIC'], 0) & 0xffffffff)
        run = {'result': result - (1 << 32) if result >> 31 else result, 'before': before,
               'after': (fault_word(), get(field('faulted')), get(field('open')))}
    if retry:
        # The word holds again, and the application's close finishes the work.
        ccu.stuck.clear()
        retried = {'result': call(dispatch, steps['CALL_CLOSE'], 0) & 0xffffffff, 'open': get(field('open'))}
    return {
        'run': run, 'retried': retried,
        'case': name, 'fault_step': fault_step, 'passes': len(results), 'last_result': results[-1],
        'done_within_bound': results[-1] == QUIESCE['DONE'], 'elapsed_us': state['time'] - start,
        'any_fault': QUIESCE['FAULT'] in results, 'open': get(field('open')),
        'recorded_fault_step': fault_word() >> 32,
        'notes': [(hex(s), hex(v)) for s, v in state['notes']],
        'lock_held': state.get('lock', 0),
        'ccu': {hex(k): hex(v) for k, v in sorted(ccu.words.items())},
        'g2d_accesses': len(g2d_regs.reads) + len(g2d_regs.writes), 'g2d_20': hex(g2d_regs.words.get(0x20, 0)),
        'de_sys_users': get(users), 'de_sys_held': get(field('de_sys')), 'de_sys_released': state['de_sys_released'],
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--image', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=False)
    image = Image(a.image, set())
    layout, steps = None, {'CALL_OPEN': 0, 'CALL_RUN': 1, 'CALL_CLOSE': 2}
    with a.image.open('rb') as stream:
        elf = ELFFile(stream)
        for cu in elf.get_dwarf_info().iter_CUs():
            if not cu.get_top_DIE().attributes['DW_AT_name'].value.decode().endswith(UNIT):
                continue
            for die in cu.iter_DIEs():
                if die.tag == 'DW_TAG_variable' and die.attributes.get('DW_AT_name') and \
                        die.attributes['DW_AT_name'].value == b'g2d' and 'DW_AT_type' in die.attributes:
                    layout = flat_members(die.get_DIE_from_attribute('DW_AT_type'))
                if die.tag == 'DW_TAG_enumerator':
                    steps[die.attributes['DW_AT_name'].value.decode()] = die.attributes['DW_AT_const_value'].value
    assert layout and steps['CALL_RUN'] == 1 and steps['CALL_CLOSE'] == 2
    opened = {0xa40: 0x80000000, 0xa44: 0x00010001, 0xa74: 0x00010000}
    cases = [
        ('fault-after-engine-open', steps['G2D_STEP_TOP'], opened, None),
        ('fault-before-bus-gate', steps['G2D_STEP_BUS_GATE'], {0xa40: 0, 0xa44: 0x00010000, 0xa74: 0x00010000}, None),
        ('close-step-fails', steps['G2D_STEP_TOP'], opened, {0xa44: 0x00010001}),
        ('run-after-failed-close', steps['G2D_STEP_TOP'], opened, {0xa44: 0x00010001}),
        ('close-retried', steps['G2D_STEP_TOP'], opened, {0xa44: 0x00010001}),
        ('shared-de-sys', steps['G2D_STEP_TOP'], opened, None),
    ]
    rows, failures = [], []
    for name, step, words, stuck in cases:
        row = run_case(image, layout, steps, name, step, words, stuck, run_after=name == 'run-after-failed-close',
                       retry=name == 'close-retried', de_sys_users=2 if name == 'shared-de-sys' else 1)
        problems = []
        if name == 'run-after-failed-close':
            run = row['run']
            if run['result'] != -1:
                problems.append(f"a run on a faulted service must be refused: result {run['result']}")
            if run['after'] != run['before'] or run['before'][0] != step << 32:
                problems.append(f"the refused run must leave the fault unchanged: {run['before']} -> {run['after']}")
        if name in ('close-step-fails', 'run-after-failed-close', 'close-retried'):
            if row['done_within_bound'] or row['last_result'] != QUIESCE['FAULT']:
                problems.append('a failed close step must leave the service FAULT')
            if len(row['notes']) != 1 or int(row['notes'][0][0], 16) & 0xfff != SITE_G2D:
                problems.append('one fault note with site 0x931 expected')
            elif int(row['notes'][0][1], 16) != steps['G2D_STEP_CLOSE'] + 2 << 24 | 0x10001:
                problems.append(f"the note's value must be the step of the close that failed and the word read, "
                                f"{steps['G2D_STEP_CLOSE'] + 2 << 24 | 0x10001:#x}: {row['notes'][0][1]}")
            if name == 'close-retried':
                r, ccu = row['retried'], {int(k, 16): int(v, 16) for k, v in row['ccu'].items()}
                if r['result'] != 1 or r['open'] or row['recorded_fault_step'] != step:
                    problems.append(f"the application's close must finish the work and keep the first fault: {r}")
                if ccu.get(0xa40, 0) & 0x80000000 or ccu.get(0xa44, 0) & 0x10001:
                    problems.append('the module and bus gates must be closed and the G2D reset asserted by the retry')
        else:
            if not row['done_within_bound']:
                problems.append(f'the registry did not reach DONE within {BOUND_US} us: the return stops at 0x742')
            if row['notes']:
                problems.append('a closed service must not publish a fault note')
            if row['open'] or row['recorded_fault_step'] != step:
                problems.append('the service must be closed with its first fault kept')
            ccu = {int(k, 16): int(v, 16) for k, v in row['ccu'].items()}
            shared = name == 'shared-de-sys'
            if ccu.get(0xa40, 0) & 0x80000000 or ccu.get(0xa44, 0) & 0x10001:
                problems.append('the module and bus gates must be closed and the G2D reset asserted')
            if bool(ccu.get(0xa74, 0) & 0x10000) != shared:
                problems.append('the shared DE_SYS reset must be asserted by the last user only')
            if row['de_sys_held'] or row['de_sys_users'] != (1 if shared else 0) or \
               row['de_sys_released'] != (0 if shared else 1):
                problems.append(f"the close must return its DE_SYS use, and the last use the lease: users "
                                f"{row['de_sys_users']}, held {row['de_sys_held']}, released {row['de_sys_released']}")
            if name == 'fault-before-bus-gate' and row['g2d_accesses']:
                problems.append('no G2D register may be touched before its bus clock and reset open')
            if name == 'fault-after-engine-open' and int(row['g2d_20'], 16) & 0x50:
                problems.append('0x20 update and interrupt bits must be cleared')
        if row['lock_held']:
            problems.append('the service kept the register lock every driver and the watchdog share')
        row['passed'] = not problems
        row['problems'] = problems
        if problems:
            failures.append(name)
        rows.append(row)
    gives = run_case(image, layout, steps, 'interrupt-wakes-owner', steps['G2D_STEP_TOP'], opened, None, irq=True)['gives']
    ok = gives == [0]
    rows.append({'case': 'interrupt-wakes-owner', 'gives': gives, 'passed': ok,
                 'problems': [] if ok else [f'the handler must give the owner one notification at index 0: gave {gives}']})
    if not ok:
        failures.append('interrupt-wakes-owner')
    save(a.output / 'result.json', {
        'passed': not failures, 'physical_access': False, 'image': str(a.image),
        'image_sha256': hashlib.sha256(a.image.read_bytes()).hexdigest(), 'cases': rows,
        'sources_sha256': {n: hashlib.sha256((Path(__file__).resolve().parents[1] / n).read_bytes()).hexdigest()
                           for n in ('apps/os/g2d.c', 'apps/os/quiesce.c', 'checks/os-g2d-fault-return.py')}})
    for row in rows:
        detail = f"gives {row['gives']}" if 'gives' in row else f"{row['passes']} passes, {row['elapsed_us']} us"
        print('PASS' if row['passed'] else 'FAIL', row['case'], detail, '; '.join(row['problems']))
    if failures:
        raise SystemExit(f'{len(failures)} of {len(rows)} cases failed')
    print('PASS faulted G2D service: closes and returns within the bound; a failed close step stays FAULT')


if __name__ == '__main__':
    main()
