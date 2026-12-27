#!/usr/bin/env python3
"""Verify fast-path local memory, wake coalescing, CCCB caching, zero-waiter
event notification, lock-contention telemetry, and the refusal of operations that have their own entry."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP, UC_ARM64_REG_PSTATE
from elf_image import Image
from harness import machine, save, map_segments

ROOT = Path(__file__).resolve().parents[1]
SCRATCH = 0x50000000

GATE_RUNS = [['--image', '{elf:ret-gpu}', '--output', '{output}']]
UNIT = '/drivers/gpu/pvr_gpu_service.c'


def run_host_invariants(output):
    binary = output / 'gpu-fast-invariants'
    sources = [
        ROOT / 'checks/gpu-fast-invariants.c',
        ROOT / 'apps/os/obs-accel.c',
        ROOT / 'drivers/gpu/gpu_queue.c',
        ROOT / 'drivers/gpu/pvr_compute_queue.c',
        ROOT / 'drivers/gpu/pvr_compute_job.c',
        ROOT / 'drivers/gpu/pvr_cccb.c',
        ROOT / 'drivers/gpu/pvr_ccb.c',
        ROOT / 'drivers/gpu/pvr_fw_state.c',
    ]
    cmd = [
        'clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
        '-ffunction-sections', '-Wl,--gc-sections',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
        '-DSUNSTONE_A733_OS=1', '-DSUNSTONE_SYSINFO', '-DSUNSTONE_COUNTER_MODEL',
        '-I' + str(ROOT / 'include'),
        '-I' + str(ROOT / 'apps/os'),
        '-I' + str(ROOT / 'checks/host'),
        '-I' + str(Path.home() / '.cache/sunstoneos/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2/include'),
        *map(str, sources),
        '-o', str(binary),
    ]
    subprocess.run(cmd, check=True)
    res = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
    return res.stdout.strip()


def run_linked_invariants(image_path):
    types = {'pvr_gpu_service', 'pvr_gpu_service_config', 'pvr_gpu_service_client',
             'pvr_gpu_service_request', 'pvr_compute_queue', 'pvr_compute_fast',
             'pvr_gpu_start_ops'}
    image = Image(image_path, types)
    enums = dict(image.enums)

    def setup():
        u = machine()
        map_segments(u, image.segments, extra=((SCRATCH, 0x40000),))
        return u

    def put(u, addr, val, w=8):
        u.mem_write(addr, int(val).to_bytes(w, 'little'))

    def get(u, addr, w=8):
        return int.from_bytes(u.mem_read(addr, w), 'little')

    def field(base, typ, name):
        return base + image.layouts[typ][name]

    def call(u, fn, *args, hooks=None):
        hooks = hooks or {}
        def cb(uc, addr, size, unused):
            h = hooks.get(addr)
            if h is not None:
                h(uc)
        handle = u.hook_add(UC_HOOK_CODE, cb)
        u.reg_write(UC_ARM64_REG_PSTATE, 4)
        u.reg_write(UC_ARM64_REG_SP, SCRATCH + 0x3f000)
        u.reg_write(UC_ARM64_REG_LR, SCRATCH)
        for i, a in enumerate(args):
            u.reg_write(UC_ARM64_REG_X0 + i, a)
        u.emu_start(fn, SCRATCH, count=2000000)
        u.hook_del(handle)
        return u.reg_read(UC_ARM64_REG_X0)

    def ret(uc, val=0):
        uc.reg_write(UC_ARM64_REG_X0, val)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    results = []

    # Case 1: Zero-waiter pvr_gpu_service_notify_clients skips vTaskEnterCritical.
    u = setup()
    svc = SCRATCH + 0x1000
    client = SCRATCH + 0x30000
    put(u, field(svc, 'pvr_gpu_service', 'clients'), client)
    put(u, field(svc, 'pvr_gpu_service', 'client_count'), 1, 4)
    put(u, field(svc, 'pvr_gpu_service', 'event_sequence'), 10)
    crit = [0]
    notified = [0]
    hooks = {
        image.address('vTaskEnterCritical'): lambda uc: (crit.__setitem__(0, crit[0] + 1), ret(uc)),
        image.address('vTaskExitCritical'): lambda uc: ret(uc),
        image.address('xTaskGenericNotify'): lambda uc: (notified.__setitem__(0, notified[0] + 1), ret(uc, 1)),
    }
    call(u, image.address('pvr_gpu_service_notify_clients'), svc, hooks=hooks)
    assert get(u, field(svc, 'pvr_gpu_service', 'event_sequence')) == 11
    assert crit[0] == 0 and notified[0] == 0, (crit, notified)
    results.append({'case': 'notify-zero-waiters-lock-free', 'criticals': crit[0]})

    # Case 2: Waiting client enters vTaskEnterCritical and receives notification.
    put(u, field(client, 'pvr_gpu_service_client', 'task'), SCRATCH + 0x24000)
    put(u, field(client, 'pvr_gpu_service_client', 'event_waiting'), 1, 4)
    put(u, field(client, 'pvr_gpu_service_client', 'event_index'), 2, 4)
    call(u, image.address('pvr_gpu_service_notify_clients'), svc, hooks=hooks)
    assert get(u, field(svc, 'pvr_gpu_service', 'event_sequence')) == 12
    assert crit[0] == 1 and notified[0] == 1
    assert get(u, field(client, 'pvr_gpu_service_client', 'event_gave'), 4) == 1
    results.append({'case': 'notify-waiting-client-wakes', 'criticals': crit[0], 'notified': notified[0]})

    # Case 3: Lock-contention wait in worker does not corrupt idle_wakes or idle_wait_us.
    u = setup()
    svc, q, task = SCRATCH + 0x1000, SCRATCH + 0x10000, SCRATCH + 0x24000
    put(u, image.address('instance', UNIT), svc)
    put(u, field(svc, 'pvr_gpu_service', 'initialized'), 1, 4)
    put(u, field(svc, 'pvr_gpu_service', 'phase'), enums['PVR_GPU_SERVICE_READY'], 4)
    put(u, field(svc, 'pvr_gpu_service', 'worker'), task)
    put(u, field(svc, 'pvr_gpu_service', 'requests'), 0x8800)
    cfg = field(svc, 'pvr_gpu_service', 'config')
    put(u, field(cfg, 'pvr_gpu_service_config', 'compute_queue'), q)
    put(u, field(cfg, 'pvr_gpu_service_config', 'job_irq_ack'), SCRATCH + 0x200)
    put(u, field(cfg, 'pvr_gpu_service_config', 'irq'), SCRATCH + 0x200)
    put(u, field(field(cfg, 'pvr_gpu_service_config', 'start'), 'pvr_gpu_start_ops', 'now'), SCRATCH + 0x100)
    fast = field(q, 'pvr_compute_queue', 'fast')
    put(u, field(fast, 'pvr_compute_fast', 'enabled'), 1, 4)
    put(u, field(fast, 'pvr_compute_fast', 'locked'), 1, 4)
    woke_once = [False]
    counted = []
    def count_cb(uc):
        change = uc.reg_read(UC_ARM64_REG_X0) & 0xffffffff
        counted.append(change - (1 << 32) if change >> 31 else change)
        ret(uc)
    def take_cb(uc):
        if not woke_once[0]:
            woke_once[0] = True
            ret(uc, 1)
        else:
            uc.emu_stop()
    hooks = {
        image.address('sunstone_deadline_register'): lambda uc: ret(uc, 1),
        image.address('sunstone_deadline_now_us'): lambda uc: ret(uc, 500000),
        image.address('xQueueReceive'): lambda uc: ret(uc, 0),
        image.address('uxQueueMessagesWaiting'): lambda uc: ret(uc, 0),
        image.address('ulTaskGenericNotifyTake'): take_cb,
        image.address('os_space_lock_count'): count_cb,
        image.address('xTaskGetCurrentTaskHandle'): lambda uc: ret(uc, 0x1234),
        image.address('ss_kernel_lend'): lambda uc: ret(uc),
        image.address('ss_kernel_lend_end'): lambda uc: ret(uc),
        image.address('vTaskEnterCritical'): lambda uc: ret(uc),
        image.address('vTaskExitCritical'): lambda uc: ret(uc),
        image.address('xTaskGenericNotify'): lambda uc: ret(uc, 1),
        SCRATCH + 0x100: lambda uc: (put(uc, uc.reg_read(UC_ARM64_REG_X0 + 1), 1000), ret(uc, 1)),
    }
    def unexpected_read(uc, access, address, size, value, unused):
        raise AssertionError(('worker read queue progress under contention', hex(address)))
    u.hook_add(UC_HOOK_MEM_READ, unexpected_read,
               begin=field(q, 'pvr_compute_queue', 'phase'), end=field(q, 'pvr_compute_queue', 'sequence') + 3)
    call(u, image.address('worker', UNIT), svc, hooks=hooks)
    idle_wakes = get(u, field(svc, 'pvr_gpu_service', 'idle_wakes'))
    idle_wait_us = get(u, field(svc, 'pvr_gpu_service', 'idle_wait_us'))
    event_wakes = get(u, field(svc, 'pvr_gpu_service', 'event_wakes'))
    assert idle_wakes == 0 and idle_wait_us == 0 and event_wakes == 1, (idle_wakes, idle_wait_us, event_wakes)
    # A refused try counts nothing: the worker that waits for the lock holds none (include/os_space.h).
    assert counted and counted == [1, -1] * (len(counted) // 2), counted
    results.append({'case': 'contention-wait-telemetry-clean', 'idle_wakes': idle_wakes, 'event_wakes': event_wakes})

    # Case 4: pvr_gpu_service_send_epoch rejects PVR_GPU_SERVICE_PERFORMANCE directly (pvr_gpu_service_performance sends it).
    u = setup()
    svc, req, ticket = SCRATCH + 0x1000, SCRATCH + 0x25000, SCRATCH + 0x25100
    put(u, image.address('instance', UNIT), svc)
    put(u, field(svc, 'pvr_gpu_service', 'initialized'), 1, 4)
    put(u, field(svc, 'pvr_gpu_service', 'clients'), client)
    put(u, field(svc, 'pvr_gpu_service', 'client_count'), 1, 4)
    put(u, field(client, 'pvr_gpu_service_client', 'task'), 0x1234)
    put(u, field(req, 'pvr_gpu_service_request', 'operation'), enums['PVR_GPU_SERVICE_PERFORMANCE'], 4)
    put(u, field(req, 'pvr_gpu_service_request', 'timeout_us'), 1000)
    r = call(u, image.address('pvr_gpu_service_send_epoch'), svc, 1, req, 0, ticket, hooks={
        image.address('xTaskGetSchedulerState'): lambda uc: ret(uc, 2),
        image.address('xTaskGetCurrentTaskHandle'): lambda uc: ret(uc, 0x1234),
    })
    assert r == 0
    results.append({'case': 'send-epoch-rejects-performance', 'returned': int(r)})

    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    host_msg = run_host_invariants(args.output)
    linked = run_linked_invariants(args.image)
    save(args.output / 'results.json', {
        'physical_access': False,
        'image_sha256': hashlib.sha256(args.image.read_bytes()).hexdigest(),
        'host': host_msg,
        'linked': linked,
    })
    print(f'PASS GPU fast-path & service invariants: host ok + {len(linked)} linked ELF cases')


if __name__ == '__main__':
    main()
