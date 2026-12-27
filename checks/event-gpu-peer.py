#!/usr/bin/env python3
"""Execute GPU peer notification selection, startup and precise fence waits.

The actual application selector, runtime deadline wait and GPU notification
publishers execute. Kernel delivery, task-local pointers and timeline values are modeled. Each wait
case runs on both of the runtime's wait paths: the published path that CPU0's timer ends, and the
kernel's precise wait on CPUs 1-7 (ss_kernel_notify_take_until), whose notification index must be
the same. The four-second primary/peer ordering
models the failed lifecycle handshake, not a physical latency prediction.
"""
import argparse
import hashlib
from functools import lru_cache
from pathlib import Path
from unicorn import UC_HOOK_CODE
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP
from elf_image import Image
from harness import machine, save, skip_crumbs, map_segments

SCRATCH = 0x50000000

GATE_RUNS = [['--image', '{elf:ret-gpu}', '--output', '{output}']]
CHECK_INPUTS = ['apps/os/application.c', 'runtime/deadline.c', 'drivers/gpu/gpu_queue.c',
                'drivers/gpu/pvr_compute_queue.c', 'include/pvr_compute_fast.h', 'include/sunstone_notify.h',
                'apps/gpu-queue-peer/main.c', 'apps/gpu-lifecycle/main.c']
APP = '/apps/os/application.c'
TYPES = {'ss_application', 'pvr_compute_fast_entry',
         'pvr_gpu_service', 'pvr_gpu_service_config', 'pvr_compute_queue', 'pvr_compute_fast', 'fast_call',
         'pvr_mips_buffer', 'pvr_fw_buffer', 'pvr_compute_queue_client', 'gpu_peer', 'ss_gpu_share_set', 'ss_gpu_share'}


@lru_cache(maxsize=None)
def load(path):
    image = Image(path, TYPES)
    image.pvr_mips_buffer_bytes = image.sizes['pvr_mips_buffer']
    image.pvr_compute_queue_client_bytes = image.sizes['pvr_compute_queue_client']
    return image


def run(path, case, ready_index=None, completion_index=None, own=False):
    image = load(path)
    shared_wait = 'sunstone_deadline_task_wait_until' in image.symbols
    u = machine()
    # The board's counter runs at 24 MHz; the OS's no-deadline wait (OS_NO_DEADLINE_US) is the largest time that
    # frequency's counter can express, so the conversion needs the board's value.
    u.cpr_write(3, 3, 14, 0, 0, 24000000)
    map_segments(u, image.segments, extra=((SCRATCH, 0x40000),))
    skip_crumbs(u, image)
    task, peer, service, queue = SCRATCH + 0x1000, SCRATCH + 0x1100, SCRATCH + 0x3000, SCRATCH + 0x10000
    current = peer if 'peer' in case or case.startswith('startup-') else task
    state = {'now': 1100, 'wait_indices': [], 'callback': False, 'publisher_index': None, 'task_local': {}}

    def put(address, value, width=8):
        u.mem_write(address, int(value).to_bytes(width, 'little'))

    def get(address, width=8):
        return int.from_bytes(u.mem_read(address, width), 'little')

    def field(base, typ, name):
        return base + image.layouts[typ][name]

    registered = 'clients' in image.layouts['pvr_compute_queue']
    peer_state = SCRATCH + 0x2a000 if registered else 0
    if registered:
        submitters = SCRATCH + 0x28000
        peer_submitter = submitters + image.pvr_compute_queue_client_bytes
        put(image.address('gpu_peers', APP), peer_state)
        put(image.address('gpu_peer_count', APP), 1, 4)
        put(field(peer_state, 'gpu_peer', 'task'), peer)
        shares = image.address('ss_gpu_shares')
        assert get(field(shares, 'ss_gpu_share_set', 'count'), 4) == 1
        declaration = get(field(shares, 'ss_gpu_share_set', 'peers'))
        assert get(field(declaration, 'ss_gpu_share', 'main')) == image.address('gpu_queue_peer_main')
        put(field(peer_state, 'gpu_peer', 'declaration'), declaration)
        put(field(queue, 'pvr_compute_queue', 'clients'), submitters)
        put(field(queue, 'pvr_compute_queue', 'client_count'), 2, 4)
    else:
        put(image.address('peer_task', APP), peer)
    put(image.address('main_task', APP), task)
    fast = field(queue, 'pvr_compute_queue', 'fast')
    def peer_field(name, width=4):
        return field(peer_submitter, 'pvr_compute_queue_client', name) if registered else field(fast, 'pvr_compute_fast', name) + width

    put(field(fast, 'pvr_compute_fast', 'enabled'), 1, 4)
    put(peer_field('pending'), 2, 4)
    put(field(fast, 'pvr_compute_fast', 'completed'), 1, 4)
    put(field(queue, 'pvr_compute_queue', 'service'), service)
    if case in ('fast-irq-publisher', 'fast-task-publisher'):
        put(peer_field('task', 8), peer)
        if case == 'fast-irq-publisher':
            put(field(fast, 'pvr_compute_fast', 'submitted'), 2, 4)
            put(peer_field('waiter'), 2, 4)
            if 'capacity' in image.layouts['pvr_compute_fast']:
                put(field(fast, 'pvr_compute_fast', 'capacity'), 1, 4)
                put(field(fast, 'pvr_compute_fast', 'entry'), SCRATCH + 0x2c000)
                put(field(SCRATCH + 0x2c000, 'pvr_compute_fast_entry', 'deadline'), state['now'] + 1)
            timeline_buffer = field(queue, 'pvr_compute_queue', 'firmware') + 5 * image.pvr_mips_buffer_bytes
            put(field(field(timeline_buffer, 'pvr_mips_buffer', 'storage'), 'pvr_fw_buffer', 'cpu'), SCRATCH + 0x26000)
            put(SCRATCH + 0x26000, 2, 4)
            config = field(service, 'pvr_gpu_service', 'config')
            put(field(config, 'pvr_gpu_service_config', 'job_now'), SCRATCH + 0x200)
        else:
            put(peer_field('lock_waiter'), 1, 4)
            put(field(fast, 'pvr_compute_fast', 'locked'), 1, 4)
    if case == 'lost-peer':
        put(image.address('peer_queue', APP), queue)
        put(image.address('instance', '/drivers/gpu/gpu_queue.c'), queue)
        put(field(peer_state, 'gpu_peer', 'client'), 1, 4)
        put(peer_field('task'), peer)
        put(peer_field('client_owed'), 1, 4)
        put(field(queue, 'pvr_compute_queue', 'lost'), 1, 4)
        put(field(field(service, 'pvr_gpu_service', 'config'), 'pvr_gpu_service_config', 'job_irq_ack'), 1)
    if case in ('startup-before-arm', 'lost-peer'):
        put(image.address('peer_ready', APP), 1, 4)
    if case == 'ready-publisher':
        current = task
        app = image.address('ss_application')
        put(field(app, 'ss_application', 'main'), SCRATCH + 0x20000)

    hooks = {}
    for name in ('xTaskGetCurrentTaskHandle', 'xTaskGetSchedulerState', 'xTaskGetApplicationTaskTag', 'vTaskEnterCritical',
                 'vTaskExitCritical', 'sunstone_deadline_now_us', 'sunstone_deadline_kick',
                 'ulTaskGenericNotifyTake', 'pvr_gpu_call', 'ss_fail',
                 'gpu_queue_peer_main', 'board_service_deadline_register', 'application_entry_ready',
                 'os_application_live', 'board_live', 'os_storage_settled', 'a733_smp_counter', 'xTaskGenericNotify', 'vTaskGenericNotifyGiveFromISR',
                 'pvTaskGetThreadLocalStoragePointer', 'vTaskSetThreadLocalStoragePointer',
                 'ss_kernel_own_deadlines', 'ss_kernel_notify_take_until', 'os_space_lock_count'):
        if name in image.symbols:
            hooks[image.address(name)] = name
    hooks[SCRATCH + 0x200] = 'job-clock'

    def ret(value=0):
        u.reg_write(UC_ARM64_REG_X0, value)
        u.reg_write(UC_ARM64_REG_PC, u.reg_read(UC_ARM64_REG_LR))

    def hook(uc, address, size, unused):
        name = hooks.get(address)
        if name is None:
            return
        args = [uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(5)]
        if name == 'xTaskGetCurrentTaskHandle':
            ret(current)
        elif name == 'xTaskGetApplicationTaskTag':
            assert not state['task_local'], (case, 'task tag read after deadline registration')
            ret(SCRATCH + 0x22000 if case == 'main-selector' or (registered and current == peer) else 0)
        elif name in ('vTaskEnterCritical', 'vTaskExitCritical', 'sunstone_deadline_kick'):
            ret()
        elif name == 'pvTaskGetThreadLocalStoragePointer':
            ret(state['task_local'].get('%x:%d' % (current, args[1]), 0))
        elif name == 'vTaskSetThreadLocalStoragePointer':
            state['task_local']['%x:%d' % (current, args[1])] = args[2]
            ret()
        elif name == 'sunstone_deadline_now_us':
            ret(state['now'])
        elif name == 'a733_smp_counter':
            ret(state['now'] * 24)
        elif name in ('board_service_deadline_register', 'application_entry_ready', 'os_application_live', 'board_live',
                      'os_storage_settled'):
            ret(1)                      # the board is live and the volume's mount has settled
        elif name == 'xTaskGetSchedulerState':
            ret(2)
        elif name == 'ss_fail':
            assert case == 'lost-peer' and args[0] == 0x75c, (case, args[0])
            state['failure'] = args[0]
            uc.emu_stop()
        elif name == 'gpu_queue_peer_main':
            state['callback'] = True
            if case == 'lost-peer':
                ret()
            else:
                uc.emu_stop()
        elif name == 'job-clock':
            put(args[1], state['now'])
            ret(1)
        elif name in ('xTaskGenericNotify', 'vTaskGenericNotifyGiveFromISR'):
            assert args[0] == peer
            if case == 'ready-publisher':
                assert get(image.address('peer_ready', APP), 4) == 1, 'Ready flag must precede notification'
            elif case == 'fast-irq-publisher':
                assert name == 'vTaskGenericNotifyGiveFromISR' and args[2] == SCRATCH + 0x25000
                assert get(peer_field('waiter'), 4) == 0
                assert get(field(fast, 'pvr_compute_fast', 'completed'), 4) == 2
            else:
                assert case == 'fast-task-publisher' and name == 'xTaskGenericNotify'
                assert get(peer_field('lock_waiter'), 4) == 0
            state['publisher_index'] = args[1]
            if case == 'ready-publisher':
                uc.emu_stop()
            else:
                ret()
        elif name == 'os_space_lock_count':
            # A stop may suspend the task once its count is back: by then the lock is free and its waiters are woken.
            assert case == 'fast-task-publisher' and args[0] & 0xffffffff == 0xffffffff
            assert get(field(fast, 'pvr_compute_fast', 'locked'), 4) == 0 and 'publisher_index' in state
            ret()
        elif name == 'ss_kernel_own_deadlines':
            ret(int(own))
        elif name in ('ulTaskGenericNotifyTake', 'ss_kernel_notify_take_until'):
            # The kernel's precise wait (index, key) returns 1 when notified; a zero-tick take drains.
            if name == 'ss_kernel_notify_take_until' and not own:
                ret()
                return
            if name == 'ulTaskGenericNotifyTake' and not args[2]:
                ret()
                return
            assert (name == 'ss_kernel_notify_take_until') == own, (case, name, 'wrong wait path')
            state['wait_indices'].append(args[0])
            if case == 'direct-peer-irq':
                assert completion_index is not None
                put(field(fast, 'pvr_compute_fast', 'completed'), 2, 4)
                state['now'] = 1200 if args[0] == completion_index else 4001100
            elif case == 'startup-during-arm':
                assert ready_index is not None
                put(image.address('peer_ready', APP), 1, 4)
                state['now'] = 1200 if args[0] == ready_index else 60000000
            else:
                assert case in ('main-selector', 'service-selector')
            ret(1)
        elif name == 'pvr_gpu_call':
            assert case == 'direct-peer-irq' and args[0] == 2
            assert get(field(fast, 'pvr_compute_fast', 'completed'), 4) == 2
            record = field(args[1], 'fast_call', 'record')
            put(record, 1, 4)
            ret(0)
        else:
            raise AssertionError(name)

    u.hook_add(UC_HOOK_CODE, hook)

    def invoke(name, *args, unit=None):
        u.reg_write(UC_ARM64_REG_SP, SCRATCH + 0x3f000)
        u.reg_write(UC_ARM64_REG_LR, SCRATCH)
        for i, value in enumerate(args):
            u.reg_write(UC_ARM64_REG_X0 + i, value)
        u.emu_start(image.address(name, unit), SCRATCH, count=2000000)
        assert state['callback'] or state['publisher_index'] is not None or u.reg_read(UC_ARM64_REG_PC) == SCRATCH, (case, 'execution budget')
        return u.reg_read(UC_ARM64_REG_X0)

    if case in ('main-selector', 'service-selector'):
        assert invoke('sunstone_deadline_register') == 1
        assert invoke('sunstone_deadline_wait_until', state['now'] + 100) == 0
        assert state['wait_indices'] == [2 if case == 'main-selector' else 0], (case, state)
    elif case == 'peer-selector':
        selected = invoke('sunstone_deadline_notify_index')
        state['selected_index'] = selected
        assert selected == completion_index, (case, state)
    elif case == 'lost-peer':
        invoke('peer_entry', peer_state, unit=APP)
        assert state['failure'] == 0x75c and get(peer_field('client_owed'), 4) == 1
        assert not get(field(peer_state, 'gpu_peer', 'done'), 4)
    elif case.startswith('startup-'):
        invoke('peer_entry', peer_state, unit=APP)
        assert state['callback'] and state['now'] < 60000000, (case, 'ready notification lost', state)
        assert state['wait_indices'] == ([] if case == 'startup-before-arm' else [ready_index]), (case, state)
    elif case == 'ready-publisher':
        invoke('main_entry', 0, unit=APP)
        if completion_index is not None:
            assert state['publisher_index'] == completion_index, (case, state)
    elif case in ('fast-irq-publisher', 'fast-task-publisher'):
        invoke('pvr_compute_fast_snapshot' if case == 'fast-irq-publisher' else 'pvr_compute_fast_unlock',
               queue, SCRATCH + 0x25000, 0)
        assert u.reg_read(UC_ARM64_REG_PC) == SCRATCH and state['publisher_index'] is not None
    elif case == 'direct-peer-irq':
        if not shared_wait:
            assert invoke('sunstone_deadline_register') == 1
        result = invoke('direct_wait_until', queue, 1 | 1 << 32, SCRATCH + 0x23000, 4001100, 0, 0,
                        unit='/drivers/gpu/gpu_queue.c')
        assert result == 0, (case, result, state)
        # Main starts its four-second peer wait 100 us before the peer starts
        # this fence wait. A lost IRQ produces two collected jobs but publishes
        # peer completion after the main application's check11 deadline.
        state['primary_peer_check_11'] = int(state['now'] >= 4001000)
        assert not state['primary_peer_check_11'], (case, 'check11 peer timeout after successful collection', state)
        assert state['wait_indices'] == [completion_index], (case, state)
    if shared_wait and case in ('startup-before-arm', 'startup-during-arm', 'direct-peer-irq'):
        assert not state['task_local'], (case, 'peer claimed a deadline slot', state)
    return {'case': case, **state}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--baseline-image', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    rows = [run(args.image, case) for case in ('fast-irq-publisher', 'fast-task-publisher', 'ready-publisher')]
    irq_index, task_index, ready_index = [row['publisher_index'] for row in rows]
    assert irq_index == task_index == ready_index, ('linked producers disagree', rows)
    cases = ('main-selector', 'peer-selector', 'service-selector', 'startup-before-arm',
             'startup-during-arm', 'direct-peer-irq', 'lost-peer')
    rows += [run(args.image, case, ready_index, irq_index) for case in cases]
    rows += [{**run(args.image, case, ready_index, irq_index, own=True), 'own': True}
             for case in ('main-selector', 'service-selector', 'startup-during-arm', 'direct-peer-irq')]
    rejected = []
    wrong_index = (irq_index + 1) % 3
    for case, image, ready, signal, own in [(c, args.image, r, s, own) for own in (False, True) for c, r, s in (
            ('startup-during-arm', wrong_index, irq_index), ('direct-peer-irq', ready_index, wrong_index))] + (
            [('peer-selector', args.baseline_image, ready_index, irq_index, False),
             ('ready-publisher', args.baseline_image, ready_index, irq_index, False),
             ('direct-peer-irq', args.baseline_image, ready_index, irq_index, False)] if args.baseline_image else []):
        try:
            run(image, case, ready, signal, own)
        except AssertionError as error:
            rejected.append({'case': case, 'own': own, 'ready_index': ready, 'completion_index': signal,
                             'image': str(image), 'failure': str(error)})
        else:
            raise AssertionError(('negative control passed', case, ready))
    save(args.output/'results.json', {'physical_access': False, 'cases': rows,
         'negative_controls': rejected, 'image_sha256': hashlib.sha256(args.image.read_bytes()).hexdigest()})
    print('PASS GPU peer notification routing:', len(rows), 'cases;', len(rejected), 'negative controls')


if __name__ == '__main__':
    main()
