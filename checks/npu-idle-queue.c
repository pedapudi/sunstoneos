/* The idle clock gate of the direct NPU queue (drivers/npu/npu_runtime_queue.c) around jobs: the doorbell ungates in
 * place, no gate happens while a job is in flight, no fence completes while the clocks are gated, and the stop path
 * ungates (docs/designs/npu-idle-power-owner.md). checks/npu-idle-queue.py compiles the whole driver with only its
 * system-register reads and barriers replaced, and includes it here, so the cases call its static functions. The NPU
 * registers are plain memory holding the values the gate and resume read back on the board; the counter normally advances one
 * tick per read. The register effects are modelled, not measured: this proves ordering and state, not timing. */
#include "FreeRTOS.h"
#include "task.h"
#include <setjmp.h>
/* The owner's sleep without an alarm returns to the case that ran it (hung_job). */
static jmp_buf asleep;
static uint32_t sleep_for_good(void) { longjmp(asleep, 2); }
#undef ulTaskNotifyTake
#define ulTaskNotifyTake(clear, wait) sleep_for_good()
#include "npu_runtime_queue_host.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define FREQUENCY UINT64_C(24000000)
#define FULL_IDLE UINT32_C(0x7fffffff)
#define DEVICE UINT32_C(0x10000000)

static uint64_t clock_ticks, idle_at, tick_step = 1;
static uint32_t regs[0x1000 / 4];
uint64_t host_ticks(void)
{
    clock_ticks += tick_step;
    if (clock_ticks == idle_at) regs[a733_npu_idle_part.status / 4] = FULL_IDLE;
    return clock_ticks;
}
int npu_runtime_command_admitted(struct npu_runtime *rt, const struct a733_npu_command *c)
{ (void)rt; return c && c->device == DEVICE; }
int sunstone_deadline_register(void) { return 1; }
/* Claim and return are not exercised: the cases set up the claimed state directly. */
int npu_runtime_tables_intact(struct npu_runtime *r) { (void)r; return 0; }
uint64_t npu_service_irq_completions(const struct npu_service *s) { (void)s; return 0; }
static unsigned sleeps;          /* passes of the owner left before its sleep returns to the case */
int sunstone_deadline_wait_until(uint64_t at)
{
    if (!sleeps--) longjmp(asleep, 1);
    while (clock_ticks * 1000000u / FREQUENCY < at) clock_ticks += FREQUENCY / 1000000u;
    return SUNSTONE_DEADLINE_EXPIRED;
}

static struct a733_npu_startup startup;
static struct npu_runtime rt;
static struct npu_runtime_queue q;
static struct npu_queue_command command;
static struct npu_queue_job job;
static int quiet_answer = 1;
static unsigned progresses;
static StaticTask_t client_state, owner_state;
static StackType_t client_stack[256], owner_stack[256];
static void parked(void *unused) { (void)unused; for (;;) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY); }
static int quiet(void *cookie) { assert(cookie == &rt); return quiet_answer; }
static void progress(void *cookie, BaseType_t *woken) { (void)cookie; (void)woken; ++progresses; }
static uint32_t reg(uint32_t offset) { return regs[offset / 4]; }
static uint32_t owner_notes(void) { return ulTaskGenericNotifyValueClear(q.power_task, 0, 0); }

/* A claimed queue with an idle owner state, as after npu_runtime_queue_claim and npu_runtime_queue_power_start. */
static void setup(void)
{
    regs[a733_npu_idle_part.clock / 4] = 0x100;      /* the scaler field value OPEN leaves */
    regs[a733_npu_idle_part.shader / 4] = 0x80;
    regs[a733_npu_idle_part.status / 4] = FULL_IDLE;
    regs[NPU_REG_EVENTS / 4] = 1;                    /* every interrupt in these cases is a completion event */
    atomic_store(&startup.window_open, 1);
    rt.native.registers = (uintptr_t)regs; rt.startup = &startup;
    rt.service.signals = &rt.service.own_signals; rt.service.irq_cookie = &rt; rt.service.direct = &q.direct;
    q.runtime = &rt; q.claimed = 1; q.frequency = FREQUENCY; q.last_idle = FULL_IDLE;
    const struct npu_queue_ops ops = {validate, start, complete, notify};
    assert(npu_queue_init(&q.queue, &ops, &q) == 1);
    q.direct = (struct npu_service_direct){irq, &q};
    q.progress_from_isr = progress;
    q.task = xTaskCreateStatic(parked, "client", 256, NULL, 2, client_stack, &client_state);
    q.power_task = xTaskCreateStatic(parked, "npu-power", 256, NULL, 3, owner_stack, &owner_state);
    q.power_config = (struct npu_runtime_queue_power_config){&a733_npu_idle_part, 1, 0, 3, quiet};
    const struct npu_idle_ops power = {power_read, power_write, power_now, power_health};
    assert(npu_idle_init(&q.power, &a733_npu_idle_part, &power, &q, FREQUENCY, 1, 0) == 1);
    const struct a733_npu_command hardware = {DEVICE, 4096, &command};
    assert(npu_queue_register(&q.queue, &command, &hardware) == 1);
}
/* The owner's decision after 11 ms without a job: gate when the queue is idle. */
static int owner_gates(void)
{
    clock_ticks += 11 * FREQUENCY / 1000;
    return power_idle(&q) && npu_idle_gate(&q.power) == 1;
}
static int submit(void)
{
    struct npu_queue_fence out;
    if (job.held) assert(npu_queue_release(&q.queue, &job) == 1);
    return npu_queue_submit(&q.queue, &job, &command, (struct npu_queue_fence){0}, 100000, &out);
}
static void interrupt(void) { BaseType_t woken = pdFALSE; irq(&q, &woken); }

/* The first job after a gated gap: its start ungates in place before the command address, the job completes, and its
 * doorbell requests one owner wake before any interrupt. */
static int doorbell_ungate(void)
{
    if (!owner_gates() || q.power.phase != NPU_IDLE_SUSPENDED || !(reg(0) & 1)) return 0;
    if (submit() != 1) { printf("the first job after the gap was refused\n"); return 0; }
    if (q.power.phase != NPU_IDLE_ON || (reg(0) & 1) || reg(NPU_REG_COMMAND_ADDRESS) != DEVICE) return 0;
    if (!q.power_rearm) return 0;
    q.power_rearm = 0;   /* consumed by ss_npu_queue_svc */
    interrupt();
    if (atomic_load(&q.queue.completed) != 1 || q.power.phase != NPU_IDLE_ON || owner_notes() != 0) return 0;
    if (submit() != 1) return 0;
    if (q.power_rearm) return 0;  /* warm job with an ordinary timeout */
    struct npu_queue_job short_job = {0};
    struct npu_queue_fence out;
    if (npu_queue_submit(&q.queue, &short_job, &command, job.fence, 500, &out) != 1 || q.power_rearm) return 0;
    interrupt();   /* starts the 500 us job from the previous job's IRQ */
    if (atomic_load(&q.queue.completed) != 2 || owner_notes() != 1 || q.power_rearm) return 0;
    interrupt();
    return npu_queue_fence_status(&q.queue, out) == 1 && owner_notes() == 1 && q.power_stats.resume_requests == 1;
}
/* A job in flight (one joined sequence is one job: its parts have no completion between them) holds the clocks on,
 * however long it runs; its completion restarts the idle time. */
static int in_flight(void)
{
    if (submit() != 1) return 0;
    if (owner_gates()) { printf("gated with a job in flight\n"); return 0; }
    interrupt();
    if (atomic_load(&q.queue.completed) != 1 || q.power.phase != NPU_IDLE_ON) return 0;
    if (npu_idle_eligible(&q.power, clock_ticks)) return 0;   /* the 10 ms count from the completion */
    return owner_gates() && q.power.phase == NPU_IDLE_SUSPENDED;
}
/* An interrupt while the clocks are gated is retained without a register access and completes no fence. The gated
 * state with a job in flight is forced here: it is the state the in-flight rule prevents. */
static int fence_while_gated(void)
{
    if (submit() != 1) return 0;
    q.power.phase = NPU_IDLE_SUSPENDED;
    regs[NPU_REG_EVENTS / 4] = 1;
    interrupt();
    return atomic_load(&q.queue.completed) == 0 && atomic_load(&q.queue.failed) == 1 &&
        q.power.phase == NPU_IDLE_RETAINED && reg(NPU_REG_EVENTS) == 1;
}
/* The stop path ungates outside a job; no job runs afterwards. */
static int stop_ungates(void)
{
    if (!owner_gates()) return 0;
    if (npu_runtime_queue_ungate(&q) != 1) return 0;
    return q.power.phase == NPU_IDLE_ON && !(reg(0) & 1) && reg(NPU_REG_COMMAND_ADDRESS) == 0;
}
/* An interrupt pending right after the ungate retains the queue before the doorbell. */
static int resume_irq(void)
{
    if (!owner_gates()) return 0;
    quiet_answer = 0;
    struct npu_queue_fence out;
    const int r = npu_queue_submit(&q.queue, &job, &command, (struct npu_queue_fence){0}, 100000, &out);
    return r != 1 && q.power.phase == NPU_IDLE_RETAINED && reg(NPU_REG_COMMAND_ADDRESS) == 0;
}
/* A busy unit after clock resume keeps the failed job's DMA buffers held. The
 * failure leaves both doorbell registers and the read-to-acknowledge event alone. */
static int resume_busy(void)
{
    if (!owner_gates()) return 0;
    regs[a733_npu_idle_part.status / 4] = FULL_IDLE & ~UINT32_C(8);
    struct npu_queue_fence out;
    if (npu_queue_submit(&q.queue, &job, &command, (struct npu_queue_fence){0}, 100000, &out) != -1)
        return 0;
    interrupt();
    return q.power.phase == NPU_IDLE_RETAINED && q.power.failure.site == NPU_IDLE_FULL_IDLE &&
        q.power.failure.step == NPU_IDLE_STEP_RESUME && atomic_load(&rt.service.signals->runtime_failed) == 1 &&
        reg(NPU_REG_COMMAND_ADDRESS) == 0 && reg(NPU_REG_COMMAND_FETCH) == 0 && reg(NPU_REG_EVENTS) == 1 &&
        q.queue.head == &job && job.held && command.users == 1 && !npu_queue_release(&q.queue, &job) &&
        npu_queue_fence_status(&q.queue, out) == -1 && atomic_load(&q.queue.completed) == 0;
}
/* Let setup consume the dependent job's entire microsecond before fetch. */
static int late_fetch(void)
{
    struct npu_queue_job next = {0};
    if (submit() != 1 || npu_queue_submit(&q.queue, &next, &command, job.fence, 1, &next.fence) != 1)
        return 0;
    regs[NPU_REG_COMMAND_FETCH / 4] = 0;
    tick_step = FREQUENCY / 1000000u;
    interrupt();
    return !reg(NPU_REG_COMMAND_FETCH) && atomic_load(&q.queue.completed) == 1 &&
        atomic_load(&rt.service.signals->runtime_failed) && q.queue.head == &next &&
        next.held && !npu_queue_release(&q.queue, &next) && npu_queue_fence_status(&q.queue, next.fence) == -1;
}
/* The event arrives before expiry. The first full-idle observation falls on the deadline. */
static int late_idle(void)
{
    if (submit() != 1) return 0;
    regs[a733_npu_idle_part.status / 4] = FULL_IDLE & ~UINT32_C(8);
    idle_at = q.started + q.timeout_ticks - 1;
    clock_ticks = idle_at - 2;
    interrupt();
    return progresses == 1 && ulTaskGenericNotifyValueClear(q.task, 0, 0) == 1 &&
        q.last_idle == FULL_IDLE && npu_queue_fence_status(&q.queue, job.fence) == -1 &&
        atomic_load(&rt.service.signals->runtime_failed) && !atomic_load(&q.queue.completed) &&
        q.queue.head == &job && job.held && !npu_queue_release(&q.queue, &job);
}
/* A job that never ends raises no interrupt. The owner itself, woken by its alarms alone, lets it run for its 95 ms and
 * then fails the queue, so that whoever waits for the fence returns. An interrupt after that completes nothing. */
static int hung_job(void)
{
    struct npu_queue_fence out;
    if (!owner_gates() || npu_queue_submit(&q.queue, &job, &command, (struct npu_queue_fence){0}, 95000, &out) != 1 ||
        !q.power_rearm) return 0;
    const uint64_t began = clock_ticks;
    sleeps = 5;
    if (!setjmp(asleep)) power_owner(&q);
    if (atomic_load(&q.queue.failed) || clock_ticks - began >= q.timeout_ticks) return 0;
    sleeps = 20;
    if (setjmp(asleep) == 0) power_owner(&q);
    if (!atomic_load(&q.queue.failed)) { printf("the job still runs after its time\n"); return 0; }
    /* The 10 ms idle cadence would round this up to 100 ms. Allow two
     * microseconds for timer rounding and the modeled counter reads. */
    if (clock_ticks - q.started > q.timeout_ticks + 2 * FREQUENCY / 1000000) return 0;
    interrupt();
    return npu_queue_fence_status(&q.queue, out) == -1 && atomic_load(&rt.service.signals->runtime_failed) == 1 &&
        atomic_load(&q.queue.completed) == 0 && job.held;
}
int main(int argc, char **argv)
{
    static const struct { const char *name; int (*run)(void); } cases[] = {
        {"doorbell-ungate", doorbell_ungate}, {"in-flight", in_flight}, {"fence-while-gated", fence_while_gated},
        {"stop-ungates", stop_ungates}, {"resume-irq", resume_irq}, {"resume-busy", resume_busy},
        {"late-fetch", late_fetch}, {"late-idle", late_idle}, {"hung-job", hung_job}};
    if (argc != 2) return 2;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        if (strcmp(argv[1], cases[i].name)) continue;
        setup();
        const int ok = cases[i].run();
        printf("%s %s phase %u gates %llu resumes %llu\n", ok ? "PASS" : "FAIL", cases[i].name, (unsigned)q.power.phase,
               (unsigned long long)q.power.counters.gates, (unsigned long long)q.power.counters.resumes);
        return ok ? 0 : 1;
    }
    return 2;
}
