#ifndef SUNSTONE_A733_CE_H
#define SUNSTONE_A733_CE_H
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include "a733_clock_leases.h"
#include "a733_range.h"
#define A733_CE_RANDOM_BYTES 32u
#define A733_CE_DESCRIPTOR_BYTES 208u
#define A733_CE_HASH_INPUT_BYTES 2048u
enum a733_ce_profile { A733_CE_TRNG_ONLY, A733_CE_SHA256_ONLY, A733_CE_TRNG_SHA256,
    A733_CE_AES128_ONLY,A733_CE_SHA256_AES128,A733_CE_TRNG_AES128,A733_CE_TRNG_SHA256_AES128 };
#define A733_CE_CAP_TRNG 1u
#define A733_CE_CAP_SHA256 2u
#define A733_CE_CAP_AES128 4u
/* The SHA256 and AES128 capability bits admit the whole hash and symmetric
 * execution units: every SHA method below, and AES-128/192/256 ECB, CBC and
 * CTR. Memory, clock and security authority is the same for each method. */
#define A733_CE_CAP_HASH A733_CE_CAP_SHA256
#define A733_CE_CAP_AES A733_CE_CAP_AES128
/* SHA descriptor HASH SEL values. a733_ce_digest_methods.h adds MD5/SM3
 * and helpers that cover every implemented hash method. */
enum a733_ce_hash_method { A733_CE_SHA1=1,A733_CE_SHA224=2,A733_CE_SHA256=3,A733_CE_SHA384=4,A733_CE_SHA512=5 };
/* Compression block, chained state and final digest bytes; zero if invalid.
 * The engine writes the full state of SHA-224 and SHA-384 for intermediate
 * packages, which software truncates to the digest after the last task. */
static inline unsigned a733_ce_hash_block(unsigned method)
{return method>=A733_CE_SHA1 && method<=A733_CE_SHA256 ? 64:(method==A733_CE_SHA384 || method==A733_CE_SHA512 ? 128:0);}
static inline unsigned a733_ce_hash_state(unsigned method)
{
    switch (method) {
    case A733_CE_SHA1:return 20;case A733_CE_SHA224:case A733_CE_SHA256:return 32;
    case A733_CE_SHA384:case A733_CE_SHA512:return 64;default:return 0;
    }
}
static inline unsigned a733_ce_hash_digest(unsigned method)
{
    switch (method) {
    case A733_CE_SHA1:return 20;case A733_CE_SHA224:return 28;case A733_CE_SHA256:return 32;
    case A733_CE_SHA384:return 48;case A733_CE_SHA512:return 64;default:return 0;
    }
}
/* Values are the symmetric control word's operation-mode field. */
enum a733_ce_aes_mode { A733_CE_AES_ECB=0,A733_CE_AES_CBC=1,A733_CE_AES_CTR=2 };
/* One symmetric task. key_bytes is 16, 24 or 32. CBC and CTR take a 16-byte
 * IV or initial counter block; ECB takes none. CTR always runs the forward
 * cipher, so decrypt must be 0; counter_bits is 32 or 128 for CTR, else 0. */
struct a733_ce_symmetric {
    const uint8_t *key,*iv;
    size_t key_bytes;
    unsigned mode,decrypt,counter_bits;
};
static inline unsigned a733_ce_capabilities(enum a733_ce_profile profile)
{
    switch (profile) {
    case A733_CE_TRNG_ONLY:return 1;case A733_CE_SHA256_ONLY:return 2;case A733_CE_TRNG_SHA256:return 3;
    case A733_CE_AES128_ONLY:return 4;case A733_CE_SHA256_AES128:return 6;
    case A733_CE_TRNG_AES128:return 5;case A733_CE_TRNG_SHA256_AES128:return 7;default:return 0;
    }
}
#define A733_CE_NS_INTID 200u
#define A733_CE_S_INTID 201u
/* Separate complete cache lines: hash/TRNG descriptors occupy 208 bytes;
 * symmetric descriptors occupy 220 bytes. CBC and CTR read their IV from the
 * iv line and the engine writes its next counter block to the output line.
 * Storage, aliases and physical extents remain exclusively reserved forever
 * after init; task completion permits reuse under the same reservation,
 * but no global drain or release operation is provided. */
struct a733_ce_memory {
    _Alignas(64) uint8_t descriptor[256];
    _Alignas(64) uint8_t output[64];
    _Alignas(64) uint8_t iv[64];
    _Alignas(64) uint8_t input[A733_CE_HASH_INPUT_BYTES];
    _Alignas(64) uint8_t cipher_output[1024];
    _Alignas(64) uint8_t key[64];
};
/* No deadline: beyond any reading of the microsecond clock (the 24 MHz counter / 24), and still convertible back to
 * counter ticks without overflow. The bring-up's lock entries take it; each request carries its own (a733_ce_request). */
#define A733_CE_NO_DEADLINE (UINT64_MAX/24)
struct a733_ce_config {
    /* reserved0 and reserved1 are unused; they keep the radio profile's byte layout (apps/board/application.h). */
    uint64_t owner, reserved0, health_profile, reserved1;
    uint64_t descriptor_physical, output_physical;
    uint32_t fabric[3], fabric_hz[3]; /* AHB0500, NSI0580, MBUS0588. */
    uint32_t health[4]; /* Reserved, zero: the vendor's non-secure driver programs no health register. */
    enum a733_ce_profile profile; /* Immutable admitted capabilities; zero preserves TRNG. */
    unsigned configure_health; /* Reserved, zero. */
};
enum a733_ce_sync { A733_CE_PUBLISH, A733_CE_ACQUIRE,
    A733_CE_CIPHER_PUBLISH,A733_CE_CIPHER_ACQUIRE,A733_CE_KEY_CLEAN,A733_CE_SCRUB,
    A733_CE_RANDOM_SCRUB };
struct a733_ce_ops {
    int (*now_us)(void *,uint64_t *);
    /* Authenticate owner, handoff, actual token and the complete memory mapping.
     * Require independent prior CE DMA drain; exclusion of ALL secure/nonsecure
     * clients, remote firmware, IRQ handlers and clock/reset writers;
     * For TRNG capability: RC16M, supplies and the double-entropy-source mode enabled here (non-secure bank only, as
     * the vendor sunxi-ce driver does); stable AHB/NSI/MBUS paths; both
     * GIC routes owned/masked; qualified recovery. A supervised RAM-only image
     * may bind confirmed whole-board power removal as terminal recovery while
     * retaining the DEVICE page, descriptors, keys and all authority forever
     * on uncertainty. Manual removal supplies no live drain or reuse proof;
     * initial DMA drain, mappings, exclusion and entropy qualification remain
     * mandatory. A CPU/interconnect stall can prevent software deadlines.
     * This provides authority, not
     * measured entropy or substitute register observations.
     * Memory must be private normal RAM, mapped to the specified CE physical
     * addresses without IOMMU inference. SHA or AES capability requires the complete
     * contiguous memory object beginning at descriptor_physical (output +256,
     * IV +320, input +384), including all cache lines. AES uses
     * cipher output +2432 (1024 bytes) and key +3456 (64 bytes). TRNG uses 256/64-byte DMA extents;
     * cache-line ownership, no aliases or remote accesses. Keep all leases.
     * Success grants immutable authority through the retained lifetime and all
     * rearmed requests and every capability in profile. SHA-only admission
     * or AES-only admission requires no health profile or entropy/startup assertion. deadline_us bounds execution only; it cannot limit or
     * silently extend this lifetime authority. */
    int (*authorize)(void *,const struct a733_ce_config *,const struct a733_clock_token *,
        const struct a733_ce_memory *);
    int (*enter)(void *,uint64_t); /* 1 held; 0 busy; other uncertain. */
    void (*leave)(void *);
    void (*retain)(void *); /* Retain the common register mutex after uncertainty. */
    int (*read)(void *,uintptr_t,uint32_t *);
    int (*write)(void *,uintptr_t,uint32_t);
    /* Publish cleans descriptor, IV and input and cleans/invalidates output
     * before DMA. CIPHER_PUBLISH instead cleans the key and cleans/invalidates
     * the complete cipher output and output lines. CIPHER_ACQUIRE invalidates
     * the complete cipher output and output lines. Acquire invalidates output after successful completion.
     * Scrubs follow a completed task whose result was copied, after software
     * zeroed the lines: KEY_CLEAN cleans output, IV, input, cipher output and
     * key after a consumed AES task; SCRUB cleans output, IV and input after a SHA task;
     * RANDOM_SCRUB cleans only output after a TRNG task. Exact 1 means completed cache maintenance and barriers, never
     * memory drain or release. */
    int (*sync)(void *,struct a733_ce_memory *,enum a733_ce_sync);
};
enum a733_ce_result { A733_CE_PENDING,A733_CE_BUSY,A733_CE_RANDOM,
    A733_CE_CONSUMED,A733_CE_RETAINED,A733_CE_INVALID,A733_CE_DIGEST,A733_CE_CIPHER,A733_CE_KEY_CLEARED };
struct a733_ce {
    uintptr_t self;
    struct a733_ce_config config;
    struct a733_ce_ops ops;
    struct a733_clock_token token;
    struct a733_clock_leases *registry;
    struct a733_ce_memory *memory;
    void *cookie;
    atomic_uint busy;
    uint64_t last_now;
    uint64_t deadline; /* The current request's (a733_ce_request); A733_CE_NO_DEADLINE before the first. */
    uint32_t error_ns,error_secure,status_ns,status_secure;
    uint64_t hash_total_bits;
    unsigned initialized,stage,fault,held,health_programmed;
    unsigned fail_line; /* The source line of the first failure in a733_ce.c; zero while healthy. */
    /* The first fault's place in the board's fault order (a733_fault_order.h), zero while healthy, and how far its
     * containment got (A733_CE_CONTAINED and the values after it). */
    uint32_t fault_order;
    unsigned contained;
    unsigned operation,task_configured,hash_bytes,hash_continue;
    unsigned cipher_bytes,cipher_decrypt,key_dirty,key_clean_complete;
    unsigned hash_method,result_bytes,cipher_control;
};
/* Zero controller storage once. All inputs, registry and DMA memory are pairwise
 * disjoint and live throughout retained lifetime. Borrow an immutable actual
 * token: CE exclusive; PERI0/REF/OSC/FABRIC stable, plus RC16M for TRNG. All overlapping writers
 * use the same registry and common register mutex. Callbacks are bounded and
 * non-reentrant; exactly 1 means success, authorize/enter may return 0 pending.
 * Uses adopted enabled CE400 clocks. It follows the vendor's non-secure sunxi-ce driver: the secure bank is not
 * touched and no health-test register is programmed or read, so the TRNG health tests run at hardware defaults.
 * No startup-test completion or physical entropy qualification is inferred.
 * Never supplies threshold defaults, seed fallback or an entropy-credit claim.
 * TRNG output is UNQUALIFIED for production security use: characterization of the raw source
 * and a source-backed successful startup protocol for the current test-enable
 * epoch remain required. Assessed thresholds or request counts do not prove it. */
int a733_ce_init(struct a733_ce *,const struct a733_ce_config *,const struct a733_ce_ops *,
    void *,struct a733_clock_leases *,const struct a733_clock_token *,struct a733_ce_memory *);
/* Each request produces one fixed TRNG block. Output is unchanged unless RANDOM, emitted once only.
 * The private output cannot be accessed while DMA owns it. Failure retains all
 * resources; retention BUSY retries metadata only. No reset, retry or reclamation.
 * Task completion permits copying output; it does not establish global drain. */
enum a733_ce_result a733_ce_poll(struct a733_ce *,uint8_t output[A733_CE_RANDOM_BYTES]);
/* Start another request only after the previous RANDOM was consumed, or update
 * the first request deadline before admission. Authenticate the same live token,
 * observe clear status/errors, stable health/clocks and disabled IRQs, then reuse
 * the same retained buffers. No reset, global drain or external success callback.
 * BUSY makes no request pending; retry this function. The new deadline is absolute. */
enum a733_ce_result a733_ce_request(struct a733_ce *,uint64_t deadline_us);
/* Typed SHA-256 compression task: 64..2048 input bytes, multiple of 64, copied
 * into private memory before publication. continuation reuses an opaque 32-byte
 * intermediate digest as IV. total_bits counts all submitted blocks including
 * caller software padding. Every task keeps LPKG clear; no hardware padding.
 * Returns DIGEST for the task's 32-byte digest using the same poll API. The
 * shared session is the sole caller; do not interleave direct controller use. */
enum a733_ce_result a733_ce_hash_request(struct a733_ce *,const uint8_t *,size_t,
    const uint8_t iv[32],unsigned continuation,uint64_t total_bits,uint64_t deadline_us);
/* The same compression task for any hash method: input is a whole number of
 * the method's blocks, at most 2048 bytes, and continuation state has
 * a733_ce_hash_state bytes. a733_ce_digest_poll returns that complete state. */
enum a733_ce_result a733_ce_digest_request(struct a733_ce *,enum a733_ce_hash_method,const uint8_t *,
    size_t,const uint8_t *state,unsigned continuation,uint64_t total_bits,uint64_t deadline_us);
enum a733_ce_result a733_ce_digest_poll(struct a733_ce *,uint8_t *state,size_t bytes);
/* Typed AES-128 ECB task, 16..1024 bytes in complete blocks, decrypt 0/1.
 * Input/key are copied into private memory; normal input-key selection only.
 * No IV, counter, padding, authentication or key-ladder operation. The actual
 * session is the sole caller. CIPHER returns task bytes once; all later tasks
 * and client release remain blocked until key cleanup succeeds. */
enum a733_ce_result a733_ce_cipher_request(struct a733_ce *,const uint8_t key[16],
    const uint8_t *,size_t,unsigned decrypt,uint64_t deadline_us);
/* The same task for any AES key size and for CBC or CTR. Software chains IVs
 * between tasks; the engine's next-counter write is never read back. The
 * IV, counter, key, input and output lines are all cleared by key cleanup. */
enum a733_ce_result a733_ce_symmetric_request(struct a733_ce *,const struct a733_ce_symmetric *,
    const uint8_t *,size_t,uint64_t deadline_us);
enum a733_ce_result a733_ce_cipher_task_poll(struct a733_ce *,uint8_t *,size_t);
/* Only a consumed successful AES task permits zeroing its key, IV, counter,
 * input and cipher output lines and completing cache clean/barriers. Earlier faults retain
 * secret DMA backing. A successful SHA completion zeros output, IV and input
 * the same way before returning its result; a TRNG completion zeros output. Neither proves internal CE
 * key-register erasure or global engine drain. */
enum a733_ce_result a733_ce_cipher_clear_key(struct a733_ce *);
/* Callback-free completion boundary used by the retained session owner. */
int a733_ce_idle(const struct a733_ce *);
/* Callback-free stage queries for interrupt-driven waiting (drivers/crypto/a733_ce_events.c). */
int a733_ce_submitting(const struct a733_ce *);
int a733_ce_waiting(const struct a733_ce *);
/* Task-context check of CE_ISR_NS under the register lock after unmasking INTID 200 in WAIT:
 * returns 1 if completion/error is latched (or stage is no longer WAIT), 0 if hardware is still
 * running, -2 if busy, or -1 on fault/timeout. */
int a733_ce_wait_status(struct a733_ce *);
/* Optional image-owned hook called once, at the controller's first fault, before its containment and before its clock
 * token is released, so the first-failure breadcrumb names the CE site. */
void a733_ce_retained_note(const struct a733_ce *,unsigned line,const void *here);
/* A fault ends with the CE's own block held in reset and gated: CE_BGR_REG (CCU 0xac4) gates 1:0 and resets 17:16
 * clear, CE_CLK_REG (0xac0) gate 31, source 26:24 and divider 4:0 clear, the CE's MBUS gate (bit 2 of 0x5e4) clear;
 * the state a733_ce_clock_provision brings the CE up from, so a restart is that bring-up again. No parent clock, PLL
 * or fabric word (0x500/0x580/0x588) is written. contained records the outcome: */
enum { A733_CE_CONTAINED=1,        /* reset held and gated, each write read back */
       A733_CE_CONTAIN_NO_LOCK=2,  /* the register lock was not had within A733_CE_CONTAIN_US: may still be clocked */
       A733_CE_CONTAIN_WRITE=3 };  /* a write or its readback failed: may still be clocked */
/* The fault path's wait for the register lock. Every holder keeps the lock for a bounded register sequence; a holder
 * that keeps it longer is itself stuck, and the fault path does not wait on it. Chosen as two 1 ms scheduler ticks
 * (a733_platform_lock_enter waits in ticks), not measured. */
#define A733_CE_CONTAIN_US 2000u
/* Fault the controller from outside (its engine's fault): the same path as a controller failure, so it ends with the
 * block contained and the token released. BUSY while another call holds the controller. */
enum a733_ce_result a733_ce_fault(struct a733_ce *);
#endif
