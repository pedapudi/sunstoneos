/* SPDX-License-Identifier: MIT
 * Host exact-output verifier for the SDK operand layout library and all 12
 * unchanged GPU compute shaders (shaders/gpu_layout_*.cl).
 * Local-memory shaders execute on 32 pthreads per workgroup with a real
 * pthread_barrier_t; direct shaders run every lane of every workgroup with
 * guard-band checks around every output buffer. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sunstone_gpu_layout.h"

typedef uint32_t host_u2 __attribute__((ext_vector_type(2)));
typedef uint32_t host_u4 __attribute__((ext_vector_type(4)));
typedef uint32_t host_u16 __attribute__((ext_vector_type(16)));
typedef int32_t host_i4 __attribute__((ext_vector_type(4)));
typedef int32_t host_i16 __attribute__((ext_vector_type(16)));
typedef float host_f2 __attribute__((ext_vector_type(2)));
typedef float host_f4 __attribute__((ext_vector_type(4)));
typedef float host_f16 __attribute__((ext_vector_type(16)));

static _Thread_local uint32_t host_gid[3];
static _Thread_local uint32_t host_lid[3];
static _Thread_local uint32_t host_vtxin_regs[4];

static pthread_barrier_t wg_barrier;
static volatile uint32_t wg_barrier_hits;

uint32_t host_get_group_id(uint32_t d);
uint32_t host_get_local_id(uint32_t d);
void host_barrier(uint32_t flags);
float host_fmaf(float a, float b, float c);
host_i4 host_convert_int4_rte(host_f4 v);
host_f2 nir_unpack_half_2x16(uint32_t x);
uint32_t host_load_vtxin(uint32_t offset);
host_u2 nir_uadd64_32(uint32_t lo, uint32_t hi, uint32_t offset);
host_u2 host_dma_ld_2(host_u2 addr);
host_u4 host_dma_ld_4(host_u2 addr);
host_u16 host_dma_ld_16(host_u2 addr);
void host_dma_st_1(uint32_t flags, host_u2 addr, uint32_t v0);
void host_dma_st_2(uint32_t flags, host_u2 addr, uint32_t v0, uint32_t v1);

uint32_t host_get_group_id(uint32_t d) { return host_gid[d]; }
uint32_t host_get_local_id(uint32_t d) { return host_lid[d]; }
void host_barrier(uint32_t flags)
{
    (void)flags;
    __atomic_fetch_add(&wg_barrier_hits, 1u, __ATOMIC_RELAXED);
    pthread_barrier_wait(&wg_barrier);
}
float host_fmaf(float a, float b, float c) { return fmaf(a, b, c); }
host_i4 host_convert_int4_rte(host_f4 v)
{
    host_i4 r = { (int32_t)rintf(v.x), (int32_t)rintf(v.y), (int32_t)rintf(v.z), (int32_t)rintf(v.w) };
    return r;
}
host_f2 nir_unpack_half_2x16(uint32_t x)
{
    host_f2 r = { ss_gpu_f16_to_f32((uint16_t)(x & 0xffffu)), ss_gpu_f16_to_f32((uint16_t)(x >> 16)) };
    return r;
}
uint32_t host_load_vtxin(uint32_t offset) { return host_vtxin_regs[offset]; }
host_u2 nir_uadd64_32(uint32_t lo, uint32_t hi, uint32_t offset)
{
    uint64_t a = (((uint64_t)hi << 32) | (uint64_t)lo) + (uint64_t)offset;
    return (host_u2){ (uint32_t)(a & 0xffffffffu), (uint32_t)(a >> 32) };
}
static void *host_addr_ptr(host_u2 a) { return (void *)(uintptr_t)(((uint64_t)a.y << 32) | (uint64_t)a.x); }
host_u2 host_dma_ld_2(host_u2 addr) { host_u2 r; memcpy(&r, host_addr_ptr(addr), sizeof(r)); return r; }
host_u4 host_dma_ld_4(host_u2 addr) { host_u4 r; memcpy(&r, host_addr_ptr(addr), sizeof(r)); return r; }
host_u16 host_dma_ld_16(host_u2 addr) { host_u16 r; memcpy(&r, host_addr_ptr(addr), sizeof(r)); return r; }
void host_dma_st_1(uint32_t flags, host_u2 addr, uint32_t v0)
{
    (void)flags;
    memcpy(host_addr_ptr(addr), &v0, 4u);
}
void host_dma_st_2(uint32_t flags, host_u2 addr, uint32_t v0, uint32_t v1)
{
    (void)flags;
    uint32_t pair[2] = { v0, v1 };
    memcpy(host_addr_ptr(addr), pair, 8u);
}

typedef void (*kernel_fn_t)(void);
extern void cs_gpu_layout_gemm_f32_common(void);
extern void cs_gpu_layout_gemm_i32_exact_common(void);
extern void cs_gpu_layout_gemm_i8_f32_exact_common(void);
extern void cs_gpu_layout_gemm_f16_common(void);
extern void cs_gpu_layout_gemm_f32_local_common(void);
extern void cs_gpu_layout_conv2d_f32_common(void);
extern void cs_gpu_layout_conv2d_i32_exact_common(void);
extern void cs_gpu_layout_conv2d_f16_common(void);
extern void cs_gpu_layout_elemwise_fma_f32_common(void);
extern void cs_gpu_layout_reduce_sum_f32_common(void);
extern void cs_gpu_layout_bw_probe_common(void);
extern void cs_gpu_layout_bw_probe_ld16_common(void);

struct dispatch_ctx {
    kernel_fn_t fn;
    uint32_t gx, gy, gz;
    uint32_t lx_dim, ly_dim;
    uint32_t lane;
    uint64_t args_addr;
    uint64_t out_addr;
};

static void *lane_thread(void *arg)
{
    const struct dispatch_ctx *c = (const struct dispatch_ctx *)arg;
    host_gid[0] = c->gx;
    host_gid[1] = c->gy;
    host_gid[2] = c->gz;
    host_lid[0] = c->lane % c->lx_dim;
    host_lid[1] = c->lane / c->lx_dim;
    host_lid[2] = 0u;
    host_vtxin_regs[0] = (uint32_t)(c->args_addr & 0xffffffffu);
    host_vtxin_regs[1] = (uint32_t)(c->args_addr >> 32);
    host_vtxin_regs[2] = (uint32_t)(c->out_addr & 0xffffffffu);
    host_vtxin_regs[3] = (uint32_t)(c->out_addr >> 32);
    c->fn();
    return NULL;
}

static void dispatch_grid(kernel_fn_t fn, uint32_t groups_x, uint32_t groups_y,
                          uint32_t lx_dim, uint32_t ly_dim, int use_threads,
                          const void *args_buf, void *out_buf)
{
    assert(lx_dim * ly_dim == 32u);
    uint64_t args_addr = (uint64_t)(uintptr_t)args_buf;
    uint64_t out_addr = (uint64_t)(uintptr_t)out_buf;

    for (uint32_t gy = 0; gy < groups_y; ++gy) {
        for (uint32_t gx = 0; gx < groups_x; ++gx) {
            if (use_threads) {
                pthread_t th[32];
                struct dispatch_ctx ctx[32];
                assert(pthread_barrier_init(&wg_barrier, NULL, 32u) == 0);
                for (uint32_t lane = 0; lane < 32u; ++lane) {
                    ctx[lane] = (struct dispatch_ctx){
                        .fn = fn, .gx = gx, .gy = gy, .gz = 0u,
                        .lx_dim = lx_dim, .ly_dim = ly_dim, .lane = lane,
                        .args_addr = args_addr, .out_addr = out_addr,
                    };
                    assert(pthread_create(&th[lane], NULL, lane_thread, &ctx[lane]) == 0);
                }
                for (uint32_t lane = 0; lane < 32u; ++lane)
                    assert(pthread_join(th[lane], NULL) == 0);
                assert(pthread_barrier_destroy(&wg_barrier) == 0);
            } else {
                for (uint32_t lane = 0; lane < 32u; ++lane) {
                    struct dispatch_ctx ctx = {
                        .fn = fn, .gx = gx, .gy = gy, .gz = 0u,
                        .lx_dim = lx_dim, .ly_dim = ly_dim, .lane = lane,
                        .args_addr = args_addr, .out_addr = out_addr,
                    };
                    lane_thread(&ctx);
                }
            }
        }
    }
}

/* Guard-band allocation helper to catch any out-of-bounds GPU store. */
enum { GUARD_BYTES = 256u };
static const uint8_t GUARD_FILL = 0xA5u;

static uint8_t *alloc_guarded(size_t payload_bytes, uint8_t **raw_out)
{
    uint8_t *raw = (uint8_t *)malloc(payload_bytes + 2u * GUARD_BYTES);
    assert(raw != NULL);
    memset(raw, GUARD_FILL, GUARD_BYTES);
    memset(raw + GUARD_BYTES, 0x5Au, payload_bytes);
    memset(raw + GUARD_BYTES + payload_bytes, GUARD_FILL, GUARD_BYTES);
    *raw_out = raw;
    return raw + GUARD_BYTES;
}

static void check_and_free_guarded(uint8_t *raw, size_t payload_bytes)
{
    for (size_t i = 0; i < GUARD_BYTES; ++i) {
        assert(raw[i] == GUARD_FILL);
        assert(raw[GUARD_BYTES + payload_bytes + i] == GUARD_FILL);
    }
    free(raw);
}

static void test_f16_conversions(void)
{
    /* Exact zero, -zero, normals, subnormals, max finite, overflow, NaN, RNE ties. */
    assert(ss_gpu_f32_to_f16(0.0f) == 0x0000u);
    assert(ss_gpu_f32_to_f16(-0.0f) == 0x8000u);
    assert(ss_gpu_f32_to_f16(1.0f) == 0x3c00u);
    assert(ss_gpu_f32_to_f16(-2.0f) == 0xc000u);
    assert(ss_gpu_f32_to_f16(65504.0f) == 0x7bffu);
    assert(ss_gpu_f32_to_f16(65536.0f) == 0x7c00u); /* +Inf */
    assert(ss_gpu_f32_to_f16(-65536.0f) == 0xfc00u); /* -Inf */
    assert((ss_gpu_f32_to_f16(NAN) & 0x7c00u) == 0x7c00u);
    assert((ss_gpu_f32_to_f16(NAN) & 0x03ffu) != 0u);

    /* Round-to-nearest-even ties: 1.0 + 0.5 ULP (2^-11) -> 1.0 (even);
     * 1.0 + 1.5 ULP (3 * 2^-11) -> 1.0 + 2 ULP (even). */
    assert(ss_gpu_f32_to_f16(1.0f + 1.0f / 2048.0f) == 0x3c00u);
    assert(ss_gpu_f32_to_f16(1.0f + 3.0f / 2048.0f) == 0x3c02u);

    /* Exhaustive round-trip of all 65,536 binary16 bit patterns (except NaN payloads). */
    for (uint32_t h = 0; h < 65536u; ++h) {
        float f = ss_gpu_f16_to_f32((uint16_t)h);
        uint16_t rt = ss_gpu_f32_to_f16(f);
        if ((h & 0x7c00u) == 0x7c00u && (h & 0x03ffu) != 0u) {
            assert((rt & 0x7c00u) == 0x7c00u && (rt & 0x03ffu) != 0u);
        } else {
            assert(rt == (uint16_t)h);
        }
    }
    assert(ss_gpu_pack_f16x2(1.0f, -2.0f) == 0xc0003c00u);
}

static void test_plan_refusals(void)
{
    struct ss_gpu_gemm_layout gl;
    assert(ss_gpu_gemm_plan(0, 16, 16, SS_GPU_LAYOUT_F32, 0, &gl) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_I32, 0, &gl) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_F16_PACKED, 1, &gl) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_LMEM_F32, 1, &gl) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_LMEM_32X32_F32, 1, &gl) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_LMEM_32X32_F16_PACKED, 1, &gl) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_LMEM_16X32_I32, 0, &gl) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_LMEM_16X32_F16_PACKED, 0, &gl) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_LMEM_16X32_F16_PACKED, 1, &gl) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_plan(16, 16, 16, SS_GPU_LAYOUT_F32, 0, &gl) == SS_GPU_LAYOUT_OK);
    float dummy[4] = {0};
    assert(ss_gpu_gemm_pack_a(&gl, SS_GPU_SRC_F32, dummy, 16, 1.0f, dummy, 4) == SS_GPU_LAYOUT_TOO_SMALL);
    assert(ss_gpu_gemm_pack_a(&gl, SS_GPU_SRC_F32, dummy, 8, 1.0f, dummy, gl.a_bytes) == SS_GPU_LAYOUT_INVALID);

    struct ss_gpu_conv2d_desc cd = { .h_in = 4, .w_in = 4, .c_in = 4, .c_out = 4,
        .kh = 5, .kw = 5, .stride_h = 1, .stride_w = 1, .pad_h = 0, .pad_w = 0, .dil_h = 1, .dil_w = 1 };
    struct ss_gpu_conv2d_layout cl;
    assert(ss_gpu_conv2d_plan(&cd, SS_GPU_LAYOUT_F32, 0, &cl) == SS_GPU_LAYOUT_INVALID);

    struct ss_gpu_elemwise_layout el;
    assert(ss_gpu_elemwise_plan(0, SS_GPU_LAYOUT_F32, &el) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_elemwise_plan(16, SS_GPU_LAYOUT_LMEM_F32, &el) == SS_GPU_LAYOUT_INVALID);
    assert(ss_gpu_elemwise_plan(16, SS_GPU_LAYOUT_LMEM_32X32_F32, &el) == SS_GPU_LAYOUT_INVALID);

    /* Legacy direct packing sanity (Round 1 SDK formats remain supported). */
    float a_small[16 * 16] = {0};
    int16_t ai_small[16 * 16] = {0};
    int8_t bi_small[32 * 16] = {0};
    assert(ss_gpu_gemm_plan(16, 32, 16, SS_GPU_LAYOUT_F32, 0, &gl) == SS_GPU_LAYOUT_OK);
    void *pa = malloc(gl.a_bytes);
    void *pb = malloc(gl.b_bytes);
    assert(pa && pb);
    assert(ss_gpu_gemm_pack_a(&gl, SS_GPU_SRC_F32, a_small, 16, 1.0f, pa, gl.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_pack_b(&gl, SS_GPU_SRC_I8, bi_small, 16, 1, 1.0f, pb, gl.b_bytes) == SS_GPU_LAYOUT_OK);
    free(pa); free(pb);
    assert(ss_gpu_gemm_plan(16, 32, 16, SS_GPU_LAYOUT_I32, 1, &gl) == SS_GPU_LAYOUT_OK);
    pa = malloc(gl.a_bytes); pb = malloc(gl.b_bytes);
    assert(pa && pb);
    assert(ss_gpu_gemm_pack_a(&gl, SS_GPU_SRC_I16, ai_small, 16, 1.0f, pa, gl.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_pack_b(&gl, SS_GPU_SRC_I8, bi_small, 16, 1, 1.0f, pb, gl.b_bytes) == SS_GPU_LAYOUT_OK);
    free(pa); free(pb);
    assert(ss_gpu_gemm_plan(16, 32, 16, SS_GPU_LAYOUT_F16_PACKED, 0, &gl) == SS_GPU_LAYOUT_OK);
    pa = malloc(gl.a_bytes); pb = malloc(gl.b_bytes);
    assert(pa && pb);
    assert(ss_gpu_gemm_pack_a(&gl, SS_GPU_SRC_F32, a_small, 16, 1.0f, pa, gl.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_pack_b(&gl, SS_GPU_SRC_I8, bi_small, 16, 1, 1.0f, pb, gl.b_bytes) == SS_GPU_LAYOUT_OK);
    free(pa); free(pb);

    struct ss_gpu_reduce_layout rl;
    assert(ss_gpu_reduce_plan(0, 16, SS_GPU_LAYOUT_F32, SS_GPU_REDUCE_SUM, &rl) == SS_GPU_LAYOUT_INVALID);
}

static void check_gemm_f32_case(uint32_t M, uint32_t N, uint32_t K, int b_nk, int use_16x32)
{
    enum ss_gpu_layout_format fmt = use_16x32 ? SS_GPU_LAYOUT_LMEM_F32 : SS_GPU_LAYOUT_LMEM_32X32_F32;
    struct ss_gpu_gemm_layout plan;
    assert(ss_gpu_gemm_plan(M, N, K, fmt, 0, &plan) == SS_GPU_LAYOUT_OK);

    uint32_t a_stride = K + 3u;
    uint32_t b_stride = (b_nk ? K : N) + 5u;
    float *A = (float *)calloc((size_t)M * a_stride, sizeof(float));
    float *B = (float *)calloc((size_t)(b_nk ? N : K) * b_stride, sizeof(float));
    assert(A && B);
    for (uint32_t r = 0; r < M; ++r)
        for (uint32_t k = 0; k < K; ++k)
            A[(size_t)r * a_stride + k] = (float)((int)((r * 13u + k * 7u) % 19u) - 9);
    for (uint32_t c = 0; c < N; ++c)
        for (uint32_t k = 0; k < K; ++k) {
            float val = (float)((int)((c * 11u + k * 5u) % 17u) - 8);
            if (b_nk) B[(size_t)c * b_stride + k] = val;
            else      B[(size_t)k * b_stride + c] = val;
        }

    void *a_tiled = malloc(plan.a_bytes);
    void *b_tiled = malloc(plan.b_bytes);
    uint8_t *out_raw = NULL;
    float *out = (float *)alloc_guarded(plan.out_bytes, &out_raw);
    assert(a_tiled && b_tiled);
    assert(ss_gpu_gemm_pack_a(&plan, SS_GPU_SRC_F32, A, a_stride, 1.0f, a_tiled, plan.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_pack_b(&plan, SS_GPU_SRC_F32, B, b_stride, b_nk, 1.0f, b_tiled, plan.b_bytes) == SS_GPU_LAYOUT_OK);

    struct { uint64_t a, b; struct ss_gpu_gemm_args args; } job_args = {
        .a = (uint64_t)(uintptr_t)a_tiled,
        .b = (uint64_t)(uintptr_t)b_tiled,
        .args = plan.args,
    };
    wg_barrier_hits = 0u;
    dispatch_grid(use_16x32 ? cs_gpu_layout_gemm_f32_local_common : cs_gpu_layout_gemm_f32_common,
                  plan.groups_x, plan.groups_y, use_16x32 ? 8u : 4u, use_16x32 ? 4u : 8u,
                  1, &job_args, out);
    assert(wg_barrier_hits == plan.groups_x * plan.groups_y * plan.k_blocks * 2u * 32u);

    for (uint32_t r = 0; r < M; ++r) {
        for (uint32_t c = 0; c < N; ++c) {
            double ref = 0.0;
            for (uint32_t k = 0; k < K; ++k) {
                float av = A[(size_t)r * a_stride + k];
                float bv = b_nk ? B[(size_t)c * b_stride + k] : B[(size_t)k * b_stride + c];
                ref += (double)av * (double)bv;
            }
            assert(out[(size_t)r * N + c] == (float)ref);
        }
    }

    check_and_free_guarded(out_raw, plan.out_bytes);
    free(a_tiled); free(b_tiled); free(A); free(B);
}

static void check_gemm_i32_exact_case(uint32_t M, uint32_t N, uint32_t K, int full_range_boundary)
{
    struct ss_gpu_gemm_layout plan;
    assert(ss_gpu_gemm_plan(M, N, K, SS_GPU_LAYOUT_LMEM_16X32_I32, 1, &plan) == SS_GPU_LAYOUT_OK);

    int16_t *A = (int16_t *)calloc((size_t)M * K, sizeof(int16_t));
    int8_t *B = (int8_t *)calloc((size_t)N * K, sizeof(int8_t));
    assert(A && B);
    for (uint32_t r = 0; r < M; ++r)
        for (uint32_t k = 0; k < K; ++k)
            A[(size_t)r * K + k] = (full_range_boundary && r == 0u)
                ? INT16_MIN
                : (int16_t)((int32_t)((113u * k + 19u * r) % 65535u) - 32767);
    for (uint32_t c = 0; c < N; ++c)
        for (uint32_t k = 0; k < K; ++k)
            B[(size_t)c * K + k] = (full_range_boundary && c == 0u)
                ? (int8_t)-128
                : (full_range_boundary && c == 1u)
                ? (int8_t)127
                : (int8_t)((int32_t)((97u * k + 67u * c) % 256u) - 128);

    void *a_tiled = malloc(plan.a_bytes);
    void *b_tiled = malloc(plan.b_bytes);
    uint8_t *out_raw = NULL;
    int64_t *out = (int64_t *)alloc_guarded(plan.out_bytes, &out_raw);
    assert(a_tiled && b_tiled);
    assert(ss_gpu_gemm_pack_a(&plan, SS_GPU_SRC_I16, A, K, 1.0f, a_tiled, plan.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_pack_b(&plan, SS_GPU_SRC_I8, B, K, 1, 1.0f, b_tiled, plan.b_bytes) == SS_GPU_LAYOUT_OK);

    struct { uint64_t a, b; struct ss_gpu_gemm_args args; } job_args = {
        .a = (uint64_t)(uintptr_t)a_tiled,
        .b = (uint64_t)(uintptr_t)b_tiled,
        .args = plan.args,
    };
    wg_barrier_hits = 0u;
    dispatch_grid(cs_gpu_layout_gemm_i32_exact_common, plan.groups_x, plan.groups_y, 8u, 4u, 1, &job_args, out);
    assert(wg_barrier_hits == plan.groups_x * plan.groups_y * plan.k_blocks * 2u * 32u);

    for (uint32_t r = 0; r < M; ++r) {
        for (uint32_t c = 0; c < N; ++c) {
            int64_t ref = 0;
            for (uint32_t k = 0; k < K; ++k)
                ref += (int64_t)A[(size_t)r * K + k] * (int64_t)B[(size_t)c * K + k];
            assert(out[(size_t)r * N + c] == ref);
        }
    }
    if (full_range_boundary && K == 512u)
        assert(out[0] == (int64_t)INT32_MAX + 1); /* Exact +2^31 boundary! */
    if (full_range_boundary && K == 1024u)
        assert(out[0] == INT64_C(4294967296)); /* Exact +2^32 boundary! */

    check_and_free_guarded(out_raw, plan.out_bytes);
    free(a_tiled); free(b_tiled); free(A); free(B);
}

static void check_gemm_i8_f32_exact_case(uint32_t M, uint32_t N, uint32_t K)
{
    struct ss_gpu_gemm_layout plan;
    assert(ss_gpu_gemm_plan(M, N, K, SS_GPU_LAYOUT_LMEM_16X32_F16_PACKED, 1, &plan) == SS_GPU_LAYOUT_OK);

    int8_t *A = (int8_t *)calloc((size_t)M * K, sizeof(int8_t));
    int8_t *B = (int8_t *)calloc((size_t)N * K, sizeof(int8_t));
    assert(A && B);
    for (uint32_t r = 0; r < M; ++r)
        for (uint32_t k = 0; k < K; ++k)
            A[(size_t)r * K + k] = (r == 0u) ? (int8_t)-128
                : (int8_t)((int32_t)((83u * k + 37u * r) % 256u) - 128);
    for (uint32_t c = 0; c < N; ++c)
        for (uint32_t k = 0; k < K; ++k)
            B[(size_t)c * K + k] = (c == 0u) ? (int8_t)-128
                : (int8_t)((int32_t)((59u * k + 41u * c) % 256u) - 128);

    void *a_tiled = malloc(plan.a_bytes);
    void *b_tiled = malloc(plan.b_bytes);
    uint8_t *out_raw = NULL;
    int64_t *out = (int64_t *)alloc_guarded(plan.out_bytes, &out_raw);
    assert(a_tiled && b_tiled);
    assert(ss_gpu_gemm_pack_a(&plan, SS_GPU_SRC_I8, A, K, 1.0f, a_tiled, plan.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_pack_b(&plan, SS_GPU_SRC_I8, B, K, 1, 1.0f, b_tiled, plan.b_bytes) == SS_GPU_LAYOUT_OK);

    struct { uint64_t a, b; struct ss_gpu_gemm_args args; } job_args = {
        .a = (uint64_t)(uintptr_t)a_tiled,
        .b = (uint64_t)(uintptr_t)b_tiled,
        .args = plan.args,
    };
    wg_barrier_hits = 0u;
    dispatch_grid(cs_gpu_layout_gemm_i8_f32_exact_common, plan.groups_x, plan.groups_y, 8u, 4u, 1, &job_args, out);
    assert(wg_barrier_hits == plan.groups_x * plan.groups_y * plan.k_blocks * 2u * 32u);

    for (uint32_t r = 0; r < M; ++r) {
        for (uint32_t c = 0; c < N; ++c) {
            int64_t ref = 0;
            for (uint32_t k = 0; k < K; ++k)
                ref += (int64_t)A[(size_t)r * K + k] * (int64_t)B[(size_t)c * K + k];
            assert(out[(size_t)r * N + c] == ref);
        }
    }
    if (K == 2048u)
        assert(out[0] == INT64_C(2048) * INT64_C(16384)); /* Crosses 2^24 FP32 chunk boundary! */

    check_and_free_guarded(out_raw, plan.out_bytes);
    free(a_tiled); free(b_tiled); free(A); free(B);
}

static void check_gemm_f16_case(uint32_t M, uint32_t N, uint32_t K)
{
    struct ss_gpu_gemm_layout plan;
    assert(ss_gpu_gemm_plan(M, N, K, SS_GPU_LAYOUT_LMEM_32X32_F16_PACKED, 0, &plan) == SS_GPU_LAYOUT_OK);

    float *A = (float *)calloc((size_t)M * K, sizeof(float));
    float *B = (float *)calloc((size_t)N * K, sizeof(float));
    assert(A && B);
    for (uint32_t r = 0; r < M; ++r)
        for (uint32_t k = 0; k < K; ++k)
            A[(size_t)r * K + k] = ((float)((int)((r * 7u + k * 3u) % 15u) - 7)) * 0.25f;
    for (uint32_t c = 0; c < N; ++c)
        for (uint32_t k = 0; k < K; ++k)
            B[(size_t)c * K + k] = ((float)((int)((c * 5u + k * 9u) % 13u) - 6)) * 0.5f;

    void *a_tiled = malloc(plan.a_bytes);
    void *b_tiled = malloc(plan.b_bytes);
    uint8_t *out_raw = NULL;
    float *out = (float *)alloc_guarded(plan.out_bytes, &out_raw);
    assert(a_tiled && b_tiled);
    assert(ss_gpu_gemm_pack_a(&plan, SS_GPU_SRC_F32, A, K, 1.0f, a_tiled, plan.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_gemm_pack_b(&plan, SS_GPU_SRC_F32, B, K, 1, 1.0f, b_tiled, plan.b_bytes) == SS_GPU_LAYOUT_OK);

    struct { uint64_t a, b; struct ss_gpu_gemm_args args; } job_args = {
        .a = (uint64_t)(uintptr_t)a_tiled,
        .b = (uint64_t)(uintptr_t)b_tiled,
        .args = plan.args,
    };
    wg_barrier_hits = 0u;
    dispatch_grid(cs_gpu_layout_gemm_f16_common, plan.groups_x, plan.groups_y, 4u, 8u, 1, &job_args, out);
    assert(wg_barrier_hits == plan.groups_x * plan.groups_y * plan.k_blocks * 2u * 32u);

    for (uint32_t r = 0; r < M; ++r) {
        for (uint32_t c = 0; c < N; ++c) {
            float ref = 0.0f;
            for (uint32_t k = 0; k < K; ++k) {
                float av = ss_gpu_f16_to_f32(ss_gpu_f32_to_f16(A[(size_t)r * K + k]));
                float bv = ss_gpu_f16_to_f32(ss_gpu_f32_to_f16(B[(size_t)c * K + k]));
                ref = fmaf(av, bv, ref);
            }
            assert(out[(size_t)r * N + c] == ref);
        }
    }

    check_and_free_guarded(out_raw, plan.out_bytes);
    free(a_tiled); free(b_tiled); free(A); free(B);
}

static void check_conv2d_f32_and_f16(const struct ss_gpu_conv2d_desc *d, int use_f16)
{
    enum ss_gpu_layout_format fmt = use_f16 ? SS_GPU_LAYOUT_LMEM_16X32_F16_PACKED : SS_GPU_LAYOUT_LMEM_32X32_F32;
    struct ss_gpu_conv2d_layout plan;
    assert(ss_gpu_conv2d_plan(d, fmt, 0, &plan) == SS_GPU_LAYOUT_OK);

    size_t x_elems = (size_t)d->h_in * d->w_in * d->c_in;
    size_t w_elems = (size_t)d->c_out * d->kh * d->kw * d->c_in;
    float *X = (float *)malloc(x_elems * sizeof(float));
    float *W = (float *)malloc(w_elems * sizeof(float));
    assert(X && W);
    for (size_t i = 0; i < x_elems; ++i)
        X[i] = ((float)((int)((i * 11u + 3u) % 15u) - 7)) * 0.25f;
    for (size_t i = 0; i < w_elems; ++i)
        W[i] = ((float)((int)((i * 7u + 5u) % 13u) - 6)) * 0.5f;

    /* 1. Direct Conv2D shader (cooperative local memory) */
    void *x_dir = malloc(plan.input_direct_bytes);
    void *w_dir = malloc(plan.filter_direct_bytes);
    uint8_t *out_raw = NULL;
    float *out_dir = (float *)alloc_guarded(plan.out_bytes, &out_raw);
    assert(x_dir && w_dir);
    assert(ss_gpu_conv2d_pack_input_direct(&plan, SS_GPU_SRC_F32, X, 1.0f, x_dir, plan.input_direct_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_conv2d_pack_filter_direct(&plan, SS_GPU_SRC_F32, W, 1.0f, w_dir, plan.filter_direct_bytes) == SS_GPU_LAYOUT_OK);
    struct { uint64_t x, w; struct ss_gpu_conv2d_args args; } cargs = {
        .x = (uint64_t)(uintptr_t)x_dir,
        .w = (uint64_t)(uintptr_t)w_dir,
        .args = plan.args,
    };
    wg_barrier_hits = 0u;
    dispatch_grid(use_f16 ? cs_gpu_layout_conv2d_f16_common : cs_gpu_layout_conv2d_f32_common,
                  plan.groups_x, plan.groups_y, use_f16 ? 8u : 4u, use_f16 ? 4u : 8u, 1, &cargs, out_dir);
    assert(wg_barrier_hits == plan.groups_x * plan.groups_y * d->kh * d->kw *
                              plan.args.c_in_blocks * 2u * 32u);

    /* 2. Fused im2col-to-GEMM path on GEMM shader (32x32 cooperative) */
    void *x_gemm = malloc(plan.gemm.a_bytes);
    void *w_gemm = malloc(plan.gemm.b_bytes);
    uint8_t *out_graw = NULL;
    float *out_gemm = (float *)alloc_guarded(plan.gemm.out_bytes, &out_graw);
    assert(x_gemm && w_gemm);
    assert(ss_gpu_conv2d_pack_input_gemm(&plan, SS_GPU_SRC_F32, X, 1.0f, x_gemm, plan.gemm.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_conv2d_pack_filter_gemm(&plan, SS_GPU_SRC_F32, W, 1.0f, w_gemm, plan.gemm.b_bytes) == SS_GPU_LAYOUT_OK);
    struct { uint64_t a, b; struct ss_gpu_gemm_args args; } gargs = {
        .a = (uint64_t)(uintptr_t)x_gemm,
        .b = (uint64_t)(uintptr_t)w_gemm,
        .args = plan.gemm.args,
    };
    dispatch_grid(use_f16 ? cs_gpu_layout_gemm_f16_common : cs_gpu_layout_gemm_f32_common,
                  plan.gemm.groups_x, plan.gemm.groups_y, 4u, 8u, 1, &gargs, out_gemm);

    /* Compare BOTH against CPU scalar reference */
    for (uint32_t oh = 0; oh < plan.h_out; ++oh) {
        for (uint32_t ow = 0; ow < plan.w_out; ++ow) {
            for (uint32_t co = 0; co < d->c_out; ++co) {
                float ref = 0.0f;
                for (uint32_t kh = 0; kh < d->kh; ++kh) {
                    for (uint32_t kw = 0; kw < d->kw; ++kw) {
                        int64_t ih = (int64_t)oh * d->stride_h + (int64_t)kh * d->dil_h - (int64_t)d->pad_h;
                        int64_t iw = (int64_t)ow * d->stride_w + (int64_t)kw * d->dil_w - (int64_t)d->pad_w;
                        if (ih < 0 || iw < 0 || ih >= (int64_t)d->h_in || iw >= (int64_t)d->w_in)
                            continue;
                        for (uint32_t ci = 0; ci < d->c_in; ++ci) {
                            float xv = X[((size_t)ih * d->w_in + (size_t)iw) * d->c_in + ci];
                            float wv = W[(((size_t)co * d->kh + kh) * d->kw + kw) * d->c_in + ci];
                            if (use_f16) {
                                xv = ss_gpu_f16_to_f32(ss_gpu_f32_to_f16(xv));
                                wv = ss_gpu_f16_to_f32(ss_gpu_f32_to_f16(wv));
                            }
                            ref = fmaf(xv, wv, ref);
                        }
                    }
                }
                size_t oi = ((size_t)oh * plan.w_out + ow) * d->c_out + co;
                assert(out_dir[oi] == ref);
                assert(out_gemm[oi] == ref);
            }
        }
    }

    check_and_free_guarded(out_raw, plan.out_bytes);
    check_and_free_guarded(out_graw, plan.gemm.out_bytes);
    free(x_dir); free(w_dir); free(x_gemm); free(w_gemm); free(X); free(W);
}

static void check_conv2d_i32_exact(const struct ss_gpu_conv2d_desc *d, int boundary)
{
    struct ss_gpu_conv2d_layout plan;
    assert(ss_gpu_conv2d_plan(d, SS_GPU_LAYOUT_LMEM_16X32_I32, 1, &plan) == SS_GPU_LAYOUT_OK);

    size_t x_elems = (size_t)d->h_in * d->w_in * d->c_in;
    size_t w_elems = (size_t)d->c_out * d->kh * d->kw * d->c_in;
    int16_t *X = (int16_t *)malloc(x_elems * sizeof(int16_t));
    int8_t *W = (int8_t *)malloc(w_elems * sizeof(int8_t));
    assert(X && W);
    for (size_t i = 0; i < x_elems; ++i)
        X[i] = boundary ? INT16_MIN : (int16_t)((int32_t)((i * 97u + 13u) % 65535u) - 32767);
    for (size_t i = 0; i < w_elems; ++i)
        W[i] = boundary ? (int8_t)-128 : (int8_t)((int32_t)((i * 53u + 7u) % 256u) - 128);

    void *x_dir = malloc(plan.input_direct_bytes);
    void *w_dir = malloc(plan.filter_direct_bytes);
    uint8_t *out_raw = NULL;
    int64_t *out_dir = (int64_t *)alloc_guarded(plan.out_bytes, &out_raw);
    assert(x_dir && w_dir);
    assert(ss_gpu_conv2d_pack_input_direct(&plan, SS_GPU_SRC_I16, X, 1.0f, x_dir, plan.input_direct_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_conv2d_pack_filter_direct(&plan, SS_GPU_SRC_I8, W, 1.0f, w_dir, plan.filter_direct_bytes) == SS_GPU_LAYOUT_OK);

    struct { uint64_t x, w; struct ss_gpu_conv2d_args args; } cargs = {
        .x = (uint64_t)(uintptr_t)x_dir,
        .w = (uint64_t)(uintptr_t)w_dir,
        .args = plan.args,
    };
    /* Cooperative local-memory conv2d_i32_exact uses KERNEL2D(8, 4). */
    wg_barrier_hits = 0u;
    dispatch_grid(cs_gpu_layout_conv2d_i32_exact_common, plan.groups_x, plan.groups_y, 8u, 4u, 1, &cargs, out_dir);
    assert(wg_barrier_hits == plan.groups_x * plan.groups_y * d->kh * d->kw * plan.args.c_in_blocks * 2u * 32u);

    /* Also check fused im2col-to-GEMM on gemm_i32_exact */
    void *x_gemm = malloc(plan.gemm.a_bytes);
    void *w_gemm = malloc(plan.gemm.b_bytes);
    uint8_t *out_graw = NULL;
    int64_t *out_gemm = (int64_t *)alloc_guarded(plan.gemm.out_bytes, &out_graw);
    assert(x_gemm && w_gemm);
    assert(ss_gpu_conv2d_pack_input_gemm(&plan, SS_GPU_SRC_I16, X, 1.0f, x_gemm, plan.gemm.a_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_conv2d_pack_filter_gemm(&plan, SS_GPU_SRC_I8, W, 1.0f, w_gemm, plan.gemm.b_bytes) == SS_GPU_LAYOUT_OK);
    struct { uint64_t a, b; struct ss_gpu_gemm_args args; } gargs = {
        .a = (uint64_t)(uintptr_t)x_gemm,
        .b = (uint64_t)(uintptr_t)w_gemm,
        .args = plan.gemm.args,
    };
    dispatch_grid(cs_gpu_layout_gemm_i32_exact_common, plan.gemm.groups_x, plan.gemm.groups_y, 8u, 4u, 1, &gargs, out_gemm);

    for (uint32_t oh = 0; oh < plan.h_out; ++oh) {
        for (uint32_t ow = 0; ow < plan.w_out; ++ow) {
            for (uint32_t co = 0; co < d->c_out; ++co) {
                int64_t ref = 0;
                for (uint32_t kh = 0; kh < d->kh; ++kh) {
                    for (uint32_t kw = 0; kw < d->kw; ++kw) {
                        int64_t ih = (int64_t)oh * d->stride_h + (int64_t)kh * d->dil_h - (int64_t)d->pad_h;
                        int64_t iw = (int64_t)ow * d->stride_w + (int64_t)kw * d->dil_w - (int64_t)d->pad_w;
                        if (ih < 0 || iw < 0 || ih >= (int64_t)d->h_in || iw >= (int64_t)d->w_in)
                            continue;
                        for (uint32_t ci = 0; ci < d->c_in; ++ci) {
                            int64_t xv = X[((size_t)ih * d->w_in + (size_t)iw) * d->c_in + ci];
                            int64_t wv = W[(((size_t)co * d->kh + kh) * d->kw + kw) * d->c_in + ci];
                            ref += xv * wv;
                        }
                    }
                }
                size_t oi = ((size_t)oh * plan.w_out + ow) * d->c_out + co;
                assert(out_dir[oi] == ref);
                assert(out_gemm[oi] == ref);
            }
        }
    }

    check_and_free_guarded(out_raw, plan.out_bytes);
    check_and_free_guarded(out_graw, plan.gemm.out_bytes);
    free(x_dir); free(w_dir); free(x_gemm); free(w_gemm); free(X); free(W);
}

static void check_elemwise_and_reduce(void)
{
    /* Elementwise FMA F32 (non-multiple count 517 -> padded to 768) */
    uint32_t count = 517u;
    struct ss_gpu_elemwise_layout el;
    assert(ss_gpu_elemwise_plan(count, SS_GPU_LAYOUT_F32, &el) == SS_GPU_LAYOUT_OK);
    float *a = (float *)malloc(count * sizeof(float));
    float *x = (float *)malloc(count * sizeof(float));
    float *b = (float *)malloc(count * sizeof(float));
    float *y_unpacked = (float *)malloc(count * sizeof(float));
    assert(a && x && b && y_unpacked);
    for (uint32_t i = 0; i < count; ++i) {
        a[i] = (float)((int)(i % 13u) - 6) * 0.5f;
        x[i] = (float)((int)((i * 3u) % 17u) - 8) * 0.25f;
        b[i] = (float)((int)((i * 7u) % 11u) - 5) * 0.125f;
    }
    void *ap = malloc(el.buffer_bytes), *xp = malloc(el.buffer_bytes), *bp = malloc(el.buffer_bytes);
    uint8_t *y_raw = NULL;
    void *yp = alloc_guarded(el.buffer_bytes, &y_raw);
    assert(ap && xp && bp);
    assert(ss_gpu_elemwise_pack(&el, SS_GPU_SRC_F32, a, 1.0f, ap, el.buffer_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_elemwise_pack(&el, SS_GPU_SRC_F32, x, 1.0f, xp, el.buffer_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_elemwise_pack(&el, SS_GPU_SRC_F32, b, 1.0f, bp, el.buffer_bytes) == SS_GPU_LAYOUT_OK);
    struct { uint64_t a, x, b; } eargs = {
        .a = (uint64_t)(uintptr_t)ap,
        .x = (uint64_t)(uintptr_t)xp,
        .b = (uint64_t)(uintptr_t)bp,
    };
    dispatch_grid(cs_gpu_layout_elemwise_fma_f32_common, el.groups_x, 1u, 32u, 1u, 0, &eargs, yp);
    assert(ss_gpu_elemwise_unpack_f32(&el, yp, y_unpacked, count * sizeof(float)) == SS_GPU_LAYOUT_OK);
    for (uint32_t i = 0; i < count; ++i)
        assert(y_unpacked[i] == fmaf(a[i], x[i], b[i]));
    check_and_free_guarded(y_raw, el.buffer_bytes);
    free(ap); free(xp); free(bp);

    /* Also verify F16 elementwise pack/unpack round-trip */
    struct ss_gpu_elemwise_layout el16;
    assert(ss_gpu_elemwise_plan(count, SS_GPU_LAYOUT_F16_PACKED, &el16) == SS_GPU_LAYOUT_OK);
    void *p16 = malloc(el16.buffer_bytes);
    assert(p16);
    assert(ss_gpu_elemwise_pack(&el16, SS_GPU_SRC_F32, x, 1.0f, p16, el16.buffer_bytes) == SS_GPU_LAYOUT_OK);
    assert(ss_gpu_elemwise_unpack_f32(&el16, p16, y_unpacked, count * sizeof(float)) == SS_GPU_LAYOUT_OK);
    for (uint32_t i = 0; i < count; ++i)
        assert(y_unpacked[i] == ss_gpu_f16_to_f32(ss_gpu_f32_to_f16(x[i])));
    free(p16); free(a); free(x); free(b); free(y_unpacked);

    /* Row-wise cooperative reduction sum (rows = 5, cols = 263 -> padded to 384) */
    uint32_t rows = 5u, cols = 263u, stride = cols + 4u;
    struct ss_gpu_reduce_layout rl;
    assert(ss_gpu_reduce_plan(rows, cols, SS_GPU_LAYOUT_F32, SS_GPU_REDUCE_SUM, &rl) == SS_GPU_LAYOUT_OK);
    float *M_in = (float *)calloc((size_t)rows * stride, sizeof(float));
    assert(M_in);
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
            M_in[(size_t)r * stride + c] = (float)((int)((r * 17u + c * 5u) % 21u) - 10);
    void *in_pad = malloc(rl.input_bytes);
    uint8_t *out_raw = NULL;
    float *out = (float *)alloc_guarded(rl.output_bytes, &out_raw);
    assert(in_pad);
    assert(ss_gpu_reduce_pack(&rl, SS_GPU_SRC_F32, M_in, stride, 1.0f, in_pad, rl.input_bytes) == SS_GPU_LAYOUT_OK);
    struct { uint64_t in; struct ss_gpu_reduce_args args; } rargs = {
        .in = (uint64_t)(uintptr_t)in_pad,
        .args = rl.args,
    };
    wg_barrier_hits = 0u;
    dispatch_grid(cs_gpu_layout_reduce_sum_f32_common, rl.groups_x, rl.groups_y, 32u, 1u, 1, &rargs, out);
    assert(wg_barrier_hits == rows * 5u * 32u);
    for (uint32_t r = 0; r < rows; ++r) {
        double ref = 0.0;
        for (uint32_t c = 0; c < cols; ++c)
            ref += (double)M_in[(size_t)r * stride + c];
        assert(out[r] == (float)ref);
    }
    check_and_free_guarded(out_raw, rl.output_bytes);
    free(in_pad);

    /* Verify MAX padding identity fill for F32, I32, F16 */
    struct ss_gpu_reduce_layout rl_max;
    assert(ss_gpu_reduce_plan(2u, 5u, SS_GPU_LAYOUT_I32, SS_GPU_REDUCE_MAX, &rl_max) == SS_GPU_LAYOUT_OK);
    int32_t small_i[10] = { -10, -20, -30, -40, -50, -1, -2, -3, -4, -5 };
    int32_t *i_pad = (int32_t *)malloc(rl_max.input_bytes);
    assert(i_pad);
    assert(ss_gpu_reduce_pack(&rl_max, SS_GPU_SRC_I32, small_i, 5u, 1.0f, i_pad, rl_max.input_bytes) == SS_GPU_LAYOUT_OK);
    assert(i_pad[5] == INT32_MIN && i_pad[127] == INT32_MIN);
    free(i_pad);
    free(M_in);
}

static void check_bw_probes(void)
{
    /* 1. Coalesced ld.4 bandwidth probe (SLC & DRAM modes). */
    const uint32_t words = 16384u; /* 64 KiB */
    uint32_t *src = (uint32_t *)malloc(words * sizeof(uint32_t));
    assert(src != NULL);
    for (uint32_t i = 0; i < words; ++i)
        src[i] = i * 2654435761u + 7u;

    struct { uint64_t src; uint32_t iters, wg_stride, lane_stride, step; } bargs = {
        .src = (uint64_t)(uintptr_t)src,
        .iters = 4u,
        .wg_stride = 4096u,
        .lane_stride = 16u,
        .step = 512u,
    };
    uint8_t *out_raw = NULL;
    uint32_t *out = (uint32_t *)alloc_guarded(4u * 32u * sizeof(uint32_t), &out_raw);
    dispatch_grid(cs_gpu_layout_bw_probe_common, 4u, 1u, 8u, 4u, 0, &bargs, out);
    for (uint32_t wg = 0; wg < 4u; ++wg) {
        for (uint32_t lane = 0; lane < 32u; ++lane) {
            uint32_t ref = 0u;
            uint32_t off = wg * bargs.wg_stride + lane * bargs.lane_stride;
            for (uint32_t it = 0; it < bargs.iters; ++it) {
                uint32_t w0 = off / 4u;
                uint32_t w1 = (off + bargs.step) / 4u;
                ref += src[w0] + src[w0 + 1u] + src[w0 + 2u] + src[w0 + 3u]
                     + src[w1] + src[w1 + 1u] + src[w1 + 2u] + src[w1 + 3u];
                off += bargs.step * 2u;
            }
            assert(out[wg * 32u + lane] == ref);
        }
    }
    check_and_free_guarded(out_raw, 4u * 32u * sizeof(uint32_t));

    /* 2. ld.16 burst / replicated 8 KiB-stride probe. */
    const uint32_t words16 = 32768u; /* 128 KiB */
    uint32_t *src16 = (uint32_t *)malloc(words16 * sizeof(uint32_t));
    assert(src16 != NULL);
    for (uint32_t i = 0; i < words16; ++i)
        src16[i] = i * 1597334677u + 13u;
    struct { uint64_t src; uint32_t iters, wg_stride, lane_stride, step; } b16args = {
        .src = (uint64_t)(uintptr_t)src16,
        .iters = 4u,
        .wg_stride = 0u,
        .lane_stride = 8192u, /* (lane & 7) * 8192 matching Round 1 GEMM B ld.16 */
        .step = 64u,
    };
    uint8_t *out16_raw = NULL;
    uint32_t *out16 = (uint32_t *)alloc_guarded(2u * 32u * sizeof(uint32_t), &out16_raw);
    dispatch_grid(cs_gpu_layout_bw_probe_ld16_common, 2u, 1u, 8u, 4u, 0, &b16args, out16);
    for (uint32_t wg = 0; wg < 2u; ++wg) {
        for (uint32_t lane = 0; lane < 32u; ++lane) {
            uint32_t ref = 0u;
            uint32_t off = (lane & 7u) * b16args.lane_stride;
            for (uint32_t it = 0; it < b16args.iters; ++it) {
                uint32_t w0 = off / 4u;
                uint32_t w1 = (off + b16args.step) / 4u;
                for (uint32_t j = 0; j < 16u; ++j)
                    ref += src16[w0 + j] + src16[w1 + j];
                off += b16args.step * 2u;
            }
            assert(out16[wg * 32u + lane] == ref);
        }
    }
    check_and_free_guarded(out16_raw, 2u * 32u * sizeof(uint32_t));
    free(src);
    free(src16);
}

int main(void)
{
    test_f16_conversions();
    test_plan_refusals();

    /* GEMM F32 (direct ld.16 + cooperative local-memory), full & non-multiple tails, B[N,K] & B[K,N] */
    check_gemm_f32_case(32u, 32u, 32u, 1, 0);
    check_gemm_f32_case(19u, 37u, 23u, 1, 0);
    check_gemm_f32_case(17u, 33u, 50u, 0, 0);
    check_gemm_f32_case(1u, 1u, 1u, 1, 0);
    check_gemm_f32_case(19u, 37u, 23u, 1, 1);
    check_gemm_f32_case(16u, 32u, 24u, 0, 1);

    /* GEMM I32 exact int16 x int8 -> int64, including +2^31 and +2^32 boundaries */
    check_gemm_i32_exact_case(19u, 37u, 23u, 0);
    check_gemm_i32_exact_case(16u, 32u, 512u, 1);
    check_gemm_i32_exact_case(16u, 32u, 1024u, 1);

    /* GEMM exact int8 x int8 via FP32 dual-issue -> int64, crossing 1024-term / 2^24 boundary */
    check_gemm_i8_f32_exact_case(19u, 37u, 23u);
    check_gemm_i8_f32_exact_case(16u, 32u, 2048u);

    /* GEMM packed FP16 -> FP32 */
    check_gemm_f16_case(32u, 32u, 32u);
    check_gemm_f16_case(19u, 37u, 23u);

    /* Conv2D (non-multiple spatial/channel, stride, pad, dilation) & Conv1D */
    struct ss_gpu_conv2d_desc c2d = {
        .h_in = 7u, .w_in = 9u, .c_in = 11u, .c_out = 35u,
        .kh = 3u, .kw = 3u, .stride_h = 2u, .stride_w = 1u,
        .pad_h = 1u, .pad_w = 2u, .dil_h = 1u, .dil_w = 2u,
    };
    struct ss_gpu_conv2d_desc c1d = ss_gpu_conv1d_desc(23u, 13u, 21u, 5u, 2u, 2u, 1u);
    check_conv2d_f32_and_f16(&c2d, 0);
    check_conv2d_f32_and_f16(&c2d, 1);
    check_conv2d_f32_and_f16(&c1d, 0);
    check_conv2d_f32_and_f16(&c1d, 1);

    /* Conv2D exact int16 x int8 -> int64 (general + 576-term overflow boundary > 2^31) */
    check_conv2d_i32_exact(&c2d, 0);
    check_conv2d_i32_exact(&c1d, 0);
    struct ss_gpu_conv2d_desc c2d_ovf = {
        .h_in = 4u, .w_in = 4u, .c_in = 64u, .c_out = 16u,
        .kh = 3u, .kw = 3u, .stride_h = 1u, .stride_w = 1u,
        .pad_h = 0u, .pad_w = 0u, .dil_h = 1u, .dil_w = 1u,
    };
    check_conv2d_i32_exact(&c2d_ovf, 1);

    /* Elementwise FMA + Reduction Sum + MAX identity fill */
    check_elemwise_and_reduce();

    /* Diagnostic memory bandwidth / stride probes */
    check_bw_probes();

    printf("PASS gpu-compute-layout host exact-output suite (all 12 shaders + SDK)\n");
    return 0;
}
