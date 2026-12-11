/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "gpu_queue.h"
#include "sunstone_gpu_layout.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern const struct gpu_queue_program *const gemm_f32;
extern const struct gpu_queue_program *const gemm_i32_exact;
extern const struct gpu_queue_program *const gemm_i8_f32_exact;
extern const struct gpu_queue_program *const gemm_f16;
extern const struct gpu_queue_program *const gemm_f32_local;
extern const struct gpu_queue_program *const conv2d_f32;
extern const struct gpu_queue_program *const conv2d_i32_exact;
extern const struct gpu_queue_program *const conv2d_f16;

enum {
    VARIANTS = 8,
    WARMUP = 2,
    SAMPLES = 8,
    /* GEMM benchmark shape: 256 x 256 x 512 = 33,554,432 MACs per job */
    GEMM_M = 256, GEMM_N = 256, GEMM_K = 512,
    /* Exact multi-chunk boundary probe: 16 x 32 x 1040 (crosses 2^24 & 2^31) */
    EDGE_M = 16, EDGE_N = 32, EDGE_K = 1040,
    /* Conv2D benchmark shape: 32x32x32 -> 64, 3x3 s=1 p=1 = 18,874,368 MACs */
    CONV_H = 32, CONV_W = 32, CONV_CIN = 32, CONV_COUT = 64,
    CONV_KH = 3, CONV_KW = 3,
    IN_LEASE_BYTES = 2u << 20,
    OUT_LEASE_BYTES = 2u << 20,
    SRC_MEM_BYTES = 2u << 20,
    B_OFFSET = 1u << 20, /* 1 MiB into input lease */
};
#define WAIT_TICKS pdMS_TO_TICKS(1000)

struct bench_kernel_stats {
    uint32_t macs_per_job;
    uint32_t measured_jobs;
    uint32_t checked_elements;
    uint32_t minimum_us;
    uint32_t median_us;
    uint32_t maximum_us;
    uint32_t sum_us;
    uint32_t pack_us;
};
struct layout_bench_result {
    uint32_t magic;
    uint32_t version;
    uint32_t warmup;
    uint32_t total_jobs;
    struct bench_kernel_stats kernel[VARIANTS];
};
_Static_assert(sizeof(struct layout_bench_result) == 272, "layout bench result size");

static void check(int status, unsigned step)
{
    if (status != GPU_QUEUE_OK)
        ss_fail_value(step, (uint32_t)status);
}

static uint32_t elapsed_us(uint64_t start_ticks)
{
    uint64_t dt = ss_counter_ticks() - start_ticks;
    return (uint32_t)(dt / 24u);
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

static uint32_t run_one(struct gpu_queue_context ctx, const struct gpu_queue_job *job,
                        unsigned variant, int first)
{
    struct gpu_queue_fence fence;
    struct gpu_queue_record rec = {0};
    check(submit_ready(ctx, job, &fence, first), 10u + 4u * variant);
    int waited = gpu_queue_wait_fence(fence, &rec, WAIT_TICKS);
    if (waited != GPU_QUEUE_OK)
        ss_fail_value(11u + 4u * variant, (uint32_t)waited | ((uint32_t)rec.detail << 8));
    if (rec.sequence != job->sequence || rec.result != GPU_QUEUE_OK || !rec.kick_to_done_us)
        ss_fail_value(12u + 4u * variant, rec.sequence);
    return rec.kick_to_done_us;
}

static void record_samples(struct gpu_queue_context ctx, struct gpu_queue_job *job,
                           unsigned variant, int first_overall,
                           struct bench_kernel_stats *stats, uint32_t *total_jobs)
{
    uint32_t samples[SAMPLES];
    for (unsigned n = 0; n < WARMUP + SAMPLES; ++n) {
        job->sequence = n + 1u;
        uint32_t dt = run_one(ctx, job, variant, first_overall && !n);
        ++(*total_jobs);
        if (n >= WARMUP) {
            unsigned idx = stats->measured_jobs++;
            stats->sum_us += dt;
            while (idx && dt < samples[idx - 1u]) {
                samples[idx] = samples[idx - 1u];
                --idx;
            }
            samples[idx] = dt;
        }
        job->binding[1].sync_bytes = 0u;
        job->binding[2].sync_bytes = 0u;
        ss_progress();
    }
    stats->minimum_us = samples[0];
    stats->median_us = (samples[SAMPLES / 2 - 1] + samples[SAMPLES / 2]) / 2u;
    stats->maximum_us = samples[SAMPLES - 1];
}

static void fill_gemm_f32_src(float *a, float *b)
{
    for (unsigned r = 0; r < GEMM_M; ++r)
        for (unsigned k = 0; k < GEMM_K; ++k)
            a[r * GEMM_K + k] = (float)((int)((r * 13u + k * 7u) % 15u) - 7);
    for (unsigned c = 0; c < GEMM_N; ++c)
        for (unsigned k = 0; k < GEMM_K; ++k)
            b[c * GEMM_K + k] = (float)((int)((c * 11u + k * 5u) % 13u) - 6);
}

static void fill_gemm_i16_i8_src(int16_t *a, int8_t *b, unsigned m, unsigned n, unsigned k, int edge)
{
    for (unsigned r = 0; r < m; ++r)
        for (unsigned i = 0; i < k; ++i)
            a[r * k + i] = (edge && r == 0u) ? INT16_MIN :
                (int16_t)((int32_t)((113u * i + 19u * r) % 65535u) - 32767);
    for (unsigned c = 0; c < n; ++c)
        for (unsigned i = 0; i < k; ++i)
            b[c * k + i] = (edge && c == 0u) ? (int8_t)-128 :
                (int8_t)((int32_t)((97u * i + 67u * c) % 256u) - 128);
}

static void fill_gemm_i8_i8_src(int8_t *a, int8_t *b, unsigned m, unsigned n, unsigned k, int edge)
{
    for (unsigned r = 0; r < m; ++r)
        for (unsigned i = 0; i < k; ++i)
            a[r * k + i] = (edge && r == 0u) ? (int8_t)-128 :
                (int8_t)((int32_t)((83u * i + 37u * r) % 256u) - 128);
    for (unsigned c = 0; c < n; ++c)
        for (unsigned i = 0; i < k; ++i)
            b[c * k + i] = (edge && c == 0u) ? (int8_t)-128 :
                (int8_t)((int32_t)((59u * i + 41u * c) % 256u) - 128);
}

static void fill_conv_f32_src(float *x, float *w)
{
    const unsigned x_n = CONV_H * CONV_W * CONV_CIN;
    const unsigned w_n = CONV_COUT * CONV_KH * CONV_KW * CONV_CIN;
    for (unsigned i = 0; i < x_n; ++i)
        x[i] = (float)((int)((i * 11u + 3u) % 15u) - 7);
    for (unsigned i = 0; i < w_n; ++i)
        w[i] = (float)((int)((i * 7u + 5u) % 13u) - 6);
}

static void fill_conv_i16_i8_src(int16_t *x, int8_t *w)
{
    const unsigned x_n = CONV_H * CONV_W * CONV_CIN;
    const unsigned w_n = CONV_COUT * CONV_KH * CONV_KW * CONV_CIN;
    for (unsigned i = 0; i < x_n; ++i)
        x[i] = (int16_t)((int32_t)((i * 97u + 13u) % 65535u) - 32767);
    for (unsigned i = 0; i < w_n; ++i)
        w[i] = (int8_t)((int32_t)((i * 53u + 7u) % 256u) - 128);
}

static uint32_t verify_gemm_f32(const float *a, const float *b, const volatile float *out, unsigned variant)
{
    for (unsigned r = 0; r < GEMM_M; ++r) {
        for (unsigned c = 0; c < GEMM_N; ++c) {
            int64_t ref = 0;
            for (unsigned k = 0; k < GEMM_K; ++k)
                ref += (int64_t)(int32_t)a[r * GEMM_K + k] * (int64_t)(int32_t)b[c * GEMM_K + k];
            if (out[r * GEMM_N + c] != (float)ref)
                ss_fail_value(100u + variant, r * GEMM_N + c);
        }
        if (!(r & 15u)) ss_progress();
    }
    return GEMM_M * GEMM_N;
}

static uint32_t verify_gemm_i16_i8(const int16_t *a, const int8_t *b,
                                   const volatile int64_t *out, unsigned m, unsigned n, unsigned k,
                                   unsigned variant)
{
    for (unsigned r = 0; r < m; ++r) {
        for (unsigned c = 0; c < n; ++c) {
            int64_t ref = 0;
            for (unsigned i = 0; i < k; ++i)
                ref += (int64_t)a[r * k + i] * (int64_t)b[c * k + i];
            if (out[r * n + c] != ref)
                ss_fail_value(100u + variant, r * n + c);
        }
        if (!(r & 15u)) ss_progress();
    }
    return m * n;
}

static uint32_t verify_gemm_i8_i8(const int8_t *a, const int8_t *b,
                                  const volatile int64_t *out, unsigned m, unsigned n, unsigned k,
                                  unsigned variant)
{
    for (unsigned r = 0; r < m; ++r) {
        for (unsigned c = 0; c < n; ++c) {
            int64_t ref = 0;
            for (unsigned i = 0; i < k; ++i)
                ref += (int64_t)a[r * k + i] * (int64_t)b[c * k + i];
            if (out[r * n + c] != ref)
                ss_fail_value(100u + variant, r * n + c);
        }
        if (!(r & 15u)) ss_progress();
    }
    return m * n;
}

static uint32_t verify_conv_f32(const float *x, const float *w, const volatile float *out, unsigned variant)
{
    for (unsigned oh = 0; oh < CONV_H; ++oh) {
        for (unsigned ow = 0; ow < CONV_W; ++ow) {
            for (unsigned co = 0; co < CONV_COUT; ++co) {
                int64_t ref = 0;
                for (int kh = 0; kh < CONV_KH; ++kh) {
                    int ih = (int)oh + kh - 1;
                    if (ih < 0 || ih >= CONV_H) continue;
                    for (int kw = 0; kw < CONV_KW; ++kw) {
                        int iw = (int)ow + kw - 1;
                        if (iw < 0 || iw >= CONV_W) continue;
                        const float *xp = x + ((unsigned)ih * CONV_W + (unsigned)iw) * CONV_CIN;
                        const float *wp = w + (((co * CONV_KH + (unsigned)kh) * CONV_KW + (unsigned)kw) * CONV_CIN);
                        for (unsigned ci = 0; ci < CONV_CIN; ++ci)
                            ref += (int64_t)(int32_t)xp[ci] * (int64_t)(int32_t)wp[ci];
                    }
                }
                unsigned oi = (oh * CONV_W + ow) * CONV_COUT + co;
                if (out[oi] != (float)ref)
                    ss_fail_value(100u + variant, oi);
            }
        }
        ss_progress();
    }
    return CONV_H * CONV_W * CONV_COUT;
}

static uint32_t verify_conv_i16_i8(const int16_t *x, const int8_t *w, const volatile int64_t *out, unsigned variant)
{
    for (unsigned oh = 0; oh < CONV_H; ++oh) {
        for (unsigned ow = 0; ow < CONV_W; ++ow) {
            for (unsigned co = 0; co < CONV_COUT; ++co) {
                int64_t ref = 0;
                for (int kh = 0; kh < CONV_KH; ++kh) {
                    int ih = (int)oh + kh - 1;
                    if (ih < 0 || ih >= CONV_H) continue;
                    for (int kw = 0; kw < CONV_KW; ++kw) {
                        int iw = (int)ow + kw - 1;
                        if (iw < 0 || iw >= CONV_W) continue;
                        const int16_t *xp = x + ((unsigned)ih * CONV_W + (unsigned)iw) * CONV_CIN;
                        const int8_t *wp = w + (((co * CONV_KH + (unsigned)kh) * CONV_KW + (unsigned)kw) * CONV_CIN);
                        for (unsigned ci = 0; ci < CONV_CIN; ++ci)
                            ref += (int64_t)xp[ci] * (int64_t)wp[ci];
                    }
                }
                unsigned oi = (oh * CONV_W + ow) * CONV_COUT + co;
                if (out[oi] != ref)
                    ss_fail_value(100u + variant, oi);
            }
        }
        ss_progress();
    }
    return CONV_H * CONV_W * CONV_COUT;
}

void gpu_layout_bench_init(void);
void gpu_layout_bench_main(const struct ss_grant *grant);

void gpu_layout_bench_init(void)
{
    ss_main_task(2, 16384, SS_CORE(6));
}

void gpu_layout_bench_main(const struct ss_grant *grant)
{
    const struct gpu_queue_program *const programs[VARIANTS] = {
        gemm_f32, gemm_i32_exact, gemm_i8_f32_exact, gemm_f16,
        gemm_f32_local, conv2d_f32, conv2d_i32_exact, conv2d_f16,
    };
    void *in_mem = NULL, *out_mem = NULL, *src_mem = NULL;
    if (!(grant->devices & SS_DEVICE_GPU) || grant->region_count ||
        ss_memory_acquire(IN_LEASE_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &in_mem) != SS_MEMORY_OK ||
        ss_memory_acquire(OUT_LEASE_BYTES, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &out_mem) != SS_MEMORY_OK ||
        ss_memory_acquire(SRC_MEM_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &src_mem) != SS_MEMORY_OK)
        ss_fail(1);

    unsigned char *in_buf = in_mem;
    unsigned char *out_buf = out_mem;
    unsigned char *src_a = src_mem;
    unsigned char *src_b = src_a + (1u << 20);

    struct layout_bench_result result = {
        .magic = UINT32_C(0x31424c47), /* "GLB1" */
        .version = 1u,
        .warmup = WARMUP,
    };
    struct gpu_queue_context_config cfg = {
        .job_us = 200000u, .outstanding_jobs = 1u, .lease_count = 2u,
        .lease = {{.address = (uintptr_t)out_mem}, {.address = (uintptr_t)in_mem}},
        .program = programs[0],
    };
    struct gpu_queue_context primary;
    check(gpu_queue_context_create(&cfg, WAIT_TICKS, &primary, NULL), 2);

    const struct ss_gpu_conv2d_desc cdesc = {
        .h_in = CONV_H, .w_in = CONV_W, .c_in = CONV_CIN, .c_out = CONV_COUT,
        .kh = CONV_KH, .kw = CONV_KW,
        .stride_h = 1u, .stride_w = 1u, .pad_h = 1u, .pad_w = 1u,
        .dil_h = 1u, .dil_w = 1u,
    };

    for (unsigned v = 0; v < VARIANTS; ++v) {
        struct gpu_queue_context ctx = primary;
        if (v) {
            cfg.program = programs[v];
            check(gpu_queue_context_create(&cfg, WAIT_TICKS, &ctx, NULL), 3u + v);
        }
        struct bench_kernel_stats *st = &result.kernel[v];
        if (v < 5u) {
            /* GEMM variants */
            enum ss_gpu_layout_format fmt =
                v == 0u ? SS_GPU_LAYOUT_F32 :
                v == 1u ? SS_GPU_LAYOUT_I32 :
                v == 2u ? SS_GPU_LAYOUT_F32 :
                v == 3u ? SS_GPU_LAYOUT_F16_PACKED : SS_GPU_LAYOUT_LMEM_F32;
            int exact64 = (v == 1u || v == 2u);
            struct ss_gpu_gemm_layout plan;
            if (ss_gpu_gemm_plan(GEMM_M, GEMM_N, GEMM_K, fmt, exact64, &plan) != SS_GPU_LAYOUT_OK)
                ss_fail_value(50u, v);

            if (v == 0u || v == 3u || v == 4u) {
                fill_gemm_f32_src((float *)src_a, (float *)src_b);
                uint64_t t0 = ss_counter_ticks();
                if (ss_gpu_gemm_pack_a(&plan, SS_GPU_SRC_F32, src_a, GEMM_K, 1.0f, in_buf, B_OFFSET) != SS_GPU_LAYOUT_OK ||
                    ss_gpu_gemm_pack_b(&plan, SS_GPU_SRC_F32, src_b, GEMM_K, 1, 1.0f, in_buf + B_OFFSET, B_OFFSET) != SS_GPU_LAYOUT_OK)
                    ss_fail_value(51u, v);
                st->pack_us = elapsed_us(t0);
            } else if (v == 1u) {
                fill_gemm_i16_i8_src((int16_t *)src_a, (int8_t *)src_b, GEMM_M, GEMM_N, GEMM_K, 0);
                uint64_t t0 = ss_counter_ticks();
                if (ss_gpu_gemm_pack_a(&plan, SS_GPU_SRC_I16, src_a, GEMM_K, 1.0f, in_buf, B_OFFSET) != SS_GPU_LAYOUT_OK ||
                    ss_gpu_gemm_pack_b(&plan, SS_GPU_SRC_I8, src_b, GEMM_K, 1, 1.0f, in_buf + B_OFFSET, B_OFFSET) != SS_GPU_LAYOUT_OK)
                    ss_fail_value(51u, v);
                st->pack_us = elapsed_us(t0);
            } else {
                fill_gemm_i8_i8_src((int8_t *)src_a, (int8_t *)src_b, GEMM_M, GEMM_N, GEMM_K, 0);
                uint64_t t0 = ss_counter_ticks();
                if (ss_gpu_gemm_pack_a(&plan, SS_GPU_SRC_I8, src_a, GEMM_K, 1.0f, in_buf, B_OFFSET) != SS_GPU_LAYOUT_OK ||
                    ss_gpu_gemm_pack_b(&plan, SS_GPU_SRC_I8, src_b, GEMM_K, 1, 1.0f, in_buf + B_OFFSET, B_OFFSET) != SS_GPU_LAYOUT_OK)
                    ss_fail_value(51u, v);
                st->pack_us = elapsed_us(t0);
            }

            st->macs_per_job = GEMM_M * GEMM_N * GEMM_K;
            struct gpu_queue_job job = {
                .bindings = 3u,
                .argument_bytes = sizeof(plan.args),
                .groups = { plan.groups_x, plan.groups_y, 1u },
                .binding = {
                    { .lease = 0u, .address = 0u, .sync_offset = 0u, .sync_bytes = (uint32_t)plan.out_bytes },
                    { .lease = 1u, .address = 0u, .sync_offset = 0u, .sync_bytes = (uint32_t)plan.a_bytes },
                    { .lease = 1u, .address = B_OFFSET, .sync_offset = B_OFFSET, .sync_bytes = (uint32_t)plan.b_bytes },
                },
            };
            memcpy(job.arguments, &plan.args, sizeof(plan.args));
            record_samples(ctx, &job, v, v == 0u, st, &result.total_jobs);

            if (v == 0u || v == 3u || v == 4u)
                st->checked_elements = verify_gemm_f32((const float *)src_a, (const float *)src_b, (const volatile float *)out_buf, v);
            else if (v == 1u)
                st->checked_elements = verify_gemm_i16_i8((const int16_t *)src_a, (const int8_t *)src_b, (const volatile int64_t *)out_buf, GEMM_M, GEMM_N, GEMM_K, v);
            else
                st->checked_elements = verify_gemm_i8_i8((const int8_t *)src_a, (const int8_t *)src_b, (const volatile int64_t *)out_buf, GEMM_M, GEMM_N, GEMM_K, v);

            /* Full-range exact boundary verification job (untimed) for exact int64 kernels */
            if (v == 1u || v == 2u) {
                struct ss_gpu_gemm_layout eplan;
                if (ss_gpu_gemm_plan(EDGE_M, EDGE_N, EDGE_K, fmt, 1, &eplan) != SS_GPU_LAYOUT_OK)
                    ss_fail_value(52u, v);
                if (v == 1u) {
                    fill_gemm_i16_i8_src((int16_t *)src_a, (int8_t *)src_b, EDGE_M, EDGE_N, EDGE_K, 1);
                    if (ss_gpu_gemm_pack_a(&eplan, SS_GPU_SRC_I16, src_a, EDGE_K, 1.0f, in_buf, B_OFFSET) != SS_GPU_LAYOUT_OK ||
                        ss_gpu_gemm_pack_b(&eplan, SS_GPU_SRC_I8, src_b, EDGE_K, 1, 1.0f, in_buf + B_OFFSET, B_OFFSET) != SS_GPU_LAYOUT_OK)
                        ss_fail_value(53u, v);
                } else {
                    fill_gemm_i8_i8_src((int8_t *)src_a, (int8_t *)src_b, EDGE_M, EDGE_N, EDGE_K, 1);
                    if (ss_gpu_gemm_pack_a(&eplan, SS_GPU_SRC_I8, src_a, EDGE_K, 1.0f, in_buf, B_OFFSET) != SS_GPU_LAYOUT_OK ||
                        ss_gpu_gemm_pack_b(&eplan, SS_GPU_SRC_I8, src_b, EDGE_K, 1, 1.0f, in_buf + B_OFFSET, B_OFFSET) != SS_GPU_LAYOUT_OK)
                        ss_fail_value(53u, v);
                }
                struct gpu_queue_job ejob = {
                    .sequence = WARMUP + SAMPLES + 1u,
                    .bindings = 3u,
                    .argument_bytes = sizeof(eplan.args),
                    .groups = { eplan.groups_x, eplan.groups_y, 1u },
                    .binding = {
                        { .lease = 0u, .address = 0u, .sync_offset = 0u, .sync_bytes = (uint32_t)eplan.out_bytes },
                        { .lease = 1u, .address = 0u, .sync_offset = 0u, .sync_bytes = (uint32_t)eplan.a_bytes },
                        { .lease = 1u, .address = B_OFFSET, .sync_offset = B_OFFSET, .sync_bytes = (uint32_t)eplan.b_bytes },
                    },
                };
                memcpy(ejob.arguments, &eplan.args, sizeof(eplan.args));
                (void)run_one(ctx, &ejob, v, 0);
                ++result.total_jobs;
                if (v == 1u)
                    st->checked_elements += verify_gemm_i16_i8((const int16_t *)src_a, (const int8_t *)src_b, (const volatile int64_t *)out_buf, EDGE_M, EDGE_N, EDGE_K, v);
                else
                    st->checked_elements += verify_gemm_i8_i8((const int8_t *)src_a, (const int8_t *)src_b, (const volatile int64_t *)out_buf, EDGE_M, EDGE_N, EDGE_K, v);
            }
        } else {
            /* Direct Conv2D variants */
            enum ss_gpu_layout_format fmt =
                v == 5u ? SS_GPU_LAYOUT_F32 :
                v == 6u ? SS_GPU_LAYOUT_I32 : SS_GPU_LAYOUT_F16_PACKED;
            int exact64 = (v == 6u);
            struct ss_gpu_conv2d_layout cplan;
            if (ss_gpu_conv2d_plan(&cdesc, fmt, exact64, &cplan) != SS_GPU_LAYOUT_OK)
                ss_fail_value(60u, v);

            if (v == 5u || v == 7u) {
                fill_conv_f32_src((float *)src_a, (float *)src_b);
                uint64_t t0 = ss_counter_ticks();
                if (ss_gpu_conv2d_pack_input_direct(&cplan, SS_GPU_SRC_F32, src_a, 1.0f, in_buf, B_OFFSET) != SS_GPU_LAYOUT_OK ||
                    ss_gpu_conv2d_pack_filter_direct(&cplan, SS_GPU_SRC_F32, src_b, 1.0f, in_buf + B_OFFSET, B_OFFSET) != SS_GPU_LAYOUT_OK)
                    ss_fail_value(61u, v);
                st->pack_us = elapsed_us(t0);
            } else {
                fill_conv_i16_i8_src((int16_t *)src_a, (int8_t *)src_b);
                uint64_t t0 = ss_counter_ticks();
                if (ss_gpu_conv2d_pack_input_direct(&cplan, SS_GPU_SRC_I16, src_a, 1.0f, in_buf, B_OFFSET) != SS_GPU_LAYOUT_OK ||
                    ss_gpu_conv2d_pack_filter_direct(&cplan, SS_GPU_SRC_I8, src_b, 1.0f, in_buf + B_OFFSET, B_OFFSET) != SS_GPU_LAYOUT_OK)
                    ss_fail_value(61u, v);
                st->pack_us = elapsed_us(t0);
            }

            st->macs_per_job = CONV_H * CONV_W * CONV_COUT * CONV_KH * CONV_KW * CONV_CIN;
            struct gpu_queue_job job = {
                .bindings = 3u,
                .argument_bytes = sizeof(cplan.args),
                .groups = { cplan.groups_x, cplan.groups_y, 1u },
                .binding = {
                    { .lease = 0u, .address = 0u, .sync_offset = 0u, .sync_bytes = (uint32_t)cplan.out_bytes },
                    { .lease = 1u, .address = 0u, .sync_offset = 0u, .sync_bytes = (uint32_t)cplan.input_direct_bytes },
                    { .lease = 1u, .address = B_OFFSET, .sync_offset = B_OFFSET, .sync_bytes = (uint32_t)cplan.filter_direct_bytes },
                },
            };
            memcpy(job.arguments, &cplan.args, sizeof(cplan.args));
            record_samples(ctx, &job, v, 0, st, &result.total_jobs);

            if (v == 5u || v == 7u)
                st->checked_elements = verify_conv_f32((const float *)src_a, (const float *)src_b, (const volatile float *)out_buf, v);
            else
                st->checked_elements = verify_conv_i16_i8((const int16_t *)src_a, (const int8_t *)src_b, (const volatile int64_t *)out_buf, v);
        }

        if (v)
            check(gpu_queue_context_destroy(ctx, WAIT_TICKS), 70u + v);
    }

    check(gpu_queue_close(primary, WAIT_TICKS), 90u);
    ss_finish(&result, sizeof(result));
}
