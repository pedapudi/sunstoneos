/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "gpu_queue.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stddef.h>
#include <string.h>

extern const struct gpu_queue_program *const fp32_baseline, *const fp32_grouped;
extern const struct gpu_queue_program *const integer_baseline, *const integer_grouped;

enum {
    FP_GROUPS = 2048, FP_LANES = FP_GROUPS * 32, FP_STEPS = 2048,
    ROWS = 128, CHANNELS = 128, K = 1024, SUMS = 65536,
    VARIANTS = 4, WARMUP = 2, SAMPLES = 16,
    FP_OUTPUT_BYTES = FP_LANES * 2 * sizeof(float),
    INTEGER_OUTPUT_BYTES = SUMS + ROWS * CHANNELS * sizeof(int64_t),
};
#define WAIT_TICKS pdMS_TO_TICKS(4000)

static uint64_t now_us(void)
{
    return ss_counter_ticks() / 24;
}

struct integer_input {
    int8_t weight[CHANNELS][K];
    int16_t activation[ROWS][K];
};
struct integer_arguments {
    uint32_t shape, rows, strides, tag;
};
union kernel_input {
    float fp[FP_LANES][6];
    struct integer_input integer;
};
struct kernel_stats {
    uint32_t macs_per_job, measured_jobs, checked_words;
    uint32_t minimum_us, median_us, maximum_us, sum_us;
};
struct throughput_result {
    uint32_t magic, version, warmup, total_jobs;
    struct kernel_stats kernel[VARIANTS];
};
_Static_assert(sizeof(struct throughput_result) == 128, "kernel timing result");
_Static_assert(INTEGER_OUTPUT_BYTES <= FP_OUTPUT_BYTES, "output partition");

static void check(int status, unsigned step)
{
    if (status != GPU_QUEUE_OK) ss_fail_value(step, status);
}

static int submit_ready(struct gpu_queue_context context, const struct gpu_queue_job *job,
    struct gpu_queue_fence *fence, int first)
{
    const TickType_t began = xTaskGetTickCount();
    for (;;) {
        const int status = gpu_queue_submit_fence(context, job, fence);
        if (fence->serial || (status != GPU_QUEUE_BUSY && !(first && status == GPU_QUEUE_PARKED)) ||
            ss_live() < 0 || xTaskGetTickCount() - began >= WAIT_TICKS)
            return status;
        ss_progress();
        vTaskDelay(1);
    }
}

static void fill_fp(float values[FP_LANES][6])
{
    for (unsigned lane = 0; lane < FP_LANES; ++lane)
        for (unsigned i = 0; i < 6; ++i)
            values[lane][i] = (int)((lane * (2 * i + 1) + i) % 23) - 11;
}

static void fill_integer(struct integer_input *input)
{
    for (unsigned r = 0; r < ROWS; ++r)
        for (unsigned i = 0; i < K; ++i)
            input->activation[r][i] = r ? (int)((113u * i + 19u * r) % 65535) - 32767 : -32767;
    for (unsigned c = 0; c < CHANNELS; ++c)
        for (unsigned i = 0; i < K; ++i)
            input->weight[c][i] = c < 2 ? (c ? 127 : -128) : (int)((97u * i + 67u * c) % 256) - 128;
}

static unsigned verify_fp(const float input[FP_LANES][6], const volatile float output[FP_LANES][2])
{
    for (unsigned lane = 0; lane < FP_LANES; ++lane) {
        const float *v = input[lane];
        if (output[lane][0] != v[0] + FP_STEPS * v[2] * v[3] ||
            output[lane][1] != v[1] + FP_STEPS * v[4] * v[5]) ss_fail_value(10, lane);
        if (!(lane & 4095)) ss_progress();
    }
    return FP_LANES * 2;
}

static unsigned verify_integer(const struct integer_input *input, const unsigned char *output,
    uint32_t tag)
{
    enum { TAGS = CHANNELS / 16 * (ROWS / 32) * 32 };
    const volatile uint32_t *tags = (const void *)(output + SUMS - TAGS * sizeof(uint32_t));
    for (unsigned n = 0; n < TAGS; ++n)
        if (tags[n] != tag) ss_fail_value(11, n);
    const volatile int64_t *sums = (const void *)(output + SUMS);
    for (unsigned r = 0; r < ROWS; ++r) {
        for (unsigned c = 0; c < CHANNELS; ++c) {
            int64_t expected = 0;
            for (unsigned i = 0; i < K; ++i)
                expected += (int32_t)input->activation[r][i] * input->weight[c][i];
            if (sums[r * CHANNELS + c] != expected) ss_fail_value(12, r * CHANNELS + c);
        }
        if (!(r & 7)) ss_progress();
    }
    return TAGS + ROWS * CHANNELS * 2;
}

static uint32_t run_job(struct gpu_queue_context context, const struct gpu_queue_job *job,
    unsigned variant, int first)
{
    struct gpu_queue_fence fence;
    struct gpu_queue_record record = {0};
    check(submit_ready(context, job, &fence, first), 3 + 16 * variant);
    int waited = gpu_queue_wait_fence(fence, &record, WAIT_TICKS);
    if (waited != GPU_QUEUE_OK) ss_fail_value(4 + 16 * variant, (unsigned)waited | (record.detail << 8));
    if (record.sequence != job->sequence || record.result != GPU_QUEUE_OK || !record.kick_to_done_us)
        ss_fail(5);
    return record.kick_to_done_us;
}

static void measure(struct gpu_queue_context context, unsigned variant, union kernel_input *input,
    const unsigned char *output, struct throughput_result *result, int full_range)
{
    const int integer = variant >= 2;
    const unsigned offset = (variant % 2) * FP_OUTPUT_BYTES;
    struct integer_arguments arguments = {
        .shape = K | (CHANNELS << 16), .rows = ROWS,
        .strides = K | ((K * sizeof(int16_t)) << 16),
    };
    /* Binding zero goes to unified registers 2–3. Grid-inline puts the
     * second binding's address in registers 0–1. Grid puts its argument
     * record there: weight pointer, activation pointer, then these words. */
    struct gpu_queue_job job = {
        .bindings = integer ? 3 : 2,
        .argument_bytes = integer ? sizeof(arguments) : 0,
        .groups = {integer ? CHANNELS / 16 : FP_GROUPS, integer ? ROWS / 32 : 1, 1},
        .binding = {{.lease = 0, .address = offset, .sync_offset = offset,
                     .sync_bytes = integer ? INTEGER_OUTPUT_BYTES : FP_OUTPUT_BYTES},
                    {.lease = 1, .sync_bytes = integer ? sizeof(input->integer.weight) : sizeof(input->fp)},
                    {.lease = 1, .address = offsetof(struct integer_input, activation),
                     .sync_offset = offsetof(struct integer_input, activation),
                     .sync_bytes = sizeof(input->integer.activation)}},
    };
    uint32_t samples[SAMPLES];
    struct kernel_stats *stats = &result->kernel[variant];
    stats->macs_per_job = integer ? ROWS * CHANNELS * K : FP_LANES * FP_STEPS * 2;
    for (unsigned n = 0; n < WARMUP + SAMPLES; ++n) {
        job.sequence = n + 1;
        if (integer) {
            arguments.tag = (variant + 1) * (WARMUP + SAMPLES) + job.sequence;
            memcpy(job.arguments, &arguments, sizeof(arguments));
        }
        const uint32_t sample = run_job(context, &job, variant, !variant && !n);
        ++result->total_jobs;
        if (n >= WARMUP) {
            unsigned index = stats->measured_jobs++;
            stats->sum_us += sample;
            while (index && sample < samples[index - 1]) {
                samples[index] = samples[index - 1];
                --index;
            }
            samples[index] = sample;
        }
        /* The input buffers remain resident. The queue publishes the tag
         * from the job's own argument record for each integer dispatch. */
        job.binding[1].sync_bytes = 0;
        job.binding[2].sync_bytes = 0;
        ss_progress();
    }
    stats->minimum_us = samples[0];
    stats->median_us = (samples[SAMPLES / 2 - 1] + samples[SAMPLES / 2]) / 2;
    stats->maximum_us = samples[SAMPLES - 1];
    stats->checked_words = integer ?
        verify_integer(&input->integer, output + offset, arguments.tag) :
        verify_fp(input->fp, (const void *)(output + offset));
    if (full_range) {
        /* Column zero has -128 weights. The 1,024-term sum for
         * row zero is +2^32, including the full-range +2^31 boundary
         * at each 512-term prefix. Time only the original input above. */
        for (unsigned i = 0; i < K; ++i)
            input->integer.activation[0][i] = INT16_MIN;
        job.sequence += 1;
        arguments.tag = (VARIANTS + 1) * (WARMUP + SAMPLES) + variant;
        memcpy(job.arguments, &arguments, sizeof(arguments));
        job.binding[2].sync_bytes = sizeof(input->integer.activation[0]);
        run_job(context, &job, variant, 0);
        ++result->total_jobs;
        stats->checked_words += verify_integer(&input->integer, output + offset, arguments.tag);
        for (unsigned i = 0; i < K; ++i)
            input->integer.activation[0][i] = -32767;
    }
}

void gpu_throughput_init(void);
void gpu_throughput_main(const struct ss_grant *grant);

void gpu_throughput_init(void)
{
    ss_main_task(2, 8192, SS_CORE(6));
}

void gpu_throughput_main(const struct ss_grant *grant)
{
    const struct gpu_queue_program *const programs[VARIANTS] = {
        fp32_baseline, fp32_grouped, integer_baseline, integer_grouped,
    };
    for (unsigned variant = 0; variant < VARIANTS; ++variant) {
        const unsigned abi = programs[variant]->abi;
        const int supported = variant < 2 ? abi == GPU_QUEUE_ABI_GRID_INLINE :
            abi == GPU_QUEUE_ABI_GRID || abi == GPU_QUEUE_ABI_LOCAL;
        if (!supported)
            ss_fail_value(14, variant);
    }
    if (grant->main_core != 6 || !(grant->devices & SS_DEVICE_GPU) || grant->region_count)
        ss_fail(1);
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_live() < 0 || now_us() >= grant->finish_by_us)
            ss_fail_value(15, (uint32_t)ss_clock_ready() | ((uint32_t)ss_throttled() << 1));
        ss_progress();
        ss_wait_until(now_us() + 1000);
    }
    void *in, *out;
    if (ss_memory_acquire(sizeof(union kernel_input), SS_MEMORY_READ|SS_MEMORY_WRITE|SS_MEMORY_GPU_READ, &in)
            != SS_MEMORY_OK ||
        ss_memory_acquire(2 * FP_OUTPUT_BYTES, SS_MEMORY_READ|SS_MEMORY_GPU_WRITE, &out)
            != SS_MEMORY_OK) ss_fail(1);
    union kernel_input *input = in;
    struct gpu_queue_context_config config = {
        .job_us = 200000, .outstanding_jobs = 1, .lease_count = 2,
        .lease = {{.address = (uintptr_t)out}, {.address = (uintptr_t)in}},
        .program = programs[0],
    };
    struct throughput_result result = {
        .magic = UINT32_C(0x31545047), .version = 3, .warmup = WARMUP,
    };
    ss_progress();
    struct gpu_queue_context primary;
    check(gpu_queue_context_create(&config, WAIT_TICKS, &primary, NULL), 2);
    fill_fp(input->fp);
    measure(primary, 0, input, out, &result, 0);
    for (unsigned variant = 1; variant < VARIANTS; ++variant) {
        if (variant == 2) fill_integer(&input->integer);
        config.program = programs[variant];
        struct gpu_queue_context secondary;
        check(gpu_queue_context_create(&config, WAIT_TICKS, &secondary, NULL), 6);
        measure(secondary, variant, input, out, &result,
            programs[variant]->abi == GPU_QUEUE_ABI_LOCAL);
        check(gpu_queue_context_destroy(secondary, WAIT_TICKS), 7);
    }
    check(gpu_queue_close(primary, WAIT_TICKS), 8);
    ss_finish(&result, sizeof(result));
}
