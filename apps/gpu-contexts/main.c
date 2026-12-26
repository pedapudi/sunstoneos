/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "gpu_queue.h"
#ifdef GPU_CONTEXTS_WRITEBACK
#include "program.h"
#else
#include "../queue-add/program.h"
#endif
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

enum { ELEMENTS = 65, STRIDE = 1024, JOB_US = 200000 };
#ifdef GPU_CONTEXTS_WRITEBACK
enum { PROBE_ROUNDS = 1 << 19, RESULT_VERSION = 3, JOBS = 5 };
#else
enum { PROBE_ROUNDS = 0, RESULT_VERSION = 4, JOBS = 11 };
#endif
#define WAIT_TICKS pdMS_TO_TICKS(1000)

struct contexts_result {
    uint32_t magic, version, jobs, primary, secondary, recreated, overlapping, stale;
    uint32_t sums[JOBS], kick_to_done_us[JOBS];
#ifndef GPU_CONTEXTS_WRITEBACK
    uint32_t submit_us[2];
#endif
};
_Static_assert(sizeof(struct contexts_result) == (PROBE_ROUNDS ? 72 : 128), "raw context result size");

static void expect(int actual, int expected, unsigned step)
{
    if (actual != expected) ss_fail_value(step, actual);
    ss_progress();
}

static struct gpu_queue_job vector_job(unsigned sequence, unsigned offset)
{
    const unsigned lanes = gpu_queue_program.local_size[0];
    struct gpu_queue_job job = {
        .sequence = sequence, .bindings = 2, .argument_bytes = sizeof(uint32_t),
        .groups = {(ELEMENTS + lanes - 1) / lanes, 1, 1},
        .binding = {{.lease = 0, .address = offset, .sync_offset = offset, .sync_bytes = ELEMENTS * 4},
                    {.lease = 1, .address = offset, .sync_offset = offset, .sync_bytes = ELEMENTS * 8}}
    };
    job.arguments[0] = ELEMENTS;
    return job;
}

static void fill(unsigned char *input, const struct gpu_queue_job *job)
{
    uint32_t *words = (void *)(input + job->binding[1].address);
    for (unsigned i = 0; i < ELEMENTS; ++i) {
        words[i] = UINT32_MAX - 3u * i;
        words[ELEMENTS + i] = 7u * i + 9u + job->sequence;
    }
}

static int submit_ready(struct gpu_queue_context context, const struct gpu_queue_job *jobs,
                        unsigned count, struct gpu_queue_fence *fences)
{
    const TickType_t began = xTaskGetTickCount();
    for (;;) {
        uint32_t accepted;
        const int result = gpu_queue_submit_batch(context, jobs, count, fences, &accepted);
        if (result == GPU_QUEUE_OK)
            return accepted == count ? GPU_QUEUE_OK : GPU_QUEUE_FAULT;
        if (accepted || (result != GPU_QUEUE_BUSY && result != GPU_QUEUE_PARKED) ||
            xTaskGetTickCount() - began >= WAIT_TICKS)
            return result;
        ss_progress();
        vTaskDelay(1);
    }
}

static void collect(struct gpu_queue_fence fence, const struct gpu_queue_job *job, const unsigned char *output,
                    struct contexts_result *result, unsigned index, unsigned rounds)
{
    struct gpu_queue_record record;
    expect(gpu_queue_wait_fence(fence, &record, WAIT_TICKS), GPU_QUEUE_OK, 9 + index);
    if (record.result != GPU_QUEUE_OK || record.sequence != job->sequence) ss_fail(12);
    const volatile uint32_t *words = (const void *)(output + job->binding[0].address);
    for (unsigned i = 0; i < ELEMENTS; ++i) {
        uint32_t expected = 4u * i + 8u + job->sequence;
        for (unsigned r = 0; r < rounds; ++r) {
            expected ^= UINT32_C(0x9e3779b9);
            expected = (expected << 5) | (expected >> 27);
            expected += r;
        }
        const uint32_t value = words[i];
        if (value != expected) ss_fail_value(13 + index, i);
        result->sums[index] += value;
    }
    result->kick_to_done_us[index] = record.kick_to_done_us;
    ++result->jobs;
}

#ifndef GPU_CONTEXTS_WRITEBACK
static void compete(struct gpu_queue_context primary, struct gpu_queue_context_config config,
                    void *input, void *output, struct contexts_result *result, unsigned reverse)
{
    struct gpu_queue_context context[3] = {primary};
    struct gpu_queue_fence fences[3];
    struct gpu_queue_job jobs[3];
    config.outstanding_jobs = 1;
    for (unsigned i = 1; i <= 2; ++i) {
        config.priority = i == 1 + reverse ? GPU_QUEUE_PRIORITY_LOW : GPU_QUEUE_PRIORITY_HIGH;
        expect(gpu_queue_context_create(&config, WAIT_TICKS, &context[i], NULL), GPU_QUEUE_OK, 30 + i);
    }

    const unsigned base = result->jobs;
    for (unsigned i = 0; i < 3; ++i) {
        jobs[i] = vector_job(24 + 3 * reverse + i, STRIDE * i);
        /* Extra groups execute the shader's bounds check. Keep the memory
         * traffic fixed while the normal grid covers both later kicks. */
        jobs[i].groups[0] = i ? 32768 : 65536;
        fill(input, &jobs[i]);
    }
    const uint64_t start = ss_counter_ticks();
    for (unsigned i = 0; i < 3; ++i)
        expect(submit_ready(context[i], &jobs[i], 1, &fences[i]), GPU_QUEUE_OK, 32 + i);
    result->submit_us[reverse] = (uint32_t)((ss_counter_ticks() - start + 23) / 24);
    for (unsigned i = 0; i < 3; ++i)
        collect(fences[i], &jobs[i], output, result, base + i, 0);
    for (unsigned i = 2; i > 0; --i)
        expect(gpu_queue_context_destroy(context[i], WAIT_TICKS), GPU_QUEUE_OK, 35 + i);
}
#endif

void gpu_contexts_init(void);
void gpu_contexts_main(void);
const uint32_t ss_result_bytes = sizeof(struct contexts_result);

void gpu_contexts_init(void)
{
    ss_main_task(2, 65536, SS_CORE(2));
}

void gpu_contexts_main(void)
{
    void *input, *output;
    if (ss_memory_acquire(2 * STRIDE + ELEMENTS * 8u, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &input)
            != SS_MEMORY_OK ||
        ss_memory_acquire(2 * STRIDE + ELEMENTS * 4u, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &output)
            != SS_MEMORY_OK) ss_fail(1);

    const struct gpu_queue_context_config config = {
        .job_us = JOB_US, .program = &gpu_queue_program, .lease_count = 2, .outstanding_jobs = 2,
        .lease = {{.address = (uintptr_t)output}, {.address = (uintptr_t)input}}
    };
    struct gpu_queue_context primary, secondary, recreated;
    expect(gpu_queue_context_create(&config, WAIT_TICKS, &primary, NULL), GPU_QUEUE_OK, 2);
    expect(gpu_queue_context_create(&config, WAIT_TICKS, &secondary, NULL), GPU_QUEUE_OK, 3);

    const struct gpu_queue_job first = vector_job(1, 0), second = vector_job(7, STRIDE);
    const struct gpu_queue_job overlap = vector_job(7, 0), third = vector_job(9, STRIDE);
    struct gpu_queue_fence first_fence, second_fence = {0}, third_fence;
    struct contexts_result result = {.magic = UINT32_C(0x31584347), .version = RESULT_VERSION,
                                     .primary = primary.generation, .secondary = secondary.generation};
    fill(input, &first);
    fill(input, &second);
    expect(submit_ready(primary, &first, 1, &first_fence), GPU_QUEUE_OK, 4);
    result.overlapping = gpu_queue_submit_fence(secondary, &overlap, &second_fence);
    expect(result.overlapping, GPU_QUEUE_BUSY, 5);
    if (second_fence.serial) ss_fail(6);
    expect(submit_ready(secondary, &second, 1, &second_fence), GPU_QUEUE_OK, 7);
    if (!primary.generation || secondary.generation <= primary.generation || first_fence.serial != 1 ||
        second_fence.serial != 1) ss_fail(8);
    collect(second_fence, &second, output, &result, 1, 0);
    collect(first_fence, &first, output, &result, 0, 0);

    expect(gpu_queue_context_destroy(secondary, WAIT_TICKS), GPU_QUEUE_OK, 16);
    expect(gpu_queue_context_create(&config, WAIT_TICKS, &recreated, NULL), GPU_QUEUE_OK, 17);
    result.recreated = recreated.generation;
    if (recreated.generation <= secondary.generation) ss_fail(18);
    fill(input, &third);
    result.stale = gpu_queue_submit(secondary, &third);
    expect(result.stale, GPU_QUEUE_REFUSED, 19);
    expect(submit_ready(recreated, &third, 1, &third_fence), GPU_QUEUE_OK, 20);
    if (third_fence.serial != 1) ss_fail(21);
    collect(third_fence, &third, output, &result, 2, 0);

    /* Reuse both ranges through the primary after the other mapping wrote
     * the second. One KICK publishes two jobs with a timeline update each. */
    struct gpu_queue_job batch[] = {vector_job(16, 0), vector_job(23, STRIDE)};
    struct gpu_queue_fence fences[2];
    if (PROBE_ROUNDS) {
        const uint32_t rounds = PROBE_ROUNDS;
        batch[1].argument_bytes += sizeof(rounds);
        memcpy(batch[1].arguments + sizeof(rounds), &rounds, sizeof(rounds));
    }
    fill(input, &batch[0]);
    fill(input, &batch[1]);
    expect(submit_ready(primary, batch, 2, fences), GPU_QUEUE_OK, 24);
    if (fences[0].serial != 2 || fences[1].serial != 3) ss_fail(25);
    collect(fences[0], &batch[0], output, &result, 3, 0);
    if (PROBE_ROUNDS) {
        struct gpu_queue_record pending;
        expect(gpu_queue_wait_fence(fences[1], &pending, 0), GPU_QUEUE_TIMEOUT, 26);
    }
    collect(fences[1], &batch[1], output, &result, 4, PROBE_ROUNDS);

    expect(gpu_queue_context_destroy(recreated, WAIT_TICKS), GPU_QUEUE_OK, 22);
#ifndef GPU_CONTEXTS_WRITEBACK
    compete(primary, config, input, output, &result, 0);
    compete(primary, config, input, output, &result, 1);
#endif
    expect(gpu_queue_close(primary, WAIT_TICKS), GPU_QUEUE_OK, 23);
    ss_finish(&result, sizeof(result));
}
