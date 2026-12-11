/*
 * Copyright (c) 2015 Intel Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Adapted from NimBLE 1.8.0 ble_sm_alg.c. The buffer layout and byte-order
 * conversions are unchanged. The TinyCrypt backend uses caller-owned schedules. */
#include "bt_smp_crypto.h"
#include <tinycrypt/aes.h>
#include <tinycrypt/cmac_mode.h>

static void swap_buf(uint8_t *dst, const uint8_t *src, size_t len)
{
    for (size_t i = 0; i < len; ++i)
        dst[i] = src[len - 1 - i];
}

static void swap_block(uint8_t *block)
{
    for (size_t i = 0; i < 8; ++i) {
        uint8_t tmp = block[i];
        block[i] = block[15 - i];
        block[15 - i] = tmp;
    }
}

void bt_smp_wipe(void *data, size_t len)
{
    volatile uint8_t *p = data;
    while (len--)
        *p++ = 0;
}

static int cmac(const uint8_t key[16], const uint8_t *data, size_t length, uint8_t out[16])
{
    struct tc_aes_key_sched_struct schedule;
    struct tc_cmac_struct state;
    const int ok = tc_cmac_setup(&state, key, &schedule) && tc_cmac_update(&state, data, length) &&
                   tc_cmac_final(out, &state);
    bt_smp_wipe(&state, sizeof(state));
    bt_smp_wipe(&schedule, sizeof(schedule));
    return ok ? 0 : -1;
}

/* Core Vol 3 Part H 2.2.2, with the address and IRK in Bluetooth byte order. */
int bt_smp_resolves(const uint8_t irk[16], const uint8_t address[6])
{
    struct tc_aes_key_sched_struct schedule;
    uint8_t key[16], block[16] = {0}, result[16];
    swap_buf(key, irk, sizeof(key));
    swap_buf(block + 13, address + 3, 3);
    const int match = tc_aes128_set_encrypt_key(&schedule, key) && tc_aes_encrypt(result, block, &schedule) &&
                      result[13] == address[2] && result[14] == address[1] && result[15] == address[0];
    bt_smp_wipe(&schedule, sizeof(schedule));
    bt_smp_wipe(key, sizeof(key));
    bt_smp_wipe(result, sizeof(result));
    return match;
}

int bt_smp_f4(const uint8_t *u, const uint8_t *v, const uint8_t *x,
              uint8_t z, uint8_t *out)
{
    uint8_t xs[16], m[65];
    swap_buf(m, u, 32);
    swap_buf(m + 32, v, 32);
    m[64] = z;
    swap_buf(xs, x, 16);
    int rc = cmac(xs, m, sizeof(m), out);
    bt_smp_wipe(xs, sizeof(xs));
    if (rc == 0)
        swap_block(out);
    return rc;
}

int bt_smp_f5(const uint8_t *w, const uint8_t *n1, const uint8_t *n2,
              const uint8_t *a1, const uint8_t *a2, uint8_t *mackey, uint8_t *ltk)
{
    static const uint8_t salt[16] = {
        0x6c, 0x88, 0x83, 0x91, 0xaa, 0xf5, 0xa5, 0x38,
        0x60, 0x37, 0x0b, 0xdb, 0x5a, 0x60, 0x83, 0xbe,
    };
    uint8_t m[53] = {0, 0x62, 0x74, 0x6c, 0x65, [51] = 0x01};
    uint8_t ws[32], t[16];
    swap_buf(ws, w, 32);
    int rc = cmac(salt, ws, sizeof(ws), t);
    bt_smp_wipe(ws, sizeof(ws));
    if (rc == 0) {
        swap_buf(m + 5, n1, 16);
        swap_buf(m + 21, n2, 16);
        m[37] = a1[0];
        swap_buf(m + 38, a1 + 1, 6);
        m[44] = a2[0];
        swap_buf(m + 45, a2 + 1, 6);
        rc = cmac(t, m, sizeof(m), mackey);
    }
    if (rc == 0) {
        m[0] = 1;
        rc = cmac(t, m, sizeof(m), ltk);
    }
    bt_smp_wipe(t, sizeof(t));
    if (rc == 0) {
        swap_block(mackey);
        swap_block(ltk);
    }
    return rc;
}

int bt_smp_f6(const uint8_t *w, const uint8_t *n1, const uint8_t *n2,
              const uint8_t *r, const uint8_t *iocap, const uint8_t *a1,
              const uint8_t *a2, uint8_t *check)
{
    uint8_t ws[16], m[65];
    swap_buf(m, n1, 16);
    swap_buf(m + 16, n2, 16);
    swap_buf(m + 32, r, 16);
    swap_buf(m + 48, iocap, 3);
    m[51] = a1[0];
    swap_buf(m + 52, a1 + 1, 6);
    m[58] = a2[0];
    swap_buf(m + 59, a2 + 1, 6);
    swap_buf(ws, w, 16);
    int rc = cmac(ws, m, sizeof(m), check);
    bt_smp_wipe(ws, sizeof(ws));
    bt_smp_wipe(m + 32, 16);
    if (rc == 0)
        swap_block(check);
    return rc;
}

int bt_smp_g2(const uint8_t *u, const uint8_t *v, const uint8_t *x,
              const uint8_t *y, uint32_t *passkey)
{
    uint8_t m[80], xs[16], mac[16];
    swap_buf(m, u, 32);
    swap_buf(m + 32, v, 32);
    swap_buf(m + 64, y, 16);
    swap_buf(xs, x, 16);
    int rc = cmac(xs, m, sizeof(m), mac);
    bt_smp_wipe(xs, sizeof(xs));
    if (rc == 0) {
        const uint32_t value = ((uint32_t)mac[12] << 24) | ((uint32_t)mac[13] << 16) |
                               ((uint32_t)mac[14] << 8) | mac[15];
        *passkey = value % 1000000u;
    }
    bt_smp_wipe(mac, sizeof(mac));
    return rc;
}
