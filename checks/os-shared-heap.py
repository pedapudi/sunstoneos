#!/usr/bin/env python3
"""Exercise the shared FreeRTOS heap against a page-based ledger model."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['checks/os-shared-heap.c', 'apps/os/shared-heap.c', 'apps/os/os-mutex.h',
                'apps/os/application.h', 'include/umem.h']

FREERTOS_HEADER = '''#pragma once
#include <stddef.h>
#include <stdint.h>
typedef long BaseType_t;
typedef unsigned long UBaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY (~(TickType_t)0)
#define configNUMBER_OF_CORES 8
#define INCLUDE_xTaskGetIdleTaskHandle 1
void shared_heap_check_assert(int cond);
void shared_heap_check_isr(void);
void shared_heap_check_yield(void);
#define configASSERT(x) shared_heap_check_assert((x) != 0)
#define portASSERT_IF_IN_ISR() shared_heap_check_isr()
#define portYIELD() shared_heap_check_yield()
#define portGET_CORE_ID() 0
void *pvPortMalloc(size_t bytes);
void vPortFree(void *pointer);
'''
TASK_HEADER = '''#pragma once
#include "FreeRTOS.h"
typedef struct tskTaskControlBlock *TaskHandle_t;
#define taskSCHEDULER_SUSPENDED 0
#define taskSCHEDULER_NOT_STARTED 1
#define taskSCHEDULER_RUNNING 2
void shared_heap_check_enter(void);
void shared_heap_check_exit(void);
BaseType_t xTaskGetSchedulerState(void);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
TaskHandle_t xTaskGetIdleTaskHandleForCore(BaseType_t core);
#define taskENTER_CRITICAL() shared_heap_check_enter()
#define taskEXIT_CRITICAL() shared_heap_check_exit()
'''
SEMPHR_HEADER = '''#pragma once
#include "FreeRTOS.h"
typedef struct StaticSemaphore { int placeholder; } StaticSemaphore_t;
typedef struct SemaphoreHandle *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage);
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem);
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--source-root', type=Path, default=ROOT)
    args = parser.parse_args()
    out = args.output.resolve()
    source = args.source_root.resolve()
    headers = out / 'include'
    headers.mkdir(parents=True, exist_ok=True)
    (headers / 'FreeRTOS.h').write_text(FREERTOS_HEADER)
    (headers / 'task.h').write_text(TASK_HEADER)
    (headers / 'semphr.h').write_text(SEMPHR_HEADER)
    binary = out / 'os-shared-heap'
    subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-I', str(headers), '-I', str(source / 'apps/os'),
                    '-I', str(source / 'include'), str(ROOT / 'checks/os-shared-heap.c'),
                    str(source / 'apps/os/shared-heap.c'), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
