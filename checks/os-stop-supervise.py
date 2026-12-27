#!/usr/bin/env python3
"""Run the stop's supervisor pass and the application's step of it, as written in apps/os, over the production registry."""
import argparse
import importlib.util
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--output', '{output}']]
CHECK_INPUTS = ['apps/os/cpu-return.c', 'apps/os/cpu-return.h', 'apps/os/board-slots.h', 'apps/os/application.c',
                'apps/os/services.c', 'apps/os/os.h', 'apps/os/os-services.h',
                'apps/os/quiesce.c', 'apps/os/quiesce.h', 'checks/os-stop-supervise.c', 'checks/os-failure-step.py']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output
    out.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('failure_step', ROOT / 'checks/os-failure-step.py')
    source = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(source)
    stop, application = ((ROOT / 'apps/os' / name).read_text() for name in ('cpu-return.c', 'application.c'))
    state = ''.join(re.findall(
        r'^static (?:atomic_uint overran|uint64_t class_since|unsigned class_at|uint64_t drain_since)[^\n]*\n', stop, re.M))
    services = (ROOT / 'apps/os/services.c').read_text()
    state += services[services.index('enum { STALE_WORKER'):services.index('static int services_watched')]
    state += 'static uint64_t stop_detail;\n' + services[services.index('struct board_radio;'):services.index('static int renew(')]
    state += next(line for line in (ROOT / 'apps/os/os.h').read_text().splitlines(True) if line.startswith('#define OS_RENEW_US '))
    state += next(line for line in stop.splitlines(True) if line.startswith('#define STOP_REPLY_US '))
    state += 'static uint64_t return_lock_deadline(void *unused)' + source.function(stop, 'return_lock_deadline') + '\n'
    state += 'static int stop_renew(void *supervisor,uint64_t now)' + source.function(stop, 'stop_renew') + '\n'
    (out / 'stop.inc').write_text(
        state + 'static void park_secondaries(uint64_t now)' + source.function(stop, 'park_secondaries') +
        '\nint os_application_stopped(void)' + source.function(application, 'os_application_stopped') +
        '\nstatic enum os_quiesce_result application_quiesce_step(struct os_quiesce *q)' +
        source.function(application, 'application_quiesce_step') +
        '\nint os_stop_request(enum os_stop_target t)' + source.function(stop, 'os_stop_request') +
        '\nint os_stop_critical(uint32_t site,uint32_t value,const void *caller)' + source.function(stop, 'os_stop_critical') +
        '\nint os_stop_halted(void)' + source.function(stop, 'os_stop_halted') +
        '\nint os_stop_snapshot_ready(void)' + source.function(stop, 'os_stop_snapshot_ready') +
        '\nint os_stop_supervise(void *supervisor)' + source.function(stop, 'os_stop_supervise') + '\n')
    subprocess.run(['clang-21', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'apps/os'), '-I' + str(out),
                    str(ROOT / 'checks/os-stop-supervise.c'), str(ROOT / 'apps/os/quiesce.c'), '-o', str(out / 'stop')], check=True)
    for case in ('healthy', 'overrun', 'stalled-core', 'slow-final', 'contained', 'uncontained', 'late-fault',
                 'critical', 'critical-while-parking', 'policy', 'reload'):
        subprocess.run([str(out / 'stop'), case], check=True)


if __name__ == '__main__':
    main()
