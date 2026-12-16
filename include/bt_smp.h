/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_SMP_H
#define SUNSTONE_BT_SMP_H

#include <stddef.h>
#include <stdint.h>

/* SMP uses the connection addresses from the air, each encoded as its address type
 * (0 public, 1 random) and six little-endian bytes. IO uses the Core 5.4 Vol 3 Part H
 * 3.5.1 capability values. An optional local IRK belongs to the application for the
 * lifetime of this connection. Supply it only with a public or static identity. With refuse
 * set when a peripheral receives a Pairing Request, it answers Pairing Not Supported. */
struct bt_smp_config {
    uint8_t local[7], peer[7], peripheral, io, bonding, refuse;
    const uint8_t *local_irk;
};

struct bt_smp_bond {
    uint8_t ltk[16], irk[16], identity[7], has_irk, level;
};

enum bt_smp_action_kind {
    BT_SMP_NONE, BT_SMP_SEND, BT_SMP_RANDOM, BT_SMP_PUBLIC_KEY, BT_SMP_DHKEY, BT_SMP_ENCRYPT,
    BT_SMP_PASSKEY_DISPLAY, BT_SMP_PASSKEY_REQUEST, BT_SMP_NUMERIC_COMPARE, BT_SMP_RESULT, BT_SMP_BONDED,
};

#define BT_SMP_PDU_MAX 65u
#define BT_SMP_TIMEOUT 0x100u

struct bt_smp_action {
    uint8_t kind, length, data[BT_SMP_PDU_MAX];
    uint16_t status;
    uint32_t value;
};

/* The radio owner alone advances the procedure. SMP needs one object per declared
 * link, including when the peer initiates. Action data stays owned by this object. */
struct bt_smp {
    struct bt_smp_config config;
    struct bt_smp_action action;
    struct bt_smp_bond bond;
    uint64_t deadline;
    uint32_t passkey;
    uint16_t failure;
    uint8_t phase, expected, minimum_level, method, timed_out, round;
    uint8_t local_keys, peer_keys, bonding, ltk_ready;
    uint8_t got_public, got_confirm, got_random, got_check;
    uint8_t request[7], response[7];
    uint8_t local_public[64], peer_public[64], dhkey[32];
    uint8_t nonce[16], peer_nonce[16], peer_confirm[16], peer_check[16];
    uint8_t local_check[16], expected_check[16];
};

void bt_smp_init(struct bt_smp *, const struct bt_smp_config *);
/* Start with minimum level 1 (encrypted) or 2 (authenticated), 1 started,
 * 0 busy, -1 invalid or expired. The local peripheral sends Security Request. */
int bt_smp_start(struct bt_smp *, unsigned level, uint64_t now);
void bt_smp_input(struct bt_smp *, const uint8_t *, size_t, uint64_t now);

/* SEND carries an SMP PDU. RANDOM requests length random bytes. PUBLIC_KEY returns
 * 64 bytes. DHKEY carries 64 peer key bytes and returns 32 shared key bytes (a
 * successful reply implies the controller validated the P-256 point). PUBLIC_KEY
 * and DHKEY own the same controller private key. ENCRYPT carries 16 LTK bytes.
 * Complete ENCRYPT when the controller accepts the command and use bt_smp_encrypted
 * for its eventual outcome. Complete prompt actions after queuing their events.
 * Display and comparison carry value, the six-digit passkey or comparison number.
 * RESULT carries the attained security level in value and the SMP status or
 * BT_SMP_TIMEOUT in status. BONDED makes bt_smp_bond available until completed.
 * Complete with status 0 on success. A peer failure or an SMP timeout can cancel
 * an action while HCI owns it. The caller must discard that stale HCI completion. */
const struct bt_smp_action *bt_smp_next(struct bt_smp *, uint64_t now);
void bt_smp_complete(struct bt_smp *, unsigned status, const uint8_t *, size_t, uint64_t now);
int bt_smp_reply(struct bt_smp *, int accept, unsigned passkey);
void bt_smp_encrypted(struct bt_smp *, int enabled, uint64_t now);
int bt_smp_active(const struct bt_smp *);
int bt_smp_can_restore(const struct bt_smp *);
uint64_t bt_smp_deadline(const struct bt_smp *, uint64_t until);
const uint8_t *bt_smp_ltk(const struct bt_smp *);
const struct bt_smp_bond *bt_smp_bond(const struct bt_smp *);

#endif
