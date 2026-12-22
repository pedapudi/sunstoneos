#!/usr/bin/env python3
"""A restart of the Bluetooth controller against the application's calls (apps/os/bluetooth.c, LE service)."""
import argparse
import runpy
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = [
    'checks/bt-restart.c',
    'apps/bluetooth-check/le.c',
    'apps/bluetooth-check/host.py',
    'apps/os/bluetooth.c',
    'drivers/bluetooth/bt_le.c',
    'drivers/bluetooth/bt_gatt.c',
    'drivers/bluetooth/bt_unique.c',
]
GATE_RUNS = [['--output', '{output}']]
# The kernel declarations the service's headers use. The model runs one thread and calls none of the kernel's waits.
KERNEL = '''#pragma once
#include <stddef.h>
#include <stdint.h>
typedef void *TaskHandle_t, *SemaphoreHandle_t, *QueueHandle_t;
typedef long BaseType_t;
typedef unsigned long UBaseType_t, StackType_t;
typedef uint64_t TickType_t;
typedef void (*TaskFunction_t)(void *);
typedef struct { void *unused; } StaticSemaphore_t, StaticTask_t, StaticQueue_t;
#define portGET_CORE_ID() 0u
#define configTICK_RATE_HZ 1000u
#define portMAX_DELAY UINT64_MAX
#define pdTRUE 1
#define pdFALSE 0
#define portYIELD_FROM_ISR(woken) ((void)(woken))
void radio_notify(TaskHandle_t);
#define vTaskNotifyGiveFromISR(task, woken) (radio_notify(task), (void)(woken))
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define taskENTER_CRITICAL_FROM_ISR() ((UBaseType_t)0)
#define taskEXIT_CRITICAL_FROM_ISR(saved) ((void)(saved))
#define xTaskNotifyGive(task) radio_notify(task)
TaskHandle_t xTaskGetCurrentTaskHandle(void);
BaseType_t xTaskGetSchedulerState(void);
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    output = parser.parse_args().output.resolve()
    kernel = output / 'kernel'
    kernel.mkdir(parents=True)
    for name in ('FreeRTOS.h', 'task.h', 'semphr.h', 'queue.h'):
        (kernel / name).write_text(KERNEL)
    model = output / 'bt-restart-model'
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-type-limits', '-O1', '-g',
                    '-DSUNSTONE_A733_BLUETOOTH_MEASURE=1', '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections',
                    # The port is closed: a call of a hardware driver is a fault, as its address is zero.
                    '-Wl,--gc-sections,--unresolved-symbols=ignore-all', '-I', kernel, '-I', ROOT / 'include', '-I', ROOT / 'apps/os',
                    '-I', ROOT / 'platform/a733-smp-cached', ROOT / 'checks/bt-restart.c', ROOT / 'apps/bluetooth-check/le.c',
                    *(ROOT / name for name in CHECK_INPUTS if name.startswith('drivers/')), '-o', model], check=True)
    subprocess.run([model], check=True, timeout=60)
    for command in ('posted', 'late', 'blocked', 'submitted', 'shutdown', 'shutdown-retained'):
        subprocess.run([model, command], check=True, timeout=60)
    print('A retained UART ends pending and active scans once without restarting.')
    print('Shutdown reports closed or retained hardware with a suspended scan caller.')
    decoder = runpy.run_path(str(ROOT / 'apps/bluetooth-check/host.py'))
    values = decoder['decode'](subprocess.check_output([model, 'credit'], timeout=60))
    assert not decoder['failures'](values), values
    print('Host credit withheld on scan enable:', values['credit'])
    for key, bad in [('first_tx_bytes', 17), ('second_tx_bytes', 17), ('setup_us', 1999999),
                     ('setup_us', 5000000), ('rescan_us', 99999), ('second_status', 31)]:
        assert decoder['failures']({**values, 'credit': {**values['credit'], key: bad}})
    values['reports']['received'] = 1
    assert decoder['failures'](values)
    payload = subprocess.check_output([model, 'restart'], timeout=60)
    values = decoder['decode'](payload)
    assert not decoder['failures'](values), values
    print('Passive LE scan restart:', values['restart'])
    values['bluetooth']['restarts'] = 2
    assert decoder['failures'](values)


if __name__ == '__main__':
    main()
