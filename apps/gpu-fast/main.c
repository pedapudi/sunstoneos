/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "gpu_queue.h"
#include "gpu_queue_dispatch_probe.h"
#include "../queue-add/program.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

void gpu_fast_main(const struct ss_grant *grant);
void gpu_fast_init(void);
#define GPU_FAST_REGION_CONFIG 0u

#define SAMPLES 10000u
#define WARMUP 64u
enum {
    PIPELINE_DEPTH = 4,
    BATCH_SMALL = 8,
    BATCH_LARGE = 64,
    BATCH_LARGE_JOBS = 9984, /* 156 * 64 */
    VERIFY_BATCH = 8,
    VERIFY_ELEMENTS = 65,
    VERIFY_STRIDE = 1024
};
enum dispatch_mode { ORDINARY_WARM, TIMED_WARM, TIMED_IDLE, TIMED_SWITCH, DISPATCH_MODES };
enum { DISPATCH_SAMPLES = 32 };
struct bench_input { uint32_t magic, jobs, payload_cache, flags; };
struct dispatch_sample {
    uint64_t previous_completion, submit, submit_return, irq_counter, wake_counter, completion;
    struct gpu_queue_dispatch_probe probe;
};
struct dispatch_result {
    uint32_t magic, version, payload_cache, samples, frequency, warmup, verified_jobs, verified_words;
    struct dispatch_sample data[DISPATCH_MODES][DISPATCH_SAMPLES];
};
_Static_assert(sizeof(struct dispatch_sample) == 256 && sizeof(struct dispatch_result) == 32800,
    "GPU dispatch result");
struct bench_result {
    uint32_t magic, version, payload_cache, jobs, frequency, serial_jobs, pipeline_jobs, irq_samples;
    uint32_t rtt[3], submit[3], irq_wait[3];
    uint32_t pipeline_ticks, pipeline_submit_ticks, depth, warmup, wake[3];
    uint32_t submit_to_irq[3], batch8_jobs, batch8_ticks, batch8_submit_ticks;
    uint32_t verified_jobs, verified_words;
    uint32_t batch64_jobs, batch64_ticks, batch64_submit_ticks, priority;
    uint32_t reserved[4];
};
_Static_assert(sizeof(struct bench_result) == 160, "benchmark result");

static uint64_t counter(void)
{ uint64_t value; __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(value) :: "memory"); return value; }
static void sift(uint32_t *a, unsigned root, unsigned n)
{
    for (;;) {
        unsigned child = 2 * root + 1;
        if (child >= n) return;
        if (child + 1 < n && a[child] < a[child + 1]) ++child;
        if (a[root] >= a[child]) return;
        uint32_t v = a[root]; a[root] = a[child]; a[child] = v; root = child;
    }
}
static void distribution(uint32_t *a, unsigned n, uint32_t out[3])
{
    for (unsigned i = n / 2; i; i--) sift(a, i - 1, n);
    for (unsigned i = n; i > 1; i--) { uint32_t v = a[0]; a[0] = a[i - 1]; a[i - 1] = v; sift(a, 0, i - 1); }
    out[0] = a[(n + 1) / 2 - 1]; out[1] = a[(99 * n + 99) / 100 - 1]; out[2] = a[n - 1];
}
static int submit_ready(struct gpu_queue_context context, const struct gpu_queue_job *job)
{
    TickType_t began = xTaskGetTickCount();
    int r;
    while ((r = gpu_queue_submit(context, job)) == GPU_QUEUE_PARKED || r == GPU_QUEUE_BUSY) {
        if (ss_live() < 0 || xTaskGetTickCount() - began >= 500) return r;
        ss_progress(); vTaskDelay(1);
    }
    return r;
}
static void pipeline_single(struct gpu_queue_context context, const struct gpu_queue_job *prototype,
    unsigned count, uint32_t *sequence, uint32_t *completed, uint32_t *ticks, uint32_t *submit_ticks)
{
    const unsigned first = *sequence + 1;
    unsigned queued = 0;
    uint64_t began = counter(), cpu = 0;
    while (queued < PIPELINE_DEPTH) {
        struct gpu_queue_job job = *prototype;
        job.sequence = ++*sequence;
        uint64_t s = counter();
        int r = gpu_queue_submit(context, &job);
        cpu += counter() - s;
        if (r != GPU_QUEUE_OK) ss_fail_value(7, r);
        ++queued;
    }
    while (*completed < count) {
        struct gpu_queue_record record;
        if (gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) != GPU_QUEUE_OK ||
            record.sequence != first + *completed) ss_fail(8);
        ++*completed;
        if (queued < count) {
            struct gpu_queue_job job = *prototype;
            job.sequence = ++*sequence;
            uint64_t s = counter();
            int r = gpu_queue_submit(context, &job);
            cpu += counter() - s;
            if (r != GPU_QUEUE_OK) ss_fail_value(7, r);
            ++queued;
        }
        if (!(*completed & 127)) ss_progress();
    }
    uint64_t elapsed = counter() - began;
    if (elapsed > UINT32_MAX || cpu > UINT32_MAX) ss_fail(9);
    *ticks = (uint32_t)elapsed;
    *submit_ticks = (uint32_t)cpu;
}
static void run_batched(struct gpu_queue_context context, const struct gpu_queue_job *prototype,
    unsigned total_jobs, unsigned width, uint32_t *sequence, uint32_t *completed,
    uint32_t *ticks, uint32_t *submit_ticks)
{
    static struct gpu_queue_job jobs[BATCH_LARGE];
    static struct gpu_queue_fence fences[BATCH_LARGE];
    if (width > BATCH_LARGE || (total_jobs % width)) ss_fail(7);
    const unsigned first = *sequence + 1;
    uint64_t began = counter(), cpu = 0;
    while (*completed < total_jobs) {
        for (unsigned i = 0; i < width; ++i) {
            jobs[i] = *prototype;
            jobs[i].sequence = ++*sequence;
        }
        uint32_t accepted = 0;
        uint64_t s = counter();
        int r = gpu_queue_submit_batch(context, jobs, width, fences, &accepted);
        cpu += counter() - s;
        if (r != GPU_QUEUE_OK || accepted != width) ss_fail_value(7, r);
        for (unsigned i = 0; i < width; ++i) {
            struct gpu_queue_record record;
            if (gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) != GPU_QUEUE_OK ||
                record.sequence != first + *completed) ss_fail(8);
            ++*completed;
        }
        if (!(*completed & 127)) ss_progress();
    }
    uint64_t elapsed = counter() - began;
    if (elapsed > UINT32_MAX || cpu > UINT32_MAX) ss_fail(9);
    *ticks = (uint32_t)elapsed;
    *submit_ticks = (uint32_t)cpu;
}
static void verify_batch(struct gpu_queue_context context, void *input, const void *output,
    uint32_t sequence, unsigned width, uint32_t *verified_jobs, uint32_t *verified_words)
{
    static struct gpu_queue_job jobs[VERIFY_BATCH];
    static struct gpu_queue_fence fences[VERIFY_BATCH];
    if (width > VERIFY_BATCH) ss_fail(11);
    for (unsigned j = 0; j < width; ++j) {
        const uint32_t offset = j * VERIFY_STRIDE;
        uint32_t *words = (void *)((unsigned char *)input + offset);
        for (unsigned i = 0; i < VERIFY_ELEMENTS; ++i) {
            words[i] = UINT32_MAX - 3 * i;
            words[VERIFY_ELEMENTS + i] = 7 * i + 9 + j;
        }
        jobs[j] = (struct gpu_queue_job) {
            .sequence = sequence + j + 1, .bindings = 2, .argument_bytes = sizeof(uint32_t),
            .groups = {(VERIFY_ELEMENTS + gpu_queue_program.local_size[0] - 1) / gpu_queue_program.local_size[0], 1, 1},
            .binding = {{.lease = 0, .address = offset, .sync_offset = offset, .sync_bytes = VERIFY_ELEMENTS * 4},
                        {.lease = 1, .address = offset, .sync_offset = offset, .sync_bytes = VERIFY_ELEMENTS * 8}},
            .arguments = {VERIFY_ELEMENTS},
        };
    }
    uint32_t accepted = 0;
    if (gpu_queue_submit_batch(context, jobs, width, fences, &accepted) != GPU_QUEUE_OK ||
        accepted != width) ss_fail(11);
    for (unsigned j = width; j-- > 0;) {
        struct gpu_queue_record record;
        if (gpu_queue_wait_fence(fences[j], &record, GPU_QUEUE_WAIT_FOREVER) != GPU_QUEUE_OK ||
            record.sequence != jobs[j].sequence) ss_fail(12);
        const volatile uint32_t *words = (const void *)((const unsigned char *)output + j * VERIFY_STRIDE);
        for (unsigned i = 0; i < VERIFY_ELEMENTS; ++i) {
            if (words[i] != 4 * i + 8 + j) ss_fail_value(13, i);
            ++*verified_words;
        }
        ++*verified_jobs;
    }
}
static void measure_dispatch(struct gpu_queue_context primary, const struct gpu_queue_context_config *config,
    struct gpu_queue_job prototype, const struct bench_input *input, uint32_t frequency, void *inout,
    void *input_words, void *output_words)
{
    struct gpu_queue_context context[2] = {primary};
    if (gpu_queue_context_create(config, 4000, &context[1], NULL) != GPU_QUEUE_OK) ss_fail(14);

    struct dispatch_result *result = inout;
    memset(result, 0, sizeof(*result));
    result->magic = input->magic;
    result->version = 5;
    result->payload_cache = input->payload_cache;
    result->frequency = frequency;
    result->samples = DISPATCH_SAMPLES;
    struct gpu_queue_record record;
    uint32_t sequence = 0;
    for (unsigned i = 0; i < WARMUP; ++i) {
        const struct gpu_queue_context c = context[(i + 1) & 1];
        prototype.sequence = ++sequence;
        if (submit_ready(c, &prototype) != GPU_QUEUE_OK || gpu_queue_wait(c, &record, 1000) != GPU_QUEUE_OK ||
            record.sequence != sequence) ss_fail(15);
        ++result->warmup;
    }
    uint64_t previous_completion = counter();
    for (unsigned mode = 0; mode < DISPATCH_MODES; ++mode) {
        for (unsigned i = 0; i < DISPATCH_SAMPLES; ++i) {
            const unsigned c = mode == TIMED_SWITCH ? (i + 1) & 1 : 0;
            struct dispatch_sample *sample = &result->data[mode][i];
            struct gpu_queue_fence fence;
            if (mode == TIMED_IDLE) vTaskDelay(pdMS_TO_TICKS(2));
            sample->previous_completion = previous_completion;
            prototype.sequence = ++sequence;
            const TickType_t began = xTaskGetTickCount();
            int r;
            do {
                sample->submit = counter();
                r = mode == ORDINARY_WARM ? gpu_queue_submit_fence(context[c], &prototype, &fence) :
                    gpu_queue_submit_probe(context[c], &prototype, &fence, &sample->probe);
                sample->submit_return = counter();
                if (r != GPU_QUEUE_BUSY && r != GPU_QUEUE_PARKED) break;
                ss_progress();
                vTaskDelay(1);
            } while (ss_live() >= 0 && xTaskGetTickCount() - began < pdMS_TO_TICKS(500));
            if (r != GPU_QUEUE_OK) ss_fail_value(16, r);
            if (gpu_queue_wait_fence(fence, &record, pdMS_TO_TICKS(1000)) != GPU_QUEUE_OK ||
                record.sequence != sequence) ss_fail(17);
            previous_completion = sample->completion = counter();
            sample->irq_counter = gpu_queue_last_irq_counter(context[c]);
            sample->wake_counter = gpu_queue_last_wake_counter(context[c]);
            ss_progress();
        }
    }
    if (gpu_queue_context_destroy(context[1], 4000) != GPU_QUEUE_OK) ss_fail(18);

    verify_batch(primary, input_words, output_words, sequence, VERIFY_BATCH,
        &result->verified_jobs, &result->verified_words);
    if (gpu_queue_close(primary, 4000) != GPU_QUEUE_OK) ss_fail(10);
    ss_finish(result, sizeof(*result));
}

void gpu_fast_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}
void gpu_fast_main(const struct ss_grant *grant)
{
    if (grant->region_count != 1 || grant->regions[GPU_FAST_REGION_CONFIG].bytes != sizeof(struct bench_input)) ss_fail(1);
    /* The CPU fills the input, which the GPU reads; the GPU writes the output, which the CPU only reads; the samples are the CPU's. */
    void *in, *out, *taken;
    if (ss_memory_acquire(16384, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &in) != SS_MEMORY_OK ||
        ss_memory_acquire(16384, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &out) != SS_MEMORY_OK ||
        ss_memory_acquire(262144, SS_MEMORY_READ | SS_MEMORY_WRITE, &taken) != SS_MEMORY_OK) ss_fail(1);
    struct bench_input input;
    memcpy(&input, grant->regions[GPU_FAST_REGION_CONFIG].base, sizeof(input));
    const unsigned dispatch = input.flags & 1u;
    const unsigned high_prio = (input.flags >> 1) & 1u;
    if (input.magic != UINT32_C(0x31464750) || input.payload_cache > GPU_QUEUE_PAYLOAD_UNCACHED ||
        (input.flags & ~3u) ||
        (dispatch ? input.jobs != DISPATCH_SAMPLES : (input.jobs && input.jobs != SAMPLES)))
        ss_fail(2);
    uint64_t frequency;
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(frequency));
    const uint32_t priority = high_prio ? GPU_QUEUE_PRIORITY_HIGH : GPU_QUEUE_PRIORITY_NORMAL;
    struct bench_result result = {.magic = input.magic, .version = 5, .payload_cache = input.payload_cache,
        .jobs = input.jobs, .frequency = (uint32_t)frequency, .priority = priority};
    const struct gpu_queue_context_config config = {.job_us = 200000, .program = &gpu_queue_program,
        .outstanding_jobs = dispatch ? VERIFY_BATCH : BATCH_LARGE,
        .lease_count = 2, .lease = {{.address = (uintptr_t)out}, {.address = (uintptr_t)in}},
        .priority = priority, .payload_cache = input.payload_cache};
    struct gpu_queue_context context;
    struct gpu_queue_lease_info leases[2];
    ss_progress();
    if (gpu_queue_context_create(&config, 4000, &context, leases) != GPU_QUEUE_OK) ss_fail(3);
    /* The existing vector-add shader receives count zero. Its ordinary
     * argument DMA still executes, and every lane exits before data access.
     * Both pointers select the read-only GPU lease; no output maintenance is
     * necessary for this empty workload. */
    struct gpu_queue_job job = {.bindings = 2, .argument_bytes = 4, .groups = {1, 1, 1},
        .binding = {{.lease = 1}, {.lease = 1}}};
    if (dispatch) {
        measure_dispatch(context, &config, job, &input, (uint32_t)frequency, taken, in, out);
        return;
    }
    uint32_t sequence = 0;
    struct gpu_queue_record record;
    if (input.jobs) {
        for (unsigned i = 0; i < WARMUP; ++i) {
            job.sequence = ++sequence;
            if (submit_ready(context, &job) != GPU_QUEUE_OK || gpu_queue_wait(context, &record, 1000) != GPU_QUEUE_OK ||
                record.sequence != sequence) ss_fail(4);
        }
        result.warmup = WARMUP;
        uint32_t *rtt = taken, *submit = rtt + SAMPLES, *irq = submit + SAMPLES, *wake = irq + SAMPLES;
        uint32_t *submit_to_irq = wake + SAMPLES;
        uint32_t wake_samples = 0;
        for (unsigned i = 0; i < input.jobs; ++i) {
            job.sequence = ++sequence;
            uint64_t began = counter();
            int r = gpu_queue_submit(context, &job);
            uint64_t kicked = counter();
            if (r != GPU_QUEUE_OK) ss_fail(0x100u | (unsigned)r);
            if (gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) != GPU_QUEUE_OK || record.sequence != sequence) ss_fail(5);
            uint64_t end = counter(), interrupt = gpu_queue_last_irq_counter(context);
            uint64_t resumed = gpu_queue_last_wake_counter(context);
            if (end - began > UINT32_MAX || kicked - began > UINT32_MAX || (interrupt && (end < interrupt || end - interrupt > UINT32_MAX))) ss_fail(6);
            rtt[i] = (uint32_t)(end - began); submit[i] = (uint32_t)(kicked - began);
            if (interrupt) {
                irq[result.irq_samples] = (uint32_t)(end - interrupt);
                /* IRQ may arrive before the measured submit return. */
                submit_to_irq[result.irq_samples] = interrupt > kicked ? (uint32_t)(interrupt - kicked) : 0;
                ++result.irq_samples;
            }
            if (interrupt && resumed >= interrupt && resumed <= end) wake[wake_samples++] = (uint32_t)(resumed - interrupt);
            ++result.serial_jobs;
            if (!(i & 127)) ss_progress();
        }
        distribution(rtt, SAMPLES, result.rtt); distribution(submit, SAMPLES, result.submit);
        if (result.irq_samples) {
            distribution(irq, result.irq_samples, result.irq_wait);
            distribution(submit_to_irq, result.irq_samples, result.submit_to_irq);
        }
        if (wake_samples) distribution(wake, wake_samples, result.wake);
        result.irq_samples |= wake_samples << 16;
        result.depth = PIPELINE_DEPTH;
        pipeline_single(context, &job, input.jobs, &sequence, &result.pipeline_jobs,
            &result.pipeline_ticks, &result.pipeline_submit_ticks);
        run_batched(context, &job, input.jobs, BATCH_SMALL, &sequence, &result.batch8_jobs,
            &result.batch8_ticks, &result.batch8_submit_ticks);
        run_batched(context, &job, BATCH_LARGE_JOBS, BATCH_LARGE, &sequence, &result.batch64_jobs,
            &result.batch64_ticks, &result.batch64_submit_ticks);
        verify_batch(context, in, out, sequence, VERIFY_BATCH, &result.verified_jobs, &result.verified_words);
    }
    ss_progress();
    if (gpu_queue_close(context, 4000) != GPU_QUEUE_OK) ss_fail(10);
    ss_finish(&result, sizeof(result));
}
