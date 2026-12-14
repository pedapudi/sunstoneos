#include "pvr_gpu_service.h"
#include "platform.h"
#include <string.h>
#ifdef SUNSTONE_GPU_ASYNC_POWER
#include "a733_gpu_power.h"
static struct a733_gpu_power power_controller;
/* Banks: CCU, R_CCU and, for the owner stand-in, PCK at 0x07060000. */
#define MODEL_PCK 2
static uint32_t power_registers[3][0x6000/4], power_lease, power_requested;
#endif
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
#include "a733_gpu_memory.h"
#include "aarch64_device_memory.h"
static struct a733_gpu_memory memory, refused;
static uint64_t *fixture_level2;
#endif

extern const unsigned char gpu_firmware[], gpu_firmware_end[];
/* The runner changes this initialized fixture word without recompiling code. */
volatile uint32_t gpu_service_case = 1;
static struct pvr_gpu_service service;
static struct pvr_gpu_service_config config;
static _Alignas(4096) unsigned char arena[101 * 4096];
static uint64_t pages[79];
static unsigned char *guards[22];
static StaticTask_t tasks[3];
static StackType_t stacks[3][4096];
static uint32_t stage, peer_done, publish_waiting, publish_release, fault_mode;
static uint32_t calls, published, enabled, isolated, handled, cores, mmu_flushes;
static unsigned char registers[0xa108];
static unsigned running, stopping, first_publish = 1;
/* Cases 7/8 hold the counter at the OPEN boundary after the controller is
 * ready, while the MMU flush is still pending. Case 9 crosses it in the
 * flush completion callback. All preceding setup uses the normal clock. */
static uint64_t forced_now;
static unsigned deadline_crossed;

static uint32_t get(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void set(uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static uint64_t word(const void *ptr, unsigned bytes)
{ const unsigned char *p = ptr; uint64_t v = 0; for (unsigned i=0;i<bytes;++i) v |= (uint64_t)p[i]<<(8*i); return v; }
static void put(void *ptr, unsigned bytes, uint64_t value)
{ unsigned char *p = ptr; for (unsigned i=0;i<bytes;++i) p[i]=(unsigned char)(value>>(8*i)); }
static unsigned char *resource(unsigned id)
{ configASSERT(id < PVR_FW_RESOURCE_COUNT); return config.resources[id].storage.cpu; }
static uint64_t level(void)
{ register uint64_t result __asm__("x0"); __asm__ volatile("svc #120" : "=r"(result) :: "memory"); return result; }
/* The exception level the client tasks run at: EL0 here, EL1t (4) where a check starts every task privileged, as
 * gpu-queue.c does. */
#ifndef CLIENT_LEVEL
#define CLIENT_LEVEL 0
#endif
/* Latency measurement: the number of scheduler ticks in which the worker made
 * at least one backend callback. Worker CPU time that crosses a tick boundary
 * counts like a wait, so pacing assertions use the worker's own wait
 * counters below. */
static uint32_t active_ticks;
static TickType_t last_active = portMAX_DELAY;
static void callback(void *ctx)
{
    uint64_t el, sp;
    __asm__ volatile("mrs %0, CurrentEL\n mrs %1, spsel" : "=r"(el), "=r"(sp));
    TaskHandle_t current=xTaskGetCurrentTaskHandle();
    configASSERT(ctx == &config && el == 4 && sp == 0 && (current == service.worker ||
        (config.job_irq_ack && (current==service.clients[0].task || current==service.clients[2].task))));
    __atomic_fetch_add(&calls, 1, __ATOMIC_RELEASE);
    __atomic_fetch_or(&cores, 1u << portGET_CORE_ID(), __ATOMIC_RELEASE);
    TickType_t tick = xTaskGetTickCount();
    if (tick != last_active) { last_active = tick; __atomic_fetch_add(&active_ticks, 1, __ATOMIC_RELEASE); }
}
static void metric(const char *name, uint64_t value)
{ platform_puts("metric "); platform_puts(name); platform_puts(" "); platform_hex(value); platform_puts("\n"); }
/* Timed waits the worker began outside READY, and READY waits that expired.
 * The owner reads them after a reply or while the worker blocks. */
static uint32_t lifecycle_timed_waits(void)
{ return __atomic_load_n(&service.lifecycle_timed_waits, __ATOMIC_ACQUIRE); }
static uint32_t ready_expiries(void)
{ return __atomic_load_n(&service.ready_wait_expiries, __ATOMIC_ACQUIRE); }
/* Wait for a worker phase without sending requests, which would wake it. */
static TickType_t observe_phase(enum pvr_gpu_service_phase phase)
{
    TickType_t start = xTaskGetTickCount();
    while (__atomic_load_n(&service.phase, __ATOMIC_ACQUIRE) != phase) {
        configASSERT(__atomic_load_n(&service.phase, __ATOMIC_ACQUIRE) != PVR_GPU_SERVICE_FAILED &&
            xTaskGetTickCount() - start < 1000);
        vTaskDelay(1);
    }
    return xTaskGetTickCount() - start;
}
static int now(void *ctx, uint64_t *out)
{
    callback(ctx); uint64_t counter, frequency;
    __asm__ volatile("mrs %0, cntpct_el0\n mrs %1, cntfrq_el0" : "=r"(counter), "=r"(frequency));
    *out = (counter / frequency) * 1000000 + (counter % frequency) * 1000000 / frequency;
    if ((gpu_service_case == 7 || gpu_service_case == 8) &&
        service.phase == PVR_GPU_SERVICE_CHECKING && service.control.phase == PVR_GPU_CONTROL_READY &&
        service.flush.phase == PVR_GPU_FLUSH_SUBMIT && !forced_now) {
        /* Let the preceding flush publication finish before the clock jumps;
         * the next service step begins at this injected boundary. */
        forced_now = service.deadline - (gpu_service_case == 8);
        return 1;
    }
    if (forced_now) *out = forced_now;
    return 1;
}
static int read_reg(void *ctx, uint32_t off, uint32_t width, uint64_t *out)
{
    callback(ctx); configASSERT(off + width <= sizeof(registers));
    *out = word(registers + off, width);
    if (stopping && off != 0x100) *out = off == 0x3c8 ? 0x7f : off == 0x3898 ? 0xff : 0;
    return 1;
}
static int write_reg(void *ctx, uint32_t off, uint32_t width, uint64_t value)
{
    callback(ctx); configASSERT(get(&enabled) && off + width <= sizeof(registers));
    put(registers + off, width, value);
    if (off == 0x100 && !value) running = 1;
    return 1;
}
static int enable(void *ctx)
{
    callback(ctx); configASSERT(!running && (!get(&enabled) || get(&isolated)));
    memset(registers, 0, sizeof(registers)); stopping = 0;
    __atomic_fetch_add(&enabled, 1, __ATOMIC_RELEASE); return 1;
}
#ifdef SUNSTONE_GPU_ASYNC_POWER
static int power_acquire(void *ctx, struct a733_gpu_power_resources *out)
{
    callback(ctx); configASSERT(!get(&power_lease)); set(&power_lease, 1);
    if (gpu_service_case == 6) return 0; /* Admission took effect before failure. */
    *out = (struct a733_gpu_power_resources){A733_GPU_INITIAL_HZ, A733_GPU_SUPPLY_UV};
    return 1;
}
static int power_release(void *ctx)
{ callback(ctx); configASSERT(get(&power_lease)); set(&power_lease, 0); return 1; }
static int power_read(void *ctx, enum a733_gpu_power_bank bank, uint32_t off, uint32_t *out)
{
    callback(ctx); configASSERT((unsigned)bank < 3 && !(off & 3) && off < 0x6000);
    /* PLL_GPU0 locks once enabled with its LDO and lock enable. */
    if (bank == A733_GPU_CCU && off == 0xe0) {
        uint32_t *pll = &power_registers[bank][off/4];
        *pll = (*pll & 0xe0000000) == 0xe0000000 ? *pll | (1u << 28) : *pll & ~(1u << 28);
    }
    *out = power_registers[bank][off/4]; return 1;
}
static int power_update(void *ctx, enum a733_gpu_power_bank bank, uint32_t off, uint32_t clear, uint32_t value)
{
    uint32_t old;
    if (!power_read(ctx, bank, off, &old)) return 0;
    callback(ctx); configASSERT((unsigned)bank < 3 && !(off & 3) && off < 0x6000);
    configASSERT(bank != A733_GPU_CORE || off == 0 || off == 0x20);
    power_registers[bank][off/4] = (old & ~clear) | value;
    if (bank == A733_GPU_CCU && off == 0xb20) power_registers[bank][off/4] &= ~(1u << 27);
    return 1;
}
/* Stands in for the power-domain owner's service task, which
 * checks/power-domains-pck.c and checks/power-domains-service.c cover: it
 * answers the GPU_TOP row from the modeled PPU words. In case 5 the domain
 * never acknowledges, so the row stays pending until the GPU's deadline. */
static void power_notify(void *ctx) { (void)ctx; }
static void power_domain_answer(void)
{
    struct a733_power_domain_row *r = &power_controller.row;
    const unsigned q = atomic_load_explicit(&r->request, memory_order_acquire);
    const unsigned g = (q >> 1) & A733_POWER_ROW_GENERATION_MASK, on = q & 1;
    if ((atomic_load_explicit(&r->state, memory_order_relaxed) >> 3) == g) return;
    uint32_t *policy = &power_registers[MODEL_PCK][0x5000/4];
    *policy = (*policy & ~15u) | (on ? 8 : 0); set(&power_requested, on ? 8 : 0);
    if (gpu_service_case == 5) return;
    power_registers[MODEL_PCK][0x5008/4] = *policy & 15;
    atomic_store_explicit(&r->state, g << 3 | (on ? A733_POWER_ROW_ON : A733_POWER_ROW_OFF),
                          memory_order_release);
}
static int enable_begin(void *ctx, uint64_t absolute_deadline)
{
    callback(ctx); configASSERT(service.phase == PVR_GPU_SERVICE_ENABLING);
    configASSERT(absolute_deadline == service.deadline && !running);
    return a733_gpu_power_on(&power_controller, absolute_deadline) == A733_GPU_POWER_AGAIN;
}
static int enable_poll(void *ctx)
{
    callback(ctx); configASSERT(service.phase == PVR_GPU_SERVICE_ENABLING);
    power_domain_answer();
    enum a733_gpu_power_result r = a733_gpu_power_poll(&power_controller);
    if (r == A733_GPU_POWER_AGAIN) return 0;
    if (r != A733_GPU_POWER_OK) return -1;
    configASSERT(power_controller.phase == A733_GPU_POWER_ON && get(&power_lease));
    return enable(ctx);
}
#endif
static int publish(void *ctx)
{
    callback(ctx);
    configASSERT(word(resource(PVR_FW_OS_INIT) + 40, 4) == 3);
    configASSERT(word(resource(PVR_FW_SYSTEM_INIT) + 344, 4) == config.state.gpu_clock_hz);
    configASSERT(!resource(PVR_FW_SYSTEM_INIT)[352]);
    configASSERT(word(resource(PVR_FW_HOST_CONTROL) + 132, 4) == 127);
    configASSERT(word(config.firmware_buffers[2].storage.cpu, 4));
    if (first_publish) {
        first_publish = 0; set(&publish_waiting, 1);
        TickType_t start = xTaskGetTickCount();
        while (!get(&publish_release)) { configASSERT(xTaskGetTickCount() - start < 500); vTaskDelay(1); }
        callback(ctx); configASSERT(portGET_CORE_ID() == 1);
    }
    __asm__ volatile("dsb sy" ::: "memory");
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    configASSERT(a733_gpu_memory_publish(&memory));
#endif
    __atomic_fetch_add(&published, 1, __ATOMIC_RELEASE); return 1;
}
static int started(void *ctx, uint32_t *out)
{
    callback(ctx); *out = 0;
    if (running && get(&fault_mode) != 1) {
        resource(PVR_FW_SYSTEM_INIT)[352] = 1; *out = 1;
        unsigned char *b = resource(PVR_FW_OS_INIT) + 40;
        put(b + 8, 8, PVR_FW_A733_BVNC); put(b + 24, 8, PVR_FW_A733_BVNC); b[56] = 1;
    }
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_started(&memory, out);
#else
    return 1;
#endif
}
static int read_mem(void *ctx, enum pvr_ccb_region region, uint32_t off, void *out, size_t n)
{
    callback(ctx); configASSERT(off <= pvr_ccb_region_bytes(region) && n <= pvr_ccb_region_bytes(region) - off);
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_read(&memory, region, off, out, n);
#else
    if (n == 4) { uint32_t v = get((uint32_t *)(resource(region) + off)); memcpy(out, &v, 4); }
    else memcpy(out, resource(region) + off, n);
    return 1;
#endif
}
static int write_mem(void *ctx, enum pvr_ccb_region region, uint32_t off, const void *in, size_t n)
{
    callback(ctx); configASSERT(off <= pvr_ccb_region_bytes(region) && n <= pvr_ccb_region_bytes(region) - off);
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_write(&memory, region, off, in, n);
#else
    memcpy(resource(region) + off, in, n); return 1;
#endif
}
static int barrier(void *ctx, enum pvr_ccb_barrier kind)
{
    callback(ctx);
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_barrier(&memory, kind);
#else
    (void)kind; __asm__ volatile("dsb sy" ::: "memory"); return 1;
#endif
}
static void fixture_executed(void)
{
    uint32_t *count = (uint32_t *)(resource(PVR_FW_OS_DATA) + 568);
    __asm__ volatile("dsb sy" ::: "memory");
    set(count, get(count) + 1);
}
static int executed(void *ctx, uint32_t *out)
{
    callback(ctx);
    if (gpu_service_case == 9 && service.flush.phase == PVR_GPU_FLUSH_WAIT && service.flush.consumed) {
        forced_now = service.deadline;
        deadline_crossed = 1;
    }
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_executed(&memory, out);
#else
    *out = get((uint32_t *)(resource(PVR_FW_OS_DATA) + 568)); return 1;
#endif
}
static int kick(void *ctx, uint32_t off, uint32_t value)
{
    callback(ctx); configASSERT(running && off == 0xb00 && !value);
    unsigned next = (unsigned)word(resource(0), 4), slot = (next - 1) & 127;
    unsigned char *command = resource(1) + slot * 88;
    uint32_t type = (uint32_t)word(command, 4);
    configASSERT(type == PVR_CCB_HEALTH || type == (PVR_CCB_MAGIC | 107) || type == (PVR_CCB_MAGIC | 102));
    if (type == (PVR_CCB_MAGIC | 102)) {
        /* The MMU-cache command once, after the health check and before
         * READY: catalogue level, the MMU sync object, update value 0. */
        configASSERT(service.phase == PVR_GPU_SERVICE_CHECKING && service.control.phase == PVR_GPU_CONTROL_READY);
        configASSERT(word(command + 8, 4) == 0x0400001f &&
                     word(command + 12, 4) == pvr_fw_state_layout(PVR_FW_MMU_SYNC)->address && !word(command + 16, 4));
        __atomic_fetch_add(&mmu_flushes, 1, __ATOMIC_RELEASE);
    } else if (type != PVR_CCB_HEALTH) {
        configASSERT(!word(resource(PVR_FW_POWER_SYNC), 4));
        if (get(&fault_mode) != 2) put(resource(PVR_FW_POWER_SYNC), 4, 1);
        if (word(command + 8, 4) == 1) stopping = 1;
    }
    /* With the executed count bound, the fixture models the open A733
     * firmware: the health and MMU-cache commands get no return word
     * (board-session-20261025-18, apps/gpu-power-id/fw-job.inc). Fixtures
     * that bind no count model a firmware that writes it. The executed count
     * (OS data +568) passes every consumed command. */
    put(resource(0) + 128, 4, next);
    if (!config.executed || (type != PVR_CCB_HEALTH && type != (PVR_CCB_MAGIC | 102)))
        put(resource(2) + slot * 4, 4, 1);
    fixture_executed();
    return 1;
}
static int irq_read(void *ctx, uint32_t off, uint32_t *out)
{
    callback(ctx); configASSERT(off == 0x8a8);
    if (get(&fault_mode) == 3) return 0;
    if ((gpu_service_case == 7 || gpu_service_case == 8) &&
        service.control.phase == PVR_GPU_CONTROL_READY && service.flush.phase == PVR_GPU_FLUSH_SUBMIT) {
        /* A pending IRQ can keep control_poll returning AGAIN forever after
         * its own opening deadline no longer applies (case 7). In case 8,
         * time crosses the boundary inside a successful controller poll. */
        if (gpu_service_case == 8) { forced_now = service.deadline; deadline_crossed = 1; }
        *out = gpu_service_case == 7;
        return 1;
    }
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    if (get(&fault_mode) == 4) {
        /* Publish one firmware event, then deliberately violate pinned writable
         * mappings. This is a fault fixture, not a supported live remap. Keep NC
         * attributes; no cached alias exists. Reading the event stays valid; the
         * queue write that consumes it must refuse before writing. */
        static unsigned published_event;
        if (!published_event++) {
            unsigned write = get((uint32_t *)resource(PVR_FW_EVENT_CONTROL));
            unsigned char *command = resource(PVR_FW_EVENTS) + (write & 31) * 88;
            memset(command, 0, 88); put(command, 4, PVR_CCB_MAGIC | 101); put(command + 8, 4, 0x1234);
            __atomic_store_n((uint32_t *)resource(PVR_FW_EVENT_CONTROL), (write + 1) & 31, __ATOMIC_RELEASE);
        }
        fixture_level2[(0x46000000 - 0x40000000) / 0x200000] |= 1u << 7;
        configASSERT(aarch64_device_cache(AARCH64_CACHE_CLEAN, (uintptr_t)fixture_level2, 4096));
        __asm__ volatile("dsb sy\n tlbi vmalle1is\n dsb sy\n isb" ::: "memory");
        *out = 0; return 1;
    }
#endif
    *out = get((uint32_t *)resource(3)) != get((uint32_t *)(resource(3) + 128)); return 1;
}
static int irq_write(void *ctx, uint32_t off, uint32_t value)
{ callback(ctx); configASSERT(off == 0x8b0 && value == 1); return 1; }
static int compat(void *ctx, uint32_t off, void *out, size_t n)
{
    callback(ctx); configASSERT(off <= 64 && n <= 64 - off);
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_compat(&memory, off, out, n);
#else
    memcpy(out, resource(PVR_FW_OS_INIT) + 40 + off, n); return 1;
#endif
}
static int event(void *ctx, const unsigned char command[88])
{
    callback(ctx); configASSERT(word(command, 4) == (PVR_CCB_MAGIC | 101));
    configASSERT(word(command + 8, 4) == 0x1234);
    __atomic_fetch_add(&handled, 1, __ATOMIC_RELEASE); return 1;
}
static int sync_write(void *ctx, uint32_t value)
{
    callback(ctx);
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_sync_write(&memory, value);
#else
    put(resource(PVR_FW_POWER_SYNC), 4, value); return 1;
#endif
}
static int sync_read(void *ctx, uint32_t *out)
{
    callback(ctx);
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_sync_read(&memory, out);
#else
    *out = (uint32_t)word(resource(PVR_FW_POWER_SYNC), 4); return 1;
#endif
}
static int isolate(void *ctx)
{
    callback(ctx); configASSERT(stopping && service.queue.phase == PVR_CCB_RETIRED);
    /* The vendor RGXStop asserts no reset: SOFT_RESET keeps the start's release value. */
    configASSERT(!word(registers + 0x100, 8));
    running = 0; __atomic_fetch_add(&isolated, 1, __ATOMIC_RELEASE);
#ifdef SUNSTONE_GPU_ASYNC_POWER
    /* The fixture models quiescence above; clock-off is not isolation proof.
     * This bounded, preemptible model callback exercises real power release. */
    configASSERT(a733_gpu_power_off(&power_controller, service.deadline) == A733_GPU_POWER_AGAIN);
    enum a733_gpu_power_result result;
    do { power_domain_answer(); result = a733_gpu_power_poll(&power_controller);
         if (result == A733_GPU_POWER_AGAIN) vTaskDelay(1); }
    while (result == A733_GPU_POWER_AGAIN);
    configASSERT(result == A733_GPU_POWER_OK && !get(&power_lease));
#endif
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    return a733_gpu_memory_reclaim(&memory);
#else
    return 1;
#endif
}
static struct pvr_gpu_service_reply request(enum pvr_gpu_service_operation op, uint64_t us)
{
    struct pvr_gpu_service_request r = {op, us}; struct pvr_gpu_service_reply reply; uint64_t ticket;
    configASSERT(level() == CLIENT_LEVEL && pvr_gpu_service_send(&service, &r, 100, &ticket));
    configASSERT(pvr_gpu_service_collect(&service, ticket, &reply, 1000) && level() == CLIENT_LEVEL);
    return reply;
}
static struct pvr_gpu_service_reply wait_phase(enum pvr_gpu_service_phase phase)
{
    TickType_t start = xTaskGetTickCount();
    for (;;) {
        struct pvr_gpu_service_reply r = request(PVR_GPU_SERVICE_STATUS, 0);
        if (r.phase == phase) return r;
        configASSERT(r.phase != PVR_GPU_SERVICE_FAILED && xTaskGetTickCount() - start < 1000);
        vTaskDelay(1);
    }
}
static void wait_flag(const uint32_t *p, uint32_t value)
{
    TickType_t start = xTaskGetTickCount();
    while (get(p) != value) { configASSERT(xTaskGetTickCount() - start < 2000); vTaskDelay(1); }
}
/* Publish one firmware UPDATE_STATS event for process zero at the next slot. */
static void publish_statistic(uint32_t statistic, uint32_t change)
{
    unsigned write = get((uint32_t *)resource(PVR_FW_EVENT_CONTROL));
    unsigned char *command = resource(PVR_FW_EVENTS) + (write & 31) * 88;
    memset(command, 0, 88); put(command, 4, PVR_CCB_MAGIC | 107);
    put(command + 8, 4, statistic); put(command + 16, 4, change);
    __atomic_store_n((uint32_t *)resource(PVR_FW_EVENT_CONTROL), (write + 1) & 31, __ATOMIC_RELEASE);
}
static void wait_statistic(unsigned statistic, int64_t value)
{
    TickType_t start = xTaskGetTickCount();
    while (__atomic_load_n(&service.statistics[statistic - 1], __ATOMIC_ACQUIRE) != value) {
        configASSERT(xTaskGetTickCount() - start < 1000); vTaskDelay(1);
    }
}
static void supervisor(void *arg)
{
    (void)arg; uint64_t ticket = 42; struct pvr_gpu_service_request r = {PVR_GPU_SERVICE_STATUS, 0};
    configASSERT(level() == CLIENT_LEVEL && !pvr_gpu_service_send(&service, &r, 0, &ticket) && ticket == 42);
    wait_flag(&publish_waiting, 1);
    vTaskCoreAffinitySet(service.worker, 2); set(&publish_release, 1);
    vTaskSuspend(NULL);
}
static void peer(void *arg)
{
    (void)arg; wait_flag(&stage, 1);
    configASSERT(!request(PVR_GPU_SERVICE_STATUS, 0).owns_session);
    configASSERT(request(PVR_GPU_SERVICE_CLOSE, 100000).result == PVR_GPU_SERVICE_DENIED);
    configASSERT(request(PVR_GPU_SERVICE_OPEN, 100000).result == PVR_GPU_SERVICE_BUSY);
    set(&peer_done, 1);
    if (gpu_service_case != 1) vTaskSuspend(NULL);
    wait_flag(&stage, 2);
    configASSERT(request(PVR_GPU_SERVICE_OPEN, 1000000).result == PVR_GPU_SERVICE_OK);
    struct pvr_gpu_service_reply r = wait_phase(PVR_GPU_SERVICE_READY);
    configASSERT(r.owns_session && r.epoch == 2);
    configASSERT(request(PVR_GPU_SERVICE_CLOSE, 1000000).result == PVR_GPU_SERVICE_OK);
    configASSERT(!wait_phase(PVR_GPU_SERVICE_STOPPED).owns_session);
    set(&peer_done, 2); vTaskSuspend(NULL);
}
static void owner(void *arg)
{
    (void)arg;
    if (gpu_service_case >= 7 && gpu_service_case <= 9) {
        configASSERT(request(PVR_GPU_SERVICE_OPEN, 1000000).result == PVR_GPU_SERVICE_OK);
        vTaskDelay(80); /* The worker must enforce OPEN without a new request. */
        struct pvr_gpu_service_reply response = request(PVR_GPU_SERVICE_STATUS, 0);
        metric("deadline_phase", response.phase); metric("deadline_error", response.error);
        configASSERT(response.phase == PVR_GPU_SERVICE_FAILED && response.result == PVR_GPU_SERVICE_FAULT);
        configASSERT(response.owns_session && get(&enabled) && !get(&isolated));
        configASSERT(response.error == (gpu_service_case == 9 ? PVR_GPU_SERVICE_CONTROL : PVR_GPU_SERVICE_CLOCK));
        configASSERT(gpu_service_case == 7 || deadline_crossed);
        configASSERT(get(&mmu_flushes) == (gpu_service_case == 9));
        configASSERT(service.flush.phase != PVR_GPU_FLUSH_COMPLETE || gpu_service_case == 9);
        unsigned count = get(&calls);
        configASSERT(request(PVR_GPU_SERVICE_OPEN, 100000).result == PVR_GPU_SERVICE_FAULT);
        configASSERT(request(PVR_GPU_SERVICE_CLOSE, 100000).result == PVR_GPU_SERVICE_FAULT);
        vTaskDelay(5); configASSERT(get(&calls) == count);
        for (unsigned i=0;i<22;++i) for (unsigned j=0;j<4096;++j) configASSERT(guards[i][j] == 0xa5);
        platform_puts("PASS GPU service: case "); platform_hex(gpu_service_case);
        platform_puts("; opening deadline bounds controller READY and MMU completion; retained ownership\n");
        platform_exit(0);
    }
#ifdef SUNSTONE_GPU_ASYNC_POWER
    if (gpu_service_case == 5 || gpu_service_case == 6) {
        struct pvr_gpu_service_reply response = request(PVR_GPU_SERVICE_OPEN, 50000);
        configASSERT(response.result == PVR_GPU_SERVICE_OK && response.phase == PVR_GPU_SERVICE_ENABLING);
        if (gpu_service_case == 5) {
            /* STATUS is serviced while the domain has not acknowledged power-on. */
            response = request(PVR_GPU_SERVICE_STATUS, 0);
            configASSERT(response.phase == PVR_GPU_SERVICE_ENABLING && response.owns_session);
            configASSERT(request(PVR_GPU_SERVICE_CLOSE, 50000).result == PVR_GPU_SERVICE_BUSY);
        }
        vTaskDelay(80); /* No requests are needed to enforce the deadline. */
        response = request(PVR_GPU_SERVICE_STATUS, 0);
        configASSERT(response.result == PVR_GPU_SERVICE_FAULT && response.owns_session);
        /* The service's opening clock and the power controller share the
         * deadline; whichever reads the clock first reports its expiry. */
        configASSERT(response.error == PVR_GPU_SERVICE_ENABLE ||
            (gpu_service_case == 5 && response.error == PVR_GPU_SERVICE_CLOCK));
        /* In case 5 the power controller fails only by its deadline. */
        configASSERT(gpu_service_case != 5 || response.error != PVR_GPU_SERVICE_ENABLE ||
            (power_controller.phase == A733_GPU_POWER_FAILED &&
             power_controller.error == A733_GPU_POWER_TIMEOUT));
        configASSERT(get(&power_lease) && !get(&published) && !get(&enabled) && !running);
        if (gpu_service_case == 5) configASSERT(get(&power_requested) == 8);
        unsigned count = get(&calls);
        configASSERT(request(PVR_GPU_SERVICE_OPEN, 100000).result == PVR_GPU_SERVICE_FAULT);
        configASSERT(request(PVR_GPU_SERVICE_CLOSE, 100000).result == PVR_GPU_SERVICE_FAULT);
        vTaskDelay(5); configASSERT(get(&calls) == count);
        for (unsigned i=0;i<22;++i) for (unsigned j=0;j<4096;++j) configASSERT(guards[i][j] == 0xa5);
        platform_puts("PASS GPU service: case "); platform_hex(gpu_service_case);
        platform_puts("; asynchronous power failure retains ownership before firmware startup\n");
        platform_exit(0);
    }
#endif
    struct pvr_gpu_service_request r = {PVR_GPU_SERVICE_STATUS, 0};
    struct pvr_gpu_service_reply reply = {.ticket = 42}; uint64_t ticket, ignored = 99;
    configASSERT(!pvr_gpu_service_send(&service, &r, portMAX_DELAY, &ignored));
    configASSERT(pvr_gpu_service_send(&service, &r, 0, &ticket));
    configASSERT(!pvr_gpu_service_collect(&service, ticket, &reply, 0) && reply.ticket == 42);
    configASSERT(!pvr_gpu_service_collect(&service, ticket + 1, &reply, 0));
    configASSERT(!pvr_gpu_service_send(&service, &r, 0, &ignored) && ignored == 99);
    r.operation = PVR_GPU_SERVICE_OPEN;
    configASSERT(pvr_gpu_service_collect(&service, ticket, &reply, 1000));
    configASSERT(reply.phase == PVR_GPU_SERVICE_COLD && !reply.owns_session);
    configASSERT(!pvr_gpu_service_collect(&service, ticket, &reply, 0));
    configASSERT(request((enum pvr_gpu_service_operation)-1, 0).result == PVR_GPU_SERVICE_INVALID);
    configASSERT(request(PVR_GPU_SERVICE_OPEN, 0).result == PVR_GPU_SERVICE_INVALID);
    configASSERT(request(PVR_GPU_SERVICE_CLOSE, 10000).result == PVR_GPU_SERVICE_DENIED);
    configASSERT(request(PVR_GPU_SERVICE_OPEN, 1000000).result == PVR_GPU_SERVICE_OK);
    set(&stage, 1); wait_flag(&peer_done, 1);
    configASSERT(wait_phase(PVR_GPU_SERVICE_READY).owns_session);
    configASSERT(get(&mmu_flushes) == 1 && service.flush.phase == PVR_GPU_FLUSH_COMPLETE &&
                 service.flush.executed_after != service.flush.executed_before);
    if (gpu_service_case == 1) {
        /* Firmware model publishes one known event. Worker polls without a
         * request; release/acquire on the cursor makes payload publication safe. */
        unsigned char *command = resource(PVR_FW_EVENTS);
        put(command, 4, PVR_CCB_MAGIC | 101); put(command + 8, 4, 0x1234);
        __atomic_store_n((uint32_t *)resource(PVR_FW_EVENT_CONTROL), 1, __ATOMIC_RELEASE);
        wait_flag(&handled, 1);
        /* Statistics events update the service counters without reaching the
         * platform handler; the session remains ready. */
        for (unsigned i = 1; i <= PVR_GPU_SERVICE_STATISTICS; ++i) publish_statistic(i, i + 2);
        publish_statistic(1, UINT32_MAX); /* A negative change of one. */
        wait_statistic(1, 2);
        for (unsigned i = 2; i <= PVR_GPU_SERVICE_STATISTICS; ++i) wait_statistic(i, i + 2);
        configASSERT(get(&handled) == 1 && request(PVR_GPU_SERVICE_STATUS, 0).phase == PVR_GPU_SERVICE_READY);
        configASSERT(request(PVR_GPU_SERVICE_CLOSE, 1000000).result == PVR_GPU_SERVICE_OK);
        configASSERT(!wait_phase(PVR_GPU_SERVICE_STOPPED).owns_session);
        configASSERT(get(&isolated) == 1); set(&stage, 2); wait_flag(&peer_done, 2);
        configASSERT(get(&isolated) == 2 && get(&published) == 2);
        /* Pacing: startup, an idle ready session without interrupt delivery,
         * and shutdown, observed without requests that would wake the worker. */
        uint32_t active = get(&active_ticks), waits = lifecycle_timed_waits();
        configASSERT(request(PVR_GPU_SERVICE_OPEN, 1000000).result == PVR_GPU_SERVICE_OK);
        metric("open-ticks", observe_phase(PVR_GPU_SERVICE_READY));
        /* The model answers every hardware wait at once, so start and stop
         * need no timed waits, except that with asynchronous power the GPU
         * reads the GPU_TOP row's answer at its next poll: one timed wait. */
        uint32_t measured = get(&active_ticks) - active;
        metric("open-active-ticks", measured);
        measured = lifecycle_timed_waits() - waits;
#ifdef SUNSTONE_GPU_ASYNC_POWER
        metric("open-timed-waits", measured); configASSERT(measured == 1);
#else
        metric("open-timed-waits", measured); configASSERT(measured == 0);
#endif
        vTaskDelay(2); active = get(&active_ticks); uint32_t expired = ready_expiries();
        vTaskDelay(200);
        measured = get(&active_ticks) - active;
        metric("idle-active-ticks-per-200", measured);
        /* Without interrupt callbacks the idle session wakes every
         * IDLE_POLL_US; the window can split one period. */
        measured = ready_expiries() - expired;
        metric("idle-expired-waits-per-200", measured);
        configASSERT(measured + 1 >= 200000 / PVR_GPU_SERVICE_IDLE_POLL_US &&
                     measured <= 200000 / PVR_GPU_SERVICE_IDLE_POLL_US + 1);
        active = get(&active_ticks); waits = lifecycle_timed_waits();
        configASSERT(request(PVR_GPU_SERVICE_CLOSE, 1000000).result == PVR_GPU_SERVICE_OK);
        metric("close-ticks", observe_phase(PVR_GPU_SERVICE_STOPPED));
        measured = get(&active_ticks) - active;
        metric("close-active-ticks", measured);
        measured = lifecycle_timed_waits() - waits;
        metric("close-timed-waits", measured); configASSERT(measured == 0);
        metric("longest-yield-us", __atomic_load_n(&service.longest_yield_us, __ATOMIC_ACQUIRE));
        metric("yield-blocks", __atomic_load_n(&service.yield_blocks, __ATOMIC_ACQUIRE));
        configASSERT(get(&isolated) == 3 && get(&published) == 3);
        set(&fault_mode, 1);
        configASSERT(request(PVR_GPU_SERVICE_OPEN, 100000).result == PVR_GPU_SERVICE_OK);
        vTaskDelay(150); /* Startup expires autonomously without STATUS requests. */
    } else if (gpu_service_case == 2) {
        set(&fault_mode, 2);
        configASSERT(request(PVR_GPU_SERVICE_CLOSE, 20000).result == PVR_GPU_SERVICE_OK);
        vTaskDelay(50); /* Missing power acknowledgment expires without a client. */
    } else {
        configASSERT(gpu_service_case == 3
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
            || gpu_service_case == 4
#endif
        );
        /* Without interrupt delivery an idle ready worker notices the control
         * failure at its next idle wake-up. */
        set(&fault_mode, gpu_service_case); vTaskDelay(PVR_GPU_SERVICE_IDLE_POLL_US / 1000 + 10);
    }
    reply = request(PVR_GPU_SERVICE_STATUS, 0);
    configASSERT(reply.result == PVR_GPU_SERVICE_FAULT && reply.phase == PVR_GPU_SERVICE_FAILED && reply.owns_session);
    configASSERT(reply.error == (gpu_service_case == 1 ? PVR_GPU_SERVICE_START :
        gpu_service_case == 2 ? PVR_GPU_SERVICE_STOP : PVR_GPU_SERVICE_CONTROL));
    uint32_t count = get(&calls);
    configASSERT(request(PVR_GPU_SERVICE_CLOSE, 100000).result == PVR_GPU_SERVICE_FAULT);
    configASSERT(request(PVR_GPU_SERVICE_OPEN, 100000).result == PVR_GPU_SERVICE_FAULT);
    vTaskDelay(5); configASSERT(count == get(&calls));
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    configASSERT(memory.phase == (gpu_service_case == 4 ? A733_GPU_MEMORY_FAILED : A733_GPU_MEMORY_PUBLISHED));
#endif
    for (unsigned i=0;i<22;++i) for (unsigned j=0;j<4096;++j) configASSERT(guards[i][j] == 0xa5);
    configASSERT(get(&cores) == 3);
    platform_puts("PASS GPU service: case "); platform_hex(gpu_service_case);
    platform_puts("; EL0 ownership, EL1t worker, prepared firmware lifecycle, retained fault, intact guards\n");
    platform_exit(0);
}
void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{ (void)task; platform_panic(name, 0); }
void kernel_main(void)
{
    static PVR_GPU_SERVICE_TABLE(service_table, 9);
    platform_init(); memset(arena, 0xa5, sizeof(arena));
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    uint64_t ttbr;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));
    uint64_t *root = (void *)(uintptr_t)(ttbr & UINT64_C(0x000ffffffffff000));
    fixture_level2 = (void *)(uintptr_t)(root[1] & UINT64_C(0x000ffffffffff000));
    memset((void *)(uintptr_t)0x46000000, 0xa5, 0x200000);
#endif
    char move[8] = "abcdefg";
    configASSERT(memmove(move + 1, move, 6) == move + 1 && !memcmp(move, "aabcdef", 8));
    configASSERT(memmove(move, move + 1, 6) == move && !memcmp(move, "abcdeff", 8));
    configASSERT(memmove(move, move, 8) == move && memmove(move, move + 1, 0) == move);
    config.firmware = gpu_firmware; config.firmware_bytes = (size_t)(gpu_firmware_end - gpu_firmware);
    config.state = (struct pvr_fw_state_config){.bvnc = PVR_FW_A733_BVNC, .gpu_clock_hz = 123456789,
        .clusters = 1, .slc_kilobytes = 16};
    config.queue = (struct pvr_ccb_ops){read_mem, write_mem, barrier, kick};
    config.start = (struct pvr_gpu_start_ops){now, read_reg, write_reg, started, publish};
    config.control = (struct pvr_gpu_control_ops){now, irq_read, irq_write, compat, event};
    config.executed = executed; config.flush_mmu = 1;
    config.stop = (struct pvr_gpu_stop_ops){now, read_reg, write_reg, sync_write, sync_read, isolate,NULL};
    config.enable = enable; config.context = &config;
#ifdef SUNSTONE_GPU_ASYNC_POWER
    config.state.gpu_clock_hz = A733_GPU_INITIAL_HZ;
    config.enable = NULL; config.power = (struct pvr_gpu_service_enable_ops){enable_begin, enable_poll};
    power_registers[A733_GPU_CCU][0x5c0/4] = 1u << 7;
    power_registers[A733_GPU_CCU][0x5e0/4] = 1u << 16;
    power_registers[A733_GPU_R_CCU][0x1ac/4] = 1;
    const struct a733_gpu_power_ops power_ops = {now, power_acquire, power_release,
                                               power_read, power_update};
    configASSERT(a733_gpu_power_init(&power_controller, &power_ops, &config));
    power_controller.row = (struct a733_power_domain_row){
        .domains = (struct a733_power_domains *)(void *)power_registers, .notify = power_notify, .domain = 5};
#endif
    unsigned byte = 0, page = 0;
    for (unsigned i=0;i<22;++i) {
        unsigned n = i < 2 ? (i ? 20480 : 102400) : i == 2 ? 16384 :
            pvr_fw_state_layout((enum pvr_fw_resource)(i - 3))->allocation_bytes;
        struct pvr_mips_buffer *b = i < 3 ? &config.firmware_buffers[i] : &config.resources[i - 3];
        unsigned char *cpu = arena + byte;
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
        if (i >= 3) cpu = (void *)(uintptr_t)(0x46000000 + byte);
#endif
        *b = (struct pvr_mips_buffer){{cpu, n}, pages + page, n/4096};
        for (unsigned p=0;p<n/4096;++p) pages[page++] = (uintptr_t)(cpu + p*4096);
        guards[i] = cpu + n; byte += n + 4096;
    }
    configASSERT(page == 79 && byte == sizeof(arena));
    struct pvr_mips_buffer saved = config.resources[0];
    config.resources[0].storage.cpu = config.firmware_buffers[0].storage.cpu;
    configASSERT(!pvr_gpu_service_init(&service, &config, 4, 1, &service_table, sizeof(service_table)) && !service.initialized && !get(&calls));
    config.resources[0] = saved;
    uint64_t pa = pages[34]; pages[34] = pages[0];
    configASSERT(!pvr_gpu_service_init(&service, &config, 4, 1, &service_table, sizeof(service_table)) && !service.initialized && !get(&calls));
    pages[34] = pa;
#ifdef SUNSTONE_GPU_ASYNC_POWER
    config.enable = enable;
    configASSERT(!pvr_gpu_service_init(&service, &config, 4, 1, &service_table, sizeof(service_table)) && !service.initialized && !get(&calls));
    config.enable = NULL; config.power.poll = NULL;
    configASSERT(!pvr_gpu_service_init(&service, &config, 4, 1, &service_table, sizeof(service_table)) && !service.initialized && !get(&calls));
    config.power.poll = enable_poll;
#endif
#ifdef SUNSTONE_GPU_NATIVE_MEMORY
    /* Cached shared memory, wrong PA, read-only NC and absent mappings must be
     * refused before any resource or adapter mutation. */
    const uintptr_t invalid_cpu[] = {(uintptr_t)arena + 0x60000, (uintptr_t)saved.storage.cpu,
                                     0x47000000, 0x48000000};
    for (unsigned i = 0; i < 4; ++i) {
        config.resources[0].storage.cpu = (void *)invalid_cpu[i];
        pages[34] = i == 1 ? pa + 4096 : invalid_cpu[i];
        configASSERT(!a733_gpu_memory_init(&refused, config.firmware_buffers, config.resources));
        for (unsigned j = 0; j < sizeof(refused); ++j) configASSERT(!((unsigned char *)&refused)[j]);
    }
    config.resources[0] = saved; pages[34] = pa;
    configASSERT(a733_gpu_memory_init(&memory, config.firmware_buffers, config.resources));
    configASSERT(memory.phase == A733_GPU_MEMORY_OFFLINE);
#endif
    configASSERT(!pvr_gpu_service_init(&service, &config, 4, 1, &service_table, sizeof(service_table) - 1));
    configASSERT(pvr_gpu_service_init(&service, &config, 4, 1, &service_table, sizeof(service_table)) && !get(&calls));
    configASSERT(service.client_count == 9 && uxQueueSpacesAvailable(service.requests) == PVR_GPU_SERVICE_REQUESTS(9));
    TaskHandle_t a = xTaskCreateStaticAffinitySet(owner, "owner", 4096, NULL, 5, stacks[0], &tasks[0], 1);
    TaskHandle_t b = xTaskCreateStaticAffinitySet(peer, "peer", 4096, NULL, 5, stacks[1], &tasks[1], 2);
    configASSERT(a && b && !pvr_gpu_service_bind(&service, 0, service.worker));
    configASSERT(pvr_gpu_service_bind(&service, 0, a) && !pvr_gpu_service_bind(&service, 1, a));
    /* The last of nine distinct privileged tasks exercises the usual request
     * and reply path as the peer. The others stay suspended in this fixture. */
    static StaticTask_t idle_tasks[7];
    static StackType_t idle_stacks[7][configMINIMAL_STACK_SIZE];
    for (unsigned i = 0; i < 7; ++i) {
        TaskHandle_t t = xTaskCreateStaticAffinitySet(peer, "idle client", configMINIMAL_STACK_SIZE,
            NULL, 1, idle_stacks[i], &idle_tasks[i], 1);
        configASSERT(t && pvr_gpu_service_bind(&service, 1 + i, t));
        vTaskSuspend(t);
    }
    configASSERT(pvr_gpu_service_bind(&service, 8, b) && !pvr_gpu_service_bind(&service, 9, b));
    configASSERT(xTaskCreateStaticAffinitySet(supervisor, "supervisor", 4096, NULL, 6, stacks[2], &tasks[2], 2));
    vTaskStartScheduler(); platform_panic("scheduler returned", 0);
}
