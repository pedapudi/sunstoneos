/* Exercise the real Crypto Engine service (apps/os/ce.c) and pure descriptor builders (drivers/crypto/a733_ce.c)
 * against a hardware model of the sun60iw2 non-secure CE bank (0x04603000), CCU, RTC, GIC-600 and cache.
 *
 * Covers:
 * - Cold and boot-ROM-enabled bring-up in exact vendor 6-step order, preserving MBUS neighbor bits (0x40302)
 * - Shared CCU writes via os_owner_update only; private CE registers via os_owner_rd/wr without the global lock
 * - Zero AT translations, zero CCU reads and zero global-lock updates during steady-state hash, AES and TRNG
 * - FIPS 180-4 SHA-256 and RFC 4231 HMAC-SHA256 known-answer vectors (including multi-chunk and >block keys)
 * - MD5, SHA-1, SHA-224, SHA-384, SHA-512 and SM3 padding, multi-chunk IV chaining and HMAC flows
 * - NIST SP 800-38A FIPS 197 AES-128/192/256 ECB, CBC and CTR encrypt/decrypt, in-place, chaining and scrubbing
 * - TRNG reservoir refill, ready threshold, draw, stats and all-zero-block fault containment
 * - Fault isolation (bad mapping, bad GIC route, bad parent clock, CCU refusal, CE_ERR, bad ISR, timeout)
 * - Finite chunk-scaled watchdog bounds (os_owner_call_for) and OS stop (ce_close) idle, active and post-fault. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#define SUNSTONE_OS_H
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define vTaskSuspend(t) abort()
#ifndef portGET_CORE_ID
#define portGET_CORE_ID() 0
#endif
#ifndef taskENTER_CRITICAL_FROM_ISR
#define taskENTER_CRITICAL_FROM_ISR() ((UBaseType_t)0)
#define taskEXIT_CRITICAL_FROM_ISR(s) ((void)(s))
#endif

static void xTaskNotifyGive(TaskHandle_t t);
int os_ce_entropy_ready(void);

#include "../apps/os/os-services.h"
#include "a733_clock_leases.h"
struct a733_pin_handoff;

static int service_open_ok = 1, service_running_flag;
static int os_service_open(enum os_service s) { assert(s == OS_SERVICE_CE); return service_open_ok ? 0 : -1; }
static void os_service_ready(enum os_service s) { assert(s == OS_SERVICE_CE); service_running_flag = 1; }
static int os_service_running(enum os_service s) { assert(s == OS_SERVICE_CE); return service_running_flag; }

static struct {
    struct { struct a733_clock_leases clocks; } shared;
} providers;

/* Host DMA page mapped into 40-bit physical space at DMA_PA_BASE. */
#define DMA_PA_BASE UINT64_C(0x44000000)
static _Alignas(4096) uint8_t dma_page[4096];
static uint64_t dma_pa_override;
static uint64_t gic_route_reg;

#define CE_GIC_ROUTE_DEFINED
static uint64_t ce_gic_route(uintptr_t a)
{
    assert(a == UINT32_C(0x03400000) + 0x6640u);
    return gic_route_reg;
}

#define CE_DMA_PA_DEFINED
static uint64_t ce_dma_pa(uint64_t base)
{
    if (dma_pa_override) return dma_pa_override;
    assert(base == (uint64_t)(uintptr_t)dma_page);
    return DMA_PA_BASE;
}

#include "../apps/os/ce.c"

/* --- OS/RTOS stubs -------------------------------------------------------------------------------------------------- */
static unsigned waiter_notifies, owner_notifies, isr_notifies;
static TaskHandle_t last_notified;

void platform_panic(const char *file, unsigned line) { fprintf(stderr, "panic %s:%u\n", file, line); abort(); }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)(uintptr_t)1; }
static void xTaskNotifyGive(TaskHandle_t t)
{
    last_notified = t;
    if (t == ce_owner.task) ++owner_notifies;
    else ++waiter_notifies;
}
void *os_guarded_task_stack(uint32_t words) { (void)words; static StackType_t stack[2048]; return stack; }
TaskHandle_t os_task_create_static_affinity_set(const void *space, TaskFunction_t entry, const char *name,
    uint32_t words, void *arg, UBaseType_t priority, StackType_t *stack, StaticTask_t *task, UBaseType_t affinity)
{
    (void)words; (void)stack;
    assert(!space && entry == ce_task && !strcmp(name, "os-ce") && !arg && priority == 4 && affinity == 1 &&
           task == &ce_tcb);
    return (TaskHandle_t)task;
}

static unsigned faults, fault_step, closed_calls;
static uint32_t fault_detail;
static int closed_result;
static uint64_t last_extra_us;

int os_owner_register(struct os_owner *o, enum os_quiesce_owner d, enum os_service s)
{
    assert(o == &ce_owner && d == OS_QUIESCE_CE && s == OS_SERVICE_CE);
    o->quiesce.owner = (unsigned)d;
    return 1;
}
void os_owner_begin(struct os_owner *o) { (void)o; }
int os_owner_start(struct os_owner *o) { return o && o->task && os_service_open(OS_SERVICE_CE) >= 0; }
void os_owner_fault(struct os_owner *o, unsigned step, uint32_t detail)
{
    assert(o == &ce_owner);
    atomic_store_explicit(&o->unserved, 1, memory_order_release);
    ++faults; fault_step = step; fault_detail = detail;
}
void os_owner_closed(struct os_owner *o, int ok) { assert(o == &ce_owner); ++closed_calls; closed_result = ok; }
void os_owner_notify_from_isr(const struct os_owner *o) { assert(o == &ce_owner); ++isr_notifies; }
struct os_owner_call *os_owner_take(struct os_owner *o) { (void)o; return NULL; }
struct os_owner_call *os_owner_next_until(struct os_owner *o, uint64_t until, int *stop)
{ (void)o; (void)until; *stop = 0; return NULL; }
unsigned os_owner_call_op(const struct os_owner_call *c) { (void)c; abort(); }
void *os_owner_call_arg(const struct os_owner_call *c) { (void)c; abort(); }
void os_owner_finish(struct os_owner_call *c, int r) { (void)c; (void)r; abort(); }
int os_quiesce_requested(const struct os_quiesce *q) { (void)q; return 0; }
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *q) { (void)q; return OS_QUIESCE_PENDING; }

int os_owner_call_for(struct os_owner *o, unsigned op, void *arg, uint64_t extra_us)
{
    assert(o == &ce_owner && extra_us > 0 && extra_us < UINT64_MAX - o->bound_us);
    last_extra_us = extra_us;
    if (atomic_load_explicit(&o->unserved, memory_order_acquire)) return -1;
    return dispatch(op, arg);
}

/* --- Reference SHA-256 and AES-128/192/256 for the hardware model --------------------------------------------------- */
static uint32_t load_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void store_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static void sha256_compress(uint32_t s[8], const uint8_t blk[64])
{
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
    };
    uint32_t w[64];
    for (unsigned i = 0; i < 16; ++i) w[i] = load_be32(blk + 4u * i);
    for (unsigned i = 16; i < 64; ++i) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h0 = s[7];
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h0 + S1 + ch + K[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h0 = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d; s[4] += e; s[5] += f; s[6] += g; s[7] += h0;
}

static const uint8_t aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};
static uint8_t aes_isbox[256];
static uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u)); }
static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    for (unsigned i = 0; i < 8; ++i) { if (b & 1u) p ^= a; a = xtime(a); b >>= 1; }
    return p;
}
static unsigned aes_expand(const uint8_t *key, unsigned key_bytes, uint8_t rk[240])
{
    static const uint8_t rcon[11] = {0,1,2,4,8,16,32,64,128,27,54};
    const unsigned nk = key_bytes / 4u, nr = nk + 6u;
    memcpy(rk, key, key_bytes);
    for (unsigned i = nk; i < 4u * (nr + 1u); ++i) {
        uint8_t t[4];
        memcpy(t, rk + 4u * (i - 1u), 4);
        if (i % nk == 0) {
            uint8_t tmp = t[0];
            t[0] = aes_sbox[t[1]] ^ rcon[i / nk]; t[1] = aes_sbox[t[2]]; t[2] = aes_sbox[t[3]]; t[3] = aes_sbox[tmp];
        } else if (nk > 6u && i % nk == 4u) {
            for (unsigned j = 0; j < 4; ++j) t[j] = aes_sbox[t[j]];
        }
        for (unsigned j = 0; j < 4; ++j) rk[4u * i + j] = rk[4u * (i - nk) + j] ^ t[j];
    }
    return nr;
}
static void aes_enc_block(const uint8_t *rk, unsigned nr, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    for (unsigned i = 0; i < 16; ++i) s[i] = in[i] ^ rk[i];
    for (unsigned r = 1; r <= nr; ++r) {
        uint8_t t[16];
        for (unsigned i = 0; i < 16; ++i) t[i] = aes_sbox[s[i]];
        uint8_t u[16] = {
            t[0],t[5],t[10],t[15], t[4],t[9],t[14],t[3],
            t[8],t[13],t[2],t[7],  t[12],t[1],t[6],t[11],
        };
        if (r < nr) {
            for (unsigned c = 0; c < 4; ++c) {
                uint8_t *p = u + 4u * c;
                uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
                s[4u*c+0] = gmul(a0,2)^gmul(a1,3)^a2^a3;
                s[4u*c+1] = a0^gmul(a1,2)^gmul(a2,3)^a3;
                s[4u*c+2] = a0^a1^gmul(a2,2)^gmul(a3,3);
                s[4u*c+3] = gmul(a0,3)^a1^a2^gmul(a3,2);
            }
        } else {
            memcpy(s, u, 16);
        }
        for (unsigned i = 0; i < 16; ++i) s[i] ^= rk[16u * r + i];
    }
    memcpy(out, s, 16);
}
static void aes_dec_block(const uint8_t *rk, unsigned nr, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    for (unsigned i = 0; i < 16; ++i) s[i] = in[i] ^ rk[16u * nr + i];
    for (unsigned r = nr; r-- > 0;) {
        uint8_t u[16] = {
            s[0],s[13],s[10],s[7], s[4],s[1],s[14],s[11],
            s[8],s[5],s[2],s[15],  s[12],s[9],s[6],s[3],
        };
        for (unsigned i = 0; i < 16; ++i) s[i] = aes_isbox[u[i]] ^ rk[16u * r + i];
        if (r > 0) {
            for (unsigned c = 0; c < 4; ++c) {
                uint8_t a0 = s[4u*c+0], a1 = s[4u*c+1], a2 = s[4u*c+2], a3 = s[4u*c+3];
                s[4u*c+0] = gmul(a0,14)^gmul(a1,11)^gmul(a2,13)^gmul(a3,9);
                s[4u*c+1] = gmul(a0,9)^gmul(a1,14)^gmul(a2,11)^gmul(a3,13);
                s[4u*c+2] = gmul(a0,13)^gmul(a1,9)^gmul(a2,14)^gmul(a3,11);
                s[4u*c+3] = gmul(a0,11)^gmul(a1,13)^gmul(a2,9)^gmul(a3,14);
            }
        }
    }
    memcpy(out, s, 16);
}

/* --- Hardware model (CCU, RTC, GIC-600, CE NS, umem, cache, AT) ----------------------------------------------------- */
static uint64_t now_us;
static uint32_t rtc_xo, ccu_ref, ccu_pll, ccu_a, ccu_b, ccu_g, ccu_s;
static uint32_t ccu_fab[3], ccu_ac0, ccu_ac4, ccu_5e4;
static uint32_t gic_isenabler, gic_ispendr, gic_isactiver, gic_ipriority, gic_icfgr;
static uint32_t ce_tsk0, ce_tsk1, ce_icr, ce_isr, ce_tlr, ce_err, ce_lpc;

static unsigned count_at, count_ccu_rd, count_ccu_update, count_cache_ops, count_tasks;
static unsigned ccu_fail_on_update, ccu_updates_seen;
static int fail_clock_acquire, fail_clock_release, fail_umem_alloc, fail_map_idx = -1, fail_cache_at = -1;
static unsigned cache_ops_seen;
static int inject_trng_zero, inject_timeout, inject_bad_isr;
static uint32_t inject_err;
static uint32_t prng_state = 0x13579bdfu;

struct ccu_step { uintptr_t a; uint32_t mask, val; };
static struct ccu_step ccu_log[32];
static unsigned ccu_log_n;

static int clock_token_held, clock_retained;
static int umem_allocated, umem_device_owned;
static struct umem fake_ledger;

struct umem *os_large_umem(void) { return &fake_ledger; }
int umem_alloc(struct umem *u, const struct umem_request *req, struct umem_buf *out)
{
    assert(u == &fake_ledger && req->bytes == 4096 && req->align == 4096 && req->device_mask == UMEM_DEV_CRYPTO);
    if (fail_umem_alloc) return -1;
    assert(!umem_allocated);
    umem_allocated = 1;
    out->base = (uint64_t)(uintptr_t)dma_page;
    out->bytes = 4096;
    out->generation = 7;
    return UMEM_OK;
}
int umem_ready(const struct umem *u, const struct umem_buf *b) { assert(u == &fake_ledger); return b->generation == 7; }
int umem_handoff(struct umem *u, const struct umem_buf *b, enum umem_state from, enum umem_state to,
    const struct umem_range *ranges, unsigned count)
{
    (void)ranges; (void)count;
    assert(u == &fake_ledger && b->generation == 7);
    if (from == UMEM_CPU && to == UMEM_DEVICE) { assert(!umem_device_owned); umem_device_owned = 1; return UMEM_OK; }
    if (from == UMEM_DEVICE && to == UMEM_CPU) { assert(umem_device_owned); umem_device_owned = 0; return UMEM_OK; }
    abort();
}
int umem_free(struct umem *u, const struct umem_buf *b)
{
    assert(u == &fake_ledger && umem_allocated && !umem_device_owned && b->generation == 7);
    umem_allocated = 0;
    return UMEM_OK;
}

int os_owner_clock(uint64_t owner, a733_clock_mask_t shared, a733_clock_mask_t exclusive, struct a733_clock_token *t)
{
    assert(owner == CE_OWNER && exclusive == A733_CLOCK_CE &&
           shared == (A733_CLOCK_PERI0 | A733_CLOCK_REF | A733_CLOCK_OSC | A733_CLOCK_FABRIC | A733_CLOCK_RC16M));
    if (fail_clock_acquire) return 0;
    assert(!clock_token_held);
    clock_token_held = 1;
    t->id = 42;
    return 1;
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    if (!t->id) return 1;
    if (fail_clock_release) return 0;
    assert(clock_token_held && t->id == 42);
    clock_token_held = 0;
    *t = (struct a733_clock_token){0};
    return 1;
}
enum a733_clock_result a733_clock_retain(struct a733_clock_leases *l, const struct a733_clock_token *t)
{
    assert(l == &providers.shared.clocks && t->id == 42);
    clock_retained = 1;
    clock_token_held = 0;
    return A733_CLOCK_OK;
}

int aarch64_device_translate(uintptr_t va, int write, struct aarch64_translation *out)
{
    (void)write;
    ++count_at;
    if (fail_map_idx >= 0 && (int)count_at == fail_map_idx) return 0;
    const uintptr_t dma_va = (uintptr_t)dma_page;
    if (va >= dma_va && va < dma_va + sizeof(dma_page)) {
        out->physical = DMA_PA_BASE + (va - dma_va);
        out->attributes = A733_MAIR_NORMAL_WB;
        out->shareability = 3u; /* PAR_EL1.SH inner-shareable */
        return 1;
    }
    out->physical = va;
    out->attributes = A733_MAIR_DEVICE_NGNRNE;
    out->shareability = 2u; /* PAR_EL1.SH outer-shareable */
    return 1;
}

static unsigned clean_seq, desc_cleaned_at;
int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t va, size_t bytes)
{
    assert((va & 63u) == 0 && bytes > 0 && (bytes & 63u) == 0);
    const uintptr_t dma_va = (uintptr_t)dma_page;
    const uintptr_t pool_va = (uintptr_t)pool.bytes;
    const int in_dma = va >= dma_va && va + bytes <= dma_va + sizeof(dma_page);
    const int in_pool = va >= pool_va && va + bytes <= pool_va + sizeof(pool.bytes);
    assert(in_dma || in_pool);
    ++count_cache_ops;
    ++cache_ops_seen;
    if (fail_cache_at >= 0 && (int)cache_ops_seen == fail_cache_at) return 0;
    if (in_dma && (op == AARCH64_CACHE_CLEAN || op == AARCH64_CACHE_CLEAN_INVALIDATE) &&
        va <= dma_va && va + bytes >= dma_va + 256u)
        desc_cleaned_at = ++clean_seq;
    return 1;
}

int gicv3_spi_rearm(const struct gicv3_spi *s)
{
    assert(s == &ce_line);
    gic_isenabler |= CE_BIT200;
    return 1;
}
int gicv3_spi_mask(const struct gicv3_spi *s)
{
    assert(s == &ce_line);
    gic_isenabler &= ~CE_BIT200;
    return 1;
}
int gicv3_spi_masked(const struct gicv3_spi *s)
{
    assert(s == &ce_line);
    return (gic_isenabler & CE_BIT200) == 0;
}

uint64_t os_owner_now_us(void) { return now_us; }
void os_owner_sleep_us(uint64_t us) { now_us += us; }

static void *pa_to_dma(uint64_t pa, size_t bytes)
{
    assert(pa >= DMA_PA_BASE && pa + bytes <= DMA_PA_BASE + sizeof(dma_page));
    return dma_page + (pa - DMA_PA_BASE);
}

static uint64_t load_le40(const uint8_t *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32);
}

static void execute_ce_descriptor(uint32_t doorbell)
{
    assert(ccu_ac0 == 0x81000000u && ccu_ac4 == 0x00030003u && (ccu_5e4 & 4u));
    assert((ce_icr & 4u) && (gic_isenabler & CE_BIT200));
    assert(desc_cleaned_at > 0);
    desc_cleaned_at = 0;
    ++count_tasks;

    if (inject_timeout) return;
    if (inject_err) { ce_err = inject_err; ce_isr = 0x10u; os_ce_irq(); return; }
    if (inject_bad_isr) { ce_isr = 0x20u; os_ce_irq(); return; }

    const uint64_t tsk_pa = ((uint64_t)(ce_tsk1 & 0xffu) << 32) | ce_tsk0;
    const uint8_t *d = pa_to_dma(tsk_pa, 256u);

    if (doorbell == A733_CE_TLR_HASH_RBG) {
        const uint32_t hdr = load_le32(d + 0);
        const uint32_t cmd = load_le32(d + 4);
        assert((hdr & 0xffffefffu) == 0x10002u || hdr == 0x10102u || hdr == 0x11002u);
        if (cmd == 0x203u) {
            /* TRNG with SHA-256 conditioner (sun60iw2 hash/RBG descriptor). */
            assert(hdr == 0x11002u);
            const uint64_t out_pa = load_le40(d + 29);
            const uint32_t bytes = load_le32(d + 40);
            uint8_t *out = pa_to_dma(out_pa, bytes);
            if (inject_trng_zero) {
                memset(out, 0, bytes);
            } else {
                for (uint32_t i = 0; i < bytes; ++i) {
                    prng_state = prng_state * 1664525u + 1013904223u;
                    out[i] = (uint8_t)(prng_state >> 24);
                }
                out[0] |= 1u;
            }
        } else {
            /* Hash descriptor (methods 0..6: MD5..SM3, software padding, LPKG clear). */
            assert(cmd <= SS_CE_SM3 && (hdr & (1u << 12)) == 0);
            const int cont = (hdr & (1u << 8)) != 0;
            const uint64_t data_bits = load_le40(d + 8);
            const uint64_t iv_pa = load_le40(d + 18);
            const uint64_t in_pa = load_le40(d + 24);
            const uint64_t out_pa = load_le40(d + 29);
            const uint32_t in_bytes = load_le32(d + 36);
            const uint32_t out_bytes = load_le32(d + 40);
            const uint64_t total_bits = ((uint64_t)load_le32(d + 200) << 32) | load_le32(d + 204);
            assert(data_bits == (uint64_t)in_bytes * 8u && total_bits >= data_bits);
            assert((in_bytes % a733_ce_digest_block(cmd)) == 0 && out_bytes == a733_ce_digest_state(cmd));
            const uint8_t *src = pa_to_dma(in_pa, in_bytes);
            uint8_t *dst = pa_to_dma(out_pa, out_bytes);
            if (cmd == SS_CE_SHA256) {
                static const uint32_t iv0[8] = {
                    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
                };
                uint32_t s[8];
                if (cont) {
                    const uint8_t *iv = pa_to_dma(iv_pa, 32);
                    for (unsigned i = 0; i < 8; ++i) s[i] = load_be32(iv + 4u * i);
                } else {
                    memcpy(s, iv0, sizeof(s));
                }
                for (uint32_t off = 0; off < in_bytes; off += 64u) sha256_compress(s, src + off);
                for (unsigned i = 0; i < 8; ++i) store_be32(dst + 4u * i, s[i]);
            } else {
                uint8_t st[64] = {0};
                if (cont) memcpy(st, pa_to_dma(iv_pa, out_bytes), out_bytes);
                else st[0] = (uint8_t)(cmd ^ 0x5au);
                for (uint32_t i = 0; i < in_bytes; ++i)
                    st[i % out_bytes] = (uint8_t)((st[i % out_bytes] * 33u + src[i] + i) ^ cmd);
                memcpy(dst, st, out_bytes);
            }
        }
    } else if (doorbell == A733_CE_TLR_SYMM) {
        /* Symmetric AES descriptor (sun60iw2 5-byte-address layout). */
        const uint32_t task_id = load_le32(d + 0);
        const uint32_t comm_ctl = load_le32(d + 4);
        const uint32_t sym_ctl = load_le32(d + 8);
        const uint64_t key_pa = load_le40(d + 16);
        const uint64_t iv_pa = load_le40(d + 21);
        const uint64_t next_iv_pa = load_le40(d + 26);
        const uint32_t data_bytes = load_le32(d + 32);
        const uint64_t src_pa = load_le40(d + 36);
        const uint64_t dst_pa = load_le40(d + 41);
        const uint32_t src_bytes = load_le32(d + 48);
        const uint32_t dst_bytes = load_le32(d + 52);
        assert(task_id == 2u && (comm_ctl & (1u << 31)) && (comm_ctl & 0x7fu) == 0u);
        assert(data_bytes == src_bytes && data_bytes == dst_bytes && (data_bytes % 16u) == 0);
        const unsigned dec = (comm_ctl >> 8) & 1u;
        const unsigned key_code = sym_ctl & 3u;
        const unsigned key_bytes = key_code == 0 ? 16u : key_code == 1 ? 24u : 32u;
        const unsigned mode = (sym_ctl >> 8) & 0xfu;
        const uint8_t *key = pa_to_dma(key_pa, key_bytes);
        const uint8_t *src = pa_to_dma(src_pa, data_bytes);
        uint8_t *dst = pa_to_dma(dst_pa, data_bytes);
        uint8_t rk[240];
        const unsigned nr = aes_expand(key, key_bytes, rk);
        if (mode == SS_CE_ECB) {
            for (uint32_t off = 0; off < data_bytes; off += 16u) {
                if (dec) aes_dec_block(rk, nr, src + off, dst + off);
                else aes_enc_block(rk, nr, src + off, dst + off);
            }
        } else if (mode == SS_CE_CBC) {
            uint8_t iv[16];
            memcpy(iv, pa_to_dma(iv_pa, 16), 16);
            for (uint32_t off = 0; off < data_bytes; off += 16u) {
                if (dec) {
                    uint8_t blk[16];
                    aes_dec_block(rk, nr, src + off, blk);
                    for (unsigned i = 0; i < 16; ++i) dst[off + i] = blk[i] ^ iv[i];
                    memcpy(iv, src + off, 16);
                } else {
                    uint8_t blk[16];
                    for (unsigned i = 0; i < 16; ++i) blk[i] = src[off + i] ^ iv[i];
                    aes_enc_block(rk, nr, blk, dst + off);
                    memcpy(iv, dst + off, 16);
                }
            }
            memcpy(pa_to_dma(next_iv_pa, 16), iv, 16);
        } else if (mode == SS_CE_CTR) {
            assert(((sym_ctl >> 2) & 3u) == 3u && dec == 0);
            uint8_t ctr[16];
            memcpy(ctr, pa_to_dma(iv_pa, 16), 16);
            for (uint32_t off = 0; off < data_bytes; off += 16u) {
                uint8_t ks[16];
                aes_enc_block(rk, nr, ctr, ks);
                for (unsigned i = 0; i < 16; ++i) dst[off + i] = src[off + i] ^ ks[i];
                for (unsigned i = 16; i-- > 0;) if (++ctr[i]) break;
            }
            memcpy(pa_to_dma(next_iv_pa, 16), ctr, 16);
        } else {
            abort();
        }
    } else {
        abort();
    }

    ce_isr = 0x10u;
    os_ce_irq();
}

uint32_t os_owner_rd(uintptr_t a)
{
    if (a == CE_RTC_XO) return rtc_xo;
    if (a >= CE_CCU && a < CE_CCU + 0x2000u) {
        ++count_ccu_rd;
        switch (a - CE_CCU) {
        case 0x000: return ccu_ref;
        case 0x0a0: return ccu_pll;
        case 0x0a8: return ccu_a;
        case 0x0ac: return ccu_b;
        case 0x500: return ccu_fab[0];
        case 0x580: return ccu_fab[1];
        case 0x588: return ccu_fab[2];
        case 0x5e4: return ccu_5e4;
        case 0xac0: return ccu_ac0;
        case 0xac4: return ccu_ac4;
        case 0x1908: return ccu_g;
        case 0x1988: return ccu_s;
        default: fprintf(stderr, "unexpected CCU rd %#lx\n", (unsigned long)a); abort();
        }
    }
    if (a >= CE_GIC && a < CE_GIC + 0x10000u) {
        switch (a - CE_GIC) {
        case 0x118: return gic_isenabler;
        case 0x218: return gic_ispendr;
        case 0x318: return gic_isactiver;
        case 0x4c8: return gic_ipriority;
        case 0xc30: return gic_icfgr;
        default: fprintf(stderr, "unexpected GIC rd %#lx\n", (unsigned long)a); abort();
        }
    }
    if (a >= CE_NS && a < CE_NS + 0x100u) {
        assert(ccu_ac0 == 0x81000000u && ccu_ac4 == 0x00030003u && (ccu_5e4 & 4u));
        switch (a - CE_NS) {
        case A733_CE_REG_TSK0: return ce_tsk0;
        case A733_CE_REG_TSK1: return ce_tsk1;
        case A733_CE_REG_ICR: return ce_icr;
        case A733_CE_REG_ISR: return ce_isr;
        case A733_CE_REG_TLR: return ce_tlr;
        case A733_CE_REG_ERR: return ce_err;
        case A733_CE_REG_LPC: return ce_lpc;
        default: fprintf(stderr, "unexpected CE rd %#lx\n", (unsigned long)a); abort();
        }
    }
    fprintf(stderr, "unexpected rd %#lx\n", (unsigned long)a);
    abort();
}

void os_owner_wr(uintptr_t a, uint32_t v)
{
    /* Shared CCU registers must NEVER be written via plain os_owner_wr! */
    assert(a < CE_CCU || a >= CE_CCU + 0x2000u);
    /* Secure CE bank 0x04603800 must NEVER be touched! */
    assert(a < 0x04603800u || a >= 0x04604000u);
    if (a == CE_GIC + 0x298u) { gic_ispendr &= ~v; return; }
    if (a >= CE_NS && a < CE_NS + 0x100u) {
        assert(ccu_ac0 == 0x81000000u && ccu_ac4 == 0x00030003u && (ccu_5e4 & 4u));
        switch (a - CE_NS) {
        case A733_CE_REG_TSK0: ce_tsk0 = v; return;
        case A733_CE_REG_TSK1: ce_tsk1 = v; return;
        case A733_CE_REG_ICR: ce_icr = v; return;
        case A733_CE_REG_ISR: ce_isr &= ~v; return;
        case A733_CE_REG_TLR: ce_tlr = 0; execute_ce_descriptor(v); return;
        case A733_CE_REG_LPC: ce_lpc = v; return;
        default: fprintf(stderr, "unexpected CE wr %#lx\n", (unsigned long)a); abort();
        }
    }
    fprintf(stderr, "unexpected wr %#lx\n", (unsigned long)a);
    abort();
}

int os_owner_update(uintptr_t a, uint32_t mask, uint32_t value)
{
    ++count_ccu_update;
    ++ccu_updates_seen;
    if (ccu_fail_on_update && ccu_updates_seen == ccu_fail_on_update) return 0;
    if (ccu_log_n < 32u) ccu_log[ccu_log_n++] = (struct ccu_step){a, mask, value};
    uint32_t *reg = NULL;
    if (a == CE_CCU + 0xac0u) reg = &ccu_ac0;
    else if (a == CE_CCU + 0xac4u) reg = &ccu_ac4;
    else if (a == CE_CCU + 0x5e4u) { assert(mask == 4u); reg = &ccu_5e4; }
    else { fprintf(stderr, "unexpected CCU update %#lx\n", (unsigned long)a); abort(); }
    *reg = (*reg & ~mask) | (value & mask);
    if (a == CE_CCU + 0xac4u && !(ccu_ac4 & 0x30000u)) {
        ce_tsk0 = ce_tsk1 = ce_icr = ce_isr = ce_tlr = ce_err = ce_lpc = 0;
    }
    return 1;
}

int sunstone_deadline_wait_until(uint64_t until)
{
    now_us = until;
    return SUNSTONE_DEADLINE_EXPIRED;
}

static void reset_world(int boot_rom_enabled)
{
    memset(&ce, 0, sizeof(ce));
    ce.irq_masked = 1;
    memset(&pool, 0, sizeof(pool));
    memset(&h, 0, sizeof(h));
    memset(&ce_owner, 0, sizeof(ce_owner));
    ce_owner.bound_us = CE_BASE_BOUND_US;
    memset(dma_page, 0xa5, sizeof(dma_page));

    now_us = 1000;
    rtc_xo = 0x10000003u;
    ccu_ref = 0xf8000000u | (95u << 8) | (95u << 16);
    ccu_pll = 0xfe000000u | (99u << 8) | (1u << 20) | (2u << 16) | (4u << 2);
    ccu_a = ccu_b = 0;
    ccu_g = 0x0fff0fffu;
    ccu_s = 0x0fff0000u;
    const uint32_t fab[3] = A733_BOARD_FABRIC;
    memcpy(ccu_fab, fab, sizeof(fab));
    ccu_ac0 = boot_rom_enabled ? 0x81000000u : 0u;
    ccu_ac4 = boot_rom_enabled ? 0x00030003u : 0u;
    ccu_5e4 = boot_rom_enabled ? 0x00040306u : 0x00040302u; /* neighbor bits 0x40302 must survive */
    gic_isenabler = gic_ispendr = gic_isactiver = gic_icfgr = 0;
    gic_ipriority = A733_GIC_NS_VIEW(CE_IRQ_STORED_PRIORITY);
    gic_route_reg = 0;
    ce_tsk0 = ce_tsk1 = ce_icr = ce_isr = ce_tlr = ce_err = ce_lpc = 0;

    service_open_ok = 1; service_running_flag = 0;
    faults = fault_step = closed_calls = 0; fault_detail = 0; closed_result = 0;
    waiter_notifies = owner_notifies = isr_notifies = 0;
    count_at = count_ccu_rd = count_ccu_update = count_cache_ops = count_tasks = 0;
    ccu_fail_on_update = ccu_updates_seen = ccu_log_n = 0;
    fail_clock_acquire = fail_clock_release = fail_umem_alloc = 0;
    fail_map_idx = fail_cache_at = -1; cache_ops_seen = 0;
    inject_trng_zero = inject_timeout = inject_bad_isr = 0; inject_err = 0;
    clock_token_held = clock_retained = umem_allocated = umem_device_owned = 0;
    dma_pa_override = 0; desc_cleaned_at = 0;

    assert(os_ce_pins((struct a733_pin_handoff *)1) == 1 && os_ce_pins(NULL) == 0);
    assert(os_ce_start() == 1);
}

static void expect_hex(const uint8_t *got, const char *hex, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        unsigned hi = (unsigned)(hex[2*i] <= '9' ? hex[2*i] - '0' : (hex[2*i] | 32) - 'a' + 10);
        unsigned lo = (unsigned)(hex[2*i+1] <= '9' ? hex[2*i+1] - '0' : (hex[2*i+1] | 32) - 'a' + 10);
        assert(got[i] == ((hi << 4) | lo));
    }
}

static void assert_dma_scrubbed(void)
{
    const size_t off = offsetof(struct a733_ce_memory, output);
    for (size_t i = off; i < sizeof(struct a733_ce_memory); ++i) assert(dma_page[i] == 0);
}

int main(void)
{
    for (unsigned i = 0; i < 256; ++i) aes_isbox[aes_sbox[i]] = (uint8_t)i;

    /* 1. Cold bring-up: verify exact 6-step vendor order and MBUS neighbor preservation. */
    reset_world(0);
    uint8_t digest[64];
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "", 0, digest, 32) == 1);
    expect_hex(digest, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 32);
    assert(ccu_log_n == 6u);
    assert(ccu_log[0].a == CE_CCU + 0xac0u && ccu_log[0].val == 0x01000000u);
    assert(ccu_log[1].a == CE_CCU + 0xac4u && ccu_log[1].val == 0x00030000u);
    assert(ccu_log[2].a == CE_CCU + 0xac4u && ccu_log[2].val == 0x00000001u);
    assert(ccu_log[3].a == CE_CCU + 0xac0u && ccu_log[3].val == 0x80000000u);
    assert(ccu_log[4].a == CE_CCU + 0x5e4u && ccu_log[4].val == 0x00000004u);
    assert(ccu_log[5].a == CE_CCU + 0xac4u && ccu_log[5].val == 0x00000002u);
    assert(ccu_5e4 == 0x00040306u && (ce_lpc & 2u) && service_running_flag == 1);
    assert_dma_scrubbed();

    /* 2. Boot-ROM-enabled bring-up: cycles down (6 steps) then up (6 steps), still preserving 0x40302. */
    reset_world(1);
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "abc", 3, digest, 32) == 1);
    expect_hex(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32);
    assert(ccu_log_n == 12u && ccu_5e4 == 0x00040306u);

    /* 3. Steady-state hot path: ZERO AT translations, ZERO CCU reads, ZERO global-lock CCU updates! */
    const unsigned at0 = count_at, ccu_rd0 = count_ccu_rd, ccu_upd0 = count_ccu_update;
    uint8_t msg5000[5000];
    for (size_t i = 0; i < sizeof(msg5000); ++i) msg5000[i] = (uint8_t)(i & 0xffu);
    /* FIPS 180-4 55-byte, 56-byte (boundary pad), 64-byte, and multi-chunk 5000-byte SHA-256. */
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0,
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, digest, 32) == 1);
    expect_hex(digest, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", 32);
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, msg5000, sizeof(msg5000), digest, 32) == 1);
    /* Verify 5000-byte multi-chunk against direct reference SHA-256. */
    {
        uint32_t s[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
        uint8_t tail[128] = {0};
        size_t full = (sizeof(msg5000) / 64u) * 64u, rem = sizeof(msg5000) - full;
        for (size_t o = 0; o < full; o += 64u) sha256_compress(s, msg5000 + o);
        memcpy(tail, msg5000 + full, rem); tail[rem] = 0x80u;
        size_t pad = rem + 9u <= 64u ? 64u : 128u;
        uint64_t bits = (uint64_t)sizeof(msg5000) * 8u;
        for (unsigned i = 0; i < 8; ++i) tail[pad - 1u - i] = (uint8_t)(bits >> (8u * i));
        for (size_t o = 0; o < pad; o += 64u) sha256_compress(s, tail + o);
        uint8_t ref[32];
        for (unsigned i = 0; i < 8; ++i) store_be32(ref + 4u * i, s[i]);
        assert(memcmp(digest, ref, 32) == 0);
    }

    /* RFC 4231 HMAC-SHA256 Test Cases 1, 2 and 6 (131-byte key > block size). */
    {
        uint8_t k1[20]; memset(k1, 0x0b, 20);
        assert(ss_ce_hash(SS_CE_SHA256, k1, 20, "Hi There", 8, digest, 32) == 1);
        expect_hex(digest, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7", 32);

        assert(ss_ce_hash(SS_CE_SHA256, "Jefe", 4, "what do ya want for nothing?", 28, digest, 32) == 1);
        expect_hex(digest, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 32);

        uint8_t k6[131]; memset(k6, 0xaa, 131);
        const char *d6 = "Test Using Larger Than Block-Size Key - Hash Key First";
        assert(ss_ce_hash(SS_CE_SHA256, k6, 131, d6, strlen(d6), digest, 32) == 1);
        expect_hex(digest, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54", 32);
    }

    /* All 7 hash methods + HMAC + multi-chunk + invalid-argument refusals. */
    static const unsigned methods[] = {
        SS_CE_MD5, SS_CE_SHA1, SS_CE_SHA224, SS_CE_SHA256, SS_CE_SHA384, SS_CE_SHA512, SS_CE_SM3
    };
    for (unsigned i = 0; i < sizeof(methods) / sizeof(*methods); ++i) {
        const unsigned m = methods[i], sz = a733_ce_digest_size(m);
        uint8_t k[140]; memset(k, 0x33u + i, sizeof(k));
        assert(ss_ce_hash(m, NULL, 0, msg5000, 2200, digest, sz) == 1);
        assert(ss_ce_hash(m, k, sizeof(k), msg5000, 2200, digest, sz) == 1);
        assert(ss_ce_hash(m, NULL, 0, msg5000, 10, digest, sz - 1u) == -1);
    }
    assert(ss_ce_hash(99, NULL, 0, "a", 1, digest, 32) == -1);
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 4, "a", 1, digest, 32) == -1);
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, NULL, 1, digest, 32) == -1);
    assert(ss_ce_hash(SS_CE_SHA256, msg5000, SS_CE_HMAC_KEY_MAX + 1u, "a", 1, digest, 32) == -1);

    /* NIST SP 800-38A FIPS 197 AES-128/192/256 ECB, CBC, CTR + multi-chunk + in-place + CTR carry. */
    {
        static const uint8_t key128[16] = {
            0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c
        };
        static const uint8_t pt[32] = {
            0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
            0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
        };
        uint8_t out[32], back[32], iv[16];
        /* AES-128-ECB */
        assert(ss_ce_cipher(SS_CE_ECB, 0, key128, 16, NULL, pt, out, 32) == 1);
        expect_hex(out, "3ad77bb40d7a3660a89ecaf32466ef97f5d3d58503b9699de785895a96fdbaaf", 32);
        /* In-place decrypt */
        assert(ss_ce_cipher(SS_CE_ECB, 1, key128, 16, NULL, out, out, 32) == 1);
        assert(memcmp(out, pt, 32) == 0);
        assert_dma_scrubbed();

        /* AES-128-CBC */
        static const uint8_t iv0[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
        memcpy(iv, iv0, 16);
        assert(ss_ce_cipher(SS_CE_CBC, 0, key128, 16, iv, pt, out, 32) == 1);
        expect_hex(out, "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2", 32);
        assert(memcmp(iv, out + 16, 16) == 0);
        memcpy(iv, iv0, 16);
        assert(ss_ce_cipher(SS_CE_CBC, 1, key128, 16, iv, out, back, 32) == 1);
        assert(memcmp(back, pt, 32) == 0 && memcmp(iv, out + 16, 16) == 0);

        /* AES-128-CTR (SP 800-38A F.5.1) */
        static const uint8_t ctr0[16] = {
            0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff
        };
        memcpy(iv, ctr0, 16);
        assert(ss_ce_cipher(SS_CE_CTR, 0, key128, 16, iv, pt, out, 32) == 1);
        expect_hex(out, "874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff", 32);
        /* Verify 128-bit big-endian counter carry across 0xfe,0xff -> 0xff,0x01! */
        assert(iv[14] == 0xffu && iv[15] == 0x01u);

        /* Multi-chunk (> 1024 B) AES-192 & AES-256 CBC/CTR in-place round-trips */
        uint8_t big[3072], buf[3072], key256[32];
        for (size_t i = 0; i < sizeof(big); ++i) big[i] = (uint8_t)(i * 7u + 3u);
        for (size_t i = 0; i < 32; ++i) key256[i] = (uint8_t)(0x80u + i);
        for (unsigned mode = SS_CE_ECB; mode <= SS_CE_CTR; ++mode) {
            const size_t klen = mode == SS_CE_CBC ? 24u : 32u;
            uint8_t iv1[16], iv2[16];
            memcpy(iv1, ctr0, 16); memcpy(iv2, ctr0, 16);
            memcpy(buf, big, sizeof(big));
            assert(ss_ce_cipher(mode, 0, key256, klen, mode == SS_CE_ECB ? NULL : iv1, buf, buf, sizeof(buf)) == 1);
            assert(memcmp(buf, big, sizeof(big)) != 0);
            assert(ss_ce_cipher(mode, 1, key256, klen, mode == SS_CE_ECB ? NULL : iv2, buf, buf, sizeof(buf)) == 1);
            assert(memcmp(buf, big, sizeof(big)) == 0);
            if (mode != SS_CE_ECB) assert(memcmp(iv1, iv2, 16) == 0);
        }
        /* Invalid cipher args */
        assert(ss_ce_cipher(3, 0, key128, 16, iv, pt, out, 16) == -1);
        assert(ss_ce_cipher(SS_CE_ECB, 2, key128, 16, NULL, pt, out, 16) == -1);
        assert(ss_ce_cipher(SS_CE_ECB, 0, key128, 20, NULL, pt, out, 16) == -1);
        assert(ss_ce_cipher(SS_CE_CBC, 0, key128, 16, NULL, pt, out, 16) == -1);
        assert(ss_ce_cipher(SS_CE_ECB, 0, key128, 16, NULL, pt, out, 15) == -1);
        assert(ss_ce_cipher(SS_CE_ECB, 0, key128, 16, NULL, pt, out, 0) == -1);
    }

    /* TRNG reservoir refill, ready, draw, stats (still zero AT / CCU reads / CCU updates!). */
    {
        TaskHandle_t w1 = (TaskHandle_t)(uintptr_t)0x10, w2 = (TaskHandle_t)(uintptr_t)0x20, w3 = (TaskHandle_t)(uintptr_t)0x30;
        assert(os_ce_entropy_want(w1) == 1 && os_ce_entropy_want(w1) == 1);
        assert(os_ce_entropy_want(w2) == 1 && os_ce_entropy_want(w3) == 0);
        assert(!os_ce_entropy_ready() && !os_ce_entropy_failed());
        while (pool_needs_refill()) assert(refill_one() == 1);
        assert(os_ce_entropy_ready() == 1);
        uint8_t rnd[160];
        assert(os_ce_entropy_bytes(NULL, rnd, 160) == 1);
        assert(os_ce_entropy_ready() == 0); /* 96 bytes left < 128 */
        assert(pool_needs_refill() == 1);
        assert(os_ce_entropy_bytes(NULL, rnd, 97) == 0);
        assert(os_ce_entropy_bytes(NULL, NULL, 4) == 0 && os_ce_entropy_bytes(NULL, rnd, 0) == 0);
        unsigned blocks = 0, irqs = 0, ww = 0, wdw = 0;
        os_ce_entropy_stats(&blocks, &irqs, &ww, &wdw);
        assert(blocks == 8u && irqs >= blocks && ww == 0 && wdw == 0);
    }

    /* Confirm ZERO runtime AT walks, ZERO CCU reads and ZERO global-lock CCU updates across all steady-state ops! */
    assert(count_at == at0 && count_ccu_rd == ccu_rd0 && count_ccu_update == ccu_upd0);

    /* Clean OS close after normal operation: clocks down, MBUS neighbors preserved, token & umem released, pool wiped. */
    assert(ce_close() == 1);
    assert(ccu_ac0 == 0 && ccu_ac4 == 0 && ccu_5e4 == 0x00040302u);
    assert(!clock_token_held && !umem_allocated && !umem_device_owned);
    for (size_t i = 0; i < sizeof(pool.bytes); ++i) assert(pool.bytes[i] == 0);

    /* 4. Fault isolation & containment cases. */
    /* 4a: Bad static MMIO mapping. */
    reset_world(0); fail_map_idx = 3;
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "a", 1, digest, 32) == -1);
    assert(faults == 1 && fault_step == CE_F_MAP && os_ce_entropy_failed() && !clock_token_held && !umem_allocated);
    assert(ce_close() == 1);

    /* A rejected DMA mapping must survive both fault and close untouched. */
    reset_world(0); dma_pa_override = DMA_PA_BASE + 4096;
    assert(!bring_up() && fault_step == CE_F_MAP && !umem_device_owned);
    assert(ce_close() && !umem_allocated);
    for (size_t i = 0; i < sizeof(dma_page); ++i) assert(dma_page[i] == 0xa5);

    /* Keep the page if the final wipe cannot reach memory. */
    reset_world(0);
    assert(bring_up());
    fail_cache_at = (int)cache_ops_seen + 2; /* Pool wipe precedes the DMA page. */
    assert(!ce_close() && umem_allocated && !umem_device_owned);
    assert(ce_close() && !umem_allocated);

    /* 4b: Bad GIC route (wrong core). */
    reset_world(0); gic_route_reg = 1u << 8;
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "a", 1, digest, 32) == -1);
    assert(faults == 1 && fault_step == CE_F_GIC && os_ce_entropy_failed() && ce_close() == 1);

    /* 4c: Bad parent clock (PLL_PERI0 unlocked). */
    reset_world(0); ccu_pll &= ~(UINT32_C(1) << 28);
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "a", 1, digest, 32) == -1);
    assert(faults == 1 && fault_step == CE_F_PARENTS && !clock_token_held && ce_close() == 1);

    /* 4d: Mid-bring-up CCU update refusal rolls back clocks and releases token. */
    reset_world(0); ccu_fail_on_update = 4;
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "a", 1, digest, 32) == -1);
    assert(faults == 1 && fault_step == CE_F_CCU && ccu_ac0 == 0 && ccu_ac4 == 0 && ccu_5e4 == 0x00040302u);
    assert(!clock_token_held && ce_close() == 1);

    /* 4e: Runtime hardware error (CE_ERR != 0) contains CE, wakes waiters, and fails later calls cleanly. */
    reset_world(0);
    TaskHandle_t w = (TaskHandle_t)(uintptr_t)0x55;
    assert(os_ce_entropy_want(w) == 1);
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "ok", 2, digest, 32) == 1);
    inject_err = 0x100u;
    const unsigned w_before = waiter_notifies;
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "fail", 4, digest, 32) == -1);
    assert(faults == 1 && fault_step == CE_F_ENGINE && waiter_notifies == w_before + 1);
    assert(ccu_ac0 == 0 && ccu_ac4 == 0 && ccu_5e4 == 0x00040302u && !clock_token_held);
    assert(os_ce_entropy_failed() && !os_ce_entropy_ready());
    /* Later calls fail without touching hardware. */
    const unsigned tasks_before = count_tasks;
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "after", 5, digest, 32) == -1);
    assert(os_ce_entropy_want(w) == 0 && count_tasks == tasks_before);
    assert(ce_close() == 1 && !umem_allocated);

    /* 4f: Unexpected ISR (0x20) and hardware timeout. */
    reset_world(0); inject_bad_isr = 1;
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "a", 1, digest, 32) == -1);
    assert(faults == 1 && fault_step == CE_F_ENGINE && ccu_ac0 == 0 && ccu_ac4 == 0 && ce_close() == 1);

    reset_world(0); inject_timeout = 1;
    assert(ss_ce_hash(SS_CE_SHA256, NULL, 0, "a", 1, digest, 32) == -1);
    assert(faults == 1 && fault_step == CE_F_TIMEOUT && ccu_ac0 == 0 && ccu_ac4 == 0 && ce_close() == 1);

    /* 4g: All-zero first TRNG block faults and contains CE. */
    reset_world(0); inject_trng_zero = 1;
    assert(bring_up() == 1 && refill_one() == 0);
    assert(faults == 1 && fault_step == CE_F_TRNG_ZERO && ccu_ac0 == 0 && ccu_ac4 == 0 && ce_close() == 1);

    /* 4h: Close while idle (never brought up) touches zero hardware. */
    reset_world(0);
    assert(ce_close() == 1 && count_ccu_rd == 0 && count_ccu_update == 0 && count_at == 0);

    puts("PASS CE owner: bring-up order, zero steady-state AT/CCU/lock overhead, SHA-256/HMAC/AES vectors, TRNG reservoir, fault containment and close");
    return 0;
}
