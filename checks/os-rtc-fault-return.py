#!/usr/bin/env python3
"""Execute the linked return of a faulted RTC service (apps/os/rtc.c) through the production quiesce registry.

The image's own owner task (rtc_task, with the RTC driver drivers/rtc/a733_rtc.c and the shared device owner
apps/os/device-owner.c as linked), os_quiesce_register and os_quiesce_step_to (to the halt's ceiling) run under AArch64
emulation. The RTC page (0x07090000) and the distributor words of INTID 228 are modeled as registers; the clock lease,
the register lock and the distributor mask calls are hooked. Each case opens the service through the owner's call queue
(SS_RTC_KEEP_RC, so no crystal selection), makes one call that faults, and then runs supervisor passes, 10 ms apart, with
the owner task between them. The shared bound is 3 s (OS_FAILURE_RETURN_US, apps/os/cpu-return.c); a registry that is
still not DONE then stops the image at site 0x742 and the watchdog reset ends the session.

Cases (docs/designs/failure-return-audit.md, "A faulted device service closes before it reports"). A fault that the
close can settle is closed by the owner within the call that met it; the service is then CLOSED with the fault's step
kept. A fault it cannot settle leaves the service retained, and the stop reports it.
- open-line-pending: INTID 228 reads pending at the open (step 1); the driver was never opened. The close masks the
  line and releases the clock lease: DONE, no fault note, the service CLOSED with step 1 kept.
- close-mask-propagates: as open-line-pending, with two RWP-busy reads before each mask is observed; the close must
  wait for the observation.
- read-incoherent: the calendar changes on every read, so a calendar read fails (step 4) and the driver is RETAINED
  after reads only. The close settles it: DONE.
- armed-line-refused: the alarm is armed and the distributor refuses to rearm the line (step 7); the driver is ARMED.
  The close cancels the alarm through a733_rtc_finish: alarm enable and interrupt enable read 0 and the alarm words
  are restored; DONE.
- arm-write-fails: the alarm day word does not hold its write, so the arm fails after writing (step 6) and the driver
  is RETAINED. The service stays retained and reports site 0x921 once; the registry never reaches DONE.
- close-step-fails: as open-line-pending, but the distributor never reports the line masked during the close
  (step 8). The service stays retained with site 0x921.
- reopen-write-retained: a calendar read fails (step 4, settleable), the close returns the service to CLOSED, the
  service opens again, and an alarm arm fails after its write (step 6) with the driver RETAINED. The second open began
  a new fault lifetime, so the close is judged on step 6, not on the earlier lifetime's step 4: the service stays
  retained and reports site 0x921 with step 6. An open that keeps the earlier lifetime's fault closes it and returns DONE.
- alarm-timeout and alarm-ended-by-fault: another task waits for the alarm. The owner reaches its deadline and wakes
  that worker with a timeout result, or with no result if masking fails (step 20) and the close settles the fault.
- set-refused: a calendar set with day 0 is refused by the driver before any access. The service stays OPEN, with no
  fault recorded, and the quiesce's close returns DONE.
- read-a-minute-later: a calendar read 60 s after the open. Each operation has its own deadline, so the read succeeds,
  no fault is recorded and the quiesce's close returns DONE.
These cases make their calls after a resident stop began (os_stop_resident hooked), so a fault the close cannot settle is
held for the stop's step. The outside-stop-* cases make the same faulting calls before any stop, where a fault is the
service's "no device" (apps/os/quiesce.c os_quiesce_fault_at): it is noted once when it happens (board_fail_note, site
0x921, step << 24) and the board is not failed; a fault the close can settle is closed in the same call, and the later
stop finds the service CLOSED (DONE) with no second note; arm-write-fails stays retained.
There is no case for the quiesce step racing the close's stores: the step reads one word, the owner's result
(os_quiesce_result), which only the owner's os_owner_closed sets, so no placement of the step among the close's stores
can read a half-stored state.

Usage: os-rtc-fault-return.py --image ELF --output DIR"""
import argparse
import hashlib
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X7
from elf_image import flat_members, Image
from harness import machine as harness_machine, hook_addresses, save, skip_crumbs, map_segments
from quiesce import halt_ceiling

GATE_RUNS = [['--image', '{elf:ret-rtc}', '--output', '{output}']]
UNIT = '/apps/os/rtc.c'
RTC, GICD = 0x07090000, 0x03400000
ARMER, WAITER = 0x66, 0x77
STACKS, SENTINEL, NOTE = 0x60000000, 0x60100000, 0x60100100
BOUND_US, PASS_US = 3_000_000, 10_000
QUIESCE = {'PENDING': 0, 'DONE': 1, 'FAULT': 2}
SITE_RTC = 0x921
KEEP_RC = 1
INTID = 228
# The RTC as the board's runs find it: the normal RC source (control and status 0, calibration bit 0 clear, the RC
# oscillator enabled at 0x160), calendar 2026-11-12 04:00:00, the alarm disabled and its words zero.
RTC_WORDS = {0x00: 0, 0x04: 0, 0x08: 0x1f, 0x0c: 0, 0x160: 1, 0x10: 20770, 0x14: 4 << 16,
             0x20: 0, 0x24: 0, 0x28: 0, 0x2c: 0, 0x30: 0, 0x50: 0}


class Registers:
    """Plain 32-bit registers of one page, with words that ignore writes and a calendar that may tick per read."""
    def __init__(self, base, words, stuck=(), ticking=False):
        self.base, self.words, self.stuck, self.ticking, self.writes = base, dict(words), set(stuck), ticking, []

    def read(self, uc, offset, size, data):
        v = self.words.get(offset, 0)
        if self.ticking and offset == 0x14:
            self.words[0x14] = (v + 1) & 0x1f3f3f if (v & 63) < 59 else v & ~63
        return v

    def write(self, uc, offset, size, value, data):
        self.writes.append((offset, value))
        if offset not in self.stuck:
            self.words[offset] = value


def ctypes_int(v):
    v &= 0xffffffff
    return v - (1 << 32) if v >> 31 else v


def run_case(image, layout, enums, name, request, rtc_words, stuck=(), tick_after_open=False, pending=False,
             close_mask_fails=False, close_mask_busy=0, sequence=(), inside_stop=True, idle_us=0, rearm=False,
             expire_us=0, mask_fail_first=0):
    uc = harness_machine()
    map_segments(uc, image.segments)
    uc.mem_map(STACKS, 0x100000)
    uc.mem_map(SENTINEL, 0x1000)
    uc.mem_write(NOTE, (0xd65f03c0).to_bytes(4, 'little'))             # ret
    skip_crumbs(uc, image)
    rtc_regs = Registers(RTC, rtc_words, stuck)
    word = INTID // 32 * 4
    gicd = Registers(GICD, {0x200 + word: 0})
    for regs in (rtc_regs, gicd):
        uc.mmio_map(regs.base, 0x1000, regs.read, None, regs.write, None)
    # inside_stop: the calls run after a resident stop began (os_stop_resident), so a fault is held for the stop's
    # step. Otherwise they run before any stop: a fault is the service's "no device", noted at once through
    # board_fail_note (fault_notes) and, when the close can settle it, closed by the owner in the same call
    # (rtc.c fail).
    state = {'time': 1000, 'requested': 0, 'notes': [], 'slice_done': False, 'rules': False, 'skip': 0, 'masks': 0,
             'released': 0, 'mask_reads': 0, 'stop': int(inside_stop), 'fault_notes': [], 'wakes': []}
    rtc = image.address('rtc', UNIT)
    owner = image.address('owner', UNIT)

    def put(address, value, n=4): uc.mem_write(address, int(value).to_bytes(n, 'little'))
    def get(address, n=4): return int.from_bytes(uc.mem_read(address, n), 'little')
    def field(name): return rtc + layout['rtc'][name]
    driver = field('rtc')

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
        target = m.reg_read(UC_ARM64_REG_X0)
        if target - state['time'] < 1_000_000:
            state['time'] = max(state['time'], target)        # a short pause inside an operation
            ret(m, 1)
            return
        state['slice_done'] = True                            # the owner's idle wait ends the slice
        ret(m, 1)                                             # the next slice resumes here, the wait returned
        state['resume'] = m.context_save()
        m.emu_stop()

    def worker_wait(m):
        assert m.reg_read(UC_ARM64_REG_X1) == 2, name  # SS_NOTIFY_DEADLINE
        ret(m, 0)
        state['worker'] = m.context_save()
        m.emu_stop()

    def notify(m):
        if m.reg_read(UC_ARM64_REG_X1) == 2:
            state['wakes'].append(m.reg_read(UC_ARM64_REG_X0))
        ret(m, 1)

    def note(m):
        state['notes'].append((m.reg_read(UC_ARM64_REG_X0), m.reg_read(UC_ARM64_REG_X1)))
        ret(m)

    def mask(m):
        state['masks'] += 1
        ret(m, 1)

    def masked(m):
        # The rules apply to the masks after the first `skip` since they were enabled: the open's own check is not the
        # close under test.
        if state['rules'] and state['masks'] > state['skip']:
            state['mask_reads'] += 1
            ret(m, int(not close_mask_fails and state['mask_reads'] > mask_fail_first and
                       state['mask_reads'] % (close_mask_busy + 1) == 0))
        else:
            ret(m, 1)

    def acquire(m):
        state['acquired'] = state.get('acquired', 0) + 1
        put(m.reg_read(UC_ARM64_REG_X7), state['acquired'], 8)       # the token (the eighth argument): its id is a held lease
        ret(m, enums['A733_CLOCK_OK'])

    def release(m):
        state['released'] += 1
        ret(m, enums['A733_CLOCK_OK'])

    hooks = {
        'sunstone_deadline_register': lambda m: ret(m, 1),
        'sunstone_deadline_now_us': now,
        'sunstone_deadline_wait_until': wait,
        'a733_counter_clock_now': counter_now,
        'a733_platform_lock_enter': lambda m: ret(m, 1),
        'a733_platform_lock_leave': lambda m: ret(m),
        'a733_clock_acquire': acquire,
        'a733_clock_release': release,
        'ss_counter_ticks': lambda m: ret(m, state['time'] * 24),
        'gicv3_spi_mask': mask,
        'gicv3_spi_masked': masked,
        'gicv3_spi_rearm': lambda m: ret(m, 1 if rearm else -1),
        'vTaskEnterCritical': lambda m: ret(m),
        'vTaskExitCritical': lambda m: ret(m),
        'os_stop_requested': lambda m: ret(m, state['requested']),
        'os_stop_resident': lambda m: ret(m, state['stop']),
        'board_fail_note': lambda m: (state['fault_notes'].append((m.reg_read(UC_ARM64_REG_X0), m.reg_read(UC_ARM64_REG_X1))),
                                      ret(m)),
        'xTaskGetCurrentTaskHandle': lambda m: ret(m, WAITER),
        'sunstone_deadline_task_wait_until': worker_wait,
        'ulTaskGenericNotifyTake': lambda m: ret(m, 0),
        'xTaskGenericNotify': notify,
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

    task = image.address('rtc_task', UNIT)

    # The owner task runs its start once (the OS-start crystal selection, apps/os/rtc.c rtc_task) and then loops; a
    # slice ends at its idle wait, and the next slice resumes from that wait rather than entering the task again.
    def owner_enter():
        if state.get('resume') is None:
            enter(task, 0, stack=STACKS + 0x40000)
        else:
            uc.context_restore(state['resume'])

    def owner_slice(what):
        state['slice_done'] = False
        owner_enter()
        uc.emu_start(uc.reg_read(UC_ARM64_REG_PC), SENTINEL, count=5_000_000)
        assert state['slice_done'], (name, what, 'the owner task did not reach its wait')

    # A call as an application's os_owner_call queues it: an os_owner_call and its arguments, on the owner's list.
    CALL, ARGS = STACKS + 0xc0000, STACKS + 0xc0100
    oc, args = image.layouts['os_owner_call'], image.layouts['rtc_call']

    def serve(op, a=0, b=0):
        uc.mem_write(CALL, bytes(image.sizes['os_owner_call']))
        uc.mem_write(ARGS, bytes(image.sizes['rtc_call']))
        put(CALL + oc['op'], enums[op]); put(CALL + oc['arg'], ARGS, 8); put(CALL + oc['result'], 0xffffffff)
        put(CALL + oc['owner'], owner, 8)   # which owner finishes the call (os_owner_finish)
        put(CALL + oc['waiter'], ARMER, 8)
        put(ARGS + args['a'], a); put(ARGS + args['b'], b)
        put(owner + image.layouts['os_owner']['head'], CALL, 8); put(owner + image.layouts['os_owner']['tail'], CALL, 8)
        owner_slice(op)
        assert get(CALL + oc['done']) == 1, (name, op, 'not served')
        return int.from_bytes(uc.mem_read(CALL + oc['result'], 4), 'little', signed=True)

    def phase():
        return 'FAULT' if get(field('faulted')) else 'OPEN' if get(field('open')) else 'CLOSED'

    assert call(image.address('os_owner_register'), owner, enums['OS_QUIESCE_RTC'], enums['OS_SERVICE_RTC']) == 1, \
        (name, 'registration')
    owner_slice('start')
    # From here the line may read pending, and the masks of the call under test follow the rules of the case: the open's
    # own check of the line is not the close under test.
    if pending:
        gicd.words[0x200 + word] = 1 << INTID % 32
    state['rules'], state['skip'], state['masks'] = not expire_us, int(pending), 0
    results = {'open': serve('OPEN_OP', KEEP_RC)}
    rtc_regs.ticking = tick_after_open
    state['time'] += idle_us
    if expire_us:
        call(image.address('ss_rtc_wait'), expire_us * 2)
        assert 'worker' not in state, (name, 'slept without an alarm')
    if request:
        op, a, b = request
        results[op] = serve(op, a, b)
    if expire_us:
        # Suspend the worker after subscription, then run the owner before the worker's own deadline.
        call(image.address('ss_rtc_wait'), expire_us * 2)
        assert 'worker' in state, (name, 'did not wait for pending alarm')
        state['time'] += expire_us
        state['rules'], state['skip'], state['mask_reads'] = True, state['masks'], 0   # the masks of the alarm's end are the case's
        owner_slice('alarm deadline')
        assert state['wakes'] == [WAITER], (name, state['wakes'])
        uc.context_restore(state.pop('worker'))
        uc.emu_start(uc.reg_read(UC_ARM64_REG_PC), SENTINEL, count=5_000_000)
        call(image.address('ss_rtc_wait'), expire_us * 2)
        assert 'worker' not in state, (name, 'slept after alarm ended')
        alarm = STACKS + 0xc0800
        results['alarm'] = ctypes_int(call(image.address('ss_rtc_alarm'), alarm))
        results['status'] = get(alarm)
    # Calls made in order, each after its register change: (op, a, b, ticking, stuck words).
    results['sequence'] = []
    for op, a, b, ticking, words in sequence:
        rtc_regs.ticking, rtc_regs.stuck = ticking, set(words)
        results['sequence'].append((op, serve(op, a, b), get(field('fault_step')), phase()))
    fault_after_request = get(field('fault_step'))
    phase_after_request = phase()
    driver_after_request = get(driver + layout['a733_rtc']['state'])
    state['requested'] = 1
    state['stop'] = 1
    start, passes = state['time'], []
    while state['time'] - start < BOUND_US:
        result = call(image.address('os_quiesce_step_to'), NOTE, halt_ceiling(), 0) & 0xffffffff
        passes.append(result)
        if result == QUIESCE['DONE']:
            break
        owner_slice('quiesce')
        state['time'] += PASS_US
    return {
        'case': name, 'results': results, 'fault_after_request': fault_after_request,
        'phase_after_request': phase_after_request, 'driver_after_request': driver_after_request,
        'alarm_enabled': any(o == 0x28 and v & 1 for o, v in rtc_regs.writes), 'passes': len(passes), 'last_result': passes[-1],
        'any_fault': QUIESCE['FAULT'] in passes,
        'done_within_bound': passes[-1] == QUIESCE['DONE'], 'elapsed_us': state['time'] - start,
        'phase': phase(), 'fault': get(field('fault_step')),
        'driver_state': get(driver + layout['a733_rtc']['state']),
        'notes': [(hex(s), hex(v)) for s, v in state['notes']], 'wakes': state['wakes'],
        'releases_total': state['released'], 'acquires_total': state.get('acquired', 0),
        'fault_notes': [(hex(s), hex(v)) for s, v in state['fault_notes']], 'inside_stop': inside_stop,
        'mask_reads': state['mask_reads'],
        'rtc': {hex(k): hex(v) for k, v in sorted(rtc_regs.words.items())},
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--image', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=False)
    image = Image(a.image, {'a733_rtc', 'os_owner', 'os_owner_call', 'rtc_call'})
    layout, enums = {'a733_rtc': image.layouts['a733_rtc']}, {}
    with a.image.open('rb') as stream:
        elf = ELFFile(stream)
        for cu in elf.get_dwarf_info().iter_CUs():
            unit = cu.get_top_DIE().attributes['DW_AT_name'].value.decode()
            for die in cu.iter_DIEs():
                if unit.endswith(UNIT) and die.tag == 'DW_TAG_variable' and die.attributes.get('DW_AT_name') and \
                        die.attributes['DW_AT_name'].value == b'rtc' and 'DW_AT_type' in die.attributes:
                    layout['rtc'] = flat_members(die.get_DIE_from_attribute('DW_AT_type'))
                if die.tag == 'DW_TAG_enumerator' and (unit.endswith(UNIT) or 'A733_CLOCK_OK' == die.attributes['DW_AT_name'].value.decode()
                                                       or die.attributes['DW_AT_name'].value.decode().startswith('A733_RTC_')):
                    enums.setdefault(die.attributes['DW_AT_name'].value.decode(), die.attributes['DW_AT_const_value'].value)
    assert 'rtc' in layout and {'OPEN_OP', 'OS_QUIESCE_RTC', 'OS_SERVICE_RTC'} <= set(enums), (sorted(enums))
    cases = [
        ('open-line-pending', None, {'pending': True}),
        ('close-mask-propagates', None, {'pending': True, 'close_mask_busy': 2}),
        ('read-incoherent', ('READ_OP', 0, 0), {'tick_after_open': True}),
        ('armed-line-refused', ('ARM_OP', 3, 0), {}),
        ('arm-write-fails', ('ARM_OP', 3, 0), {'stuck': (0x20,)}),
        ('close-step-fails', None, {'pending': True, 'close_mask_fails': True}),
        ('alarm-timeout', ('ARM_OP', 3, 0), {'rearm': True, 'expire_us': 30_000_000}),
        ('alarm-ended-by-fault', ('ARM_OP', 3, 0), {'rearm': True, 'expire_us': 30_000_000, 'mask_fail_first': 100}),
        ('set-refused', ('SET_OP', 0, 4 << 16), {}),
        ('read-a-minute-later', ('READ_OP', 0, 0), {'idle_us': 60_000_000}),
        ('reopen-write-retained', None, {'sequence': (('READ_OP', 0, 0, True, ()), ('CLOSE_OP', 0, 0, False, ()),
                                                      ('OPEN_OP', KEEP_RC, 0, False, ()), ('ARM_OP', 3, 0, False, (0x20,)))}),
    ]
    rows, failures = [], []
    for name, request, options in cases:
        row = run_case(image, layout, enums, name, request, dict(RTC_WORDS), **options)
        problems = []
        if name == 'close-mask-propagates' and row['mask_reads'] != 3:
            problems.append('the close must observe two RWP-busy reads and one disabled readback')
        # What the owner closes itself, in the call that met the fault; the rest stays retained.
        closes = name not in ('arm-write-fails', 'close-step-fails', 'reopen-write-retained')
        want = {'arm-write-fails': 'A733_RTC_RETAINED', 'reopen-write-retained': 'A733_RTC_RETAINED'}.get(name)
        if name == 'reopen-write-retained':
            got = [(op, r, f) for op, r, f, _ in row['results']['sequence']]
            if got != [('READ_OP', -1, 4), ('CLOSE_OP', 1, 4), ('OPEN_OP', 1, 0), ('ARM_OP', -1, 6)]:
                problems.append(f'the read must fault at step 4, the close and reopen succeed with the fault cleared, '
                                f'and the arm fault at step 6: {got}')
        if want and row['driver_after_request'] != enums[want]:
            problems.append(f"the driver must be {want} after the call, not {row['driver_after_request']}")
        if name == 'alarm-ended-by-fault' and row['results']['alarm'] != -1:
            problems.append('a fault must discard the alarm')
        if name == 'armed-line-refused' and not row['alarm_enabled']:
            problems.append('the arm must have enabled the alarm')
        if name == 'alarm-timeout':
            if row['results']['alarm'] != 1 or row['results']['status'] != 2 or row['fault_after_request']:
                problems.append('the owner must publish SS_RTC_ALARM_TIMEOUT without a service fault')
        elif name == 'set-refused':
            if row['results'].get('SET_OP') != -1 or row['phase_after_request'] != 'OPEN' or row['fault_after_request']:
                problems.append('an invalid calendar must be refused with the service open and no fault recorded')
        elif name == 'read-a-minute-later':
            if row['results'].get('READ_OP') != 1 or row['phase_after_request'] != 'OPEN' or row['fault_after_request']:
                problems.append('a read long after the open must succeed with no fault recorded')
        elif row['phase_after_request'] != ('CLOSED' if closes else 'FAULT') or not row['fault_after_request']:
            problems.append(f"the faulting call must leave the service {'CLOSED' if closes else 'retained'} with its step kept, "
                            f"not {row['phase_after_request']} step {row['fault_after_request']}")
        if closes:
            if not row['done_within_bound']:
                problems.append(f'the registry did not reach DONE within {BOUND_US} us: the return stops at 0x742')
            if row['notes']:
                problems.append('a closed service must not publish a fault note')
            if row['phase'] != 'CLOSED' or row['fault'] != row['fault_after_request']:
                problems.append('the service must be CLOSED with its first fault kept')
            if row['releases_total'] != row['acquires_total']:
                problems.append('every clock lease taken must be released once')
            rtc = {int(k, 16): int(v, 16) for k, v in row['rtc'].items()}
            if (rtc[0x28] | rtc[0x2c]) & 1 or rtc[0x20] != RTC_WORDS[0x20] or rtc[0x24] != RTC_WORDS[0x24]:
                problems.append('the alarm must be disabled and its words restored')
        else:
            if row['done_within_bound'] or row['last_result'] != QUIESCE['FAULT']:
                problems.append('the service must stay retained and the stop FAULT')
            if len(row['notes']) != 1 or int(row['notes'][0][0], 16) & 0xfff != SITE_RTC:
                problems.append('one fault note with site 0x921 expected')
            elif int(row['notes'][0][1], 16) != row['fault'] << 24:
                problems.append(f"the note's value must be the fault step << 24, {row['fault'] << 24:#x}: {row['notes'][0][1]}")
        row['passed'] = not problems
        row['problems'] = problems
        if problems:
            failures.append(name)
        rows.append(row)
    # The same faults before any stop: each is the RTC service's "no device". A fault the close can settle is closed by
    # the owner in the same call; one it cannot leaves the service retained. Either is noted once, when it happens, with
    # the service's site and the fault step << 24, and the board is not failed; a later stop then returns DONE for the
    # closed service and FAULT for the other, with no second note.
    for name, request, options in cases:
        if name not in ('open-line-pending', 'read-incoherent', 'armed-line-refused', 'arm-write-fails'):
            continue
        row = run_case(image, layout, enums, name, request, dict(RTC_WORDS), inside_stop=False, **options)
        row['case'] = 'outside-stop-' + name
        problems = []
        settled = name != 'arm-write-fails'
        notes = row['fault_notes']
        if len(notes) != 1 or int(notes[0][0], 16) & 0xfff != SITE_RTC or int(notes[0][1], 16) != row['fault'] << 24:
            problems.append(f"one fault note at the fault with site 0x921 and step {row['fault']} << 24 expected: {notes}")
        if row['notes']:
            problems.append(f"the stop must not note the fault again: {row['notes']}")
        if settled:
            if row['phase_after_request'] != 'CLOSED' or row['fault'] != row['fault_after_request']:
                problems.append('the call must close the service at once, with its first fault kept')
            # Every lease taken is given back once: the OS-start open's and the faulted service's, which its close
            # released at the fault. The stop releases nothing more.
            if not row['done_within_bound'] or row['releases_total'] != row['acquires_total']:
                problems.append('the stop must find the service closed (DONE), with each clock lease released once')
            rtc = {int(k, 16): int(v, 16) for k, v in row['rtc'].items()}
            if (rtc[0x28] | rtc[0x2c]) & 1 or rtc[0x20] != RTC_WORDS[0x20] or rtc[0x24] != RTC_WORDS[0x24]:
                problems.append('the alarm must be disabled and its words restored')
        elif row['phase_after_request'] != 'FAULT' or row['done_within_bound'] or row['last_result'] != QUIESCE['FAULT']:
            problems.append('a fault the close cannot settle must leave the service retained, and the stop FAULT')
        row['passed'] = not problems
        row['problems'] = problems
        if problems:
            failures.append(row['case'])
        rows.append(row)
    save(a.output / 'result.json', {
        'passed': not failures, 'physical_access': False, 'image': str(a.image),
        'image_sha256': hashlib.sha256(a.image.read_bytes()).hexdigest(), 'cases': rows,
        'sources_sha256': {n: hashlib.sha256((Path(__file__).resolve().parents[1] / n).read_bytes()).hexdigest()
                           for n in ('apps/os/rtc.c', 'apps/os/application.c', 'apps/os/device-owner.c', 'drivers/rtc/a733_rtc.c', 'apps/os/quiesce.c',
                                     'checks/os-rtc-fault-return.py')}})
    for row in rows:
        print('PASS' if row['passed'] else 'FAIL', row['case'],
              f"fault {row['fault']}, {row['passes']} passes, {row['elapsed_us']} us", '; '.join(row['problems']))
    if failures:
        raise SystemExit(f'{len(failures)} of {len(rows)} cases failed')
    print('PASS faulted RTC service: closes and returns within the bound when its close can settle the driver; '
          'a write the driver retained or a failed close step stays FAULT')


if __name__ == '__main__':
    main()
