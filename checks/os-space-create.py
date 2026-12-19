#!/usr/bin/env python3
"""Check the task-creation hook of include/os_space.h: the tag from the creator or the creation call, a direct creation in the init hook tagged as the application's with its cores noted, the default affinity of an OS task equal to the build's service mask, that of an application's task equal to the A55 cores outside the service mask and the network core, and an application task's priority capped below the service tasks when its mask touches a service core."""
import argparse
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
import harness

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['include/os_space.h', 'include/a733_smp_placement.h', 'apps/os/os-services.h', 'checks/os-space-create.c']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    def build(name, defines):
        binary = args.output / name
        result = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
                                 *defines, '-I' + str(ROOT / 'include'), str(ROOT / 'checks/os-space-create.c'),
                                 '-o', str(binary)], capture_output=True, text=True, cwd=ROOT, env=harness.environment())
        return binary, result

    # The default service mask is core 0 alone, today's placement; a build that sets cores 0 to 4 gives every OS task that
    # mask and leaves core 5 to applications. A build that starts the network dedicates core 5 to the network owner, which
    # leaves cores 1 to 4 to applications.
    for name, defines in (('os-space-create', ['-DEXPECTED_SERVICE_MASK=1u', '-DEXPECTED_APPLICATION_MASK=0x3Eu']),
                          ('os-space-create-spread', ['-DA733_SMP_SERVICE_MASK=0x1Fu', '-DEXPECTED_SERVICE_MASK=0x1Fu',
                                                      '-DEXPECTED_APPLICATION_MASK=0x20u']),
                          ('os-space-create-network', ['-DA733_SMP_NETWORK_CORE=5u', '-DEXPECTED_SERVICE_MASK=1u',
                                                       '-DEXPECTED_APPLICATION_MASK=0x1Eu']),
                          ('os-space-create-elastic', ['-DA733_SMP_ELASTIC_POOL=1', '-DEXPECTED_SERVICE_MASK=1u',
                                                       '-DEXPECTED_APPLICATION_MASK=0x3Eu'])):
        binary, result = build(name, defines)
        print(result.stdout + result.stderr, end='')
        result.check_returncode()
        result = subprocess.run([str(binary)], capture_output=True, text=True, env=harness.environment())
        print(name + ': ' + result.stdout + result.stderr, end='')
        result.check_returncode()
    # A mask without the service core, or with an A76 core, a mask that leaves applications no A55 core, and a dedicated
    # core on an A76 or inside the service mask must not compile (include/a733_smp_placement.h).
    for defines, refusal in ((['-DA733_SMP_SERVICE_MASK=0x3Eu'], 'the service mask must hold the service core'),
                             (['-DA733_SMP_SERVICE_MASK=0xC1u'], 'the service mask must hold the service core'),
                             (['-DA733_SMP_SERVICE_MASK=0x3Fu'], 'leave no A55 core to applications'),
                             (['-DA733_SMP_SERVICE_MASK=0x1Fu', '-DA733_SMP_NETWORK_CORE=5u'], 'leave no A55 core to applications'),
                             (['-DA733_SMP_NETWORK_CORE=6u'], 'a dedicated core must be an A55 core outside the service mask'),
                             (['-DA733_SMP_SERVICE_MASK=0x31u', '-DA733_SMP_NETWORK_CORE=5u'],
                              'a dedicated core must be an A55 core outside the service mask')):
        _, result = build('os-space-create-refused', defines + ['-DEXPECTED_SERVICE_MASK=1u', '-DEXPECTED_APPLICATION_MASK=0u'])
        if result.returncode == 0 or refusal not in result.stderr:
            sys.exit('%s compiled; the placement header must refuse it' % ' '.join(defines))
        print('%s refused' % ' '.join(defines))
    # Priority call-dependency enforcement (apps/os/os-services.h): valid table compiles, inversions do not.
    prio_c = args.output / 'priority-deps.c'
    prio_c.write_text('#include "os_space.h"\n#include "os-services.h"\n'
                      'OS_OWNER_PRIORITY_ASSERTS(8u, OS_SPACE_SERVICE_CORE_PRIORITY)\n'
                      'int main(void) { return 0; }\n')
    res = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                          '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'apps/os'),
                          str(prio_c), '-o', str(args.output / 'priority-deps')],
                         capture_output=True, text=True, cwd=ROOT, env=harness.environment())
    print(res.stdout + res.stderr, end='')
    res.check_returncode()
    for macro, value, msg in (('OS_PRIORITY_STORAGE', '2u', 'SSH calls storage synchronously'),
                              ('OS_PRIORITY_BOARD_NET', '4u', 'network client strictly below radio owner'),
                              ('OS_PRIORITY_SD', '1u', 'strictly above applications')):
        bad = args.output / ('priority-bad-%s.c' % macro)
        bad.write_text('#include "os_space.h"\n#include "os-services.h"\n'
                       '#define %s %s\n'
                       'OS_OWNER_PRIORITY_ASSERTS(8u, OS_SPACE_SERVICE_CORE_PRIORITY)\n'
                       'int main(void) { return 0; }\n' % (macro, value))
        r = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                            '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'apps/os'),
                            str(bad), '-o', str(args.output / 'priority-bad')],
                           capture_output=True, text=True, cwd=ROOT, env=harness.environment())
        if r.returncode == 0 or msg not in r.stderr:
            sys.exit('%s=%s compiled; OS_OWNER_PRIORITY_ASSERTS must refuse it' % (macro, value))
        print('%s=%s refused' % (macro, value))
    # Elastic A55 pool registry (apps/os/services.c): NPU open excludes core 1 from every registered owner and close
    # restores it; a declared NPU queue (ss_npu_queue_edges.count != 0) keeps core 1 excluded even when closed.
    services_src = (ROOT / 'apps/os/services.c').read_text()
    elastic_start = services_src.index('#define OS_ELASTIC_MAX')
    elastic_end = services_src.index('/* Optional services', elastic_start)
    elastic_code = services_src[elastic_start:elastic_end]
    for mode, declared, want_open, want_closed in (('dynamic', 0, '0x3Cu', '0x3Eu'), ('declared', 2, '0x3Cu', '0x3Cu')):
        src = args.output / ('elastic-pool-%s.c' % mode)
        src.write_text('''#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#define configNUMBER_OF_CORES 8
#define OS_NPU_CORE 1u
#define taskSCHEDULER_NOT_STARTED 0
#define taskSCHEDULER_RUNNING 1
typedef struct fake_task { uint32_t affinity; } *TaskHandle_t;
static int sched_state = taskSCHEDULER_NOT_STARTED;
static int crit_depth;
static int xTaskGetSchedulerState(void) { return sched_state; }
static void taskENTER_CRITICAL(void) { ++crit_depth; }
static void taskEXIT_CRITICAL(void) { assert(crit_depth > 0); --crit_depth; }
static void vTaskCoreAffinitySet(TaskHandle_t t, uint32_t mask) { assert(crit_depth == 0); t->affinity = mask; }
#include "a733_rt_partition.h"
#include "sunstone_npu_queue.h"
__attribute__((weak)) const struct ss_npu_queue_edges ss_npu_queue_edges = { NULL, %d };
''' % declared + elastic_code + '''
int main(void) {
    struct fake_task t1 = {0}, t2 = {0}, t3 = {0};
    assert(os_elastic_pool_mask() == %s);
    os_elastic_pool_register(&t1);
    os_elastic_pool_register(&t2);
    assert(t1.affinity == %s && t2.affinity == %s);
    sched_state = taskSCHEDULER_RUNNING;
    os_elastic_pool_exclude_npu(1);
    assert(os_elastic_pool_mask() == %s && t1.affinity == %s && t2.affinity == %s);
    os_elastic_pool_register(&t3);
    assert(t3.affinity == %s);
    os_elastic_pool_exclude_npu(0);
    assert(os_elastic_pool_mask() == %s && t1.affinity == %s && t2.affinity == %s && t3.affinity == %s);
    assert(crit_depth == 0);
    return 0;
}
''' % (want_closed, want_closed, want_closed, want_open, want_open, want_open, want_open,
       want_closed, want_closed, want_closed, want_closed))
        exe = args.output / ('elastic-pool-%s' % mode)
        r = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
                            '-DA733_SMP_ELASTIC_POOL=1', '-I' + str(ROOT / 'include'), str(src), '-o', str(exe)],
                           capture_output=True, text=True, cwd=ROOT, env=harness.environment())
        print(r.stdout + r.stderr, end='')
        r.check_returncode()
        subprocess.run([str(exe)], check=True, env=harness.environment())
        print('elastic-pool-%s passed' % mode)

if __name__ == '__main__':
    main()
