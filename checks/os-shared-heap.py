#!/usr/bin/env python3
"""Exercise the shared FreeRTOS heap against a page-based ledger model."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['checks/os-shared-heap.c', 'apps/os/shared-heap.c', 'apps/os/application.h', 'include/umem.h']

FREERTOS_HEADER = '''#pragma once
#include <stddef.h>
void *pvPortMalloc(size_t bytes);
void vPortFree(void *pointer);
'''
TASK_HEADER = '''#pragma once
typedef struct tskTaskControlBlock *TaskHandle_t;
void shared_heap_check_enter(void);
void shared_heap_check_exit(void);
#define taskENTER_CRITICAL() shared_heap_check_enter()
#define taskEXIT_CRITICAL() shared_heap_check_exit()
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
    binary = out / 'os-shared-heap'
    subprocess.run(['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-I', str(headers), '-I', str(source / 'apps/os'),
                    '-I', str(source / 'include'), str(ROOT / 'checks/os-shared-heap.c'),
                    str(source / 'apps/os/shared-heap.c'), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
