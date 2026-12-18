// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved. */
/* Register/descriptor definitions and pure builders for the A733 (sun60iw2)
 * Crypto Engine v5 non-secure bank. No MMIO, locks or callbacks live here. */
#ifndef SUNSTONE_A733_CE_H
#define SUNSTONE_A733_CE_H
#include <stddef.h>
#include <stdint.h>

#define A733_CE_NS_BASE       UINT32_C(0x04603000)
#define A733_CE_REG_TSK0      0x00u
#define A733_CE_REG_TSK1      0x04u
#define A733_CE_REG_ICR       0x08u
#define A733_CE_REG_ISR       0x0cu
#define A733_CE_REG_TLR       0x10u
#define A733_CE_REG_ERR       0x18u
#define A733_CE_REG_LPC       0xd0u

#define A733_CE_TLR_SYMM      UINT32_C(0x001)
#define A733_CE_TLR_HASH_RBG  UINT32_C(0x400)
#define A733_CE_TLR_BUSY_MASK UINT32_C(0x8421)

#define A733_CE_NS_INTID      200u
#define A733_CE_S_INTID       201u

#define A733_CE_RANDOM_BYTES    32u
#define A733_CE_HASH_CHUNK      2048u
#define A733_CE_CIPHER_CHUNK    1024u
#define A733_CE_TASK_TIMEOUT_US 2000000u

/* Separate 64-byte cache lines inside one 4 KiB DMA page (3,520 bytes total):
 * hash/TRNG descriptors occupy 208 bytes and symmetric descriptors 220 bytes.
 * CBC and CTR read their IV from iv and write their next counter block to output. */
struct a733_ce_memory {
    _Alignas(64) uint8_t descriptor[256];
    _Alignas(64) uint8_t output[64];
    _Alignas(64) uint8_t iv[64];
    _Alignas(64) uint8_t input[A733_CE_HASH_CHUNK];
    _Alignas(64) uint8_t cipher_output[A733_CE_CIPHER_CHUNK];
    _Alignas(64) uint8_t key[64];
};

/* Hash method metadata matching enum ss_ce_hash_method (0..6: MD5, SHA1, SHA224,
 * SHA256, SHA384, SHA512, SM3). Returns 0 for an unsupported method. */
static inline unsigned a733_ce_digest_block(unsigned method)
{
    if (method <= 3u || method == 6u) return 64u;
    if (method == 4u || method == 5u) return 128u;
    return 0;
}
static inline unsigned a733_ce_digest_state(unsigned method)
{
    switch (method) {
    case 0u: return 16u;
    case 1u: return 20u;
    case 2u: case 3u: case 6u: return 32u;
    case 4u: case 5u: return 64u;
    default: return 0;
    }
}
static inline unsigned a733_ce_digest_size(unsigned method)
{
    switch (method) {
    case 0u: return 16u;
    case 1u: return 20u;
    case 2u: return 28u;
    case 3u: case 6u: return 32u;
    case 4u: return 48u;
    case 5u: return 64u;
    default: return 0;
    }
}

/* Pure CE v5 channel-2 descriptor builders. Each zeroes all 256 bytes of desc
 * before writing its fields. Addresses are 40-bit physical DMA addresses. */
void a733_ce_desc_trng(uint8_t desc[256], uint64_t output_pa, uint32_t bytes);
void a733_ce_desc_hash(uint8_t desc[256], unsigned method, uint64_t input_pa, uint32_t bytes,
    uint64_t iv_pa, unsigned continuation, uint64_t total_bits, uint64_t output_pa, uint32_t state_bytes);
void a733_ce_desc_aes(uint8_t desc[256], unsigned mode, unsigned decrypt, unsigned key_bytes,
    unsigned counter_bits, uint64_t key_pa, uint64_t iv_pa, uint64_t next_iv_pa,
    uint64_t input_pa, uint64_t output_pa, uint32_t bytes);

/* Validate the CE parent clocks read from RTC 0x07090160 and CCU (PLL_REF,
 * PLL_PERI0, AHB/NSI/MBUS fabric words at 0x500/0x580/0x588, PERI0 gates at
 * 0x1908/0x1988). require_rc16m checks bit 0 of osc (needed for TRNG). */
int a733_ce_parents_valid(uint32_t osc, uint32_t ref, uint32_t pll, uint32_t pat0, uint32_t pat1,
    const uint32_t fabric[3], const uint32_t expected_fabric[3],
    uint32_t gates_1908, uint32_t gates_1988, unsigned require_rc16m);

#endif
