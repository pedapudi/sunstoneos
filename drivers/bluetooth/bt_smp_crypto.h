/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_SMP_CRYPTO_H
#define SUNSTONE_BT_SMP_CRYPTO_H

#include <stdint.h>
#include <stddef.h>

void bt_smp_wipe(void *data, size_t len);
int bt_smp_resolves(const uint8_t irk[16], const uint8_t address[6]);

/* Multibyte SMP/HCI values are little endian. Each address starts with its type. */
int bt_smp_f4(const uint8_t *u, const uint8_t *v, const uint8_t *x, uint8_t z, uint8_t *out);
int bt_smp_f5(const uint8_t *w, const uint8_t *n1, const uint8_t *n2,
              const uint8_t *a1, const uint8_t *a2, uint8_t *mackey, uint8_t *ltk);
int bt_smp_f6(const uint8_t *w, const uint8_t *n1, const uint8_t *n2, const uint8_t *r,
              const uint8_t *iocap, const uint8_t *a1, const uint8_t *a2, uint8_t *check);
int bt_smp_g2(const uint8_t *u, const uint8_t *v, const uint8_t *x, const uint8_t *y, uint32_t *passkey);

#endif
