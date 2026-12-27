#!/usr/bin/env python3
"""Run the actual control recorder with modeled architectural boundaries.

The constructed counter values test phase arithmetic, stop ownership and final
publication. They do not model board interrupt latency. The timer mechanism is
documented in docs/designs/scheduler-partitioned.md under the control-interrupt
heading.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run_limits
import harness  # noqa: E402
import guest_run

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['runtime/control_irq.c', 'include/sunstone_control.h',
                'include/a733_counter_time.h', 'include/a733_gic_priority.h',
                'include/sunstone_latency.h', 'include/sunstone_task_capacity.h',
                'apps/latency/control.c', 'apps/latency/control.h',
                'checks/scheduler-control-stop.c', 'checks/control-stop-config/FreeRTOS.h',
                'checks/control-stop-config/task.h']
CASES = ('arithmetic', 'task-stop', 'unarmed-stop', 'last-task-write',
         'nested-control-stop', 'coalesced-notification', 'suspension-frame-ack', 'start-validation',
         'unselected-stale', 'empty-stop', 'qualification-idle', 'qualification-busy')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--case', choices=CASES, action='append')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    compiler = shutil.which('clang-21')
    if not compiler:
        raise SystemExit('clang-21 is required')
    env = dict(os.environ, TMPDIR=str(output))
    base = [compiler, '-std=c11', '-O1', '-g', '-pthread', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-I' + str(ROOT / 'checks/control-stop-config'), '-I' + str(ROOT / 'include'),
            '-I' + str(ROOT / 'runtime'), '-I' + str(ROOT / 'apps/latency')]
    sources = [str(ROOT / 'checks/scheduler-control-stop.c'), str(ROOT / 'apps/latency/control.c')]
    binary = output / 'model'
    build = [*base, '-DSUNSTONE_LATENCY=1', *sources, '-o', str(binary)]
    result = subprocess.run(build, capture_output=True, text=True, env=env)
    (output / 'model-compile.log').write_text(result.stdout + result.stderr)
    if result.returncode:
        raise RuntimeError(result.stderr)

    records = []
    timeout = run_limits.host_kill_seconds('scheduler-control-stop')
    for case in args.case or CASES:
        command = [str(binary), case]
        result = guest_run.until_booted(lambda: subprocess.run(command, capture_output=True, text=True, env=env,
                                                              timeout=timeout),
                                      lambda done: done.stdout + done.stderr, lambda done: done.returncode)
        text = result.stdout + result.stderr
        passed = result.returncode == 0 and 'PASS control stop and qualification model' in text
        log = output / ('model-' + case + '.log')
        log.write_text(text)
        records.append({'command': command, 'exit_code': result.returncode, 'expected_failure': None,
                        'passed': passed, 'log': str(log)})
        if not passed:
            raise RuntimeError(f'{case}: unexpected result {result.returncode}\n{text[-2000:]}')

    result = {'passed': True, 'physical_access': False, 'constructed_time': True,
              'reference': 'docs/designs/scheduler-partitioned.md#control-interrupts-above-the-api-mask-do-not-wait-for-kernel-spans',
              'inputs': {path: hashlib.sha256((ROOT / path).read_bytes()).hexdigest() for path in CHECK_INPUTS},
              'build_commands': [build], 'cases': records}
    (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'passed': True, 'cases': len(records), 'physical_access': False}))


if __name__ == '__main__':
    main()
