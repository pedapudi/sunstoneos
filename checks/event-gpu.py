#!/usr/bin/env python3
"""Execute native GPU waits with modeled task delivery and no hardware access.

The worker's device step is replaced by a quiet admitted device. Its actual
idle wait, deadline selection and client arm/recheck code execute. This tests
software wake policy, not physical interrupt delivery or scheduler timing.
"""
import argparse
import hashlib
from functools import lru_cache
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_CODE, UC_HOOK_INTR
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP, UC_ARM64_REG_PSTATE
from elf_image import Image
from harness import machine, save, map_segments

SCRATCH = 0x50000000
STEP_US = 50    # what one step of the worker costs in the case with CPU work

GATE_RUNS = [['--image', '{elf:ret-gpu}', '--output', '{output}']]
# The worker takes the queue's transport lock, whose code is there.
CHECK_INPUTS = ['drivers/gpu/pvr_compute_queue.c']
UNIT = '/drivers/gpu/pvr_gpu_service.c'
WAITS = ('ulTaskGenericNotifyTake', 'xQueueReceive', 'sunstone_deadline_wait_until', 'sunstone_deadline_task_wait_until')
TYPES = {'pvr_gpu_service', 'pvr_gpu_service_config', 'pvr_gpu_service_client',
         'pvr_compute_queue', 'pvr_compute_queue_client', 'pvr_compute_fast', 'pvr_compute_fast_entry', 'pvr_gpu_start_ops',
         'fast_call', 'pvr_gpu_service_reply', 'pvr_gpu_service_request',
         'pvr_gpu_start', 'pvr_gpu_start_step', 'pvr_gpu_stop', 'a733_gpu_wait', 'a733_gpu_backend',
         'a733_gpu_platform', 'a733_gpu_power'}


@lru_cache(maxsize=None)
def load(image_path):
    image = Image(image_path, TYPES)
    enums = dict(image.enums)
    performance = {}
    # The service's performance member has an anonymous structure type: it is read from the unit that defines the service.
    with image_path.open('rb') as stream:
        for cu in ELFFile(stream).get_dwarf_info().iter_CUs():
            if not cu.get_top_DIE().attributes['DW_AT_name'].value.decode().endswith('/drivers/gpu/pvr_gpu_service.c'):
                continue
            for die in cu.iter_DIEs():
                if die.tag == 'DW_TAG_structure_type' and die.attributes.get('DW_AT_name') and die.attributes['DW_AT_name'].value == b'pvr_gpu_service':
                    for member in die.iter_children():
                        if member.tag == 'DW_TAG_member' and member.attributes.get('DW_AT_name') and member.attributes['DW_AT_name'].value == b'performance':
                            typ = member.get_DIE_from_attribute('DW_AT_type')
                            performance = {m.attributes['DW_AT_name'].value.decode(): m.attributes['DW_AT_data_member_location'].value for m in typ.iter_children() if m.tag == 'DW_TAG_member'}
    assert performance, 'no performance member in struct pvr_gpu_service'
    return image, enums, performance


def run(image_path, case):
    image, enums, performance = load(image_path)
    u = machine()
    map_segments(u, image.segments, extra=((SCRATCH, 0x40000),))
    service, queue, task = SCRATCH + 0x1000, SCRATCH + 0x10000, SCRATCH + 0x24000
    state = {'now': 100, 'wakes': 0, 'waits': [], 'blocked': False, 'index': None, 'samples': 0, 'locks': 0,
             'bursts': [], 'runs': [], 'last': 100, 'began': 100, 'yields': 0, 'lends': [], 'lending': 0}
    measured_idle = case in ('idle-measured', 'idle-immediate', 'idle-clock-reversal', 'idle-duration-overflow')

    def put(address, value, width=8):
        u.mem_write(address, int(value).to_bytes(width, 'little'))

    def get(address, width=8):
        return int.from_bytes(u.mem_read(address, width), 'little')

    def field(base, typ, name):
        return base + image.layouts[typ][name]

    def set_field(base, typ, name, value, width=8):
        put(field(base, typ, name), value, width)

    put(image.address('instance', UNIT), service)
    set_field(service, 'pvr_gpu_service', 'initialized', 1, 4)
    set_field(service, 'pvr_gpu_service', 'phase', enums['PVR_GPU_SERVICE_READY'], 4)
    set_field(service, 'pvr_gpu_service', 'worker', task)
    set_field(service, 'pvr_gpu_service', 'requests', 0x8800)
    if case == 'idle-duration-overflow':
        set_field(service, 'pvr_gpu_service', 'idle_wait_us', 0xfffffffffffffff0)
    config = field(service, 'pvr_gpu_service', 'config')
    set_field(config, 'pvr_gpu_service_config', 'compute_queue', queue)
    set_field(config, 'pvr_gpu_service_config', 'job_irq_ack', SCRATCH + 0x200)
    start_ops = field(config, 'pvr_gpu_service_config', 'start')
    set_field(start_ops, 'pvr_gpu_start_ops', 'now', SCRATCH + 0x100)
    irq_ops = field(config, 'pvr_gpu_service_config', 'irq')
    put(irq_ops, SCRATCH + 0x200)
    fast = field(queue, 'pvr_compute_queue', 'fast')
    set_field(fast, 'pvr_compute_fast', 'enabled', 1, 4)
    client = SCRATCH + 0x30000
    set_field(service, 'pvr_gpu_service', 'clients', client)
    set_field(service, 'pvr_gpu_service', 'client_count', 1, 4)
    set_field(client, 'pvr_gpu_service_client', 'task', task)
    closing_locked = case in ('shutdown-lock-expiry', 'shutdown-lock-timer-error')
    if closing_locked or case in ('job-deadline', 'completed-job', 'during-arm'):
        entry = field(fast, 'pvr_compute_fast', 'entry')
        if 'capacity' in image.layouts['pvr_compute_fast']:
            set_field(fast, 'pvr_compute_fast', 'capacity', 1, 4)
            entry = SCRATCH + 0x2C000
            set_field(fast, 'pvr_compute_fast', 'entry', entry)
        set_field(entry, 'pvr_compute_fast_entry', 'serial', 1, 4)
        set_field(entry, 'pvr_compute_fast_entry', 'deadline', 12345)
        set_field(fast, 'pvr_compute_fast', 'submitted', 1, 4)
        set_field(fast, 'pvr_compute_fast', 'used', 1, 4)
        if case == 'completed-job':
            set_field(fast, 'pvr_compute_fast', 'completed', 1, 4)
    if case == 'attached-fault':
        # The producer released the lock after step missed it but before the worker armed its wait.
        peer = SCRATCH + 0x18000
        set_field(queue, 'pvr_compute_queue', 'next', peer)
        set_field(peer, 'pvr_compute_queue', 'transport_owner', queue)
        peer_fast = field(peer, 'pvr_compute_queue', 'fast')
        for name in ('enabled', 'submitted', 'completed', 'used'):
            set_field(peer_fast, 'pvr_compute_fast', name, 1, 4)
        set_field(peer_fast, 'pvr_compute_fast', 'irq_error', enums['GPU_QUEUE_HANG'], 4)
        set_field(peer_fast, 'pvr_compute_fast', 'armed_deadline', 12345)
    if case in ('close-performance-busy', 'shutdown-lock-expiry', 'owner-lock'):
        # An expired performance ticket cannot retire until the producer unlocks.
        perf = field(service, 'pvr_gpu_service', 'performance')
        put(perf + performance['ticket'], 1)
        put(perf + performance['deadline'], state['now'] - 1)
    if closing_locked:
        set_field(config, 'pvr_gpu_service_config', 'park', SCRATCH + 0x210)
        set_field(queue, 'pvr_compute_queue', 'phase', enums['PVR_COMPUTE_QUEUE_IN_FLIGHT'], 4)
        set_field(queue, 'pvr_compute_queue', 'owed', 1, 4)
        state['notified'] = 0
    holder = SCRATCH + 0x23000
    contended = case == 'direct-lock-expiry'
    if closing_locked or case == 'owner-lock' or contended:
        set_field(fast, 'pvr_compute_fast', 'locked', holder)
    if contended:
        set_field(fast, 'pvr_compute_fast', 'completed', 1, 4)
    close_case = case in ('subtick-close', 'close-wait-refused', 'close-attached')
    direct_case = contended or close_case or case in ('direct-during-arm', 'direct-expiry', 'direct-wait-refused')
    if direct_case or closing_locked:
        submitter = SCRATCH + 0x2D000
        modern = 'clients' in image.layouts['pvr_compute_queue']
        if modern:
            set_field(queue, 'pvr_compute_queue', 'clients', submitter)
            set_field(queue, 'pvr_compute_queue', 'client_count', 1, 4)
            set_field(submitter, 'pvr_compute_queue_client', 'task', task)
        submitter_fields = (submitter, 'pvr_compute_queue_client') if modern else (queue, 'pvr_compute_queue')
        pending_fields = submitter_fields if modern else (fast, 'pvr_compute_fast')
        if closing_locked:
            set_field(*submitter_fields, 'slot_state', enums['PVR_COMPUTE_QUEUE_TAKEN'], 4)
        else:
            state['now'] = 12000
        put(image.address('instance', '/drivers/gpu/gpu_queue.c'), queue)
        set_field(queue, 'pvr_compute_queue', 'service', service)
        set_field(queue, 'pvr_compute_queue', 'generation', 1, 4)
        set_field(queue, 'pvr_compute_queue', 'create_done', 1, 4)
        set_field(*submitter_fields, 'client_owed', 1, 4)
        set_field(*submitter_fields, 'completions', 0x8801)
        set_field(*pending_fields, 'pending', 1, 4)
        set_field(service, 'pvr_gpu_service', 'event_phase', enums['PVR_GPU_SERVICE_READY'], 4)
    lifecycle_case = case in ('worker-start-wait', 'lifecycle-retry-overhead', 'recovery-stop-retry', 'platform-retry-overhead')
    if lifecycle_case:
        set_field(service, 'pvr_gpu_service', 'phase', enums['PVR_GPU_SERVICE_STARTING'], 4)
        set_field(service, 'pvr_gpu_service', 'deadline', 12345)
        start = field(service, 'pvr_gpu_service', 'start')
        set_field(start, 'pvr_gpu_start', 'phase', enums['PVR_GPU_START_RUNNING'], 4)
        set_field(start, 'pvr_gpu_start', 'deadline', 12345)
        ops = field(start, 'pvr_gpu_start', 'ops')
        set_field(ops, 'pvr_gpu_start_ops', 'now', SCRATCH + 0x100)
        set_field(ops, 'pvr_gpu_start_ops', 'started', SCRATCH + 0x110)
        step = field(start, 'pvr_gpu_start', 'steps')
        set_field(step, 'pvr_gpu_start_step', 'kind', enums['WAIT_BOOT'], 4)
        if case == 'lifecycle-retry-overhead':
            wait = field(start, 'pvr_gpu_start', 'wait')
            set_field(wait, 'a733_gpu_wait', 'next_wait_us', 90)
            set_field(wait, 'a733_gpu_wait', 'kind', 1, 4)
        elif case == 'recovery-stop-retry':
            set_field(service, 'pvr_gpu_service', 'phase', enums['PVR_GPU_SERVICE_RECOVERING'], 4)
            stop = field(service, 'pvr_gpu_service', 'stop')
            set_field(stop, 'pvr_gpu_stop', 'deadline', 12345)
            wait = field(stop, 'pvr_gpu_stop', 'wait')
            set_field(wait, 'a733_gpu_wait', 'next_wait_us', 150)
            set_field(wait, 'a733_gpu_wait', 'kind', 1, 4)
        elif case == 'platform-retry-overhead':
            set_field(service, 'pvr_gpu_service', 'phase', enums['PVR_GPU_SERVICE_ENABLING'], 4)
            backend, platform = SCRATCH + 0x27000, SCRATCH + 0x29000
            set_field(config, 'pvr_gpu_service_config', 'context', backend)
            set_field(config, 'pvr_gpu_service_config', 'next_wait', image.address('next_wait', '/platform/a733/gpu_backend.c'))
            set_field(backend, 'a733_gpu_backend', 'power', platform)
            power = field(platform, 'a733_gpu_platform', 'power')
            set_field(power, 'a733_gpu_power', 'phase', enums['A733_GPU_POWER_STARTING'], 4)
            set_field(power, 'a733_gpu_power', 'deadline', 12345)
            wait = field(power, 'a733_gpu_power', 'wait')
            set_field(wait, 'a733_gpu_wait', 'next_wait_us', 90)
            set_field(wait, 'a733_gpu_wait', 'kind', 1, 4)
    if case == 'client-notify-phase':
        # A client publishes while the worker is between phases: the published
        # phase stays the worker's last publication; the sequence advances.
        set_field(service, 'pvr_gpu_service', 'phase', enums['PVR_GPU_SERVICE_STOPPING'], 4)
        set_field(service, 'pvr_gpu_service', 'event_phase', enums['PVR_GPU_SERVICE_READY'], 4)
        set_field(service, 'pvr_gpu_service', 'event_sequence', 5)
        set_field(client, 'pvr_gpu_service_client', 'event_waiting', 1, 4)
        set_field(client, 'pvr_gpu_service_client', 'event_index', 2, 4)
    state['notified'] = 0
    client_case = case in ('before-arm', 'during-arm', 'expiry')
    if client_case:
        assert 'event_sequence' in image.layouts['pvr_gpu_service'], 'native event waits absent'
        set_field(service, 'pvr_gpu_service', 'event_sequence', 2 if case == 'before-arm' else 1)
    hooks = {}
    for name in ('sunstone_deadline_register', 'sunstone_deadline_wait_until', 'sunstone_deadline_task_wait_until',
                 'sunstone_deadline_now_us',
                 'sunstone_deadline_notify_index', 'ulTaskGenericNotifyTake', 'xQueueReceive',
                 'uxQueueMessagesWaiting', 'xTaskGetSchedulerState', 'xTaskGetCurrentTaskHandle',
                 'vTaskEnterCritical', 'vTaskExitCritical', 'xTaskGenericNotify', 'platform_panic',
                 'pvr_gpu_call', 'pvr_gpu_service_send_epoch', 'pvr_gpu_service_collect', 'os_space_lock_count',
                 'uxTaskPriorityGet', 'uxTaskBasePriorityGet', 'xTaskGetApplicationTaskTag', 'ss_kernel_lend',
                 'ss_kernel_lend_end'):
        if name in image.symbols:
            hooks[image.address(name)] = name
    if closing_locked:
        for name in ('vTaskSuspend', 'xQueueGenericSend'):
            hooks[image.address(name)] = name
    elif case != 'worker-start-wait':
        hooks[image.address('step', UNIT)] = 'step'
    hooks[SCRATCH + 0x100] = 'clock'
    hooks[SCRATCH + 0x110] = 'started'
    hooks[SCRATCH + 0x200] = 'mask'

    def ret(value=0):
        u.reg_write(UC_ARM64_REG_X0, value)
        u.reg_write(UC_ARM64_REG_PC, u.reg_read(UC_ARM64_REG_LR))

    def hook(uc, address, size, unused):
        name = hooks.get(address)
        if name is None:
            return
        args = [uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(5)]
        if name in WAITS and (args[2] or name.startswith('sunstone')):
            # A stop never suspends a task that counts a lock (include/os_space.h), so none may sleep with one.
            assert state['locks'] == 0, (case, 'sleeps with a lock counted', name)
        if name == 'os_space_lock_count':
            state['locks'] += 1 if args[0] & 0xffffffff == 1 else -1
            ret()
        elif name == 'step' and case == 'cpu-work':
            state['now'] += STEP_US
            ret(1)
        elif name in ('vTaskEnterCritical', 'vTaskExitCritical', 'step'):
            ret()
        elif name == 'mask':
            ret(1)
        elif name == 'started':
            state['samples'] += 1
            put(args[1], 0, 4)
            ret(1)
        elif name == 'platform_panic':
            raise AssertionError(('native assertion', case, args))
        elif name == 'clock':
            put(args[1], state['now'])
            ret(1)
        elif name == 'sunstone_deadline_now_us':
            ret(state['now'])
        elif name == 'sunstone_deadline_register':
            assert not (client_case or direct_case), 'GPU client registered a deadline slot'
            ret(1)
        elif name == 'sunstone_deadline_notify_index':
            ret(2)
        elif name == 'xTaskGetCurrentTaskHandle':
            ret(task)
        elif name == 'xTaskGetSchedulerState':
            ret(2)
        elif name in ('uxTaskPriorityGet', 'uxTaskBasePriorityGet'):
            # The client is an application task at 5, above the worker's declared priority (0 in this fixture), so its
            # wait lends the worker its priority (include/os_priority_order.h).
            ret(5)
        elif name == 'xTaskGetApplicationTaskTag':
            ret(0x9000)
        elif name == 'ss_kernel_lend':
            assert not state['lending'], (case, 'nested loan')
            state['lending'] = 1
            state['lends'].append(args[0])
            ret()
        elif name == 'ss_kernel_lend_end':
            assert state['lending'], (case, 'loan ended twice')
            state['lending'] = 0
            ret()
        elif name == 'xQueueGenericSend':
            ret(1)
        elif name == 'vTaskSuspend':
            assert args[0] == 0
            state['suspended'] = True
            uc.emu_stop()
        elif name == 'uxQueueMessagesWaiting':
            ret()
        elif name == 'xTaskGenericNotify':
            if case == 'attached-fault':
                assert args[0] == task and args[1] == 0
            state['notified'] += 1
            ret(1)
        elif name == 'xQueueReceive' and case == 'cpu-work':
            # The worker looks for a request after each burst, before it yields or blocks, and again after it blocked.
            state['bursts'].append(state['now'] - state['last'])
            state['last'] = state['now']
            ret()
        elif name == 'xQueueReceive':
            wait = args[2]
            if wait:
                if wait in (0xffffffff, 0xffffffffffffffff):
                    state['blocked'] = True
                    uc.emu_stop()
                else:
                    state['now'] += wait * 1000
                    state['wakes'] += 1
                    if state['now'] >= 1000100:
                        uc.emu_stop()
                    else:
                        ret()
            else:
                ret()
        elif name == 'ulTaskGenericNotifyTake':
            if args[2]:
                assert args[2] in (0xffffffff, 0xffffffffffffffff), ('tick timeout', args)
                if measured_idle:
                    state['now'] += -1 if case == 'idle-clock-reversal' else 0 if case == 'idle-immediate' else 1000000
                    ret(1)
                else:
                    state['blocked'] = True
                    uc.emu_stop()
            else:
                state['index'] = args[0]
                ret()
        elif name == 'pvr_gpu_service_send_epoch':
            state['operation'] = get(field(args[2], 'pvr_gpu_service_request', 'operation'), 4)
            put(args[4], 1)
            ret(1)
        elif name == 'pvr_gpu_service_collect' and case == 'close-wait-refused':
            ret(0)
        elif name == 'pvr_gpu_service_collect':
            phase = 'PVR_GPU_SERVICE_STOPPED' if state['operation'] == enums['PVR_GPU_SERVICE_CLOSE'] else 'PVR_GPU_SERVICE_READY'
            set_field(args[2], 'pvr_gpu_service_reply', 'result', enums['PVR_GPU_SERVICE_OK'], 4)
            set_field(args[2], 'pvr_gpu_service_reply', 'phase', enums[phase], 4)
            ret(1)
        elif name == 'pvr_gpu_call':
            assert direct_case and args[0] == 2
            if contended:
                ret(enums['GPU_QUEUE_BUSY'])
                return
            record = field(args[1], 'fast_call', 'record')
            put(record, 7, 4)
            put(record + 4, enums['GPU_QUEUE_OK'], 2)
            set_field(*submitter_fields, 'client_owed', 0, 4)
            set_field(*submitter_fields, 'slot_state', enums['PVR_COMPUTE_QUEUE_IDLE'], 4)
            ret(enums['GPU_QUEUE_OK'])
        elif name in ('sunstone_deadline_wait_until', 'sunstone_deadline_task_wait_until'):
            state['waits'].append(args[0])
            if name == 'sunstone_deadline_task_wait_until':
                assert args[1] == 2, ('GPU wait used a different index from its producer', args)
            if contended or closing_locked:
                assert state['lending'] and state['lends'][-1] == holder
            if contended:
                assert get(field(*submitter_fields, 'lock_waiter'), 4)
                state['now'] = args[0]
                ret(1)
                return
            if closing_locked:
                assert args[0] == 900 and len(state['waits']) <= 2, state
                if len(state['waits']) == 1:
                    # An unrelated notification must not extend the deadline.
                    state['now'] += 100
                    ret(0)
                elif case == 'shutdown-lock-expiry':
                    state['now'] = args[0]
                    ret(1)
                else:
                    ret(0xffffffffffffffff)
                return
            assert not get(field(fast, 'pvr_compute_fast', 'locked'), 4), 'owner slept while the transport lock remained held'
            if case == 'cpu-work':
                state['runs'].append((state['began'], state['now'], args[0]))
                state['now'] = state['last'] = state['began'] = args[0]
                if len(state['runs']) == 3:
                    uc.emu_stop()
                else:
                    ret(1)
            elif lifecycle_case:
                assert args[0] == 150, (case, 'wrong controller retry deadline', state)
                uc.emu_stop()
            elif direct_case:
                assert args[0] == 12345, ('absolute deadline rounded to a tick', args)
                if case in ('direct-wait-refused', 'close-wait-refused'):
                    ret(0xffffffffffffffff)
                    return
                state['now'] = args[0] if case == 'direct-expiry' else args[0] - 1
                if case != 'direct-expiry':
                    set_field(fast, 'pvr_compute_fast', 'completed', 1, 4)
                ret(1 if case == 'direct-expiry' else 0)
            elif client_case:
                assert get(field(client, 'pvr_gpu_service_client', 'event_waiting'), 4) == 1
                assert get(field(client, 'pvr_gpu_service_client', 'event_index'), 4) == 2
                if case == 'during-arm':
                    set_field(service, 'pvr_gpu_service', 'event_sequence', 2)
                    set_field(client, 'pvr_gpu_service_client', 'event_gave', 1, 4)
                    ret(0)
                else:
                    state['now'] = args[0]
                    ret(1)
            else:
                uc.emu_stop()
        else:
            raise AssertionError(name)

    def supervisor_call(uc, number, unused):
        assert case == 'cpu-work', (case, 'exception', number)
        state['yields'] += 1

    u.hook_add(UC_HOOK_CODE, hook)
    u.hook_add(UC_HOOK_INTR, supervisor_call)
    u.reg_write(UC_ARM64_REG_PSTATE, 4)
    u.reg_write(UC_ARM64_REG_SP, SCRATCH + 0x3f000)
    u.reg_write(UC_ARM64_REG_LR, SCRATCH)
    u.reg_write(UC_ARM64_REG_X0, service)
    if closing_locked:
        # The worker has consumed the supervisor's wake. A failed producer
        # still owns the transport and a submitted fence has no completion.
        u.reg_write(UC_ARM64_REG_X0 + 1, 900)
        u.emu_start(image.address('pvr_gpu_service_quiesce'), SCRATCH, count=100000)
        assert u.reg_read(UC_ARM64_REG_X0) == 1 and state['notified'] == 1
        u.reg_write(UC_ARM64_REG_LR, SCRATCH)
        u.reg_write(UC_ARM64_REG_X0, service)
    if measured_idle:
        u.reg_write(UC_ARM64_REG_X0 + 1, SCRATCH + 0x26000)
        u.reg_write(UC_ARM64_REG_X0 + 2, 0)
        u.reg_write(UC_ARM64_REG_X0 + 3, 0)
        function = image.address('wait_request', UNIT)
    elif case == 'close-performance-busy':
        function = image.address('pvr_gpu_service_close_ready')
    elif direct_case:
        if close_case:
            if case == 'close-attached':
                set_field(queue, 'pvr_compute_queue', 'next', SCRATCH + 0x18000)
            u.reg_write(UC_ARM64_REG_X0, 1)
            u.reg_write(UC_ARM64_REG_X0 + 1, 12345)
            u.reg_write(UC_ARM64_REG_X0 + 2, enums['PVR_GPU_SERVICE_CLOSE'])
            function = image.address('lifetime_until', '/drivers/gpu/gpu_queue.c')
        else:
            u.reg_write(UC_ARM64_REG_X0, queue)
            u.reg_write(UC_ARM64_REG_X0 + 1, 1)
            u.reg_write(UC_ARM64_REG_X0 + 2, SCRATCH + 0x25000)
            u.reg_write(UC_ARM64_REG_X0 + 3, 12345)
            u.reg_write(UC_ARM64_REG_X0 + 4, 0)
            function = image.address('direct_wait_until', '/drivers/gpu/gpu_queue.c')
    elif case == 'client-notify-phase':
        function = image.address('pvr_gpu_service_notify_clients')
    elif client_case:
        u.reg_write(UC_ARM64_REG_X0 + 1, 1)
        u.reg_write(UC_ARM64_REG_X0 + 2, 12345)
        function = image.address('pvr_gpu_service_wait_event')
    else:
        function = image.address('worker', UNIT)
    u.emu_start(function, SCRATCH, count=10000000)
    if case in ('shutdown-lock-expiry', 'owner-lock'):
        assert get(perf + performance['ticket']) == 1
    if case == 'owner-lock':
        assert get(field(queue, 'pvr_compute_queue', 'owner_waiting'), 4) == 1
    if closing_locked:
        assert state['waits'] == [900, 900] and state['suspended'], state
        assert not get(field(queue, 'pvr_compute_queue', 'owner_waiting'), 4)
        assert get(field(service, 'pvr_gpu_service', 'quiesce'), 4) == 3
        assert get(field(service, 'pvr_gpu_service', 'deadline_wakes')) == (case == 'shutdown-lock-expiry')
        assert get(field(queue, 'pvr_compute_queue', 'owed'), 4) == 1
        assert get(field(*submitter_fields, 'client_owed'), 4) == 1
        assert get(field(*pending_fields, 'pending'), 4) == 1
        assert get(field(queue, 'pvr_compute_queue', 'lost'), 4) == 0
        assert get(field(fast, 'pvr_compute_fast', 'locked')) == holder
        assert state['lends'] == [holder, holder] and not state['lending']
        assert get(field(fast, 'pvr_compute_fast', 'used'), 4) == 1
        assert get(field(entry, 'pvr_compute_fast_entry', 'serial'), 4) == 1
    elif measured_idle:
        assert u.reg_read(UC_ARM64_REG_PC) == SCRATCH
        values = [get(field(service, 'pvr_gpu_service', name)) for name in
                  ('event_wakes', 'deadline_wakes', 'idle_wakes', 'idle_wait_us')]
        duration = 0xffffffffffffffff if case in ('idle-clock-reversal', 'idle-duration-overflow') else 0 if case == 'idle-immediate' else 1000000
        assert values == [1, 0, 1, duration], (case, values)
        state['owner_counters'] = values
    elif case == 'close-performance-busy':
        assert u.reg_read(UC_ARM64_REG_PC) == SCRATCH
        assert u.reg_read(UC_ARM64_REG_X0) == 0 and not state['waits']
    elif case == 'close-attached':
        assert u.reg_read(UC_ARM64_REG_PC) == SCRATCH and not state['waits']
        assert u.reg_read(UC_ARM64_REG_X0) == enums['GPU_QUEUE_BUSY']
        assert not get(field(queue, 'pvr_compute_queue', 'close_pending'), 4)
        assert get(field(*submitter_fields, 'client_owed'), 4) == 1
    elif direct_case:
        assert u.reg_read(UC_ARM64_REG_PC) == SCRATCH, (case, 'execution budget')
        assert state['waits'] == [12345], state
        assert state['index'] == 2, 'direct waiter cleanup used an application-owned index'
        # A refused deadline wait is a fault: no retry can succeed.
        if not close_case:
            assert state['lends'] == ([holder] if contended else []) and not state['lending']
            assert not get(field(*submitter_fields, 'lock_waiter'), 4)
        expected = {'direct-lock-expiry': 'GPU_QUEUE_TIMEOUT', 'direct-expiry': 'GPU_QUEUE_TIMEOUT', 'direct-wait-refused': 'GPU_QUEUE_FAULT',
                    'close-wait-refused': 'GPU_QUEUE_FAULT'}.get(case, 'GPU_QUEUE_OK')
        assert u.reg_read(UC_ARM64_REG_X0) == enums[expected], (case, 'result', u.reg_read(UC_ARM64_REG_X0), enums[expected])
        if contended or case in ('direct-expiry', 'direct-wait-refused'):
            assert get(field(*pending_fields, 'pending'), 4) == 1
            assert get(field(*submitter_fields, 'client_owed'), 4) == 1
    elif case == 'client-notify-phase':
        assert u.reg_read(UC_ARM64_REG_PC) == SCRATCH, (case, 'execution budget')
        published = get(field(service, 'pvr_gpu_service', 'event_phase'), 4)
        assert published == enums['PVR_GPU_SERVICE_READY'], ('client published the worker phase', published)
        assert get(field(service, 'pvr_gpu_service', 'event_sequence')) == 6
        assert get(field(client, 'pvr_gpu_service_client', 'event_gave'), 4) == 1 and state['notified'] == 1, state
    elif client_case:
        assert u.reg_read(UC_ARM64_REG_PC) == SCRATCH, (case, 'execution budget')
        assert u.reg_read(UC_ARM64_REG_X0) == (1 if case == 'expiry' else 0)
        assert state['waits'] == ([] if case == 'before-arm' else [12345])
        assert get(field(client, 'pvr_gpu_service_client', 'event_waiting'), 4) == 0
        # A client that waits lends the worker its priority until the event or the deadline; one that saw the event
        # before arming does not wait and lends nothing.
        assert state['lends'] == ([] if case == 'before-arm' else [task]) and not state['lending'], state
        if case == 'during-arm':
            assert state['index'] == 2, 'late event hint leaked from runtime wait'
    elif lifecycle_case:
        assert state['waits'] == [150], state
        assert state['samples'] == (1 if case == 'worker-start-wait' else 0), state
    elif case == 'attached-fault':
        assert state['notified'] == 1 and not state['waits'], state
        assert not get(field(peer_fast, 'pvr_compute_fast', 'armed_deadline'))
    elif case == 'job-deadline':
        assert state['waits'] == [12345], state
    elif case == 'cpu-work':
        # While the device always has CPU work left, a burst ends within PVR_GPU_SERVICE_BURST_US and a step, and after
        # PVR_GPU_SERVICE_CPU_RUN_US of bursts the worker blocks, so that a task of lower priority runs on its core.
        assert len(state['runs']) == 3 and state['yields'] >= 3 * 4, (case, 'the worker never blocked', state)
        for began, ended, until in state['runs']:
            assert 1000 <= ended - began <= 1000 + 200 + STEP_US and until == ended + 1000, (case, state['runs'])
        assert max(state['bursts']) <= 200 + STEP_US, (case, 'burst', state['bursts'])
    else:
        assert state['blocked'] and not state['waits'], (case, 'unsolicited idle wake', state)
    return {'case': case, **state}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--baseline-image', type=Path)
    args = parser.parse_args()
    rows = [run(args.image, case) for case in ('idle', 'idle-measured', 'idle-immediate', 'idle-clock-reversal', 'idle-duration-overflow', 'completed-job', 'attached-fault', 'job-deadline', 'owner-lock',
                                              'shutdown-lock-expiry', 'shutdown-lock-timer-error',
                                              'before-arm', 'during-arm', 'expiry', 'direct-during-arm', 'direct-expiry', 'direct-lock-expiry', 'subtick-close', 'close-attached', 'close-performance-busy',
                                              'client-notify-phase', 'direct-wait-refused', 'close-wait-refused',
                                              'worker-start-wait', 'lifecycle-retry-overhead', 'recovery-stop-retry', 'platform-retry-overhead', 'cpu-work')]
    baseline = None
    if args.baseline_image:
        try:
            run(args.baseline_image, 'idle')
        except AssertionError as failure:
            baseline = str(failure)
            assert 'unsolicited idle wake' in baseline, baseline
        else:
            raise AssertionError('baseline unexpectedly blocks without an event')
    args.output.mkdir(parents=True, exist_ok=False)
    save(args.output / 'results.json', {'physical_access': False, 'cases': rows,
         'image_sha256': hashlib.sha256(args.image.read_bytes()).hexdigest(),
         'baseline_failure': baseline, 'idle_wakes_per_second': 0})
    print('PASS native GPU event waits:', len(rows), 'cases; modeled idle wakes 0/s')


if __name__ == '__main__':
    main()
