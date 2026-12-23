/* SPDX-License-Identifier: MIT */
#include "gpu.h"
#include "sunstone_app.h"
#include "../queue-add/program.h"

/* Two full workgroups and one active lane in the last group exercise the
 * count guard in vector_add.cl. Keep queue-add's device and wait bounds. */
#define ELEMENTS 65u
#define WAIT_TICKS 500u

static struct gpu_queue_context context;
static uint32_t *input;
static const volatile uint32_t *output;

int gpu_open(void)
{
    void *in, *out;
    int rc = ss_memory_acquire(ELEMENTS * 8u, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &in);
    if (rc) return rc;
    rc = ss_memory_acquire(ELEMENTS * 4u, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &out);
    if (rc) return rc;
    const struct gpu_queue_context_config config = {
        .job_us = 200000, .program = &gpu_queue_program, .lease_count = 2,
        .lease = {{.address = (uintptr_t)out}, {.address = (uintptr_t)in}}
    };
    struct gpu_queue_lease_info info[2];
    ss_progress();
    rc = gpu_queue_context_create(&config, WAIT_TICKS, &context, info);
    if (rc) return -(GPU_CREATE_ERROR + rc);
    if (info[0].address != (uintptr_t)out || info[1].address != (uintptr_t)in) return -GPU_BAD_LEASE;
    input = in;
    output = out;
    return 1;
}

int gpu_run(uint64_t start_ticks, uint64_t end_ticks, struct gpu_result *result)
{
    struct gpu_queue_job job = {
        .bindings = 2, .argument_bytes = sizeof(uint32_t), .arguments = {ELEMENTS},
        .groups = {(ELEMENTS + 31u) / 32u, 1, 1},
        .binding = {{.lease = 0, .sync_bytes = ELEMENTS * 4u}, {.lease = 1, .sync_bytes = ELEMENTS * 8u}}
    };
    *result = (struct gpu_result){0};
    uint64_t last = start_ticks;
    if (!ss_sleep_until((start_ticks + 23u) / 24u)) return -GPU_SLEEP_FAILED;
    while (ss_counter_ticks() < end_ticks) {
        ss_progress();
        job.sequence = result->jobs + 1u;
        /* Both vectors change on every submission so stale cache lines in
         * either input or the output change the unsigned sum. */
        for (unsigned i = 0; i < ELEMENTS; ++i) {
            const uint32_t x = job.sequence + i;
            input[i] = UINT32_MAX - 3u * x;
            input[ELEMENTS + i] = 7u * x + 9u;
        }
        int rc = gpu_queue_submit(context, &job);
        if (rc == GPU_QUEUE_PARKED || rc == GPU_QUEUE_BUSY) {
            /* No job accepted. Yield for one millisecond during cooling. */
            if (!ss_sleep_until(ss_counter_ticks() / 24u + 1000u)) return -GPU_SLEEP_FAILED;
            continue;
        }
        if (rc) return -(GPU_SUBMIT_ERROR + rc);
        struct gpu_queue_record record;
        rc = gpu_queue_wait(context, &record, WAIT_TICKS);
        if (rc) return -(GPU_WAIT_ERROR + rc);
        if (record.sequence != job.sequence) return -GPU_BAD_SEQUENCE;
        if (record.result) return -(GPU_RECORD_ERROR + record.result + (record.detail << 16));
        for (unsigned i = 0; i < ELEMENTS; ++i) {
            const uint32_t actual = output[i], expected = 4u * (job.sequence + i) + 8u;
            if (actual != expected) {
                result->mismatch_index = i;
                result->expected = expected;
                result->actual = actual;
                return -GPU_MISMATCH;
            }
        }
        const uint64_t checked = ss_counter_ticks();
        if (checked > end_ticks) break;
        ++result->jobs;
        const uint32_t gap = (checked - last + 23u) / 24u;
        if (gap > result->max_gap_us) result->max_gap_us = gap;
        last = checked;
    }
    const uint32_t tail = (end_ticks - last + 23u) / 24u;
    if (tail > result->max_gap_us) result->max_gap_us = tail;
    return result->jobs ? 1 : -GPU_NO_PROGRESS;
}

int gpu_close(void)
{
    /* Close drains the owner's outstanding job even after a wait timeout.
     * The queue retains both mapped leases for the rest of this boot. */
    ss_progress();
    int rc = context.generation ? gpu_queue_close(context, WAIT_TICKS) : GPU_QUEUE_OK;
    return rc ? -rc : 1;
}
