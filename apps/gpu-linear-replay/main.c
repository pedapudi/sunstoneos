/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "gpu_queue.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

enum {
    OUTPUT, WEIGHTS0, WEIGHTS1, ACTIVATION, LEASES,
    TILE = 16, LANES = 32, TAG_BYTES = 131072,
    /* Result rows per program: the recorded trace's distinct grid shapes and the boundary job's (prepare.py); a trace
     * with more shapes needs a larger declaration. */
    MAX_SHAPES = 10,
    JOB_US = 60000,
};
#ifdef SUNSTONE_GPU_LINEAR_REPLAY_LAYOUT
extern const struct gpu_queue_program *const tiled_indexed, *const unpacked_moves, *const unpacked_forwarded;
static const struct gpu_queue_program *const *const programs[] = {
    &tiled_indexed, &unpacked_moves, &unpacked_forwarded,
};
static const char result_magic[] = "GLR2";
#else
extern const struct gpu_queue_program *const control, *const tiled_pristine;
extern const struct gpu_queue_program *const tiled_overlay, *const tiled_predicated, *const tiled_indexed;

static const struct gpu_queue_program *const *const programs[] = {
    &control, &tiled_pristine, &tiled_overlay, &tiled_predicated, &tiled_indexed,
};
static const char result_magic[] = "GLR1";
#endif
#define WAIT pdMS_TO_TICKS(1000)

struct replay_case {
    uint32_t shape, rows, depth, channels, projections, weight_stride, weights[3];
};
struct replay {
    char magic[4];
    uint32_t jobs, shapes, boundary;
    struct replay_case case_data[];
};
struct shape_result {
    uint32_t rows, depth, channels, projections;
    uint32_t jobs, sums, tags, reserved;
    uint64_t kick_us;
};
struct replay_result {
    char magic[4];
    uint32_t programs, shapes, jobs;
    struct shape_result row[];
};
struct job_arguments {
    uint32_t count, reserved;
    uint32_t shape, rows, stride, tag;
    uint32_t weights[3], reserved_tail;
};
_Static_assert(sizeof(struct replay_case) == 36, "replay case wire size");
_Static_assert(sizeof(struct shape_result) == 40, "shape result wire size");
_Static_assert(sizeof(struct job_arguments) == 40, "job argument size");

static unsigned groups(unsigned count)
{
    return (count + TILE - 1) / TILE;
}

static unsigned tags(const struct replay_case *c)
{
    return groups(c->rows) * groups(c->channels) * c->projections * LANES;
}

static unsigned width(const struct replay_case *c, int full_range)
{
    return c->depth > 512 || (full_range && c->depth == 512) ? 8 : 4;
}

static int submit(struct gpu_queue_context context, const struct gpu_queue_job *job,
                  struct gpu_queue_fence *fence, int first)
{
    const TickType_t begin = xTaskGetTickCount();
    for (;;) {
        const int status = gpu_queue_submit_fence(context, job, fence);
        if (fence->serial || !(first && status == GPU_QUEUE_PARKED) ||
            ss_stop_requested() || xTaskGetTickCount() - begin >= WAIT)
            return status;
        ss_progress();
        vTaskDelay(1);
    }
}

static void check(int status, unsigned step)
{
    if (status != GPU_QUEUE_OK)
        ss_fail_value(step, (uint32_t)status);
}

static void verify(const struct replay_case *c, const struct ss_span *models, const int16_t *activation,
                   const unsigned char *output, unsigned sum_bytes, unsigned serial)
{
    const volatile uint32_t *tag = (const void *)(output + TAG_BYTES - 4 * tags(c));
    for (unsigned i = 0; i < tags(c); ++i)
        if (tag[i] != serial)
            ss_fail_value(40, i);

    const unsigned char *sums = output + TAG_BYTES;
    for (unsigned projection = 0; projection < c->projections; ++projection) {
        const uint32_t weight = c->weights[projection];
        const int8_t *start = (const int8_t *)models[weight >> 31].base + (weight & 0x7fffffff);
        for (unsigned row = 0; row < c->rows; ++row) {
            const int16_t *x = activation + row * c->depth;
            for (unsigned ch = 0; ch < c->channels; ++ch) {
                const int8_t *w = start + ch * c->weight_stride;
                int64_t expected = 0;
                for (unsigned k = 0; k < c->depth; ++k)
                    expected += (int32_t)x[k] * w[k];
                int64_t actual = sum_bytes == 4 ? *(const volatile int32_t *)sums : *(const volatile int64_t *)sums;
                if (actual != expected)
                    ss_fail_value(41, serial);
                sums += sum_bytes;
            }
            if (row % TILE == 0)
                ss_progress();
        }
    }
}

void gpu_linear_replay_init(void);
void gpu_linear_replay_main(void);
/* The most the result holds: a row per program and shape. */
const uint32_t ss_result_bytes =
    sizeof(struct replay_result) + MAX_SHAPES * (sizeof(programs) / sizeof(programs[0])) * sizeof(struct shape_result);

/* Read the whole file at path into memory taken with access: 0, or a nonzero step for ss_fail_value. */
static unsigned load(const char *path, unsigned access, struct ss_span *span)
{
    uint64_t size = 0;
    int directory = 0;
    void *base = NULL;
    if (ss_file_stat(path, &size, &directory) || directory || !size) return 1;
    if (ss_memory_acquire(size, access, &base) != SS_MEMORY_OK) return 2;
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return 3;
    const long got = ss_file_read(fd, 0, base, (size_t)size);
    (void)ss_file_close(fd);
    if (got != (long)size) return 4;
    *span = (struct ss_span){base, (size_t)size};
    return 0;
}

void gpu_linear_replay_init(void)
{
    ss_main_task(2, 8192, SS_CORE(6));
}

void gpu_linear_replay_main(void)
{
    /* The two weight files are GPU leases; the job list is read by the CPU only. */
    static struct ss_span models[2], cases;
    static const char *const weights[2] = {"/input/base-model", "/input/overlay-with-edge.bin"};
    if (ss_storage_files(1, 512) < 0) ss_fail(1);
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned step = load(weights[i], SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &models[i]);
        if (step) ss_fail_value(1, i << 4 | step);
    }
    const unsigned step = load("/input/cases.bin", SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &cases);
    if (step) ss_fail_value(1, 2u << 4 | step);
    const struct ss_span *descriptor = &cases;
    const struct replay *trace = descriptor->base;
    if (descriptor->bytes < sizeof(*trace) || memcmp(trace->magic, "GLR1", 4) ||
        trace->boundary + UINT64_C(1) != trace->jobs || !trace->shapes || trace->shapes > trace->jobs ||
        trace->shapes > MAX_SHAPES ||
        (descriptor->bytes - sizeof(*trace)) % sizeof(struct replay_case) ||
        (descriptor->bytes - sizeof(*trace)) / sizeof(struct replay_case) != trace->jobs)
        ss_fail(2);
    unsigned activations = 0, outputs = 0;
    for (unsigned i = 0; i < trace->jobs; ++i) {
        const struct replay_case *c = &trace->case_data[i];
        if (c->shape >= trace->shapes || !c->rows || c->rows > UINT16_MAX ||
            !c->depth || c->depth > UINT16_MAX / 2 || c->depth % 8 ||
            !c->channels || c->channels > UINT16_MAX || !c->projections ||
            c->projections > sizeof(c->weights) / sizeof(c->weights[0]) ||
            c->weight_stride > UINT16_MAX || c->weight_stride % 4 || c->weight_stride < c->depth)
            ss_fail_value(3, i);
        uint64_t workgroups = (uint64_t)groups(c->rows) * groups(c->channels) * c->projections;
        uint64_t sums = (uint64_t)c->rows * c->channels * c->projections * width(c, 1);
        if (workgroups > TAG_BYTES / (4 * LANES) || sums > UINT32_MAX - TAG_BYTES - 63)
            ss_fail_value(4, i);
        for (unsigned j = 0; j < c->projections; ++j) {
            const uint32_t offset = c->weights[j] & 0x7fffffff;
            const uint64_t end = (uint64_t)offset + (c->channels - 1) * (uint64_t)c->weight_stride + c->depth;
            if (offset & 3 || end > models[c->weights[j] >> 31].bytes)
                ss_fail_value(5, i);
        }
        unsigned bytes = (c->rows * c->depth * 2u + 63u) & ~63u;
        if (bytes > activations)
            activations = bytes;
        bytes = TAG_BYTES + (((uint32_t)sums + 63u) & ~63u);
        if (bytes > outputs)
            outputs = bytes;
    }

    const unsigned variants = sizeof(programs) / sizeof(programs[0]);
    const size_t result_bytes = sizeof(struct replay_result) + (size_t)trace->shapes * variants * sizeof(struct shape_result);
    void *input_mem, *output_mem, *result_mem;
    if (ss_memory_acquire(activations, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &input_mem)
            != SS_MEMORY_OK ||
        ss_memory_acquire(outputs, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &output_mem) != SS_MEMORY_OK ||
        ss_memory_acquire(result_bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &result_mem) != SS_MEMORY_OK)
        ss_fail(6);
    const unsigned char *output = output_mem;
    int16_t *activation = input_mem;
    struct replay_result *result = result_mem;
    memcpy(result->magic, result_magic, sizeof(result->magic));
    result->programs = variants;
    result->shapes = trace->shapes;

    struct gpu_queue_context_config config = {
        .job_us = JOB_US, .outstanding_jobs = 1, .lease_count = LEASES,
        .lease = {{.address = (uintptr_t)output_mem}, {.address = (uintptr_t)models[0].base},
                  {.address = (uintptr_t)models[1].base}, {.address = (uintptr_t)input_mem}},
    };
    struct gpu_queue_context primary;
    config.program = *programs[0];
    check(gpu_queue_context_create(&config, WAIT, &primary, NULL), 7);
    for (unsigned variant = 0; variant < variants; ++variant) {
        struct gpu_queue_context context = primary;
        if (variant) {
            config.program = *programs[variant];
            check(gpu_queue_context_create(&config, WAIT, &context, NULL), 8);
        }
        const int full_range = config.program->abi == GPU_QUEUE_ABI_LOCAL;
        for (unsigned i = 0; i < trace->jobs; ++i) {
            const struct replay_case *c = &trace->case_data[i];
            const unsigned count = c->rows * c->channels * c->projections;
            const unsigned sum_bytes = width(c, full_range);
            const unsigned tag_count = tags(c);
            struct shape_result *row = &result->row[variant * trace->shapes + c->shape];
            if (row->rows && (row->rows != c->rows || row->depth != c->depth ||
                             row->channels != c->channels || row->projections != c->projections))
                ss_fail_value(9, i);
            row->rows = c->rows;
            row->depth = c->depth;
            row->channels = c->channels;
            row->projections = c->projections;
            if (i == trace->boundary && !full_range)
                continue;
            for (unsigned r = 0; r < c->rows; ++r)
                for (unsigned k = 0; k < c->depth; ++k)
                    activation[r * c->depth + k] = i == trace->boundary ? INT16_MIN :
                        (int32_t)((113u * k + 19u * r + 7u * i) % 65535u) - 32767;

            const unsigned serial = i + 1;
            struct gpu_queue_job job = {
                .sequence = serial, .bindings = LEASES, .argument_bytes = sizeof(struct job_arguments),
                .groups = {groups(c->channels), groups(c->rows), c->projections},
                .binding = {
                    {.lease = OUTPUT, .sync_offset = TAG_BYTES - 4 * tag_count,
                     .sync_bytes = 4 * tag_count + ((count * sum_bytes + 63u) & ~63u)},
                    {.lease = WEIGHTS0}, {.lease = WEIGHTS1},
                    {.lease = ACTIVATION, .sync_bytes = (2 * c->rows * c->depth + 63u) & ~63u},
                },
            };
            const struct job_arguments args = {
                .count = c->projections, .shape = c->depth | (c->channels << 16),
                .rows = c->rows, .stride = c->weight_stride | (2 * c->depth << 16), .tag = serial,
                .weights = {c->weights[0], c->weights[1], c->weights[2]},
            };
            memcpy(job.arguments, &args, sizeof(args));
            struct gpu_queue_fence fence;
            check(submit(context, &job, &fence, !variant && !i), 10 + 2 * variant);
            struct gpu_queue_record done;
            check(gpu_queue_wait_fence(fence, &done, WAIT), 11 + 2 * variant);
            if (done.sequence != serial || !done.kick_to_done_us || done.result != GPU_QUEUE_OK)
                ss_fail_value(20, serial);
            verify(c, models, activation, output, sum_bytes, serial);
            ++result->jobs;
            ++row->jobs;
            row->sums += count;
            row->tags += tag_count;
            row->kick_us += done.kick_to_done_us;
            ss_progress();
        }
        if (variant)
            check(gpu_queue_context_destroy(context, WAIT), 21);
    }
    check(gpu_queue_close(primary, WAIT), 22);
    ss_finish(result, result_bytes);
}
