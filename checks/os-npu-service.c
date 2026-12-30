/* The OS NPU wrapper (apps/os/npu.c) against the real runtime and service.
 *
 * Linked as real code: apps/os/npu.c, drivers/npu/a733_npu_runtime.c,
 * npu_service.c, a733_npu_controller.c, the model assembler and the
 * published ShuffleNetV2 model of the selected image, on the unmodified
 * FreeRTOS kernel of the host shim. Modeled: the NPU register file and its
 * interrupt (register_read/register_write below, which abort on any register
 * or sequence they do not model), the interrupt controller route (mask, rearm,
 * stop), the platform startup sequencer (clocks, resets and rails: the window
 * opens when the startup step reports ready), cache maintenance and the
 * counter. No hardware executes. The register addresses and values come from
 * drivers/npu/a733_npu_controller.c.
 *
 * Cases (argv[1]):
 *  20 the bootstrap completes 4 ms after the doorbell; OPEN, LOAD, one SUBMIT
 *     and CLOSE all succeed through the wrapper, which then stops. OPEN is
 *     answered while the controller is still booting.
 *  21 the bootstrap needs 30 ms, longer than the LOAD: the LOAD completes
 *     while the controller boots and SUBMIT is held until it is ready.
 *  34 CYCLES (20) cycles of a start, SUBMIT, CLOSE and local stop: after each
 *     stop the client reopens (os_npu_reopen), the bootstrap restarts the
 *     startup, the interrupt and the parked worker, and the slot runs its
 *     graph again; odd cycles LOAD it again, even ones keep it. Every cycle
 *     restores the state the first start had. With RESTART_COLD the thermal
 *     readings are withheld before cycle 2: that reopen is refused and the NPU
 *     stays stopped until they return. RESTART_IRQ_REFUSE and
 *     RESTART_STARTUP_RETAIN make the interrupt's or the startup's restart fail:
 *     the reopen fails with a record and no job runs.
 */
#include "host_rtos.h"
#include "os.h"
#include "npu.h"
#include "npu-test-models.h"
#include "npu_arch.h"
#include "a733_npu_native.h"
#include "a733_npu_memory.h"
#include "a733_storage_digest.h"
#include "a733_mapping_check.h"
#include "sunstone_npu_queue_service.h"
#include "npu_runtime_queue.h"
#include "../apps/os/board.h"
#include <assert.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned guarded_task_stacks;

/* The kernel initializes its task frames in these guarded mappings. The host
 * port executes the task functions on separate fiber stacks. */
void *os_guarded_task_stack(uint32_t words)
{
    const long host_page = sysconf(_SC_PAGESIZE);
    assert(host_page > 0 && words);
    const size_t page = (size_t)host_page;
    const size_t bytes = (size_t)words * sizeof(StackType_t);
    const size_t mapped = (bytes + page - 1) / page * page;
    unsigned char *base = mmap(NULL, page + mapped, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return NULL;
    if (mprotect(base + page, mapped, PROT_READ | PROT_WRITE)) {
        munmap(base, page + mapped);
        return NULL;
    }
    ++guarded_task_stacks;
    return base + page;
}

/* The fixture uses a single-core kernel and creates both workers in its OS space. */
TaskHandle_t os_task_create_static_affinity_set(const void *space, TaskFunction_t entry, const char *name,
    uint32_t stack, void *argument, UBaseType_t priority, StackType_t *stack_memory, StaticTask_t *task,
    UBaseType_t affinity)
{
    assert(!space);
    (void)affinity;
    return xTaskCreateStatic(entry, name, stack, argument, priority, stack_memory, task);
}

#ifndef OS_NPU_SOURCE
#define OS_NPU_SOURCE "../apps/os/npu.c"
#endif
/* The open's construction (apps/os/npu.c construct) runs as production code on the bootstrap task: the declaration, the
 * reservation from the memory service, the runtime's layout, the SDK, startup and interrupt bindings. What it takes from the
 * rest of the image is modeled below: the ledger, the reservation, the startup sequencer and the interrupt route. The rest of
 * the bootstrap, the client and the service are the production code too. */
static int opened;                     /* the case's open constructs the NPU on the bootstrap task */
static unsigned mode;                  /* the case (argv[1]) */
static uint64_t modeled_end(void);
#include OS_NPU_SOURCE
#include "../apps/os/npu-declaration.c"
#include "../apps/os/quiesce.c"

/* These runtime cases execute before the supervisor requests a return. The
 * registry remains real; no application client publishes retirement here. */
int os_stop_requested(void){return 0;}
/* No stop publishes a deadline here: the NPU's end is the case's own (apps/os/npu.c end). */
uint64_t os_stop_deadline_us(void){return 0;}
#ifndef UNOPENED_CASE
int os_npu_complete(void){abort();}
#endif

struct board_application board;
struct board_provider providers;
static unsigned live_value = 1;
uint64_t ss_counter_ticks(void) { return host_counter(); }
uint64_t npu_arch_current_el(void) { return 4; }
uint64_t npu_arch_stack_select(void) { return 0; }
int npu_arch_zva_block_is_64(void) { return 1; }
void npu_arch_zero_line(uintptr_t at) { memset((void *)at, 0, 64); }
int board_live(void *context) { assert(!context); return (int)live_value; }
void board_service_progress(unsigned service){(void)service;}
int board_service_deadline_register(unsigned service)
{assert(service==OS_TASK_NPU);return sunstone_deadline_register();}
int board_service_blocked_until(unsigned service,uint64_t until)
{
    struct sunstone_deadline_record record;
    assert(service==OS_TASK_NPU&&xTaskGetCurrentTaskHandle()==npu.client);
    assert(until>host_time_us()&&until<=npu.end);
    assert(sunstone_deadline_owner_record(npu.client,&record)&&!record.armed&&!record.failed);
    return 1;
}
/* As apps/os/services.c: the wait's end plus the NPU row's 5 s window, within the caller's cutoff. */
int board_service_blocked_wait(unsigned service,uint64_t until,uint64_t cutoff)
{const uint64_t limit=until>UINT64_MAX-5000000u?UINT64_MAX:until+5000000u;return board_service_blocked_until(service,limit<cutoff?limit:cutoff);}
uint32_t board_live_refusal(void) { return live_value ? 0 : UINT32_C(1) << 28; }
static unsigned board_failures;
static uint32_t first_site, first_value, first_caller;
/* The wake of the application's end wait (apps/os/application.c); no application runs here. */
unsigned os_wake_main_calls;
void os_application_wake_main(void) { ++os_wake_main_calls; }
/* The producer's OS wait and wake-up (apps/os/npu-queue.c): no application runs here, so the wait ends at once and says
 * whether it found the event it waits for. */
static unsigned os_task_wakes, os_isr_wakes, os_waits_for_event, os_waits_idle, queue_locked;
static uint64_t os_wait_span;
static struct ss_npu_queue *wake_on_arm;
void os_application_wake_task(TaskHandle_t task) { assert(task && !queue_locked); ++os_task_wakes; }
void os_application_wake_task_from_isr(TaskHandle_t task, long *woken) { assert(task); (void)woken; ++os_isr_wakes; }
int os_application_wait_ready(uint64_t until, int (*ready)(void *), void *context)
{
    if (wake_on_arm) {
        assert(ss_npu_queue_wake(wake_on_arm));
        wake_on_arm = NULL;
    }
    if (ready(context)) { ++os_waits_for_event; return 0; }
    ++os_waits_idle;
    os_wait_span = until - sunstone_deadline_now_us();
    return SUNSTONE_DEADLINE_EXPIRED;
}
void board_fail_note(uint32_t site, uint32_t value, const void *caller)
{
    if (!first_site) { first_site = site; first_value = value; first_caller = (uint32_t)(uintptr_t)caller; }
}
void board_fail(void *context) { assert(!context); ++board_failures; live_value = 0; }
void board_fail_at(uint32_t site, uint32_t value, const void *caller)
{ board_fail_note(site, value, caller); board_fail(NULL); }
int a733_counter_clock_now(void *context, uint64_t *out)
{ assert(context == &providers.shared.counter); *out = host_time_us(); return 1; }
void vApplicationStackOverflowHook(TaskHandle_t task, char *name) { (void)task; (void)name; abort(); }
void platform_panic(const char *why, uint64_t value)
{ fprintf(stderr, "panic %s %llx\n", why, (unsigned long long)value); abort(); }

static int memory_translate(void *cookie, uintptr_t cpu, int write, struct aarch64_translation *out);
/* Cache maintenance and translation: the model has coherent memory. */
int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t cpu, size_t bytes)
{ (void)op; return cpu && bytes; }
static int model_pool_unmapped_at(uintptr_t cpu);
int aarch64_device_translate(uintptr_t cpu, int write, struct aarch64_translation *out)
{ return !model_pool_unmapped_at(cpu) && memory_translate(NULL, cpu, write, out); }

/* The NPU register file. */
#define IDLE 0x7fffffffu
#define BOOTSTRAP_US 4000u
#define JOB_US 2904u
static unsigned bootstrap_us = BOOTSTRAP_US, job_us = JOB_US;
static struct {
    uint32_t regs[0x800 / 4];
    unsigned masked, latched, running, bootstrap, triggers, delivered, mmu_exception, faulted, cancel_asserted;
} model;
#ifdef SUNSTONE_NPU_FAULT_HOOK
extern unsigned char sunstone_npu_canary[];
extern int sunstone_npu_hook_slot;
extern uint32_t sunstone_npu_hook_address;
#else
static unsigned char sunstone_npu_canary[1];
static int sunstone_npu_hook_slot = -1;
static uint32_t sunstone_npu_hook_address;
#endif
/* The sizing calls of the runtime take their work memory from the caller. */
static enum npu_declaration_result reserve_with(const struct npu_runtime_model *models, unsigned count, unsigned slots,
                                                size_t pool, size_t *bytes, struct npu_runtime_bounds bounds)
{
    const size_t scratch = npu_runtime_scratch_bytes(models, count);
    if (!scratch) return NPU_DECLARATION_MODEL;
    bounds.scratch = aligned_alloc(64, (scratch + 63) & ~(size_t)63); bounds.scratch_bytes = scratch;
    assert(bounds.scratch);
    const enum npu_declaration_result r = npu_runtime_reservation_with(models, count, slots, pool, bytes, &bounds);
    free(bounds.scratch);
    return r;
}
#define npu_runtime_reservation(models, count, slots, pool, bytes) reserve_with(models, count, slots, pool, bytes, (struct npu_runtime_bounds){0})
static size_t requirements_of(const struct npu_runtime_model *models, unsigned count, unsigned slots)
{
    size_t bytes = 0;
    return reserve_with(models, count, slots, SIZE_MAX / 4, &bytes, (struct npu_runtime_bounds){0}) == NPU_DECLARATION_OK ? bytes : 0;
}
static unsigned long_run; /* case 26: many jobs through one open, which sets no job count */
/* Case 34: the cycles asked for and completed, the cold refusals seen, and the results of a failed reopen. */
static unsigned restart_cycles, restart_done, restart_cold_refused, restart_failed;
static int restart_reopen_result = 1;
static unsigned stop_during_job;
static int stopped_job_result;
static uint64_t thermal_stop_at;
static void restart_client(void);
static unsigned long_jobs_done;
static unsigned fault_case; /* case 25: descriptors aimed at unmapped addresses; each such job must fail alone and the NPU recover */
static unsigned gic_defer_left;
static struct npu_runtime *runtime_of_model;
static void deliver(void)
{
    if (model.masked) { model.latched = 1; return; }
    model.masked = 1; ++model.delivered;
    BaseType_t woken = pdFALSE;
    npu_service_irq_notify_from_isr(&runtime_of_model->service, 1, &woken);
}
static void complete_isr(void *unused)
{
    (void)unused;
    /* An MMU exception raises event bit 30 and no completion (vip_drv_hardware.h:86); +0x384 and +0x380 hold the
     * MMU status and the faulting address (vip_drv_debug.c:355, :406). */
    if (model.mmu_exception) { model.faulted = 1; model.regs[0x10 / 4] |= 0x40000000u; model.regs[0x384 / 4] = 2; model.regs[0x380 / 4] = model.mmu_exception; }
    else model.regs[0x10 / 4] |= 1;
    model.regs[1] = IDLE; model.running = 0;
    deliver();
}
/* Registers that the controller reads or writes (a733_npu_controller.c). A
 * register not listed aborts, as does a write sequence out of order. */
static int modeled(unsigned offset, int write)
{
    static const unsigned readable[] = {0x00, 0x04, 0x10, 0x14, 0x20, 0x24, 0x28, 0x30, 0x3c, 0x90, 0x100, 0x104,
                                        0x10c, 0x380, 0x384, 0x388, 0x3a8, 0x3b4, 0x414, 0x55c, 0x654};
    static const unsigned writable[] = {0x00, 0x14, 0x3c, 0x90, 0x100, 0x104, 0x10c, 0x388, 0x3a4, 0x3a8, 0x3b4,
                                        0x414, 0x55c, 0x654};
    const unsigned *list = write ? writable : readable;
    size_t n = write ? sizeof(writable) / sizeof(*writable) : sizeof(readable) / sizeof(*readable);
    for (size_t i = 0; i < n; ++i) if (list[i] == offset) return 1;
    return 0;
}
static int register_read(void *cookie, unsigned offset, uint32_t *value)
{
    assert(cookie == &runtime_of_model->native);
    if (!modeled(offset, 0)) { fprintf(stderr, "unmodeled register read %#x\n", offset); abort(); }
    /* The event register is read only while the interrupt is masked. */
    if (offset == 0x10) assert(model.masked);
    /* NPU_STALL_READ: after the first MMU exception, a read of this register never returns (a bus that does not
     * answer). */
    if (model.faulted && getenv("NPU_STALL_READ") && offset == (unsigned)strtoul(getenv("NPU_STALL_READ"), NULL, 0))
        for (;;) vTaskDelay(1);
    *value = model.regs[offset / 4];
    if (offset == 0x10) model.regs[offset / 4] = 0;
    return 1;
}
static int register_write(void *cookie, unsigned offset, uint32_t value)
{
    assert(cookie == &runtime_of_model->native);
    if (!modeled(offset, 1)) { fprintf(stderr, "unmodeled register write %#x\n", offset); abort(); }
    model.regs[offset / 4] = value;
    if (offset == 0x3a8 && (value & 1)) { model.regs[0x388 / 4] = 0; model.regs[1] = IDLE; model.running = 0; }
    /* The cancel handshake (vipdrv_hw_cancel): bit 3 set, then cleared, completes with bit 4 (NPU_NO_CANCEL: never). */
    if (offset == 0x3a8) {
        if (value & 8) model.cancel_asserted = 1;
        else if (model.cancel_asserted) {
            model.cancel_asserted = 0;
            if (!getenv("NPU_NO_CANCEL")) {
                model.regs[0x3a8 / 4] |= 16u;
                if (stop_during_job) {
                    model.running = 0;
                    model.regs[1] = IDLE;
                    model.regs[0x10 / 4] |= 1u; /* steady completion raced the masked cancel */
                }
            }
        }
    }
    if (offset == 0x3a4) {
        assert(!model.running && model.masked);
        model.bootstrap = model.regs[0x654 / 4] == runtime_of_model->bootstrap.device;
        ++model.triggers;
        model.running = 1; model.regs[1] = 0;
        /* A descriptor pointer at an unmapped device address (the negative-test build) makes the job fault. A model
         * that lets the access through (UNMAPPED_BYPASS) completes it, and a bypassing write changes the canary. */
        model.mmu_exception = 0;
        if (model.bootstrap) model.faulted = 0; /* the initial command of a recovery */
        if (!model.bootstrap && fault_case && sunstone_npu_hook_slot >= 0) {
            const uint32_t target = sunstone_npu_hook_address ? sunstone_npu_hook_address :
                (uint32_t)(uintptr_t)(sunstone_npu_canary + 0x10000);
            /* The descriptors and the data they point to live in the slot's constant region; a shader operation's
             * addresses are words of its state stream in the command region. */
            const struct npu_runtime_region *regions[2] = {&runtime_of_model->slot[0].constant, &runtime_of_model->slot[0].command};
            for (unsigned region = 0; region < 2 && !model.mmu_exception; ++region) {
                const struct npu_runtime_region *c = regions[region];
                for (size_t at = 0; at + 4 <= c->bytes; at += 4) {
                    uint32_t w; memcpy(&w, (const void *)(uintptr_t)(c->cpu + at), 4);
                    if (w == target || (!(target & 63) && region == 0 && (w & 0x03ffffffu) == target >> 6)) {
                        if (getenv("UNMAPPED_BYPASS")) { if (getenv("UNMAPPED_BYPASS_WRITE")) sunstone_npu_canary[0x10000 + 8] ^= 0xff; }
                        else model.mmu_exception = target;
                        break;
                    }
                }
            }
        }
        /* UNMAPPED_HANG: the faulting job never raises an event (an NPU that stalls on the unmapped access). */
        if (!(model.mmu_exception && getenv("UNMAPPED_HANG")))
            host_irq_at(host_time_us() + (model.bootstrap ? bootstrap_us : job_us), complete_isr, NULL);
    }
    return 1;
}
static uint64_t native_microseconds(void *cookie) { (void)cookie; return host_time_us(); }
static void native_delay(void *cookie, unsigned us) { (void)cookie; host_advance_us(us); }
static void native_barrier(void *cookie) { (void)cookie; }
static int native_publish(void *cookie, const struct a733_npu_mmu_image *image,
                         const struct a733_npu_command *command, int bootstrap)
{ (void)cookie; (void)image; (void)command; (void)bootstrap; return 1; }
static int native_finish(void *cookie, const struct a733_npu_command *command, int canceled)
{ (void)cookie; (void)command; (void)canceled; return 1; }
const struct a733_npu_ops a733_npu_native_operations = {register_read, register_write, native_microseconds,
                                                         native_delay, native_barrier, native_publish,
                                                         native_finish};
/* The adapter's table and buffer registration is the real a733_npu_memory; the model supplies
 * the translation (identity, write-back inner-shareable normal memory) and the cache. */
static int memory_translate(void *cookie, uintptr_t cpu, int write, struct aarch64_translation *out)
{
    (void)cookie; (void)write;
    *out = (struct aarch64_translation){cpu, A733_MAIR_NORMAL_WB, 3}; /* shareability field 3: inner */
    return 1;
}
static int memory_cache(void *cookie, enum aarch64_cache_op op, uintptr_t cpu, size_t bytes)
{ (void)cookie; (void)op; return cpu && bytes; }
static void memory_barrier(void *cookie) { (void)cookie; }
int a733_npu_native_init(struct a733_npu_native *n, uintptr_t register_cpu, uint64_t register_physical,
                         void *arena, size_t capacity, uint64_t arena_physical,
                         const struct a733_npu_buffer *buffers, size_t count, void (*fatal)(void *), void *cookie,
                         void *tables, size_t table_bytes)
{
    const struct a733_npu_memory_ops ops = {memory_translate, memory_cache, memory_barrier};
    if (!a733_npu_memory_init(&n->memory, arena, capacity, arena_physical, buffers, count, &ops, n, tables, table_bytes)) return 0;
    n->registers = register_cpu; n->register_physical = register_physical;
    n->fatal = fatal; n->fatal_cookie = cookie; n->initialized = 1;
    return 1;
}

/* The interrupt controller route. */
static int irq_mask(void *cookie)
{
    assert(cookie == runtime_of_model);
    /* NPU_GIC_DEFER=n: after an MMU exception, n calls of the mask operation answer "not yet"; NPU_GIC_HANG: all do. */
    if (model.faulted && getenv("NPU_GIC_HANG")) return 0;
    if (model.faulted && gic_defer_left) { --gic_defer_left; return 0; }
    model.masked = 1; return 1;
}
static int irq_rearm(void *cookie)
{
    assert(cookie == runtime_of_model && model.masked);
    model.masked = 0;
    if (model.latched) {
        model.latched = 0; model.masked = 1; ++model.delivered;
        BaseType_t woken = pdFALSE;
        npu_service_irq_notify_from_isr(&runtime_of_model->service, 1, &woken);
    }
    return 1;
}
static unsigned irq_stops, irq_restarts;
static int irq_stop(void *cookie) { assert(cookie == runtime_of_model && model.masked); ++irq_stops; return 1; }
/* The interrupt's restart (case 34): the source stopped and masked, nothing latched. */
int os_npu_irq_restart(void *cookie)
{
    assert(cookie == runtime_of_model && model.masked && !model.latched && !model.running);
    if (getenv("RESTART_IRQ_REFUSE")) return -1;
    ++irq_restarts; return 1;
}
static const struct npu_service_irq_ops irq_ops = {irq_mask, irq_rearm, irq_stop};

/* The startup sequencer: the register window opens when the step reports ready. */
int a733_npu_startup_prepared(struct a733_npu_startup *s) { return s == &npu_startup; }
/* The boot's row registration (os_npu_start): the only startup call an NPU the application never opens makes. */
static unsigned rows_registered;
int a733_npu_startup_register(struct a733_npu_startup *s, struct a733_power_domains *d, uint64_t owner)
{ assert(s == &npu_startup && d == &providers.domains && owner); ++rows_registered; return 1; }
enum a733_npu_platform_result a733_npu_startup_step(struct a733_npu_startup *s)
{
    assert(s == &npu_startup && s->stage != A733_NPU_STARTUP_STOPPED);
    s->stage = A733_NPU_STARTUP_READY;
    atomic_store_explicit(&s->window_open, 1, memory_order_release);
    return A733_NPU_PLATFORM_READY;
}
/* The stop closes the window with the NPU idle and its source stopped; it may run once for each start. */
static unsigned startup_stops, startup_restarts, startup_retained;
enum a733_npu_platform_result a733_npu_startup_stop(struct a733_npu_startup *s)
{
    assert(s == &npu_startup && s->stage == A733_NPU_STARTUP_READY && !model.running);
    assert(atomic_load(&npu.signals.irq_stopped) && atomic_load(&npu.signals.runtime_parked));
    s->stage = A733_NPU_STARTUP_STOPPED; ++startup_stops;
    atomic_store_explicit(&s->window_open, 0, memory_order_release);
    return A733_NPU_PLATFORM_READY;
}
/* The restart (case 34): from STOPPED only, by the bootstrap. It takes one PENDING step, as the settle wait does. */
enum a733_npu_platform_result a733_npu_startup_restart(struct a733_npu_startup *s)
{
    assert(s == &npu_startup && s->stage == A733_NPU_STARTUP_STOPPED && xTaskGetCurrentTaskHandle() == npu.bootstrap);
    if (getenv("RESTART_STARTUP_RETAIN")) return A733_NPU_PLATFORM_RETAINED;
    ++startup_restarts; s->stage = A733_NPU_STARTUP_SETTLE; s->wait_until = host_time_us() + 100;
    return A733_NPU_PLATFORM_PENDING;
}
void a733_npu_startup_retain(struct a733_npu_startup *s) { assert(s == &npu_startup); ++startup_retained; }
int a733_npu_startup_bind_task(struct a733_npu_startup *s, TaskHandle_t task) { s->task = task; return 1; }

uint32_t a733_npu_startup_wait_ticks(struct a733_npu_startup *s) { (void)s; abort(); }
/* The performance-mode service is on for the late retune of case 34 only. No retune reaches the NPU: the one posted
 * arrives while the NPU runs. */
int os_perf_enabled(void) { return getenv("RESTART_RETUNE") != NULL; }
unsigned os_perf_boot_mode(void) { return 0; }
int a733_npu_startup_retune_until(struct a733_npu_startup *s, unsigned mhz, uint64_t deadline_us)
{ (void)s; (void)mhz; (void)deadline_us; abort(); }
/* The application's declaration, as ss_npu_open keeps it (apps/os/npu.c declared). */
static void declare(const struct ss_npu_config *c)
{
    declared = *c;
    atomic_store_explicit(&declared_state, c->slots || c->in_flight || c->graphs ? 2u : 0u, memory_order_release);
}
/* The service table (apps/os/services.c). The cases that run the service have opened it before the scheduler starts, so
 * the bootstrap's wait for the open returns at once; case 32 never opens it. */
static TaskHandle_t npu_owner;
static unsigned npu_opened, npu_ready, npu_absent;
void os_service_owner(enum os_service s, TaskHandle_t t) { assert(s == OS_SERVICE_NPU); npu_owner = t; }
int os_service_running(enum os_service s) { assert(s == OS_SERVICE_NPU); return npu_ready != 0; }
int os_service_started(enum os_service s) { assert(s == OS_SERVICE_NPU); return (int)npu_opened; }
void os_service_await(enum os_service s) { assert(s == OS_SERVICE_NPU && npu_opened); }
static void inspect_construction(void);
void os_service_ready(enum os_service s)
{
    assert(s == OS_SERVICE_NPU);
    if (mode == 33 && !npu_ready) {
        struct ss_npu_queue *q = NULL;
        assert(ss_npu_queue_open(os_npu_in_flight(), 0, &q) == -1 && !q);
    }
    if (!npu_ready++ && opened) {
        inspect_construction();
    }
}
void os_service_absent(enum os_service s) { assert(s == OS_SERVICE_NPU); ++npu_absent; }
/* The image's memory for the open (apps/os/large.c, owner-memory.h), modeled with identity addresses below 2 GiB, where the
 * runtime registers physical addresses (below 2^40). The ledger is the production one (kernel/umem/umem.c): the open's
 * EL1 metadata comes from it, as it does in the image. The NPU's reservation is one anonymous mapping aligned to the
 * allocation group. */
#define LEDGER_BYTES (UINT64_C(128) << 20)
static int fixture_convert(void *c, uint64_t chunk, unsigned policy) { (void)c; (void)chunk; (void)policy; return 0; }
static int fixture_maintain(void *c, enum umem_op op, uint64_t base, uint64_t bytes) { (void)c; (void)op; (void)base; (void)bytes; return 0; }
static uint64_t ledger_base;
/* The application's declared command-stream size, which the open reads as a weak constant (apps/os/npu.c construct). The check
 * sets it from the case before the open, so it is one object under its own name and the linker's name of the constant. */
uint32_t fixture_command_bytes __asm__("ss_npu_graph_command_bytes");
struct umem *os_large_umem(void)
{
    static struct umem ledger;
    static int ready;
    if (!ready) {
        void *raw = mmap(NULL, LEDGER_BYTES + UMEM_CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT | MAP_NORESERVE, -1, 0);
        assert(raw != MAP_FAILED);
        const uint64_t base = ((uintptr_t)raw + UMEM_CHUNK - 1) & ~(UMEM_CHUNK - 1);
        ledger_base = base;
        const struct umem_range range = {base, LEDGER_BYTES};
        const struct umem_hooks hooks = {.convert_chunk = fixture_convert, .maintain = fixture_maintain};
        static uint8_t policy[LEDGER_BYTES / UMEM_CHUNK];
        void *cells = aligned_alloc(64, 4096 * umem_cell_bytes());
        assert(cells && umem_init(&ledger, &hooks, cells, 4096, policy, base, sizeof policy, &range, 1) == UMEM_OK);
        ready = 1;
    }
    return &ledger;
}
void *os_owner_memory(uint64_t bytes, uint64_t align, unsigned attributes)
{
    (void)attributes;
    assert(align && !(align & (align - 1)));
    void *p = aligned_alloc(align, (bytes + align - 1) & ~(align - 1));
    if (p) memset(p, 0, bytes);
    return p;
}
static void *fixture_pool; static size_t fixture_pool_bytes;
int os_memory_device_acquire(uint64_t bytes, unsigned access, uint32_t devices, void **base)
{
    assert(devices == UMEM_DEV_NPU && access == (SS_MEMORY_READ | SS_MEMORY_WRITE) && !fixture_pool && bytes && !(bytes & (NPU_RUNTIME_GROUP_BYTES - 1)));
    uint8_t *raw = mmap(NULL, bytes + NPU_RUNTIME_GROUP_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return SS_MEMORY_NO_SPACE;
    fixture_pool = (void *)(((uintptr_t)raw + NPU_RUNTIME_GROUP_BYTES - 1) & ~(uintptr_t)(NPU_RUNTIME_GROUP_BYTES - 1));
    fixture_pool_bytes = bytes;
    *base = fixture_pool;
    return SS_MEMORY_OK;
}
#ifndef UNOPENED_CASE   /* case 32 traps the open's calls (checks/os-npu-unopened-traps.c) */
int os_npu_sdk_bind(const struct npu_runtime *r) { assert(r == &RT && npu.opened && !npu_ready); return 1; }
int a733_npu_startup_init(struct a733_npu_startup *s, const struct a733_npu_startup_config *c,
                          const struct a733_npu_startup_providers *p, const struct a733_npu_startup_ops *o, void *cookie)
{
    assert(s == &npu_startup && !o && !cookie && npu_constructing());
    s->initialized = 1; s->providers = *p; s->config = *c;
    return 1;
}
static unsigned npu_irq_bound;
static void model_pool_set(void *pool, size_t bytes, int mapped);
int os_npu_irq_bind(struct npu_runtime *rt)
{
    assert(rt == &npu.device->runtime && !npu_irq_bound++);
    runtime_of_model = rt;
    /* MUTATE_POOL_UNMAPPED: the kernel's table does not map the pool, which the queue's open must refuse. */
    if (mode == 33) {
        model_pool_set(fixture_pool, fixture_pool_bytes, !getenv("MUTATE_POOL_UNMAPPED"));
    }
    /* The run's own end replaces the OS's (construct sets it before this binding). */
    npu.end = modeled_end();
    return npu_runtime_bind_irq(rt, &irq_ops, rt, 1, 0);
}
#endif
void ss_npu_service_queue_closed(void){assert(npu_ready && !npu.opened);}
#ifdef UNOPENED_CASE
/* Case 32 links the real os_npu_start. Everything the NPU's open reaches is a trap: an NPU the application never opens
 * must stop at creating its two tasks. */
static unsigned start_reached;
int ss_npu_service_bind_event(void (*f)(void *), void *c) { (void)f; (void)c; ++start_reached; return 1; }
#else
/* The check's client takes the mailbox's place (os-npu-sdk-*.c test the SDK). */
int ss_npu_service_bind_event(void (*f)(void *), void *c) { (void)f; (void)c; return 1; }
#endif

/* The client: the sequence of the OS application mailbox, through the wrapper. */
static unsigned result_open, result_load, result_submit, result_close, finished;
static unsigned state_after_open, state_after_load, state_after_submit;
static uint64_t time_open, time_load, time_submit;
/* Cases 22 and 23: every graph of a catalogue goes through LOAD and SUBMIT of the real runtime and service in turn. The
 * driver writes each graph's input tensors as files NN-K.bin (graph NN, tensor K) in argv[2]. The register file
 * completes a job without computing it, so this shows that the runtime admits, places, assembles and runs every graph,
 * and not what it computes. */
static const char *input_directory;
static unsigned graphs_run;
/* Case 25 records, for each job in turn, the result of os_npu_submit (1 completed, 2 failed with an MMU exception and
 * recovered, negative: the failure of the image) and the fault the wrapper published. */
static int fault_result[16];
static struct os_npu_fault_info fault_seen[16];
static unsigned fault_jobs;
static unsigned expected_fault_window_ms[16];
static uint32_t canary_now(void);
static void client_all(void)
{
    for (unsigned entry = 0; entry < os_npu_model_count; ++entry) {
        const int loaded = os_npu_load(entry);
        if (loaded != 1) {
            fprintf(stderr, "LOAD of graph %u returned %d; load phase %u; first failure site %#x value %#x operation %u observed %llu\n", entry, loaded,
                    (unsigned)npu.device->runtime.slot[0].phase,
                    first_site, first_value, (unsigned)os_npu_first_failure.operation, (unsigned long long)os_npu_first_failure.observed);
            fprintf(stderr, "controller state %u fault %u marks %#x recoveries %u\n", (unsigned)npu.device->runtime.service.controller.state,
                    (unsigned)npu.device->runtime.service.controller.fault, npu.device->runtime.service.runtime ? npu.device->runtime.service.runtime->marks : 0,
                    npu.device->runtime.service.runtime ? npu.device->runtime.service.runtime->recoveries : 0);
            abort();
        }
        const struct ss_npu_model *info = &os_npu_model_info[entry];
        for (unsigned i = 0; i < info->inputs; ++i) {
            struct npu_runtime_tensor t;
            char path[512];
            snprintf(path, sizeof path, "%s/%02u-%u.bin", input_directory, entry, i);
            FILE *f = fopen(path, "rb");
            assert(f && os_npu_tensor(NBG_INPUT, i, &t) == 1);
            assert(fread(t.data, 1, t.bytes, f) == t.bytes && fgetc(f) == EOF);
            fclose(f);
        }
        if (fault_case) {
            /* The record names the wait the SUBMIT had: it ends NPU_WAITER_MARGIN_US before the NPU's end (apps/os/npu.c
             * waiter_limit and end()), so a blocked worker's failure precedes the owner's refusal at the end. */
            expected_fault_window_ms[fault_jobs] = (unsigned)((end() - NPU_WAITER_MARGIN_US - host_time_us()) / 1000);
            const int r = os_npu_submit(1000000);
            fault_result[fault_jobs] = r;
            if (r == 2) fault_seen[fault_jobs] = os_npu_last_fault;
            ++fault_jobs;
            if (r < 0) { finished = 1; vTaskSuspend(NULL); }
            continue;
        }
        assert(os_npu_submit(1000000) == 1);
        ++graphs_run;
    }
}
/* The direct queue driver (drivers/npu/npu_runtime_queue.c) is aarch64 code (system registers, DSB, the MMIO doorbell); the
 * host stands in for its claim and return with the same preconditions, and links the generic queue (drivers/npu/npu_queue.c)
 * that the adapter registers each handle's command with. EL0 translation and the cache stride are the model's. */
BaseType_t npu_runtime_queue_task_privileged(TaskFunction_t entry, void *argument) { (void)entry; (void)argument; return pdFALSE; }
/* The queue's open path asks apps/os/npu-queue.c mapped(), which checks the kernel's mapping of each region through
 * aarch64_device_translate. The model maps every address write-back; the mutation (MUTATE_POOL_UNMAPPED) leaves the pool
 * unmapped, and the open must be refused with its own detail. */
static uint8_t *model_pool; static size_t model_pool_bytes; static int model_pool_unmapped;
static void model_pool_set(void *pool, size_t bytes, int mapped)
{ model_pool = pool; model_pool_bytes = bytes; model_pool_unmapped = !mapped; }
static int model_pool_unmapped_at(uintptr_t cpu)
{ return model_pool_unmapped && cpu >= (uintptr_t)model_pool && cpu - (uintptr_t)model_pool < model_pool_bytes; }
unsigned aarch64_device_cache_stride(void) { return 64; }
/* The production admission of a command (a resident slot's or a joined sequence's, each with its stream intact). */
static int fake_validate(void *context, const struct a733_npu_command *c)
{
    return npu_runtime_command_admitted(((struct npu_runtime_queue *)context)->runtime, c);
}
static unsigned queue_stop, queue_jobs;       /* QUEUE_STOP: the stop of an open queue that has a job in the NPU */
uint64_t npu_runtime_queue_lock(void) { taskENTER_CRITICAL(); queue_locked = 1; return 0; }
void npu_runtime_queue_unlock(uint64_t saved) { assert(!saved && queue_locked); queue_locked = 0; taskEXIT_CRITICAL(); }
static struct npu_runtime_queue *joined_queue;
static struct npu_runtime_model long_pair[2];
static int fake_start(void *context, const struct a733_npu_command *c, uint64_t t)
{
    struct npu_runtime_queue *d = context;
    if (d->runtime->sequences) {
        assert(c->device == d->runtime->sequence[0].command.device && t == 95000);
        joined_queue = d;
        /* Model the first start after idle. The client receives the owner's wake. */
        d->power_task = d->task;
        d->power_rearm = queue_jobs == 0;
    } else assert(queue_stop);
    ++queue_jobs;
    return 1;
}
static int fake_complete(void *context) { (void)context; return queue_stop || joined_queue; }
static void fake_notify(void *context) { (void)context; }
int npu_runtime_queue_claim(struct npu_runtime_queue *q, struct npu_runtime *rt)
{
    if (!q || !rt || q->claimed || !rt->bound || !rt->resident || rt->service.direct || rt->service.direct_request ||
        rt->service.controller.state != A733_NPU_READY || rt->service.running != NPU_SERVICE_NONE || rt->service.has_deferred) return 0;
    for (unsigned i = 0; i < rt->slots; ++i)
        if (rt->slot[i].pending || atomic_load_explicit(&rt->slot[i].state, memory_order_acquire) != NPU_RUNTIME_READY) return 0;
    const struct npu_queue_ops ops = {fake_validate, fake_start, fake_complete, fake_notify};
    q->runtime = rt;
    if (!npu_queue_init(&q->queue, &ops, q)) return 0;
    /* The worker hands the device over and parks until the queue returns it. */
    q->task = xTaskGetCurrentTaskHandle();
    rt->service.direct_owner = q->task;
    rt->service.direct_request = &q->direct;
    xTaskNotifyGive(rt->service.worker);
    while (!atomic_load(&rt->service.direct_ready)) (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
    if (atomic_load(&rt->service.direct_ready) != 1) return 0;
    q->claimed = 1;
    return 1;
}
int npu_runtime_queue_return(struct npu_runtime_queue *q)
{
    struct npu_service *s = &q->runtime->service;
    if (!npu_queue_idle(&q->queue) || !npu_queue_retire(&q->queue)) return -1;
    s->direct = NULL; s->direct_owner = NULL; atomic_store(&s->direct_ready, 0);
    q->claimed = 0;
    xTaskNotifyGive(s->worker);
    return 1;
}
/* The open path starts the idle clock gate's owner after the claim, gating enabled (checks/npu-idle-queue.py covers the
 * owner and the gate). */
int npu_runtime_queue_power_start(struct npu_runtime_queue *q, const struct npu_runtime_queue_power_config *c)
{ assert(q->claimed && c->enabled == 1 && c->part && c->quiet); q->power_config = *c; return 1; }
int npu_runtime_queue_ungate(struct npu_runtime_queue *q) { return q->claimed ? 1 : 0; }
int npu_application_irq_quiet(void *cookie) { (void)cookie; return 1; }
/* Case 33: the open path of the OS queue (apps/os/npu-queue.c) with the declaration of the image: every resident graph is
 * loaded through the worker, a handle is built for each, the direct queue is claimed and the ring is ready. Before the open,
 * the service refuses a SUBMIT of a command beyond the declared slots and one of another slot's command. */
static unsigned queue_handles, queue_wide_inputs, queue_denied, queue_invalid, queue_closed, queue_sequences;
static int walk_tables(uint32_t device, int write);
/* The queue shares the interrupt core with its owner. Complete one job
 * under the same masking as the device interrupt. */
static void complete_joined(void)
{
    BaseType_t woken = pdFALSE;
    taskENTER_CRITICAL();
    npu_queue_irq(&joined_queue->queue);
    joined_queue->progress_from_isr(joined_queue->progress_cookie, &woken);
    taskEXIT_CRITICAL();
}
static void check_stale_queue(struct ss_npu_queue *q, ss_npu_handle handle)
{
    struct ss_npu_fence first, second;
    struct ss_npu_lane *normal = &q->lane[SS_ACCEL_NORMAL];
    (void)ulTaskNotifyTake(pdTRUE, 0);
    /* Expiry before the sampling task clears ALLOW. The doorbell cannot
     * start work, and no hardware timeout is armed while the ring waits. */
    os_npu_thermal(1, 0, host_time_us(), host_time_us(), OS_NPU_STOP_THERMAL_LEVEL);
    assert(ss_npu_queue_submit(q, handle, (struct ss_npu_fence){0}, 95000, &first) == 1);
    assert(ss_npu_queue_submit(q, handle, first, 95000, &second) == 1);
    assert(!q->consuming && !queue_jobs && !ss_npu_queue_acquire_handle(q, 1));
    assert(os_npu_queue_sdk_step() == 0 && !queue_jobs && !ulTaskNotifyTake(pdTRUE, 0));
    os_npu_thermal(1, 0, npu.end, host_time_us(), OS_NPU_STOP_THERMAL_LEVEL);
    assert(ulTaskNotifyTake(pdTRUE, 0) && os_npu_queue_sdk_step() == 0);
    assert(queue_jobs == 1 && q->consuming == normal && ulTaskNotifyTake(pdTRUE, 0) == 1);
    /* The first completion still wakes its waiter when the next descriptor
     * must wait for fresh data. */
    atomic_store(&normal->waiter, first.value);
    unsigned wakes = os_isr_wakes;
    os_npu_thermal(0, 0, host_time_us(), host_time_us(), OS_NPU_STOP_THERMAL_LEVEL);
    complete_joined();
    assert(os_isr_wakes == wakes + 1 && ss_npu_queue_status(q, first) == 1);
    assert(!q->consuming && queue_jobs == 1 && !ss_npu_queue_status(q, second));
    assert(!ss_npu_queue_acquire_handle(q, 2) && ss_npu_queue_release(q, first));
    os_npu_thermal(1, 0, npu.end, host_time_us(), OS_NPU_STOP_THERMAL_LEVEL);
    assert(os_npu_queue_sdk_step() == 0 && q->consuming == normal && queue_jobs == 2);

    /* Expiry in the IRQ leaves a dependent and an unrelated job. The owner
     * must wake the waiter after unlocking and schedule the next pass. */
    struct ss_npu_fence late, dependent, next;
    assert(ss_npu_queue_submit_until(q, handle, second, SS_ACCEL_NORMAL, host_time_us() + 10, 95000, &late) == 1);
    assert(ss_npu_queue_submit(q, handle, late, 95000, &dependent) == 1);
    assert(ss_npu_queue_submit(q, handle, (struct ss_npu_fence){0}, 95000, &next) == 1);
    host_advance_us(10);
    (void)ulTaskNotifyTake(pdTRUE, 0);
    atomic_store(&normal->waiter, dependent.value);
    wakes = os_task_wakes;
    complete_joined();
    assert(ss_npu_queue_status(q, late) == SS_NPU_QUEUE_EXPIRED && !ss_npu_queue_status(q, dependent));
    assert(ulTaskNotifyTake(pdTRUE, 0) && os_npu_queue_sdk_step() == 0);
    assert(os_task_wakes == wakes + 1 && ss_npu_queue_status(q, dependent) == SS_NPU_QUEUE_CANCELLED);
    assert(ulTaskNotifyTake(pdTRUE, 0) && os_npu_queue_sdk_step() == 0);
    assert(queue_jobs == 3 && joined_queue->queue.submitted == 3 && next.value == 5);
    complete_joined();
    assert(ss_npu_queue_release(q, second) && ss_npu_queue_release(q, late));
    assert(ss_npu_queue_release(q, dependent) && ss_npu_queue_release(q, next));
    assert(ss_npu_queue_acquire_handle(q, 2) == 1);
    /* No completion can arrive for a deferred descriptor at STOP. */
    os_npu_thermal(0, 0, host_time_us(), host_time_us(), OS_NPU_STOP_THERMAL_LEVEL);
    assert(ss_npu_queue_submit(q, handle, (struct ss_npu_fence){0}, 95000, &first) == 1);
    os_npu_thermal(0, 1, 0, host_time_us(), OS_NPU_STOP_THERMAL_CRITICAL);
    assert(!q->consuming && os_npu_queue_sdk_end() == 1 && os_npu_queue_sdk_closed());
    assert(queue_jobs == 3 && !board_failures && !first_site);
    puts("PASS stale queue open, doorbell, IRQ successor, recovery and stop");
    fflush(stdout);
    _exit(0);
}
/* NPU_SEQUENCES (case 33): the ring joins handles 1 and 2 into one sequence through the public call
 * (ss_npu_queue_register_sequence), and the joined stream, its mapping and the parts' streams are checked. */
static void check_sequence(struct ss_npu_queue *q)
{
    struct npu_runtime *rt = &npu.device->runtime;
    assert(rt->sequences == 1 && rt->slots >= 2 && rt->native.memory.count == 1 + 4 * rt->slots + rt->sequences);
    const struct npu_runtime_slot *first = &rt->slot[0], *second = &rt->slot[1];
    const uint32_t before[2] = {npu_runtime_crc32c(UINT32_MAX, (const void *)first->command.cpu, first->stream_bytes),
                                npu_runtime_crc32c(UINT32_MAX, (const void *)second->command.cpu, second->stream_bytes)};
    const struct npu_runtime_sequence *joined = &rt->sequence[0];
    /* Reserve from the admitted slots. The sequence is readable, guarded and empty until built. */
    size_t command_bytes = 0;
    for (unsigned i = 0; i < rt->slots; ++i) command_bytes += rt->slot[i].command.bytes;
    assert(joined->command.bytes == command_bytes && !joined->stream_bytes);
    assert(walk_tables((uint32_t)joined->command.device, 0) == 1 && walk_tables((uint32_t)joined->command.device, 1) == 2);
    assert(walk_tables((uint32_t)(joined->command.device + joined->command.bytes - 1), 0) == 1);
    assert(walk_tables((uint32_t)(joined->command.device + joined->command.bytes), 0) == 0);
    const struct a733_npu_command *command = &rt->commands[rt->slots + 1];
    assert(command->device == joined->command.device && !npu_runtime_command_admitted(rt, command));
    /* A part named twice or beyond the handles is refused at the call; a valid list is pending until the owner's step. */
    const ss_npu_handle twice[2] = {1, 1}, beyond[2] = {1, (ss_npu_handle)(q->handles + 1)}, parts[2] = {1, 2};
    ss_npu_handle handle = 0;
    assert(ss_npu_queue_register_sequence(q, beyond, 2, &handle) == -1);
    int r = ss_npu_queue_register_sequence(q, twice, 2, &handle);
    for (unsigned spin = 0; r == 0; ++spin) {
        assert(spin < 100000 && os_npu_queue_sdk_step() >= 0);
        r = ss_npu_queue_register_sequence(q, twice, 2, &handle);
    }
    assert(r == -1 && !joined->stream_bytes && q->handles == rt->slots);
    r = ss_npu_queue_register_sequence(q, parts, 2, &handle);
    for (unsigned spin = 0; r == 0; ++spin) {
        assert(spin < 100000 && os_npu_queue_sdk_step() >= 0);
        r = ss_npu_queue_register_sequence(q, parts, 2, &handle);
    }
    assert(r == 1 && handle == rt->slots + 1 && q->handles == rt->slots + 1);
    /* The joined stream: the first part's commands without its completion, then the whole second part with its footer; the
     * rest of the fetch is END pairs. The parts' streams are unchanged and stay admitted. */
    const uint8_t *stream = (const uint8_t *)joined->command.cpu;
    assert(first->stream_bytes > 32 && first->stream_bytes <= A733_NPU_FETCH_BYTES);
    assert(second->stream_bytes <= A733_NPU_FETCH_BYTES && second->stream_bytes < joined->stream_bytes);
    assert((joined->stream_bytes > A733_NPU_FETCH_BYTES) == (long_pair[0].data != NULL));
    assert(!memcmp(stream, (const void *)first->command.cpu, first->stream_bytes - 32));
    assert(!memcmp(stream + joined->stream_bytes - second->stream_bytes, (const void *)second->command.cpu, second->stream_bytes));
    const uint32_t *tail = (const uint32_t *)(stream + joined->stream_bytes);
    for (size_t i = 0; i < (joined->command.bytes - joined->stream_bytes) / 4; i += 2) assert(tail[i] == 0x10000000u);
    assert(npu_runtime_crc32c(UINT32_MAX, (const void *)first->command.cpu, first->stream_bytes) == before[0]);
    assert(npu_runtime_crc32c(UINT32_MAX, (const void *)second->command.cpu, second->stream_bytes) == before[1]);
    assert(npu_runtime_command_admitted(rt, command) && npu_runtime_command_admitted(rt, &rt->commands[1]) &&
           npu_runtime_command_admitted(rt, &rt->commands[2]));
    /* A changed byte of the joined stream is not admitted. */
    uint8_t *byte = (uint8_t *)joined->command.cpu + joined->stream_bytes - 8;
    *byte ^= 1; assert(!npu_runtime_command_admitted(rt, command)); *byte ^= 1;
    assert(npu_runtime_command_admitted(rt, command));
    /* The declared sequences are all registered: another is refused at the call. */
    assert(ss_npu_queue_register_sequence(q, parts, 2, &handle) == -1);
    if (getenv("STALE_QUEUE")) check_stale_queue(q, handle);
    /* The first doorbell must wake the owner before any completion. The
     * second job stays warm. Neither part is available until the one IRQ. */
    (void)ulTaskNotifyTake(pdTRUE, 0);
    for (unsigned run = 1; run <= 2; ++run) {
        struct ss_npu_fence fence;
        assert(ss_npu_queue_submit(q, handle, (struct ss_npu_fence){0}, 95000, &fence) == 1);
        assert(fence.value == run && queue_jobs == run && ss_npu_queue_status(q, fence) == 0);
        assert(ulTaskNotifyTake(pdTRUE, 0) == (run == 1));
        assert(!ss_npu_queue_acquire_handle(q, 1) && !ss_npu_queue_acquire_handle(q, 2));
        if (getenv("LOST_IRQ")) {
            atomic_store(&joined_queue->queue.failed, 1);  /* power_owner detected an overdue job */
            assert(os_npu_queue_sdk_step() == -1 && ss_npu_queue_status(q, fence) == -1);
            assert(!ss_npu_queue_release(q, fence) && ss_npu_queue_acquire_handle(q, 2) == -1);
            puts("PASS timeout retains the joined fence and buffers without an IRQ");
            fflush(stdout);
            _exit(0);
        }
        if (getenv("REFUSE_NEXT")) {
            /* The application's ring names a handle the owner never registered.
             * The IRQ releases the first job, then refuses the second before claim. */
            struct ss_npu_fence next;
            assert(ss_npu_queue_submit(q, handle, fence, 95000, &next) == 1);
            q->lane[next.priority].entry[next.value - 1].handle = ++q->handles;
            complete_joined();
            assert(ss_npu_queue_status(q, next) == -1 && queue_jobs == 1 && npu_queue_idle(&joined_queue->queue));
            os_npu_thermal(0, 1, 0, host_time_us(), OS_NPU_STOP_QUEUES);
            assert(os_npu_queue_sdk_end() == 1 && os_npu_queue_sdk_closed() && !board_failures && !first_site);
            puts("PASS stop after refused dispatch returns the idle device");
            fflush(stdout);
            _exit(0);
        }
        complete_joined();
        assert(ss_npu_queue_status(q, fence) == 1 && ss_npu_queue_release(q, fence));
        assert(ss_npu_queue_acquire_handle(q, 2) == 1);
    }
    printf("Joined %u + %u into %u command bytes, %u submissions and completions\n",
           first->stream_bytes, second->stream_bytes, joined->stream_bytes, queue_jobs);
    queue_sequences = 1;
}
/* SHARE_COPIES=N (case 33): the first N graphs of the catalogue, then a second registration of each (npu_runtime_model.shares), as a
 * copy entry of the graph index gives one. Once the open has loaded every slot, each copy must read its original's
 * coefficients in the original's slot: its own read-only region holds none, and its load copied none. */
static unsigned share_copies, shared_with_coefficients;
static void check_shared(void)
{
    const struct npu_runtime *rt = &npu.device->runtime;
    uint64_t expected = 0;
    for (unsigned i = 0; i < rt->slots; ++i) {
        const struct npu_runtime_slot *s = &rt->slot[i];
        assert(atomic_load(&s->state) == NPU_RUNTIME_READY && s->model == i);
        struct nbg_model view;
        struct nbg_span section;
        assert(nbg_model_open(rt->catalogue[i].data, rt->catalogue[i].bytes, &view) == NBG_DECODE_OK);
        const uint64_t dynamic = nbg_model_section(&view, NBG_DYNA_IO, &section) ? section.bytes : 0;
        const uint32_t coeff = s->layout.buffers[NBG_ALLOC_COEFF].allocation_bytes;
        const unsigned shares = rt->catalogue[i].shares;
        if (!shares) { expected += s->layout.buffers[NBG_ALLOC_COEFF].payload_bytes + dynamic + s->layout.program_bytes; continue; }
        const struct npu_runtime_slot *o = &rt->slot[shares - 1];
        assert(i >= share_copies && shares - 1 == i - share_copies);
        /* The copy maps no coefficients of its own: its read-only region is the original's less the coefficient allocation,
         * and its coefficient target is the original's, outside the copy's regions. */
        if (s->constant.bytes + coeff != o->constant.bytes) {
            fprintf(stderr, "copy %u maps %zu read-only bytes; its original %u maps %zu, of them %u of coefficients\n", i,
                    s->constant.bytes, shares - 1, o->constant.bytes, coeff);
            abort();
        }
        assert(!memcmp(&s->targets[NBG_ALLOC_COEFF], &o->targets[NBG_ALLOC_COEFF], sizeof(s->targets[0])));
        if (coeff) {
            const uintptr_t at = (uintptr_t)s->targets[NBG_ALLOC_COEFF].cpu;
            assert(at - o->constant.cpu < o->constant.bytes && at - s->constant.cpu >= s->constant.bytes);
            ++shared_with_coefficients;
        }
        expected += dynamic + s->layout.program_bytes;
    }
    /* The loads copied each original's coefficients once, and no copy copied any. */
    if (rt->counters.copied_bytes != expected) {
        fprintf(stderr, "the loads copied %llu bytes; the originals' coefficients and every slot's dynamic and program sections are %llu\n",
                (unsigned long long)rt->counters.copied_bytes, (unsigned long long)expected);
        abort();
    }
    assert(shared_with_coefficients);
}
/* REGISTER_LATER=n (case 33): the image links no graph, as every OS image since the one-image series; the declaration reserves
 * n slots and n graphs of graph_bytes and tensor_bytes (NPU_BOUNDS), and the owner registers catalogue model REGISTER_MODEL n
 * times before the open, as an application that carries its graphs does (apps/npu-graphs). One more is refused as full. */
static unsigned register_later, register_model, queue_registered;
/* The NPU's completion interrupt of the job in flight when the stop began. */
static void queue_completion(void *argument)
{
    struct npu_runtime_queue *q = argument;
    vTaskDelay(pdMS_TO_TICKS(20));
    BaseType_t woken = pdFALSE;
    taskENTER_CRITICAL();
    npu_queue_irq(&q->queue);
    q->progress_from_isr(q->progress_cookie, &woken);
    taskEXIT_CRITICAL();
    vTaskSuspend(NULL);
}
static void queue_client(void *unused)
{
    (void)unused;
    assert(board_service_deadline_register(OS_TASK_NPU));
    for (;;) {
        int opened = os_npu_open();
        if (opened == 1) break;
        assert(opened == 0);
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
    }
    const struct npu_runtime_model *registration = &os_npu_models[register_model];
    for (unsigned i = 0; i < register_later; ++i) {
        if (long_pair[0].data) registration = &long_pair[i];
        unsigned entry = UINT32_MAX;
        if (os_npu_register(registration->data, registration->bytes, &entry) != 1 || entry != i) {
            fprintf(stderr, "registration %u refused (%u)\n", i, npu.device->runtime.register_refusal);
            abort();
        }
        ++queue_registered;
    }
    if (register_later) {
        unsigned entry = UINT32_MAX;
        assert(os_npu_register(registration->data, registration->bytes, &entry) == 0 && npu.device->runtime.register_refusal == NPU_REGISTER_FULL);
    }
    if (getenv("MUTATE_SEQUENCES")) {
        /* The queue's open asks for one more joined sequence than the NPU's open declared: it is refused, with its own
         * failure detail (0x70f), since the open reserved command allocations for the declared sequences only. */
        struct ss_npu_queue *m = NULL;
        for (unsigned spin = 0;; ++spin) {
            const int r = ss_npu_queue_open(os_npu_in_flight(), os_npu_sequences() + 1u, &m);
            if (r == 1) { fprintf(stderr, "the queue opened with more sequences than declared\n"); abort(); }
            if (r < 0) break;
            assert(spin < 100000);
            (void)os_npu_queue_sdk_step();
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
        }
        assert(first_site && (first_value & 0xffff) == 0x70f);
        puts("PASS an open asking for more sequences than declared is refused, failure detail 0x70f");
        fflush(stdout);
        _exit(0);
    }
    if (getenv("MUTATE_POOL_UNMAPPED")) {
        /* The pool is outside the application's mappings: the open must be refused, and the failure record must name the
         * statement that refused it (the mapped() test of a slot's read region: detail 0x70c). */
        struct ss_npu_queue *m = NULL;
        for (unsigned spin = 0;; ++spin) {
            const int r = ss_npu_queue_open(os_npu_in_flight(), 0, &m);
            if (r == 1) { fprintf(stderr, "the queue opened with its pool outside the application's mappings\n"); abort(); }
            if (r < 0) break;
            assert(spin < 100000);
            (void)os_npu_queue_sdk_step();
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
        }
        assert(first_site && (first_value & 0xffff) == 0x70c);
        puts("PASS the open is refused, with its own failure detail, when the pool is outside the application's mappings");
        fflush(stdout);
        _exit(0);
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        struct npu_service_request r = {NPU_SERVICE_SUBMIT, pass ? 2u : npu.device->runtime.slots + 1u, 1000000};
        uint64_t ticket; struct npu_service_reply reply;
        assert(npu_service_send(&npu.device->runtime.service, &r, pdMS_TO_TICKS(100), &ticket));
        assert(npu_service_collect(&npu.device->runtime.service, ticket, &reply, pdMS_TO_TICKS(1000)));
        if (pass) queue_invalid = reply.result == NPU_SERVICE_INVALID; else queue_denied = reply.result == NPU_SERVICE_DENIED;
    }
    struct ss_npu_queue *q = NULL;
    /* Three copies of graph-relu. The image links the first two.
     * The caller chooses the second link after reservation. */
    const int fixed = ss_npu_queue_edges.count != 0;
    const struct ss_npu_queue_edge edge = fixed ? (struct ss_npu_queue_edge){7, 0, 12, 0} :
                                                (struct ss_npu_queue_edge){0, 0, 1, 0};
    assert(ss_npu_queue_open_linked(os_npu_in_flight(), os_npu_sequences(), &edge, fixed || long_pair[0].data, &q) == 0);
    if (getenv("STALE_QUEUE")) {
        os_npu_thermal(0, 0, host_time_us(), host_time_us(), OS_NPU_STOP_THERMAL_LEVEL);
        assert(os_npu_queue_sdk_step() == 0 && !first_site);
        if (getenv("STOP_OPEN")) {
            os_npu_thermal(0, 1, 0, host_time_us(), OS_NPU_STOP_THERMAL_CRITICAL);
            assert(os_npu_queue_sdk_step() == 0 && os_npu_queue_sdk_end() == 1);
            assert(ss_npu_queue_open(os_npu_in_flight(), os_npu_sequences(), &q) == -1);
            assert(!first_site && !board_failures && !queue_jobs && os_npu_close() == 1);
            puts("PASS thermal stop cancels a deferred queue open");
            fflush(stdout);
            _exit(0);
        }
        os_npu_thermal(1, 0, npu.end, host_time_us(), OS_NPU_STOP_THERMAL_LEVEL);
    }
    /* This task plays both the producer and the owner. Consume the open request before serving it. */
    (void)ulTaskNotifyTake(pdTRUE, 0);
    struct npu_service *s = &npu.device->runtime.service;
    assert(os_npu_queue_sdk_step() == 0 && s->controller.state == A733_NPU_BOOTING && !model.delivered);
    if (getenv("QUEUE_BOOT_FAULT")) model.mmu_exception = 0x1000;
    /* A timer retry would hide a missing wake. Allow one extra bootstrap interval to observe the event. */
    const uint64_t events = os_npu_owner_wakes[1].events;
    assert(wait_until(host_time_us() + 2 * bootstrap_us, 1, 1) == 1);
    assert(model.delivered == 1 && s->controller.state == (model.mmu_exception ? A733_NPU_FAULT : A733_NPU_READY));
    assert(os_npu_owner_wakes[1].events == events + 1);
    if (model.mmu_exception) {
        assert(s->controller.fault == A733_NPU_MMU && atomic_load(&s->signals->runtime_failed));
        assert(os_npu_queue_sdk_step() == -1 && first_site && (first_value & 0xffff) == 0x703);
        assert(ss_npu_queue_open(os_npu_in_flight(), os_npu_sequences(), &q) == -1 && !queue_jobs);
        puts("PASS a bootstrap fault wakes the owner and refuses the pending open");
        fflush(stdout);
        _exit(0);
    }
    assert(os_npu_queue_sdk_step() == 1);
    assert(ss_npu_queue_open(os_npu_in_flight(), os_npu_sequences(), &q) == 1);
    queue_handles = q->handles;
    if (fixed) {
        const struct npu_runtime_slot *slot = npu.device->runtime.slot;
        assert(slot[2].read.bytes && !slot[7].read.bytes && slot[12].read.bytes);
        assert(slot[2].tensors[1].data == slot[7].tensors[0].data);
        assert(slot[7].tensors[1].data == slot[12].tensors[0].data);
        assert(q->handle[2].group == q->handle[7].group && q->handle[7].group == q->handle[12].group);
        puts("PASS only fixed links omit the read window");
    }
    /* The producer's wake-ups and its wait are the OS's, on index 2 through os_wake (include/sunstone_notify.h): the one
     * notification of index 0 that the application is owed stays, whatever the queue gives and the wait takes. */
    {
        TaskHandle_t const self = xTaskGetCurrentTaskHandle();
        assert(q->producer == (uintptr_t)self);
        (void)ulTaskNotifyTake(pdTRUE, 0);
        assert(q->backend.wait(q->context, UINT64_MAX) == 1);          /* settle what the open signalled */
        const unsigned wakes = os_task_wakes, events = os_waits_for_event, idle = os_waits_idle;
        xTaskNotifyGive(self);
        q->backend.notify(q->context, q->producer, 0);
        assert(q->backend.wait(q->context, UINT64_MAX) == 1);
        assert(os_task_wakes == wakes + 1 && os_waits_for_event == events + 1 && os_waits_idle == idle);
        assert(q->backend.wait(q->context, UINT64_MAX) == 1);          /* nothing signalled since: the wait sleeps, for at most one job's timeout */
        assert(os_waits_idle == idle + 1 && os_wait_span == SS_NPU_QUEUE_TIMEOUT_MAX_US);
        assert(q->backend.wait(q->context, host_time_us() + 50) == 0 && os_wait_span == 50);
        assert(q->backend.wait(q->context, 0) == 0 && os_waits_idle == idle + 2);
        wake_on_arm = q;
        assert(ss_npu_queue_wait_any(q, UINT64_MAX) == SS_NPU_EVENT_WAKE);
        assert(os_task_wakes == wakes + 2 && os_waits_for_event == events + 2);
        assert(!ss_npu_queue_wait_any(q, host_time_us() + 50) && os_wait_span == 50);
        assert(ulTaskNotifyTake(pdTRUE, 0) == 1 && ulTaskNotifyTake(pdTRUE, 0) == 0);
    }
    if (share_copies) check_shared();
    if (getenv("NPU_SEQUENCES")) check_sequence(q);
    if (queue_stop) {
        /* The application was stopped with one job in the NPU and another published. */
        struct ss_npu_fence fence;
        assert(ss_npu_queue_submit(q, 1, (struct ss_npu_fence){0}, 1000000, &fence) == 1);
        assert(ss_npu_queue_submit(q, 1, (struct ss_npu_fence){0}, 1000000, &fence) == 1 && queue_jobs == 1);
        struct npu_runtime_queue *const d = (struct npu_runtime_queue *)((uint8_t *)npu.device->runtime.service.direct - offsetof(struct npu_runtime_queue, direct));
        assert(xTaskCreate(queue_completion, "npu-irq", 4096, d, 5, NULL) == pdPASS);
        os_npu_thermal(0, 1, 0, host_time_us() + 2000000, OS_NPU_STOP_QUEUES);
        const int ended = os_npu_queue_sdk_end();
        printf("queue stop: ended %d, jobs started %u, failures %u, site %#x value %#x\n", ended, queue_jobs, board_failures, first_site, first_value);
        fflush(stdout);
        assert(ended == 1 && os_npu_queue_sdk_closed() && queue_jobs == 1);
        while (!os_npu_stopped()) { assert(os_npu_progress() == 1); (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25)); }
        assert(!board_failures && !first_site);
        puts("PASS a stop ends the job of an open queue, starts no other, and closes the NPU");
        fflush(stdout);
        _exit(0);
    }
    for (unsigned h = 0; h < q->handles; ++h) if (q->handle[h].inputs >= 12) queue_wide_inputs = q->handle[h].inputs;
    for (unsigned spin = 0; spin < 100000; ++spin) {
        const int r = ss_npu_queue_close(q);
        assert(r >= 0);
        if (r == 1) { queue_closed = 1; break; }
        (void)os_npu_queue_sdk_step();
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
    }
    finished = 1;
    vTaskSuspend(NULL);
}
static void client(void *unused)
{
    (void)unused;
    assert(board_service_deadline_register(OS_TASK_NPU));
    for (;;) {
        int opened = os_npu_open();
        if (opened == 1) break;
        assert(opened == 0);
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
    }
    result_open = 1; state_after_open = npu.device->runtime.service.controller.state; time_open = host_time_us();
    if (getenv("CLOSE_AT_ONCE")) {
        /* An application that opens the NPU and closes it at once: the open answers while the controller still starts. */
        assert(state_after_open == A733_NPU_BOOTING);
        result_close = (unsigned)os_npu_close();
        printf("close at once: %d, failures %u, site %#x value %#x\n", (int)result_close, board_failures, first_site, first_value);
        fflush(stdout);
        assert(result_close == 1);
        while (!os_npu_stopped()) { assert(os_npu_progress() == 1); (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25)); }
        assert(!board_failures && !first_site);
        puts("PASS a close right after the open waits for the NPU's start and closes it");
        fflush(stdout);
        _exit(0);
    }
    if (restart_cycles) {
        restart_client();
        result_load = result_submit = result_close = 1;
        finished = 1;
        vTaskSuspend(NULL);
    }
    if (input_directory) {
        client_all();
        result_load = result_submit = 1;
        result_close = (unsigned)os_npu_close();
        while (!os_npu_stopped()) (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
        finished = 1;
        vTaskSuspend(NULL);
    }
    if (long_run) {
        /* An open never fails because it has run a number of jobs: the job count is far beyond the former limit of
         * eight. */
        assert(os_npu_load(0) == 1);
        for (unsigned i = 0; i < os_npu_input_count; ++i) {
            struct npu_runtime_tensor t;
            assert(os_npu_tensor(NBG_INPUT, i, &t) == 1 && t.bytes == os_npu_inputs[i].bytes);
            memcpy(t.data, os_npu_inputs[i].data, t.bytes);
        }
        for (; long_jobs_done < long_run; ++long_jobs_done) {
            const int r = os_npu_submit(1000000);
            if (r != 1) break;
        }
        result_load = result_submit = 1;
        result_close = (unsigned)os_npu_close();
        while (!os_npu_stopped()) (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
        finished = 1;
        vTaskSuspend(NULL);
    }
    result_load = (unsigned)os_npu_load(0);
    state_after_load = npu.device->runtime.service.controller.state; time_load = host_time_us();
    for (unsigned i = 0; i < os_npu_input_count; ++i) {
        struct npu_runtime_tensor t;
        assert(os_npu_tensor(NBG_INPUT, i, &t) == 1 && t.bytes == os_npu_inputs[i].bytes);
        memcpy(t.data, os_npu_inputs[i].data, t.bytes);
    }
    result_submit = (unsigned)os_npu_submit(1000000);
    state_after_submit = npu.device->runtime.service.controller.state; time_submit = host_time_us();
    result_close = (unsigned)os_npu_close();
    while (!os_npu_stopped()) (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
    finished = 1;
    vTaskSuspend(NULL);
}
/* Case 34: CYCLES starts, each with a SUBMIT of graph 0, a CLOSE and the local stop; every cycle after the first reopens. */
static void write_inputs(void)
{
    for (unsigned i = 0; i < os_npu_input_count; ++i) {
        struct npu_runtime_tensor t;
        assert(os_npu_tensor(NBG_INPUT, i, &t) == 1 && t.bytes == os_npu_inputs[i].bytes);
        memcpy(t.data, os_npu_inputs[i].data, t.bytes);
    }
}
static void restart_client(void)
{
    const struct npu_runtime *rt = &npu.device->runtime;
    for (unsigned cycle = 0; cycle < restart_cycles; ++cycle) {
        if (cycle) {
            /* Stopped: nothing may run, and the state of the first start is back except the slot's graph. */
            assert(os_npu_stopped() && rt->slot[0].state == NPU_RUNTIME_CLOSED && os_npu_submit(1000000) == 0);
            if (cycle == 2 && getenv("RESTART_COLD")) {
                os_npu_thermal(0, 0, npu.end, host_time_us(), OS_NPU_STOP_UNKNOWN);           /* readings withheld: neither ALLOW nor STOP */
                assert(os_npu_reopen() == 0 && os_npu_stopped() && !npu.opened);
                ++restart_cold_refused;
                os_npu_thermal(1, 0, npu.end, host_time_us(), OS_NPU_STOP_UNKNOWN);
            }
            const int r = os_npu_reopen();
            if (r != 1) { restart_reopen_result = r; restart_failed = 1; return; }
            assert(npu.opened && !os_npu_stopped() && rt->service.controller.state != A733_NPU_CLOSED);
            /* The slot took back the graph it closed with. */
            assert(rt->slot[0].state == NPU_RUNTIME_READY && rt->slot[0].model == 0);
            if (getenv("RESTART_RETUNE")) {
                /* The modes saw the stopped NPU, and their request arrives after the restart: it is refused, with an answer. */
                const uint64_t limit = host_time_us() + 500000;
                perf_deadline = limit;
                atomic_store(&perf_request, cycle << 16 | 492);
                xTaskNotifyGive(npu.bootstrap);
                while (!os_npu_perf_answer(cycle)) { assert(host_time_us() < limit); vTaskDelay(1); }
                assert(os_npu_perf_answer(cycle) == 2 && !atomic_load(&perf_request));
            }
        }
        if (!cycle || (cycle & 1)) assert(os_npu_load(0) == 1);
        write_inputs();
        const char *submit_us = getenv("SUBMIT_US");
        const uint64_t before = host_time_us();
        const int result = os_npu_submit(submit_us ? strtoull(submit_us, NULL, 10) : 1000000);
        if (stop_during_job) {
            stopped_job_result = result;
            assert(thermal_stop_at && host_time_us() - thermal_stop_at <= A733_NPU_RECOVERY_CANCEL_US + 1000);
            if (getenv("NPU_NO_CANCEL")) return;
            assert(result == 0 && rt->service.controller.state == A733_NPU_DRAINED &&
                   !rt->service.controller.job.token && !rt->slot[0].pending && !model.running);
            assert(os_npu_submit(1000000) == 0 && model.triggers == 2);
        } else {
            assert(result == 1 && host_time_us() - before >= job_us);
        }
        assert(os_npu_close() == 1);
        while (!os_npu_stopped()) (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(25));
        restart_done = cycle + 1;
    }
}
/* CRC-32 of the canary pattern (apps/os/npu.c): word i is i * 0x9e3779b1 xor 0xc0ffee11, 1 MiB in all. */
static uint32_t pattern_crc(void)
{
    uint32_t crc = ~0u;
    for (uint32_t i = 0; i < (1u << 18); ++i) {
        const uint32_t v = i * UINT32_C(0x9e3779b1) ^ UINT32_C(0xc0ffee11);
        for (unsigned b = 0; b < 4; ++b) {
            crc ^= (v >> (8 * b)) & 255u;
            for (unsigned k = 0; k < 8; ++k) crc = crc >> 1 ^ (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}
/* CRC-32 of the canary as it is now. */
static uint32_t canary_now(void)
{
    uint32_t crc = ~0u;
#ifdef SUNSTONE_NPU_FAULT_HOOK
    for (size_t i = 0; i < (1u << 20); ++i) {
        crc ^= sunstone_npu_canary[i];
        for (unsigned k = 0; k < 8; ++k) crc = crc >> 1 ^ (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
    }
#endif
    return ~crc;
}
static void verify(void *unused)
{
    (void)unused;
    /* The thermal owner (apps/os/npu.c os_npu_thermal): once the open has constructed the NPU it allows work until the first
     * deadline, which the bootstrap's start waits for. */
    while (opened && !npu.started && !atomic_load(&npu.absent) && live_value) vTaskDelay(1);
    if (opened && npu.started) os_npu_thermal(1, 0, npu.end, 0, OS_NPU_STOP_UNKNOWN);
    for (unsigned waited = 0; !finished && live_value && waited < (long_run ? 2000000u : fault_case ? 30000u : npu.device && npu.device->runtime.slots > 40 ? 200000u : 5000u); ++waited) {
        if (stop_during_job && !thermal_stop_at && model.running && !model.bootstrap) {
            thermal_stop_at = host_time_us();
            os_npu_thermal(0, 1, 0, thermal_stop_at, OS_NPU_STOP_THERMAL_LEVEL);
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    if (stop_during_job) {
        const struct npu_runtime *rt = &RT;
        assert(thermal_stop_at && model.triggers == 2 && !npu.jobs);
        if (getenv("NPU_NO_CANCEL")) {
            /* Outside an OS stop the unacknowledged cancel is the NPU's own fault: the NPU service reports "no device"
             * (apps/os/quiesce.c os_quiesce_fault_at) and keeps its DMA resources, and the board runs on. */
            assert(stopped_job_result == -1 && !board_failures && npu_absent && live_value && model.running &&
                   rt->service.controller.state == A733_NPU_FAULT && rt->service.controller.job.token &&
                   atomic_load(&npu.signals.runtime_failed) && !os_npu_stopped());
            puts("PASS thermal STOP retains the DMA resources and the NPU reports no device when it never acknowledges cancellation");
        } else {
            assert(stopped_job_result == 0 && finished && !board_failures && os_npu_stopped() && irq_stops == 1);
            puts("PASS thermal STOP cancels a longer SUBMIT, drains its event and buffers, and closes the NPU");
        }
        return;
    }
    if (fault_case) {
        /* One line for each job and one summary; the driver (os-npu-service.py) judges them against the scenario. */
        for (unsigned i = 0; i < fault_jobs; ++i)
            printf("job %u result %d status %u address %#x canary %#x marks %#x window %u expected_window %u\n",
                   i, fault_result[i], fault_seen[i].mmu_status, fault_seen[i].mmu_address,
                   fault_seen[i].canary_crc, fault_seen[i].marks, fault_seen[i].window_ms, expected_fault_window_ms[i]);
        printf("summary finished %u failures %u site %#x value %#x caller %#x recoveries %u runtime_failed %u controller %u "
               "faulted_jobs %llu pattern %#x canary_now %#x marks_now %#x\n", finished, board_failures, first_site,
               first_value, first_caller, npu.device->runtime.service.runtime ? npu.device->runtime.service.runtime->recoveries : 0,
               (unsigned)atomic_load(&npu.signals.runtime_failed), (unsigned)npu.device->runtime.service.controller.state,
               (unsigned long long)npu.device->runtime.counters.faulted_jobs, pattern_crc(), canary_now(),
               npu.device->runtime.service.runtime ? npu.device->runtime.service.runtime->marks : 0);
        fflush(stdout);
        return;
    }
    if (restart_cycles) {
        const struct npu_runtime *rt = &npu.device->runtime;
        printf("restart: %u of %u cycles, starts %llu stops %llu, startup restarts %u stops %u, irq restarts %u stops %u, triggers %u, "
               "completions %u, cold refusals %u, reopen %d, retained %u, failures %u site %#x\n",
               restart_done, restart_cycles, (unsigned long long)starts, (unsigned long long)stops, startup_restarts, startup_stops,
               irq_restarts, irq_stops, model.triggers, (unsigned)npu_service_irq_completions(&rt->service), restart_cold_refused,
               restart_reopen_result, startup_retained, board_failures, first_site);
        fflush(stdout);
        if (restart_failed) {
            /* A failed restart is the NPU's recorded fault: no job ran after the last stop and nothing was resumed. Outside an
             * OS stop the NPU then reports "no device" and the board runs on (apps/os/quiesce.c os_quiesce_fault_at). */
            assert(restart_reopen_result < 0 && !board_failures && npu_absent && first_site && live_value &&
                   atomic_load(&os_npu_first_failure.ready));
            assert(restart_done == 1 && model.triggers == 2 && !irq_restarts);
            puts("PASS a refused restart records the NPU fault, reports no device and runs nothing");
            return;
        }
        assert(finished && live_value && !board_failures && !atomic_load(&os_npu_first_failure.ready));
        assert(restart_done == restart_cycles && starts == restart_cycles && stops == restart_cycles);
        assert(startup_restarts == restart_cycles - 1 && startup_stops == restart_cycles && !startup_retained);
        assert(irq_restarts == restart_cycles - 1 && rt->restarts == restart_cycles - 1);
        /* Each start runs the bootstrap command and the job: two triggers and two completions a cycle. */
        assert(model.triggers == 2 * restart_cycles && npu_service_irq_completions(&rt->service) == 2 * restart_cycles);
        assert(!getenv("RESTART_COLD") || restart_cold_refused == 1);
        printf("PASS %u cycles of start, SUBMIT, CLOSE and local stop restore the first start's state each time\n", restart_cycles);
        return;
    }
    if (long_run) {
        printf("long run: %u of %u jobs, close %u, failures %u, triggers %u\n", long_jobs_done, long_run, result_close, board_failures, model.triggers);
        assert(finished && !board_failures && long_jobs_done == long_run && result_close == 1 && model.triggers == 1 + long_run);
        return;
    }
    if (npu.device->runtime.resident) {                          /* case 33: the ring's owner holds every slot */
        printf("queue: %u handles, %u registered, widest %u inputs, closed %u, command beyond the declared slots denied %u, another slot's command refused %u, failures %u\n",
               queue_handles, queue_registered, queue_wide_inputs, queue_closed, queue_denied, queue_invalid, board_failures);
        fflush(stdout);
        assert(finished && queue_handles == npu.device->runtime.slots && queue_closed && queue_denied && queue_invalid && !board_failures);
        assert(queue_registered == register_later);
        if (getenv("NPU_SEQUENCES")) {
            assert(queue_sequences == 1);
            puts("PASS a joined sequence of two resident graphs registers through the ring: command storage mapped read-only behind a guard "
                 "page, the first part without its completion then the second whole, END after, parts unchanged and admitted");
        }
        if (getenv("EXPECT_WIDE")) assert(queue_wide_inputs == 12);
        if (share_copies)
            printf("shared: %u copies, %u read their original's coefficients; no copy maps or copies coefficients of its own\n",
                   share_copies, shared_with_coefficients);
        return;
    }
    printf("open %u load %u submit %u close %u finished %u failures %u site %#x value %#x triggers %u\n",
           result_open, result_load, result_submit, result_close, finished, board_failures, first_site,
           first_value, model.triggers);
    assert(finished && live_value && !board_failures && !atomic_load(&os_npu_first_failure.ready));
    assert(result_open == 1 && result_load == 1 && result_submit == 1 && result_close == 1);
    if (input_directory) {
        printf("%u graphs loaded and run through the real runtime\n", graphs_run);
        assert(graphs_run == os_npu_model_count && model.triggers == 1 + graphs_run);
        return;
    }
    assert(model.triggers == 2 && npu_service_irq_completions(&npu.device->runtime.service) == 2);
    /* OPEN is answered while the bootstrap runs; the job starts only after it completes. */
    printf("controller state after open %u load %u submit %u; times us: open %llu load %llu submit %llu\n",
           state_after_open, state_after_load, state_after_submit, (unsigned long long)time_open,
           (unsigned long long)time_load, (unsigned long long)time_submit);
    assert(state_after_open == A733_NPU_BOOTING && state_after_submit == A733_NPU_READY);
    assert(time_submit >= time_open + bootstrap_us + job_us);
    if (bootstrap_us > JOB_US * 4) assert(state_after_load == A733_NPU_BOOTING);
}

/* Walk the NPU page tables that the runtime built (the generated directory and leaf entries; the pool is identity
 * mapped on the host, so a physical table address is a pointer). Returns 1 translated, 2 write fault, 0 fault. */
static uint32_t entry_word(uint64_t at) { uint32_t v; memcpy(&v, (const void *)(uintptr_t)at, 4); return v; }
static int walk_tables(uint32_t device, int write)
{
    static const uint64_t page_sizes[] = {4096, 65536, 1048576, 16777216};
    const uint64_t directory = (uint64_t)(runtime_of_model->native.memory.image.pd_entry & ~15u) * 256;
    const uint32_t root = entry_word(directory + (device / 16777216u) * 4u);
    if (!(root & 1)) return 0;
    const uint64_t page = page_sizes[(root / 4) & 3], table = (directory & UINT64_C(0xff00000000)) | (root & UINT32_C(0xffffffc0));
    const uint32_t leaf = entry_word(table + ((device % 16777216u) / page) * 4);
    if (!(leaf & 1)) return 0;
    if (write && !(leaf & 4)) return 2;
    return 1;
}
/* No page-table entry below the reserved low device range maps anything, for any slot: every 4 KiB page of
 * [0, A733_NPU_MMU_LOW_RESERVED) faults for a read and a write, at its first and its last byte, in the tables the runtime
 * built. This is the basis of loader rule 5 (docs/designs/npu-loader-admission.md): an unpatched pointer word below the
 * range cannot reach DRAM through the tables, and every buffer of every slot starts at or above it. */
static void check_low_range_unmapped(const struct npu_runtime *rt)
{
    for (uint32_t at = 0; at < A733_NPU_MMU_LOW_RESERVED; at += 4096) {
        assert(walk_tables(at, 0) == 0 && walk_tables(at, 1) == 0 && walk_tables(at + 4095, 0) == 0);
    }
    for (unsigned i = 0; i < rt->slots; ++i) {
        assert(rt->slot[i].command.device >= A733_NPU_MMU_LOW_RESERVED && rt->slot[i].constant.device >= A733_NPU_MMU_LOW_RESERVED &&
               rt->slot[i].read.device >= A733_NPU_MMU_LOW_RESERVED && rt->slot[i].write.device >= A733_NPU_MMU_LOW_RESERVED);
    }
    assert(rt->bootstrap.device >= A733_NPU_MMU_LOW_RESERVED);
}
/* The slot's constant region holds the descriptors, the coefficients and, for a model with a dynamic-input section,
 * that section after them (a733_npu_runtime.c, targets()). The NPU maps the region read-only: every page reads and
 * every write faults. */
static void check_constant_region_read_only(void)
{
    const struct npu_runtime_region *constant = &npu.device->runtime.slot[0].constant;
    for (uint64_t at = 0; at < constant->bytes; at += 4096) {
        assert(walk_tables((uint32_t)(constant->device + at), 0) == 1);
        assert(walk_tables((uint32_t)(constant->device + at), 1) == 2);
    }
    assert(walk_tables((uint32_t)(constant->device + constant->bytes), 0) == 0); /* the guard page after it */
    assert(walk_tables(0, 0) == 0 && walk_tables(0xfff, 1) == 0);
}

/* Trust boundary. Every table that the EL1 code trusts must lie outside every EL0 mapping and outside the NPU's page tables:
 * a task that can write one grants itself another client's commands, or redirects what the worker writes. The model of what EL0
 * reaches is the whole pool (tasks can write the parent allocation until the fixed mappings exist: docs/designs/npu-breadth.md);
 * what the NPU reaches is the registered buffers and the page-table arena. The queue ring's tables are the one thing EL0 writes
 * by design and must be in the pool. */
static void trusted(const void *p, size_t n, uintptr_t pool_lo, uintptr_t pool_hi, const struct npu_runtime *rt, const char *what)
{
    const uintptr_t a = (uintptr_t)p, b = a + n;
    if (!p || !n) { fprintf(stderr, "trusted table %s is empty\n", what); abort(); }
    if (a < pool_hi && pool_lo < b) { fprintf(stderr, "trusted table %s lies in the pool EL0 can write\n", what); abort(); }
    for (size_t i = 0; i < rt->native.memory.count; ++i) {
        const struct a733_npu_buffer *buffer = &rt->native.memory.buffers[i];
        if (a < buffer->cpu + buffer->bytes && buffer->cpu < b) { fprintf(stderr, "trusted table %s lies in a buffer the NPU maps\n", what); abort(); }
    }
    if (a < rt->native.memory.arena + rt->native.memory.capacity && rt->native.memory.arena < b) {
        fprintf(stderr, "trusted table %s lies in the NPU's page tables\n", what); abort();
    }
}
#define TRUST(p, n) trusted((p), (n), pool_lo, pool_hi, rt, #p)
static void check_trust(const struct npu_runtime *rt, uintptr_t pool_lo, uintptr_t pool_hi)
{
    const unsigned n = rt->slots, entries = rt->capacity;
    TRUST(rt->slot, (size_t)n * sizeof(*rt->slot));
    TRUST(rt->catalogue, (size_t)entries * sizeof(*rt->catalogue));
    TRUST(rt->plans, (size_t)entries * sizeof(*rt->plans));
    for (unsigned i = 0; i < entries; ++i) TRUST(rt->plans[i].buffers, (size_t)rt->plans[i].capacity * sizeof(*rt->plans[i].buffers));
    for (unsigned i = 0; i < n; ++i) {
        TRUST(rt->slot[i].layout.buffers, (size_t)rt->slot[i].layout.capacity * sizeof(*rt->slot[i].layout.buffers));
        TRUST(rt->slot[i].targets, (size_t)rt->slot[i].layout.capacity * sizeof(*rt->slot[i].targets));
        TRUST(rt->slot[i].tensors, (size_t)rt->slot[i].tensor_capacity * sizeof(*rt->slot[i].tensors));
    }
    TRUST(rt->spans, sizeof(*rt->spans));
    TRUST(rt->scratch, rt->scratch_bytes);
    TRUST(rt->commands, ((size_t)n + 1) * sizeof(*rt->commands));
    TRUST(rt->buffers, ((size_t)n * 4 + 1) * sizeof(*rt->buffers));
    TRUST(rt->native.memory.buffers, rt->native.memory.count * sizeof(*rt->native.memory.buffers));
    TRUST(rt->native.memory.groups, rt->native.memory.count);
    TRUST(rt->native.memory.scratch_regions, rt->native.memory.count * sizeof(*rt->native.memory.scratch_regions));
    TRUST(rt->service.commands, (size_t)rt->service.table_commands * sizeof(*rt->service.commands));
    TRUST(rt->service.clients, (size_t)rt->service.client_count * sizeof(*rt->service.clients));
    TRUST(rt->service.member, (size_t)rt->service.client_count * sizeof(*rt->service.member));
    TRUST(rt->service.request_storage, (size_t)rt->service.client_count * sizeof(struct npu_service_message));
    for (unsigned i = 0; i < rt->service.client_count; ++i)
        TRUST(rt->service.clients[i].commands, NPU_SERVICE_PERMIT_WORDS(rt->service.table_commands) * sizeof(uint32_t));
    if (rt->queue_bytes) {
        /* The ring's tables are written by EL0 by design: in the pool. The adapter's tables are EL1's. */
        assert((uintptr_t)rt->queue_tables >= pool_lo && (uintptr_t)rt->queue_tables + rt->queue_bytes <= pool_hi);
        TRUST(rt->queue_meta, rt->queue_meta_bytes);
    }
}
/* The NPU's end for the modeled run (apps/os/npu.c end()), which bounds every wait. The fault scenarios end the service at 8 s,
 * so a blocked worker's reply wait (to 7 s, NPU_WAITER_MARGIN_US before it) ends inside the modeled run. */
static uint64_t modeled_end(void)
{ return long_run ? UINT64_C(1000000000000) : fault_case ? UINT64_C(8000000) : UINT64_C(60000000); }
/* The boot's two tasks (os_npu_start): the bootstrap, which constructs the NPU on the application's open, and the client. */
static void create_tasks(void)
{
    npu.end = modeled_end();
    npu.bootstrap = os_guarded_task_create_affinity_words(bootstrap, "os-npu-boot", STACK, NULL, 4,
                                                          &npu_tasks[0], OS_NPU_AFFINITY);
    TaskFunction_t worker = mode == 33 ? queue_client : client;
    npu.client = os_guarded_task_create_affinity_words(worker, "os-npu-app", STACK, NULL, 3,
                                                      &npu_tasks[1], OS_NPU_AFFINITY);
    assert(npu.bootstrap && npu.client && guarded_task_stacks == 2);
}
/* A graph pack of the catalogue's graphs, as an application gives it to ss_npu_open (apps/os/npu-graph-index.h, version 2):
 * an entry that shares names the graph it copies. */
static void *graph_pack(const struct npu_runtime_model *models, unsigned count, size_t *bytes)
{
    size_t total = 16 + 16 * (size_t)count;
    for (unsigned i = 0; i < count; ++i) if (!models[i].shares) total += (models[i].bytes + 63) & ~(size_t)63;
    uint8_t *pack = calloc(1, total);
    assert(pack);
    const uint32_t magic = OS_NPU_INDEX_MAGIC, version = 2;
    const uint64_t n = count;
    memcpy(pack, &magic, 4); memcpy(pack + 4, &version, 4); memcpy(pack + 8, &n, 8);
    size_t at = 16 + 16 * (size_t)count;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t offset = models[i].shares ? models[i].shares - 1u : at, length = models[i].shares ? 0 : models[i].bytes;
        memcpy(pack + 16 + 16 * (size_t)i, &offset, 8); memcpy(pack + 24 + 16 * (size_t)i, &length, 8);
        if (!models[i].shares) { memcpy(pack + at, models[i].data, models[i].bytes); at += (models[i].bytes + 63) & ~(size_t)63; }
    }
    *bytes = total;
    return pack;
}
/* The slot layout of a prepared runtime (case 30): every slot's regions are registered, distinct and ascending, and each lies
 * in its own pages of the NPU's address space. Prints the totals that os-npu-graphs.py compares. */
static void check_slot_regions(struct npu_runtime *rt, unsigned slots, size_t need, size_t meta_bytes)
{
    const unsigned n = rt->slots;
    unsigned regions_mapped = 1 + 3 * n; /* Bootstrap, commands, constants and outputs. */
    for (unsigned i = 0; i < n; ++i) regions_mapped += !!rt->slot[i].read.bytes;
    assert(rt->slots == slots && rt->native.memory.count == regions_mapped);
    uint64_t last = 0;
    for (unsigned i = 0; i < n; ++i) {
        const struct npu_runtime_slot *sl = &rt->slot[i];
        assert(sl->command.device > last && sl->constant.device > sl->command.device && sl->read.device > sl->constant.device);
        assert(sl->write.device > sl->read.device && (uint64_t)sl->write.device + sl->write.bytes <= UINT64_C(1) << 32);
        last = sl->command.device;
        assert(walk_tables((uint32_t)sl->constant.device, 0) == 1 && walk_tables((uint32_t)sl->write.device, 1) == 1);
    }
    check_low_range_unmapped(rt);
    /* Isolation of each slot: the page after each of its four regions is not mapped, and the regions of different slots do not
     * overlap in the device's address space (the mapped ranges above are distinct and ascending). */
    unsigned widest = 0;
    for (unsigned i = 0; i < n; ++i) {
        const struct npu_runtime_slot *sl = &rt->slot[i];
        const struct npu_runtime_region *r[4] = {&sl->command, &sl->constant, &sl->read, &sl->write};
        for (unsigned k = 0; k < 4; ++k) assert(walk_tables((uint32_t)(r[k]->device + r[k]->bytes), 0) == 0);
        assert(!!sl->read.bytes == (getenv("UNIFORM") ? !!rt->read_bytes : !!rt->plans[i].inputs));
        assert(sl->layout.capacity >= NBG_LAYOUT_ENTRIES(rt->plans[i].inputs, rt->plans[i].outputs) &&
               sl->tensor_capacity >= sl->layout.inputs + sl->layout.outputs);
        if (sl->layout.capacity > widest) widest = sl->layout.capacity;
    }
    if (getenv("EXPECT_WIDE")) assert(widest >= NBG_LAYOUT_ENTRIES(12, 10));
    assert(rt->service.client_count == n && rt->service.table_commands == n + 1);
    assert(npu_runtime_reservation(os_npu_models, os_npu_model_count, 0, UINT64_MAX >> 1, &(size_t){0}) == NPU_DECLARATION_SLOTS);
    /* The command allocation is the largest resident graph's stream rounded to a page, not the 512 KiB hardware bound. */
    for (unsigned i = 0; i < n; ++i)
        assert(rt->slot[i].command.bytes < NPU_RUNTIME_COMMAND_BYTES && !(rt->slot[i].command.bytes & 4095));
    size_t regions = 0;
    for (unsigned i = 0; i < n; ++i)
        regions += rt->slot[i].command.bytes + rt->slot[i].constant.bytes + rt->slot[i].read.bytes +
                   rt->slot[i].write.bytes;
    printf("%u slots: %zu bytes reserved, %zu bytes in the slots' regions, %zu bytes of EL1 metadata, %u buffers registered\n",
           n, need, regions, meta_bytes, (unsigned)rt->native.memory.count);
}

/* What the open built, before any job. In the cases that give the open a graph pack, a registration is refused by name; in
 * those that declare graph bounds, the command allocation follows the declared stream and a graph beyond the bound is refused. */
static uint32_t declared_command_bytes, declared_graph_bytes;
static int sealed_pack;
static void inspect_construction(void)
{
    struct npu_runtime *rt = &npu.device->runtime;
    assert(npu.pool == fixture_pool && npu.started && npu.attempted);
    /* MUTATE_META_IN_POOL: the pool EL0 can write is taken to include the ledger the metadata comes from, as if the allocator
     * were wrong; check_trust must refuse. */
    if (getenv("MUTATE_META_IN_POOL")) check_trust(rt, (uintptr_t)ledger_base, (uintptr_t)ledger_base + LEDGER_BYTES);
    else check_trust(rt, (uintptr_t)fixture_pool, (uintptr_t)fixture_pool + fixture_pool_bytes);
    check_low_range_unmapped(rt);
    check_constant_region_read_only();
    if (declared_command_bytes) {
        assert(rt->slot[0].command.bytes == ((declared_command_bytes + NBG_COMMAND_TAIL_BYTES + 4095u) & ~(size_t)4095u));
        void *too_large = calloc(1, declared_graph_bytes + 1);
        unsigned unused;
        assert(too_large && !npu_runtime_register(rt, too_large, declared_graph_bytes + 1, &unused));
        assert(rt->register_refusal == NPU_REGISTER_TOO_LARGE);
        free(too_large);
    }
    if (sealed_pack) {
        /* A pool sized exactly from its graphs has no room for another: a later registration is refused by name, and nothing
         * is taken from a slot or kept in reserve for it. */
        static unsigned char later[64];
        unsigned entry = 99;
        assert(npu_runtime_register(rt, later, sizeof later, &entry) == 0 && entry == 99);
        assert(rt->register_refusal == NPU_REGISTER_SEALED);
    }
    if (mode == 30) {
        /* The layout of every slot, and the refusal of an image whose declaration needs more metadata than it linked. */
        size_t meta = 0;
        for (const struct meta_chunk *c = meta_state.newest; c; c = c->previous) meta += c->used;
        check_slot_regions(rt, rt->slots, fixture_pool_bytes, meta);
        static struct npu_runtime shortfall;
        static struct npu_meta_window short_window;
        static uint8_t short_memory[64];
        npu_meta_window_init(&short_window, short_memory, sizeof short_memory);
        struct npu_runtime_bounds bounds = {.per_graph = 1};
        const size_t scratch_bytes = npu_runtime_scratch_bytes(os_npu_models, os_npu_model_count);
        assert(scratch_bytes);
        bounds.scratch = aligned_alloc(64, (scratch_bytes + 63) & ~(size_t)63); bounds.scratch_bytes = scratch_bytes;
        const size_t need = npu_runtime_requirements_with(os_npu_models, os_npu_model_count, rt->slots, &bounds);
        free(bounds.scratch); bounds.scratch = NULL; bounds.scratch_bytes = 0;
        assert(need);
        void *spare = mmap(NULL, need + NPU_RUNTIME_GROUP_BYTES, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT | MAP_NORESERVE, -1, 0);
        assert(spare != MAP_FAILED);
        static _Alignas(4096) uint8_t register_page[4096];
        struct npu_runtime_config config = {.models = os_npu_models, .count = os_npu_model_count, .slots = rt->slots,
            .bounds = bounds, .cpu = (((uintptr_t)spare + NPU_RUNTIME_GROUP_BYTES - 1) & ~(uintptr_t)(NPU_RUNTIME_GROUP_BYTES - 1)),
            .bytes = need, .register_cpu = (uintptr_t)register_page, .register_physical = 0x03600000, .fatal = fatal,
            .meta = &short_window.meta};
        config.physical = config.cpu;
        npu_constructor = xTaskGetCurrentTaskHandle();   /* the owner names itself while it constructs (include/npu_construct.h) */
        const int prepared = npu_runtime_prepare(&shortfall, &config);
        npu_constructor = NULL;
        if (prepared || shortfall.refusal != NPU_DECLARATION_MEMORY) fprintf(stderr, "shortfall: prepared %d refusal %s\n", prepared, npu_declaration_name(shortfall.refusal));
        assert(!prepared && shortfall.refusal == NPU_DECLARATION_MEMORY);
        fflush(stdout);
        _exit(0);
    }
}
int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    host_timer_handler(sunstone_deadline_irq);
    mode = (unsigned)strtoul(argv[1], NULL, 10);
#ifdef UNOPENED_CASE
    if (mode == 32) {
        /* Case 32: an NPU the application has not opened. The start entry creates the bootstrap and client tasks and
         * names the bootstrap the service's owner, without binding the SDK, taking the device's memory or reaching the
         * platform; the thermal and retirement hooks have nothing to act on. */
        assert(os_npu_start() == 1 && npu.bootstrap && npu.client && npu_owner == npu.bootstrap && guarded_task_stacks == 2 &&
               rows_registered == 1);
        assert(!npu.started && !npu.attempted && !npu.device && !start_reached);
        os_npu_thermal(1, 0, 1000000, 1, OS_NPU_STOP_UNKNOWN);
        assert(!npu.started && os_npu_retirement_check() == 1);
        printf("PASS case 32: an unopened NPU service touches nothing\n");
        return 0;
    }
#endif
    /* The cases below prepare the runtime themselves, so they hold the device state that the open takes from the ledger
     * (device_take in apps/os/npu.c). */
    static struct os_npu_device device;
    opened = mode == 20 || mode == 21 || mode == 22 || mode == 25 || mode == 26 || mode == 33 || mode == 34 ||
        (mode == 30 && !getenv("UNIFORM"));
    if (!opened) {
        npu.device = &device;
        device.runtime.service.signals = &npu.signals;   /* as device_take does */
    }
    if (mode == 27) {
        /* Case 27: declarations and reservations (docs/designs/npu-resources.md). The image links one graph and no
         * queue, so it needs one slot, one graph and no links. */
        size_t one = 0, many = 0, scratch = 0;
        assert(npu_runtime_reservation(os_npu_models, os_npu_model_count, 1, 8u << 20, &one) == NPU_DECLARATION_OK && one);
        assert(npu_runtime_reservation(os_npu_models, os_npu_model_count, 4, 64u << 20, &many) == NPU_DECLARATION_OK && many > one);
        /* The reservation is the exact requirement and grows with the slots. */
        assert(one == requirements_of(os_npu_models, os_npu_model_count, 1));
        assert(npu_runtime_reservation(os_npu_models, os_npu_model_count, 1, one - 1, &scratch) == NPU_DECLARATION_MEMORY);
        assert(npu_runtime_reservation(os_npu_models, os_npu_model_count, 1, one, &scratch) == NPU_DECLARATION_OK);
        unsigned char *copy = malloc(os_npu_models[0].bytes);
        memcpy(copy, os_npu_models[0].data, os_npu_models[0].bytes);
        copy[os_npu_models[0].bytes / 2] ^= 0xff; /* a damaged graph is not admissible */
        struct npu_runtime_model damaged = {copy, os_npu_models[0].bytes, 0};
        assert(npu_runtime_reservation(&damaged, 1, 1, 8u << 20, &scratch) == NPU_DECLARATION_MODEL);
        free(copy);
        /* Graphs have no count limit: forty copies of the graph (more than the former sixteen) fit, and their tables
         * (336 bytes each) are the only difference in the reservation. */
        struct npu_runtime_model forty[40];
        for (unsigned i = 0; i < 40; ++i) forty[i] = os_npu_models[0];
        size_t with_forty = 0;
        assert(npu_runtime_reservation(forty, 40, 1, 64u << 20, &with_forty) == NPU_DECLARATION_OK && with_forty >= one);
        assert(npu_runtime_tables_bytes(40, 1) >= 40 * 100);
        /* The declaration against what the image links: one slot without a queue. No table has a limit of its own. */
        struct ss_npu_config n = {0};
        assert(os_npu_declaration_admitted(&n) == NPU_DECLARATION_MISSING); /* no default: nothing declared is refused */
        n.slots = 1; n.in_flight = 1; n.graphs = 1;
        assert(os_npu_declaration_admitted(&n) == NPU_DECLARATION_OK);
        struct ss_npu_config bad = n;
        bad.slots = 2; assert(os_npu_declaration_admitted(&bad) == NPU_DECLARATION_SLOTS); /* one client task */
        bad = n; bad.in_flight = 0; assert(os_npu_declaration_admitted(&bad) == NPU_DECLARATION_DEPTH);
        bad = n; bad.graphs = 0; assert(os_npu_declaration_admitted(&bad) == NPU_DECLARATION_GRAPHS);
        bad = n; bad.graphs = 100000; assert(os_npu_declaration_admitted(&bad) == NPU_DECLARATION_OK);
        const struct npu_declaration good = {1, 1, 1, 0};
        const struct npu_image_needs none = {1, 1, 0}, two_graphs = {1, 2, 0}, queued = {3, 1, 2};
        assert(npu_declaration_check(&good, &none) == NPU_DECLARATION_OK);
        assert(npu_declaration_check(&good, &two_graphs) == NPU_DECLARATION_IMAGE_GRAPHS);
        assert(npu_declaration_check(&good, &queued) == NPU_DECLARATION_IMAGE_SLOTS);
        const struct npu_declaration slots3 = {3, 4, 1, 0};
        assert(npu_declaration_check(&slots3, &queued) == NPU_DECLARATION_IMAGE_LINKS);
        /* Fields are full width: 400 slots, a depth of 100000, 300 graphs and 5000 links. */
        const struct npu_declaration wide = {400, 100000, 300, 5000};
        assert(npu_declaration_check(&wide, &none) == NPU_DECLARATION_OK);
        printf("declarations: one slot %zu bytes, four slots %zu bytes; every refusal names its resource\n", one, many);
        return 0;
    }
    if (mode == 34) {
        restart_cycles = (unsigned)strtoul(getenv("CYCLES") ? getenv("CYCLES") : "20", NULL, 0);
        stop_during_job = getenv("STOP_DURING_JOB") != NULL;
    }
    assert(mode == 20 || mode == 21 || mode == 26 || mode == 27 || mode == 30 || mode == 33 || mode == 34 || ((mode == 22 || mode == 25) && argc == 3));
    if (argc == 3) input_directory = argv[2];
    if (mode == 21) bootstrap_us = 30000;
    if (mode == 26) { long_run = (unsigned)strtoul(getenv("LONG_JOBS") ? getenv("LONG_JOBS") : "120000", NULL, 0); job_us = 3; }
    if (getenv("JOB_US")) job_us = (unsigned)strtoul(getenv("JOB_US"), NULL, 0);
    if (mode == 25) {
        fault_case = 1;
        if (getenv("NPU_HOOK_SLOT")) sunstone_npu_hook_slot = atoi(getenv("NPU_HOOK_SLOT"));
        if (getenv("NPU_HOOK_ADDRESS")) sunstone_npu_hook_address = (uint32_t)strtoul(getenv("NPU_HOOK_ADDRESS"), NULL, 0);
        if (getenv("NPU_GIC_DEFER")) gic_defer_left = (unsigned)atoi(getenv("NPU_GIC_DEFER"));
#ifdef SUNSTONE_NPU_FAULT_HOOK
        assert((uintptr_t)sunstone_npu_canary + (1u << 20) < UINT64_C(0x100000000)); /* build this check without PIE */
#endif
    }
    if (!opened) runtime_of_model = &npu.device->runtime;   /* the open's interrupt binding sets it otherwise */
    model.regs[0x20 / 4] = 0x9000; model.regs[0x24 / 4] = 0x9202;
    model.regs[0x30 / 4] = 0x1000003b; model.regs[0x28 / 4] = 0x20240101; model.regs[1] = IDLE;
    model.masked = 1;
    /* NPU_BOUNDS=capacity,graph_bytes,tensor_bytes[,command_bytes] (case 29 sets its own). */
    struct npu_runtime_bounds bounds = {.graph_bytes = 16384, .tensor_bytes = 65536};
    if (getenv("NPU_BOUNDS"))
        sscanf(getenv("NPU_BOUNDS"), "%u,%zu,%zu,%zu", &bounds.capacity, &bounds.graph_bytes, &bounds.tensor_bytes,
               &bounds.command_bytes);
    /* Case 30: one slot for each catalogue model, each sized by its own graph (the queue image's layout); environment UNIFORM
     * sizes every slot for the largest graph, to compare the totals. */
    queue_stop = getenv("QUEUE_STOP") != NULL;
    if (mode == 33 && getenv("REGISTER_LATER")) {
        register_later = (unsigned)atoi(getenv("REGISTER_LATER"));
        if (getenv("LONG_FIRST")) {
            assert(register_later == 2 && getenv("LONG_SECOND"));
            for (unsigned i = 0; i < 2; ++i) {
                FILE *f = fopen(getenv(i ? "LONG_SECOND" : "LONG_FIRST"), "rb");
                void *data = malloc(bounds.graph_bytes);
                assert(f && data);
                size_t bytes = fread(data, 1, bounds.graph_bytes, f);
                assert(bytes && fgetc(f) == EOF && !ferror(f));
                fclose(f);
                long_pair[i] = (struct npu_runtime_model){data, bytes};
            }
        }
        register_model = getenv("REGISTER_MODEL") ? (unsigned)atoi(getenv("REGISTER_MODEL")) : 0;
        assert(register_later && register_model < os_npu_model_count && bounds.graph_bytes && bounds.tensor_bytes);
    }
    const struct npu_runtime_model *run_models = os_npu_models;
    unsigned run_count = os_npu_model_count;
    if (mode == 33 && getenv("SHARE_COPIES")) {
        assert(!register_later && !getenv("UNIFORM"));
        const unsigned n = (unsigned)atoi(getenv("SHARE_COPIES"));
        assert(n && n <= os_npu_model_count);
        static struct npu_runtime_model *both;      /* static: the runtime reads it at prepare, and it stays reachable */
        both = calloc(2 * n, sizeof(*both));
        for (unsigned i = 0; i < n; ++i) {
            both[i] = os_npu_models[i];
            both[n + i] = (struct npu_runtime_model){os_npu_models[i].data, os_npu_models[i].bytes, i + 1};
        }
        run_models = both; run_count = 2 * n; share_copies = n;
        /* A copy is refused unless the slots are per graph and it names an earlier graph of its own with the same data. */
        struct npu_runtime_bounds uniform = {0}, per = {.per_graph = 1};
        size_t scratch_size = npu_runtime_scratch_bytes(both, run_count);
        assert(scratch_size);
        uniform.scratch = per.scratch = aligned_alloc(64, (scratch_size + 63) & ~(size_t)63); uniform.scratch_bytes = per.scratch_bytes = scratch_size;
        /* Copies take less than the same graphs registered twice, each with coefficients of its own. */
        struct npu_runtime_model *twice = calloc(run_count, sizeof(*twice));
        for (unsigned i = 0; i < run_count; ++i) twice[i] = (struct npu_runtime_model){both[i].data, both[i].bytes, 0};
        const size_t shared_bytes = npu_runtime_requirements_with(both, run_count, run_count, &per),
                     twice_bytes = npu_runtime_requirements_with(twice, run_count, run_count, &per);
        assert(shared_bytes && twice_bytes && shared_bytes <= twice_bytes);
        free(twice);
        assert(!npu_runtime_requirements_with(both, run_count, 1, &uniform));
        struct npu_runtime_model wrong[3] = {os_npu_models[0], os_npu_models[1], {os_npu_models[0].data, os_npu_models[0].bytes, 3}};
        assert(!npu_runtime_requirements_with(wrong, 3, 3, &per));                       /* a copy of itself */
        wrong[2].shares = 4; assert(!npu_runtime_requirements_with(wrong, 3, 3, &per));   /* a copy of a missing entry */
        wrong[1] = (struct npu_runtime_model){os_npu_models[0].data, os_npu_models[0].bytes, 3}; wrong[2] = os_npu_models[0];
        assert(!npu_runtime_requirements_with(wrong, 3, 3, &per));                       /* a copy of a later entry */
        wrong[1].shares = 1; wrong[2] = (struct npu_runtime_model){os_npu_models[0].data, os_npu_models[0].bytes, 2};
        assert(!npu_runtime_requirements_with(wrong, 3, 3, &per));                       /* a copy of a copy */
        wrong[2].shares = 1; wrong[2].data = os_npu_models[1].data; wrong[2].bytes = os_npu_models[1].bytes;
        assert(!npu_runtime_requirements_with(wrong, 3, 3, &per));                       /* a copy that holds another graph */
        free(per.scratch);
    }
    if (opened) {
        /* The application's declaration and graph pack; the bootstrap constructs the NPU from them (apps/os/npu.c construct),
         * and inspect_construction examines the result when the service is ready. The synchronous service has one slot; the
         * queue has a slot for each graph, the links an application may choose, and the sequences it may join. An open that
         * links no graph declares the bounds of the graphs it registers later (NPU_BOUNDS=capacity,graph_bytes,tensor_bytes
         * [,command_bytes]). */
        struct ss_npu_config declaration = {.slots = 1, .in_flight = 1, .graphs = run_count};
        if (mode == 30 || mode == 33) {
            declaration.slots = declaration.graphs = register_later ? register_later : run_count;
            declaration.in_flight = 64; declaration.links = 8;
            declaration.sequences = getenv("NPU_SEQUENCES") ? (unsigned)atoi(getenv("NPU_SEQUENCES")) : 0;
        }
        if (register_later) {
            assert(bounds.graph_bytes && bounds.tensor_bytes);
            declaration.graph_bytes = (uint32_t)bounds.graph_bytes; declaration.tensor_bytes = (uint32_t)bounds.tensor_bytes;
            declared_graph_bytes = declaration.graph_bytes;
            declared_command_bytes = fixture_command_bytes = (uint32_t)bounds.command_bytes;
            if (bounds.command_bytes) {
                /* A stream longer than the NPU's address space allows is refused when the open sizes the reservation. */
                struct npu_runtime_bounds oversized = {.capacity = register_later, .graph_bytes = bounds.graph_bytes,
                    .tensor_bytes = bounds.tensor_bytes, .command_bytes = UINT32_MAX};
                size_t unused;
                assert(npu_runtime_reservation_with(NULL, 0, register_later, SIZE_MAX / 4, &unused, &oversized) ==
                       NPU_DECLARATION_DEVICE_SPACE);
            }
        } else {
            declaration.pack = graph_pack(run_models, run_count, &declaration.pack_bytes);
            sealed_pack = 1;
        }
        if (mode == 33) {
            /* The open's declaration selects the ring (os_npu_queued) when it has more than one job in flight; none declared
             * selects nothing. */
            struct ss_npu_config config = {0};
            declare(&config);
            assert(!os_npu_queued());
            config.slots = 1; config.graphs = 1; config.in_flight = 1;
            declare(&config);
            assert(!os_npu_queued());
            /* The synchronous service admits exactly one slot; the ring admits the slots declared. */
            struct ss_npu_config other = config;
            other.slots = 3; other.graphs = 3; other.links = ss_npu_queue_edges.count;
            assert(os_npu_declaration_admitted(&other) == NPU_DECLARATION_SLOTS);
            other.in_flight = 2;
            assert(os_npu_declaration_admitted(&other) == NPU_DECLARATION_OK);
            /* Joined sequences run on the ring alone. */
            other.sequences = 1;
            assert(os_npu_declaration_admitted(&other) == NPU_DECLARATION_OK);
            other.in_flight = 1; other.slots = 1; other.graphs = 1;
            assert(os_npu_declaration_admitted(&other) == NPU_DECLARATION_SEQUENCES);
            first_site = first_value = first_caller = 0;     /* the refusal above left its note */
        }
        declare(&declaration);
        npu_opened = 1;
        create_tasks();
        host_rtos_run(verify, NULL, 6, long_run ? UINT64_C(4000000000) : 30000000);
        return 0;
    }
    /* UNIFORM (case 30): every slot sized for the largest graph, which no open does, prepared on its own to compare its
     * totals with the open's per-graph slots (os-npu-graphs.py). */
    assert(mode == 30 && getenv("UNIFORM"));
    {
        struct npu_runtime_bounds uniform = {.graph_bytes = bounds.graph_bytes, .tensor_bytes = bounds.tensor_bytes};
        const unsigned slots = run_count;
        const size_t scratch_bytes = npu_runtime_scratch_bytes(run_models, run_count);
        assert(scratch_bytes);
        uniform.scratch = aligned_alloc(64, (scratch_bytes + 63) & ~(size_t)63); uniform.scratch_bytes = scratch_bytes;
        const size_t need = npu_runtime_requirements_with(run_models, run_count, slots, &uniform);
        const size_t meta_need = npu_runtime_meta_bytes_with(run_models, run_count, slots, &uniform);
        assert(meta_need && need && !(need & (NPU_RUNTIME_GROUP_BYTES - 1)));
        free(uniform.scratch); uniform.scratch = NULL; uniform.scratch_bytes = 0; /* prepare takes its work memory from the reservation */
        uint8_t *raw = mmap(NULL, need + NPU_RUNTIME_GROUP_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
        assert(raw != MAP_FAILED);
        void *pool = (void *)(((uintptr_t)raw + NPU_RUNTIME_GROUP_BYTES - 1) & ~(uintptr_t)(NPU_RUNTIME_GROUP_BYTES - 1));
        static struct npu_meta_window meta_window;
        npu_meta_window_init(&meta_window, calloc(1, meta_need + 64), meta_need);
        static _Alignas(4096) uint8_t register_page[4096];
        const struct npu_runtime_config config = {.models = run_models, .count = run_count, .slots = slots, .bounds = uniform,
            .cpu = (uintptr_t)pool, .physical = (uintptr_t)pool, .bytes = need, .register_cpu = (uintptr_t)register_page,
            .register_physical = 0x03600000, .fatal = fatal, .meta = &meta_window.meta};
        static struct os_npu_device sizing;
        npu.device = &sizing; runtime_of_model = &sizing.runtime;
        sizing.runtime.service.signals = &npu.signals;   /* as device_take does */
        assert(npu_runtime_prepare(&sizing.runtime, &config));
        check_slot_regions(&sizing.runtime, slots, need, meta_need);
    }
    return 0;
}
