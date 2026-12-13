/* SPDX-License-Identifier: GPL-2.0-only */
/* The non-cacheable allocation load (nc.h). */
#include "nc.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_app.h"
#include "sunstone_latency.h"
#include <stdatomic.h>
#include <stddef.h>

static struct latency_nc_report report;
static void *held[LATENCY_NC_MAX_CHUNKS];
static StaticTask_t nc_state;
static StackType_t nc_stack[1024];
static TaskHandle_t nc_task;
static atomic_uint stop_requested, finished;

static void nc_worker(void *unused)
{
    (void)unused;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    report.started = ss_latency_now();
    while (!atomic_load_explicit(&stop_requested, memory_order_acquire)) {
        if (report.acquired == LATENCY_NC_MAX_CHUNKS) {
            report.hit_limit = 1;
            vTaskDelay(1);
            continue;
        }
        void *base;
        const uint64_t begin = ss_latency_now();
        const int status = ss_memory_acquire(LATENCY_NC_CHUNK_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_UNCACHED, &base);
        const uint64_t ticks = ss_latency_now() - begin;
        if (status != SS_MEMORY_OK) ss_fail_value(LATENCY_NC_FAIL_ACQUIRE, (uint32_t)-status);
        if (!report.acquired) report.first_base = (uintptr_t)base;
        report.last_base = (uintptr_t)base;
        held[report.acquired++] = base;
        report.acquire_ticks_sum += ticks;
        if (ticks > report.acquire_ticks_max) report.acquire_ticks_max = ticks;
    }
    report.stopped = ss_latency_now();
    for (uint64_t i = 0; i < report.acquired; ++i) {
        const uint64_t begin = ss_latency_now();
        const int status = ss_memory_release(held[i]);
        const uint64_t ticks = ss_latency_now() - begin;
        if (status != SS_MEMORY_OK) ss_fail_value(LATENCY_NC_FAIL_RELEASE, (uint32_t)-status);
        ++report.released;
        report.release_ticks_sum += ticks;
        if (ticks > report.release_ticks_max) report.release_ticks_max = ticks;
    }
    atomic_store_explicit(&finished, 1, memory_order_release);
    for (;;) vTaskDelay(1000);
}
void latency_nc_init(void)
{
    nc_task = ss_task_create_static_affinity_set(nc_worker, "latency-nc", sizeof nc_stack / sizeof nc_stack[0], NULL, 1, nc_stack,
                                                 &nc_state, 1U << LATENCY_NC_CORE);
    configASSERT(nc_task);
}
void latency_nc_start(void) { xTaskNotifyGive(nc_task); }
void latency_nc_stop(void) { atomic_store_explicit(&stop_requested, 1, memory_order_release); }
int latency_nc_done(void) { return atomic_load_explicit(&finished, memory_order_acquire); }
void latency_nc_setup(struct latency_nc_report *out)
{
    if (!report.acquired) ss_fail_value(LATENCY_NC_FAIL_NONE, 0);
    report.magic = LATENCY_NC_MAGIC; report.version = LATENCY_NC_VERSION; report.bytes = sizeof report;
    report.chunk_bytes = LATENCY_NC_CHUNK_BYTES; report.max_chunks = LATENCY_NC_MAX_CHUNKS; report.core = LATENCY_NC_CORE;
    report.complete = 1;
    *out = report;
}
