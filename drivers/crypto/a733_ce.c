// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved. */
/* Pure CE v5 channel-2 descriptor builders and parent-clock validation for the
 * A733 (sun60iw2) non-secure Crypto Engine bank. */
#include "a733_ce.h"
#include "a733_clock_reference.h"
#include <string.h>

#define BIT(n) (UINT32_C(1) << (n))

static void put_le(uint8_t *p, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; ++i)
        p[i] = (uint8_t)(v >> (8u * i));
}

void a733_ce_desc_trng(uint8_t desc[256], uint64_t output_pa, uint32_t bytes)
{
    memset(desc, 0, 256);
    /* Channel 2, LPKG (bit 12), IE (bit 16); main_cmd TRNG (2 << 8) + SHA-256 conditioner (3). */
    put_le(desc + 0, 0x11002u, 4);
    put_le(desc + 4, 0x203u, 4);
    put_le(desc + 29, output_pa, 5);
    put_le(desc + 40, bytes, 4);
}

void a733_ce_desc_hash(uint8_t desc[256], unsigned method, uint64_t input_pa, uint32_t bytes,
    uint64_t iv_pa, unsigned continuation, uint64_t total_bits, uint64_t output_pa, uint32_t state_bytes)
{
    memset(desc, 0, 256);
    /* Channel 2, IE (bit 16), IVE (bit 8 when continuing from prior state); LPKG clear (software padding). */
    put_le(desc + 0, 0x10002u | (continuation ? (1u << 8) : 0u), 4);
    put_le(desc + 4, method, 4);
    put_le(desc + 8, (uint64_t)bytes * 8u, 5);
    if (continuation)
        put_le(desc + 18, iv_pa, 5);
    put_le(desc + 24, input_pa, 5);
    put_le(desc + 29, output_pa, 5);
    put_le(desc + 36, bytes, 4);
    put_le(desc + 40, state_bytes, 4);
    put_le(desc + 200, total_bits >> 32, 4);
    put_le(desc + 204, total_bits, 4);
}

void a733_ce_desc_aes(uint8_t desc[256], unsigned mode, unsigned decrypt, unsigned key_bytes,
    unsigned counter_bits, uint64_t key_pa, uint64_t iv_pa, uint64_t next_iv_pa,
    uint64_t input_pa, uint64_t output_pa, uint32_t bytes)
{
    const unsigned key_code = key_bytes == 16u ? 0u : key_bytes == 24u ? 1u : 2u;
    const unsigned ctr_bits = counter_bits == 32u ? (1u << 2) : counter_bits ? (3u << 2) : 0u;
    const uint32_t sym_ctl = key_code | ctr_bits | (mode << 8);

    memset(desc, 0, 256);
    /* Channel 2, TASK_INT (bit 31), OP_DIR (bit 8), METHOD AES (0). */
    put_le(desc + 0, 2u, 4);
    put_le(desc + 4, UINT32_C(0x80000000) | (decrypt << 8), 4);
    put_le(desc + 8, sym_ctl, 4);
    put_le(desc + 16, key_pa, 5);
    if (mode) {
        put_le(desc + 21, iv_pa, 5);
        put_le(desc + 26, next_iv_pa, 5);
    }
    put_le(desc + 32, bytes, 4);
    put_le(desc + 36, input_pa, 5);
    put_le(desc + 41, output_pa, 5);
    put_le(desc + 48, bytes, 4);
    put_le(desc + 52, bytes, 4);
}

int a733_ce_parents_valid(uint32_t osc, uint32_t ref, uint32_t pll, uint32_t pat0, uint32_t pat1,
    const uint32_t fabric[3], const uint32_t expected_fabric[3],
    uint32_t gates_1908, uint32_t gates_1988, unsigned require_rc16m)
{
    static const uint32_t fabric_mask[3] = {0x0300001fu, 0x8700001fu, 0x8700001fu};
    static const unsigned parent_mhz[3][8] = {
        {24, 0, 0, 600, 0, 0, 0, 0},
        {24, 0, 0, 600, 0, 0, 0, 0},
        {24, 600, 0, 0, 400, 0, 0, 0},
    };
    if (require_rc16m && !(osc & 1u))
        return 0;
    if (!a733_clock_ref24_valid(osc, ref) || !a733_clock_peri0_valid(pll) ||
        (pat0 & BIT(31)) || (pat1 & 0x8e000000u))
        return 0;
    uint32_t gates = BIT(11) | BIT(2) | BIT(1);
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t v = expected_fabric[i];
        const unsigned mhz = parent_mhz[i][(v >> 24) & 7u];
        if ((v & ~fabric_mask[i]) || (i && !(v & BIT(31))) || !mhz ||
            (fabric[i] & fabric_mask[i]) != v)
            return 0;
        if (mhz == 600u)
            gates |= BIT(9);
    }
    return (gates_1908 & (gates | (gates << 16))) == (gates | (gates << 16)) &&
           (gates_1988 & (gates << 16)) == (gates << 16);
}
