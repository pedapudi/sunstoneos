#!/usr/bin/env python3
"""Check the NPU idle clock gate around the direct queue's jobs, including late completion.

This check compiles drivers/npu/npu_runtime_queue.c on the host with only its system-register reads and barriers
replaced (REPLACE; the barrier forms of a733_mmio.h exist only for Arm), and checks/npu-idle-queue.c includes it, so the cases call the driver's own start(), irq(),
power_idle() and npu_runtime_queue_ungate() with drivers/npu/npu_idle.c and drivers/npu/npu_queue.c. The NPU registers
are plain memory: the check proves ordering and state, not timing or power (docs/designs/npu-idle-power-owner.md).

  doorbell-ungate    resume requests a wake at submission and an IRQ-chained short timeout wakes the owner again;
                     mutant: start refuses a gated device, as before the in-place ungate
  in-flight          no gate while a job (a joined sequence is one job) is in flight; mutant: the idle test ignores the queue
  fence-while-gated  an interrupt while gated is retained and completes no fence; mutant: irq() drops the gated test
  stop-ungates       the stop path's ungate runs the clocks; mutant: the ungate returns 1 without ungating
  resume-irq         an interrupt pending after the ungate retains before the doorbell; mutant: the quiet result is ignored
  resume-busy        a unit still busy after ungate retains the job without a doorbell; mutant: the idle result is ignored
  late-fetch         a dependent job expires during setup and stays pinned without triggering a fetch
  late-idle          an on-time event followed by full idle at expiry keeps the fence failed and the job pinned
  hung-job           the first job after resume fails at its 95 ms deadline without an IRQ; mutant: the owner does not look at the time
"""
import argparse
import hashlib
from pathlib import Path
import subprocess

import host_rtos
from harness import environment, save

ROOT = Path(__file__).resolve().parents[1]
DRIVER = 'drivers/npu/npu_runtime_queue.c'
CHECK_INPUTS = ['drivers/npu/npu_runtime_queue.c', 'include/npu_runtime_queue.h', 'drivers/npu/npu_idle.c', 'include/npu_idle.h',
                'include/a733_npu_idle.h', 'drivers/npu/npu_queue.c', 'include/npu_queue.h',
                'checks/npu-idle-queue.c', 'checks/npu-idle-queue.py']
REPLACE = [('__asm__ volatile("mrs %0, daif\\n msr daifset, #2" : "=r"(saved) :: "memory");', 'saved = 0;'),
           ('__asm__ volatile("msr daif, %0" :: "r"(saved) : "memory");', '(void)saved;'),
           ('__asm__ volatile("isb\\n mrs %0,cntpct_el0" : "=r"(value) :: "memory");', 'value = host_ticks();'),
           ('__asm__ volatile("mrs %0,CurrentEL" : "=r"(el));', 'el = 4;'),
           ('__asm__ volatile("mrs %0,mpidr_el1" : "=r"(mpidr));', 'mpidr = 0;'),
           ('__asm__ volatile("mrs %0,cntfrq_el0" : "=r"(q->frequency));', 'q->frequency = 24000000;'),
           ('__asm__ volatile("dsb sy" ::: "memory");', ';'),
           ('a733_mmio_write32_dsb_sy_after(', 'a733_mmio_write32(')]
MUTANTS = {
    'doorbell-ungate': ('(q->power.phase == NPU_IDLE_RETAINED || q->power_stop || !ungate_here(q))',
                        '(q->power.phase != NPU_IDLE_ON || q->power_stop)'),
    'in-flight': ('return !q->queue.head &&\n        atomic_load_explicit(&q->queue.completed, memory_order_acquire) == '
                  'q->queue.submitted &&\n', 'return '),
    'fence-while-gated': ('if (q->power.initialized && q->power.phase != NPU_IDLE_ON) {\n        irq_fault(q, woken, '
                          'NPU_IDLE_UNEXPECTED_IRQ); return;\n    }\n', ''),
    'stop-ungates': ('q->power.phase == NPU_IDLE_RETAINED ? 0 : ungate_here(q);',
                     'q->power.phase == NPU_IDLE_RETAINED ? 0 : 1;'),
    'resume-irq': ('if (quiet != 1) {', 'if (0) {'),
    'resume-busy': None,
    'hung-job': ('&& job_expired(q, now)) {', '&& 0) {'),
}


def generate(text, mutant=None):
    for old, new in REPLACE:
        assert old in text, 'the driver no longer has: ' + old
        text = text.replace(old, new)
    assert '__asm__' not in text, 'an unreplaced system-register access remains'
    if mutant:
        old, new = mutant
        assert text.count(old) == 1, 'the mutated text is not unique in the driver: ' + old
        text = text.replace(old, new)
    return '#include <stdint.h>\nuint64_t host_ticks(void);\n#line 1 "%s"\n%s' % (DRIVER, text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    digest = lambda: {name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in CHECK_INPUTS}
    inputs = digest()
    text = (ROOT / DRIVER).read_text()
    builds = {}
    for label, mutant in [('worktree', None)] + [(case, MUTANTS[case]) for case in MUTANTS]:
        generated = args.output / label / 'generated'
        generated.mkdir(parents=True)
        (generated / 'npu_runtime_queue_host.c').write_text(generate(text, mutant))
        idle = 'drivers/npu/npu_idle.c'
        if label == 'resume-busy':
            idle = host_rtos.mutated(args.output / label, idle,
                                   'if ((seen & part->full_idle) != part->full_idle) {\n        /*',
                                   'if (0) {\n        /*')
        builds[label] = host_rtos.build(args.output / label, ['checks/npu-idle-queue.c', idle,
                                        'drivers/npu/npu_queue.c'], 'npu-idle-queue', includes=[generated])
    rows = []
    for case in ('late-idle', 'late-fetch', *MUTANTS):
        runs = [('worktree', 0)]
        if case in MUTANTS:
            runs.append((case, 1))
        for label, expect in runs:
            run = subprocess.run([str(builds[label]), case], capture_output=True, text=True, env=environment())
            (args.output / ('%s-%s.log' % (case, label))).write_text(run.stdout + run.stderr)
            rows.append({'case': case, 'source': label, 'expected': expect, 'returncode': run.returncode,
                         'output': run.stdout.strip().splitlines()[-1:]})
            assert run.returncode == expect, (case, label, run.returncode, run.stdout, run.stderr)
    assert inputs == digest(), 'inputs changed during the check'
    save(args.output / 'result.json', {'passed': True, 'physical_access': False, 'cases': rows, 'inputs': inputs,
         'limits': 'Driver C with plain-memory NPU registers and a modelled counter; no board timing or power.'})
    print('PASS NPU idle gate: doorbell ungate, no gate in flight, no fence while gated, stop ungate, resume interrupt and busy timeout')


if __name__ == '__main__':
    main()
