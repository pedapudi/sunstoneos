#!/usr/bin/env python3
"""Check the RAM-copy service's return step against the audio service's retirement of the shared DMA0 pool.

The copy service is the second client of the pool that the audio service owns in every image (apps/os/dma.c), so its
step never quiesces the pool itself: it waits until the audio service's stop has retired it, and names a pool that
failed. The real callback and descriptor run with a modeled pool. This check establishes the step's control flow, not
hardware drain; dma-retirement.py runs the worker's idle retirement and abandonment cases with the real controller.
"""
import argparse
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/dma.c', 'apps/os/quiesce.h', 'apps/os/quiesce.c',
                'include/dma_service.h', 'drivers/dma/dma_service.c', 'include/sunstone_crumb.h']


def function(text, name):
    match = re.search(r'^[^\n]*\b' + re.escape(name) + r'\([^;]*?\)\s*\{', text, re.M)
    assert match, name
    begin = match.start()
    depth, at = 1, match.end()
    while depth:
        depth += text[at] == '{'
        depth -= text[at] == '}'
        at += 1
    return text[begin:at]


def registered(text):
    start = function(text, 'os_dma_start')
    return ('os_quiesce_register(&dma_quiesce)' in start and
            start.index('os_quiesce_register') < start.index('dma_service_bind'))


PRELUDE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include "quiesce.h"
#undef SUNSTONE_CRUMB_HERE
#define SUNSTONE_CRUMB_HERE() ((const void *)(uintptr_t)0x1234)
enum { A733_DMA_POOL_EMPTY, A733_DMA_POOL_WAITING, A733_DMA_POOL_READY, A733_DMA_POOL_FAILED };
struct service { atomic_uint quiesce_fault; };
/* The audio service's pool: its state, whether the audio service's stop has retired it, and its service's fault. */
struct pool { atomic_uint state, retired; struct service service; };
static struct { struct pool *p; atomic_uint ready; } dma;
static struct pool audio_pool;
static int audio_failed;
static int os_audio_failed(void) { return audio_failed; }
static _Noreturn void platform_exit(unsigned detail) { (void)detail; exit(90); }
/* The registry asks whether a stop is under way: none at the registration, then a failure's stop, which records every
 * owner's fault (apps/os/quiesce.c os_quiesce_fault). */
static int stopping;
int os_stop_requested(void) { return stopping; }
int os_stop_resident(void) { return stopping; }
'''
TEST = r'''
static void reset(void)
{
    dma.p=&audio_pool;atomic_store(&dma.ready,0);
    atomic_store(&audio_pool.state,A733_DMA_POOL_READY);atomic_store(&audio_pool.retired,0);
    atomic_store(&audio_pool.service.quiesce_fault,0);audio_failed=0;
    atomic_store(&dma_quiesce.result,OS_QUIESCE_PENDING);
    atomic_store(&dma_quiesce.fault_state,0);atomic_store(&dma_quiesce.requested,1);
}
int main(void)
{
    assert(os_quiesce_register(&dma_quiesce));
    stopping=1;
    /* Already done: nothing is read again. */
    reset();atomic_store(&dma.ready,1);dma.p=NULL;assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_DONE);
    /* No application, so no client of the pool: nothing started, nothing to retire. */
    reset();dma.p=NULL;assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_DONE&&!atomic_load(&dma.ready));
    /* The pool still being built, and a ready pool the audio service has not retired yet: the step waits. */
    reset();atomic_store(&audio_pool.state,A733_DMA_POOL_WAITING);
    assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_PENDING);
    reset();assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_PENDING&&!atomic_load(&dma.ready));
    /* Retired by the audio service: done, and it stays done. */
    atomic_store(&audio_pool.retired,1);
    assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_DONE&&atomic_load(&dma.ready));
    atomic_store(&audio_pool.state,A733_DMA_POOL_FAILED);
    assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_DONE);
    /* A failed pool is a fault named by its state and its service's fault. */
    reset();atomic_store(&audio_pool.state,A733_DMA_POOL_FAILED);atomic_store(&audio_pool.service.quiesce_fault,5);
    assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_FAULT&&!atomic_load(&dma.ready));
    assert((dma_quiesce.site&0xfff)==0x811&&dma_quiesce.value==(A733_DMA_POOL_FAILED|5u<<8));
    /* A stream that failed never retires a healthy pool: a fault at once, not a wait to the stop's deadline. */
    reset();audio_failed=1;assert(dma_quiesce_step(&dma_quiesce)==OS_QUIESCE_FAULT&&!atomic_load(&dma.ready));
    assert((dma_quiesce.site&0xfff)==0x811&&dma_quiesce.value==A733_DMA_POOL_READY);
    puts("PASS DMA return step: idle completion, waiting for the audio service's retirement, a failed pool's fault, and a pool whose stream failed");
}
'''


def build(text, out, name):
    directory = out / name
    directory.mkdir(parents=True, exist_ok=True)
    descriptor = re.search(r'static struct os_quiesce dma_quiesce=\{.*?\};', text, re.S).group(0)
    source = directory / 'check.c'
    source.write_text(PRELUDE + function(text, 'dma_quiesce_step') + '\n' + descriptor + '\n' + TEST)
    binary = directory / 'check'
    command = ['clang-21', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function',
               '-fsanitize=address,undefined', '-I' + str(ROOT / 'apps/os'), '-I' + str(ROOT / 'include'),
               str(source), str(ROOT / 'apps/os/quiesce.c'), '-o', str(binary)]
    compile_result = subprocess.run(command, capture_output=True, text=True)
    (directory / 'compile.json').write_text(json.dumps({'command': command, 'returncode': compile_result.returncode,
        'stdout': compile_result.stdout, 'stderr': compile_result.stderr}, indent=2) + '\n')
    if compile_result.returncode:
        raise RuntimeError('DMA fixture compilation failed: ' + str(source) + '\n' +
                           compile_result.stdout + compile_result.stderr)
    return subprocess.run([str(binary)], capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    text = (ROOT / 'apps/os/dma.c').read_text()
    assert registered(text), 'DMA starts without registering its return step'
    real = build(text, args.output, 'real')
    assert real.returncode == 0, real.stdout + real.stderr
    print(real.stdout.strip())
    assert not registered(text.replace('os_quiesce_register(&dma_quiesce)', '1')), 'missing registration mutation survived'
    body = function(text, 'dma_quiesce_step')
    mutant = body.replace('{', '{ platform_exit(8);', 1)
    result = build(text.replace(body, mutant), args.output, 'mutant-platform-exit')
    assert result.returncode != 0, 'platform_exit mutation survived'
    print('PASS DMA mutations: removed registration and a stop inside the return callback are rejected')


if __name__ == '__main__':
    main()
