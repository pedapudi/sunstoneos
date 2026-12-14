/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "gpu_queue.h"
#include "../queue-add/program.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

enum { ELEMENTS = 256, JOBS_PER_CASE = 64, CASES = 4, JOB_US = 10000 };
enum { OUT_BYPASS, IN_BYPASS, OUT_CACHED, IN_CACHED, LEASES };
#define WAIT_TICKS pdMS_TO_TICKS(1000)

struct case_result {
    uint32_t jobs, wrong_words, first_word, first_actual;
    uint32_t total_us, min_us, max_us;
};

struct coherence_result {
    uint32_t magic, version, elements, jobs_per_case;
    struct case_result test[CASES];
};

_Static_assert(sizeof(struct coherence_result) == 128, "coherence result size");

static uint32_t left(uint32_t sequence, unsigned i)
{
    return UINT32_C(0x9e3779b9) * sequence - 3 * i;
}

static uint32_t right(uint32_t sequence, unsigned i)
{
    return UINT32_C(0x85ebca6b) + 8 * sequence + 7 * i;
}

static uint32_t offset(unsigned lease)
{
    /* Give the four spans different offsets within their page-aligned leases. */
    return lease * 2 * ELEMENTS * sizeof(uint32_t);
}

static void submit(struct gpu_queue_context context, const struct gpu_queue_job *job,
    struct gpu_queue_fence *fence)
{
    const TickType_t began = xTaskGetTickCount();
    int status;
    do {
        status = gpu_queue_submit_fence(context, job, fence);
        if (status == GPU_QUEUE_OK) return;
        if (status != GPU_QUEUE_BUSY && (status != GPU_QUEUE_PARKED || job->sequence != 1))
            break;
        if (ss_stop_requested()) break;
        ss_progress();
        vTaskDelay(1);
    } while (xTaskGetTickCount() - began < WAIT_TICKS);
    ss_fail_value(3, status);
}

static void run_case(struct gpu_queue_context context, unsigned mode, void *const lease[LEASES],
    struct case_result *result)
{
    const unsigned input_lease = mode & 1 ? IN_CACHED : IN_BYPASS;
    const unsigned output_lease = mode & 2 ? OUT_CACHED : OUT_BYPASS;
    const unsigned input_offset = offset(input_lease), output_offset = offset(output_lease);
    uint32_t *input = (void *)((unsigned char *)lease[input_lease] + input_offset);
    const volatile uint32_t *output = (const void *)((const unsigned char *)lease[output_lease] + output_offset);
    struct gpu_queue_job job = {
        .bindings = 2, .argument_bytes = sizeof(uint32_t),
        .groups = {ELEMENTS / 32, 1, 1},
        .binding = {
            {.lease = output_lease, .address = output_offset, .sync_offset = output_offset,
             .sync_bytes = ELEMENTS * sizeof(uint32_t)},
            {.lease = input_lease, .address = input_offset, .sync_offset = input_offset,
             .sync_bytes = 2 * ELEMENTS * sizeof(uint32_t)},
        },
    };
    const uint32_t count = ELEMENTS;
    memcpy(job.arguments, &count, sizeof(count));
    result->first_word = UINT32_MAX;
    result->min_us = UINT32_MAX;
    for (unsigned n = 0; n < JOBS_PER_CASE; ++n) {
        job.sequence = 1 + mode * JOBS_PER_CASE + n;
        for (unsigned i = 0; i < ELEMENTS; ++i) {
            input[i] = left(job.sequence, i);
            input[ELEMENTS + i] = right(job.sequence, i);
        }
        struct gpu_queue_fence fence;
        submit(context, &job, &fence);
        struct gpu_queue_record record = {0};
        int status = gpu_queue_wait_fence(fence, &record, WAIT_TICKS);
        if (status != GPU_QUEUE_OK || record.sequence != job.sequence ||
            !record.kick_to_done_us || record.kick_to_done_us >= JOB_US)
            ss_fail_value(4, (unsigned)status | (record.detail << 8));
        ++result->jobs;
        result->total_us += record.kick_to_done_us;
        if (record.kick_to_done_us < result->min_us) result->min_us = record.kick_to_done_us;
        if (record.kick_to_done_us > result->max_us) result->max_us = record.kick_to_done_us;
        /* These reads leave CPU lines resident for the next reuse of the output. */
        for (unsigned i = 0; i < ELEMENTS; ++i) {
            const uint32_t value = output[i];
            if (value == left(job.sequence, i) + right(job.sequence, i)) continue;
            if (!result->wrong_words++) {
                result->first_word = n * ELEMENTS + i;
                result->first_actual = value;
            }
        }
        ss_progress();
    }
}

void gpu_slc_coherence_init(void);
void gpu_slc_coherence_main(void);
/* The 128-byte result is larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct coherence_result);

void gpu_slc_coherence_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void gpu_slc_coherence_main(void)
{
    void *lease[LEASES];
    struct gpu_queue_context_config config = {
        .job_us = JOB_US, .program = &gpu_queue_program, .outstanding_jobs = 1, .lease_count = LEASES,
    };
    for (unsigned i = 0; i < LEASES; ++i) {
        const unsigned access = i == IN_BYPASS || i == IN_CACHED ?
            SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ : SS_MEMORY_READ | SS_MEMORY_GPU_WRITE;
        if (ss_memory_acquire(offset(i) + 2 * ELEMENTS * sizeof(uint32_t), access, &lease[i]) != SS_MEMORY_OK)
            ss_fail_value(1, i);
        config.lease[i].address = (uintptr_t)lease[i];
    }
    struct gpu_queue_context context;
    if (gpu_queue_context_create(&config, WAIT_TICKS, &context, NULL) != GPU_QUEUE_OK) ss_fail(2);
    struct coherence_result result = {
        .magic = UINT32_C(0x31434c53), .version = 1, .elements = ELEMENTS, .jobs_per_case = JOBS_PER_CASE,
    };
    for (unsigned mode = 0; mode < CASES; ++mode)
        run_case(context, mode, lease, &result.test[mode]);
    if (gpu_queue_close(context, WAIT_TICKS) != GPU_QUEUE_OK) ss_fail(5);
    ss_finish(&result, sizeof(result));
}
