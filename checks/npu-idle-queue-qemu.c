/* CPU1: a priority-5 producer blocks behind its fence while a priority-4
 * peer keeps the priority-3 owner off CPU. Use the real driver with RAM
 * registers. The first job completes, the second never interrupts. */
#include "../drivers/npu/npu_runtime_queue.c"
#include "../runtime/npu_app_queue.c"
#include "platform.h"
int ss_npu_service_ready(void){return 1;}

static struct npu_runtime_queue direct;
static struct ss_npu_queue ring;
static struct npu_runtime rt;
static struct a733_npu_startup startup;
static uint32_t registers[1024];
static uint64_t failed_at, expiry;
static BaseType_t *wake;
static volatile int busy;

static uintptr_t identity(void *unused) { (void)unused; return (uintptr_t)xTaskGetCurrentTaskHandle(); }
static int on_core(void *unused) { (void)unused; return portGET_CORE_ID() == 1; }
static int wait_event(void *unused, uint64_t until_us)
{
    (void)unused;
    configASSERT(until_us == UINT64_MAX);
    configASSERT(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1);
    return 1;
}
static void signal_failure(void *unused, uintptr_t task, int isr)
{
    (void)unused;
    configASSERT(isr && task == ring.producer);
    vTaskNotifyGiveFromISR((TaskHandle_t)task, wake);
}
static void progress(void *unused, BaseType_t *woken)
{
    (void)unused;
    configASSERT(atomic_load(&rt.service.signals->runtime_failed));
    failed_at = ticks();
    wake = woken;
    ss_npu_queue_service_fail(&ring, 1);
}

void npu_busy_peer(void)
{
    busy = 1;
    while (busy && ticks() < expiry + direct.frequency / 100) {}
    if (!busy) vTaskSuspend(NULL);
    platform_panic("NPU missed timeout", 0);
}

void npu_lost_irq(void *peer)
{
    static struct npu_queue_job first, hung;
    static struct npu_queue_command command;
    rt.native.registers = (uintptr_t)registers;
    rt.startup = &startup;
    atomic_store(&startup.window_open, 1);
    rt.service.signals = &rt.service.own_signals;
    rt.service.direct = &direct.direct;
    direct.runtime = &rt;
    direct.claimed = direct.power.initialized = direct.queue.initialized = 1;
    direct.power.part = &a733_npu_idle_part;
    direct.progress_from_isr = progress;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(direct.frequency));
    direct.queue.ops = (struct npu_queue_ops){NULL, start, complete, notify};
    direct.queue.context = &direct;
    command.owner = &direct.queue;
    command.hardware = (struct a733_npu_command){0x10000000, 4096, &command};
    registers[NPU_REG_EVENTS / 4] = 1;
    registers[a733_npu_idle_part.status / 4] = a733_npu_idle_part.full_idle;
    bound = &ring;
    ring.backend = (struct ss_npu_queue_backend){
        .identity = identity, .on_core = on_core, .notify = signal_failure, .wait = wait_event};
    ring.producer = identity(NULL);
    atomic_store(&ring.state, READY);
    static struct ss_npu_queue_entry entries[2];
    ring.lane[SS_ACCEL_NORMAL].entry = entries;
    ring.lane[SS_ACCEL_NORMAL].depth = 2;
    atomic_store(&ring.lane[SS_ACCEL_NORMAL].published, 2);
    atomic_store(&ring.lane[SS_ACCEL_NORMAL].completed, 1);

    const uint64_t saved = npu_runtime_queue_lock();
    configASSERT(npu_queue_submit(&direct.queue, &first, &command, (struct npu_queue_fence){0}, 5000, &first.fence) == 1);
    configASSERT(npu_queue_submit(&direct.queue, &hung, &command, first.fence, 95000, &hung.fence) == 1);
    npu_queue_irq(&direct.queue);
    expiry = direct.started + direct.timeout_ticks;
    configASSERT(direct.queue.head == &hung && direct.alarm_ticks && direct.alarm_ticks < expiry);
    npu_runtime_queue_unlock(saved);

    xTaskNotifyGive((TaskHandle_t)peer);
    configASSERT(ss_npu_queue_wait(&ring, (struct ss_npu_fence){&ring, 2, SS_ACCEL_NORMAL}) == -1);
    const uint64_t resumed = ticks();
    configASSERT(busy);
    busy = 0;
    configASSERT(failed_at >= expiry && resumed >= failed_at && resumed < expiry + direct.frequency / 100);
    configASSERT(atomic_load(&direct.queue.completed) == 1 && direct.queue.head == &hung &&
                 hung.held && !npu_queue_release(&direct.queue, &hung));
    platform_puts("NPU lost IRQ: expiry, failure, waiter (counter ticks) ");
    platform_hex(expiry); platform_puts(" "); platform_hex(failed_at); platform_puts(" "); platform_hex(resumed);
    platform_puts("\n");
    xTaskNotifyGive((TaskHandle_t)ring.context);
    vTaskSuspend(NULL);
}

void npu_timeout_check(TaskHandle_t owner_task, TaskHandle_t peer)
{
    static StaticTask_t task;
    static StackType_t stack[1024];
    direct.task = owner_task;
    ring.context = xTaskGetCurrentTaskHandle();
    configASSERT(xTaskCreateStaticAffinitySet(npu_lost_irq, "npu", 1024, peer, 5, stack, &task, 2));
    configASSERT(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1);
}
