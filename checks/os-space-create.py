#!/usr/bin/env python3
"""Check the task-creation hook of include/os_space.h: the tag from the creator or the creation call, a direct creation in the init hook tagged as the application's with its cores noted, the default affinity of an OS task equal to the build's service mask and that of an application's task equal to the A55 cores outside the service mask and the network core. The header changes no priority: an application task keeps the priority it asks for at creation and at a later affinity change, which checks/qemu-os/rt-cores-main.c shows on the linked kernel (checks/qemu-os-boot.py)."""
import argparse
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
import harness
import host_rtos

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['include/os_space.h', 'include/a733_smp_placement.h', 'include/os_priority_order.h',
                'apps/os/os-services.h', 'apps/os/elastic-pool.c', 'apps/os/npu-placement.h', 'include/sunstone_npu_queue.h', 'checks/os-space-create.c', 'checks/host/host_rtos.c']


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
    # Priority band and strict-ordering enforcement (apps/os/os-services.h) plus runtime call-dependency enforcement
    # (include/os_priority_order.h): valid edges pass (including mutex-inherited caller), inversions abort.
    prio_c = args.output / 'priority-deps.c'
    prio_c.write_text('#include "os_space.h"\n#include "os-services.h"\n'
                      'OS_OWNER_PRIORITY_ASSERTS(8u)\n'
                      'int main(void) { return 0; }\n')
    res = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                          '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'apps/os'),
                          str(prio_c), '-o', str(args.output / 'priority-deps')],
                         capture_output=True, text=True, cwd=ROOT, env=harness.environment())
    print(res.stdout + res.stderr, end='')
    res.check_returncode()
    for macro, value, msg in (('OS_PRIORITY_BOARD_NET', '4u', 'network client strictly below radio owner'),
                              ('OS_PRIORITY_SD', '1u', 'strictly above the default application level')):
        bad = args.output / ('priority-bad-%s.c' % macro)
        bad.write_text('#include "os_space.h"\n#include "os-services.h"\n'
                       '#define %s %s\n'
                       'OS_OWNER_PRIORITY_ASSERTS(8u)\n'
                       'int main(void) { return 0; }\n' % (macro, value))
        r = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                            '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'apps/os'),
                            str(bad), '-o', str(args.output / 'priority-bad')],
                           capture_output=True, text=True, cwd=ROOT, env=harness.environment())
        if r.returncode == 0 or msg not in r.stderr:
            sys.exit('%s=%s compiled; OS_OWNER_PRIORITY_ASSERTS must refuse it' % (macro, value))
        print('%s=%s refused' % (macro, value))
    order_c = args.output / 'priority-order-runtime.c'
    order_c.write_text('''#include "host_rtos.h"
#include "semphr.h"
#include "os_priority_order.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static StaticSemaphore_t mtx_buf;
static SemaphoreHandle_t mtx;
static int invert_mode;
static void booster(void *unused)
{
    (void)unused;
    assert(xSemaphoreTake(mtx, portMAX_DELAY) == pdTRUE);
    assert(xSemaphoreGive(mtx) == pdTRUE);
    vTaskSuspend(NULL);
}
static void test_task(void *unused)
{
    (void)unused;
    /* Lower or equal base priority passes, even while temporarily boosted by mutex inheritance. */
    os_owner_priority_check(4u);
    os_owner_priority_check(3u);
    mtx = xSemaphoreCreateMutexStatic(&mtx_buf);
    assert(mtx && xSemaphoreTake(mtx, 0) == pdTRUE);
    (void)host_task_create("booster", booster, NULL, 5);
    assert(uxTaskPriorityGet(NULL) == 5 && uxTaskBasePriorityGet(NULL) == 3);
    os_owner_priority_check(3u);
    assert(xSemaphoreGive(mtx) == pdTRUE);
    if (invert_mode) os_owner_priority_check(2u);
    puts("priority-order-runtime passed");
}
int main(int argc, char **argv)
{
    invert_mode = argc > 1 && !strcmp(argv[1], "invert");
    (void)host_rtos_prepare(test_task, NULL, 3, 100000);
    host_rtos_start();
    return 0;
}
''')
    order_exe = host_rtos.build(args.output / 'priority-order', [order_c], 'priority-order')
    ok = subprocess.run([str(order_exe)], capture_output=True, text=True, env=harness.environment(), timeout=30)
    print(ok.stdout + ok.stderr, end='')
    ok.check_returncode()
    bad_run = subprocess.run([str(order_exe), 'invert'], capture_output=True, text=True, env=harness.environment(), timeout=30)
    if bad_run.returncode == 0:
        sys.exit('os_owner_priority_check accepted a caller outranking its owner')
    print('priority-order-runtime inversion refused (rc=%d)' % bad_run.returncode)
    # On the integrated OS (SUNSTONE_A733_OS + SUNSTONE_CRUMBS), a priority violation records board_fail_at()
    # with (caller_prio << 8) | owner_prio instead of panicking silently.
    os_fail_c = args.output / 'priority-order-os-fail.c'
    os_fail_c.write_text('''#include "host_rtos.h"
#include "os_priority_order.h"
#include <assert.h>
#include <stdio.h>
static unsigned fail_calls;
static uint32_t fail_site, fail_value;
void board_fail_at(uint32_t site, uint32_t value, const void *caller)
{
    (void)caller;
    ++fail_calls;
    fail_site = site;
    fail_value = value;
}
static void test_task(void *unused)
{
    (void)unused;
    os_owner_priority_check(6u);
    assert(fail_calls == 0);
    os_owner_priority_check(4u);
    assert(fail_calls == 1);
    assert((fail_site >> 12) == SUNSTONE_CRUMB_FAIL_BOARD);
    assert(fail_value == ((6u << 8) | 4u));
    puts("priority-order-os-fail passed");
}
int main(void)
{
    (void)host_rtos_prepare(test_task, NULL, 6, 100000);
    host_rtos_start();
    return 0;
}
''')
    os_fail_exe = host_rtos.build(args.output / 'priority-order-os-fail', [os_fail_c], 'priority-order-os-fail',
                                  defines=['SUNSTONE_A733_OS=1'])
    os_fail_run = subprocess.run([str(os_fail_exe)], capture_output=True, text=True, env=harness.environment(), timeout=30)
    print(os_fail_run.stdout + os_fail_run.stderr, end='')
    os_fail_run.check_returncode()
    # An application task outranks the owner it calls (include/os_priority_order.h): the order check leaves it alone, and
    # its loan (os_owner_lend, the host model of ss_kernel_lend) makes the owner serve it ahead of a middle task that
    # computes without blocking, within the owner's own work; the loan ends when the call completes and when the caller
    # gives up. Without the loan the middle task holds the owner off. One core: the owner at 2, the middle task at 3 and
    # the caller at 4, tagged as the application's.
    lend_c = args.output / 'priority-lend.c'
    lend_c.write_text('''#include "host_rtos.h"
#include "os_priority_order.h"
#include <assert.h>
#include <stdio.h>
#define WORK_US 4000u
static TaskHandle_t owner, middle, caller;
static volatile unsigned requests, served, middle_on, progress;
static void owner_task(void *unused)
{
    (void)unused;
    for (;;) {
        while (served == requests) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (unsigned i = 0; i < WORK_US / 100u; ++i) { host_advance_us(100); ++progress; }
        ++served;
        xTaskNotifyGive(caller);
    }
}
static void middle_task(void *unused)
{
    (void)unused;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (middle_on) host_advance_us(100);
    }
}
/* Hand the owner a request with the middle task computing, wait up to wait_us, and return how long it took (0: gave up). */
static uint64_t call(int lend, uint64_t wait_us)
{
    middle_on = 1;
    xTaskNotifyGive(middle);
    const int lent = lend ? os_owner_lend(owner, 2u) : 0;
    assert(lent == lend && uxTaskPriorityGet(owner) == (lend ? 4u : 2u));
    const unsigned want = ++requests;
    const uint64_t begin = host_time_us();
    xTaskNotifyGive(owner);
    while (served < want && host_time_us() - begin < wait_us)
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1));
    const uint64_t took = served >= want ? host_time_us() - begin : 0;
    os_owner_lend_end(lent);
    assert(uxTaskPriorityGet(owner) == 2u);
    return took;
}
static void test_task(void *unused)
{
    (void)unused;
    caller = xTaskGetCurrentTaskHandle();
    vTaskSetApplicationTaskTag(NULL, (TaskHookFunction_t)1);
    owner = host_task_create("owner", owner_task, NULL, 2);
    middle = host_task_create("middle", middle_task, NULL, 3);
    os_owner_priority_check(2u);                         /* an application task above its owner is not a defect */
    assert(call(0, 3 * WORK_US) == 0);                   /* no loan: the middle task holds the owner off */
    middle_on = 0;
    while (served != requests) vTaskDelay(1);
    const uint64_t took = call(1, 10 * WORK_US);         /* a loan: the owner's own work and the wake */
    assert(took >= WORK_US && took <= WORK_US + 1000u);
    middle_on = 0;
    /* A caller that gives up ends its loan in the middle of the request, and the middle task holds the owner off. */
    assert(call(1, WORK_US / 2u) == 0);
    const unsigned before = progress;
    vTaskDelay(pdMS_TO_TICKS(3 * WORK_US / 1000u));
    assert(progress == before);
    middle_on = 0;
    while (served != requests) vTaskDelay(1);
    printf("priority-lend passed: served in %llu us of %u us work above a computing middle task\\n",
           (unsigned long long)took, WORK_US);
}
int main(void)
{
    (void)host_rtos_prepare(test_task, NULL, 4, 100000);
    host_rtos_start();
    return 0;
}
''')
    lend_exe = host_rtos.build(args.output / 'priority-lend', [lend_c], 'priority-lend',
                               defines=['configUSE_APPLICATION_TASK_TAG=1'])
    lend_run = subprocess.run([str(lend_exe)], capture_output=True, text=True, env=harness.environment(), timeout=30)
    print(lend_run.stdout + lend_run.stderr, end='')
    lend_run.check_returncode()
    # Elastic A55 pool registry (apps/os/elastic-pool.c): NPU open excludes core 1 from every registered owner and close
    # restores it; a declared NPU queue (ss_npu_queue_edges.count != 0) keeps core 1 excluded even when closed.
    for mode, declared, want_open, want_closed in (('dynamic', 0, '0x3Cu', '0x3Eu'), ('declared', 2, '0x3Cu', '0x3Cu')):
        src = args.output / ('elastic-pool-%s.c' % mode)
        src.write_text('''#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#define configNUMBER_OF_CORES 8
#define SUNSTONE_OS_TASK_H /* Model the scheduler operations below. */
#define taskSCHEDULER_NOT_STARTED 0
#define taskSCHEDULER_RUNNING 1
typedef struct fake_task { uint32_t affinity; } *TaskHandle_t;
static int sched_state = taskSCHEDULER_NOT_STARTED;
static int crit_depth, affinity_sets;
static int xTaskGetSchedulerState(void) { return sched_state; }
static void taskENTER_CRITICAL(void) { ++crit_depth; }
static void taskEXIT_CRITICAL(void) { assert(crit_depth > 0); --crit_depth; }
static void vTaskCoreAffinitySet(TaskHandle_t t, uint32_t mask) { assert(crit_depth == 0); ++affinity_sets; t->affinity = mask; }
#include "a733_rt_partition.h"
#include "sunstone_npu_queue.h"
__attribute__((weak)) const struct ss_npu_queue_edges ss_npu_queue_edges = { NULL, %d };
#include "elastic-pool.c"
int main(void) {
    struct fake_task t1 = {os_elastic_pool_mask()}, t2 = t1;
    struct fake_task t3 = t1; /* Created before NPU open, registered after it. */
    assert(os_elastic_pool_mask() == %s);
    os_elastic_pool_register(&t1);
    os_elastic_pool_register(&t2);
    assert(t1.affinity == %s && t2.affinity == %s);
    assert(affinity_sets == 0);
    sched_state = taskSCHEDULER_RUNNING;
    os_elastic_pool_exclude_npu(1);
    assert(os_elastic_pool_mask() == %s && t1.affinity == %s && t2.affinity == %s);
    os_elastic_pool_register(&t3);
    assert(t3.affinity == %s);
    os_elastic_pool_exclude_npu(0);
    assert(os_elastic_pool_mask() == %s && t1.affinity == %s && t2.affinity == %s && t3.affinity == %s);
    assert(crit_depth == 0);
    assert(affinity_sets == (ss_npu_queue_edges.count ? 0 : 2 + 1 + 3));
    return 0;
}
''' % (declared, want_closed, want_closed, want_closed, want_open, want_open, want_open, want_open,
       want_closed, want_closed, want_closed, want_closed))
        exe = args.output / ('elastic-pool-%s' % mode)
        r = subprocess.run([str(harness.CLANG), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
                            '-DA733_SMP_ELASTIC_POOL=1', '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'apps/os'), str(src), '-o', str(exe)],
                           capture_output=True, text=True, cwd=ROOT, env=harness.environment())
        print(r.stdout + r.stderr, end='')
        r.check_returncode()
        subprocess.run([str(exe)], check=True, env=harness.environment())
        print('elastic-pool-%s passed' % mode)

if __name__ == '__main__':
    main()
