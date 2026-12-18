// SPDX-License-Identifier: Apache-2.0
#ifndef SUNSTONE_BT_LE_SECURITY_H
#define SUNSTONE_BT_LE_SECURITY_H
#include <stdatomic.h>
#include "bt_le.h"
#include "sunstone_ble.h"

struct bt_le_security_event {
    unsigned type, status, level, restored, token, passkey;
    const struct ss_ble_bond_record *record;
    const struct ss_ble_bond *saved;   /* the saved key the event is about, or NULL */
};
struct bt_le_security {
    struct bt_le *le;
    const struct ss_ble *app;
    int (*publish)(unsigned link, const struct bt_le_security_event *);
    unsigned generation, next_token, key_owner, ecc_failed, progress;
    atomic_uint refuse;   /* written by the application's task (ss_ble_pairable) */
    /* The application's request to forget one saved key (bt_le_security_remove_post): its state, the peer's identity and
     * the owner's answer. */
    atomic_uint removal;
    unsigned removal_type, removal_result;
    uint8_t removal_address[6];
    void *removal_waiter;
    struct { uint64_t tag; unsigned kind, opcode, link, generation; } command;
    struct { uint64_t deadline; unsigned kind, link, generation; } ecc;
};
void bt_le_security_init(struct bt_le_security *, struct bt_le *, const struct ss_ble *,
                         int (*publish)(unsigned, const struct bt_le_security_event *));
void bt_le_security_connect(struct bt_le_security *, unsigned link);
int bt_le_security_record(struct bt_le_security *, const struct bt_h4_record *, uint64_t now);
void bt_le_security_step(struct bt_le_security *, unsigned link, uint64_t now);
void bt_le_security_end(struct bt_le_security *, unsigned link);
uint64_t bt_le_security_deadline(const struct bt_le_security *, unsigned link, uint64_t until);
int bt_le_security_request(struct bt_le_security *, unsigned link, unsigned level);
int bt_le_security_reply(struct bt_le_security *, unsigned link, unsigned token, unsigned accept, unsigned passkey);
int bt_le_security_ccc(struct bt_le_security *, unsigned link, unsigned handle, unsigned bits, unsigned security);
void bt_le_security_clear(const struct ss_ble *);
void bt_le_security_expire(struct bt_le_security *, uint64_t now);
int bt_le_security_import(const struct ss_ble *, const struct ss_ble_bond_record *);
/* Forgetting one saved key while links are up is the owner's work, because the owner reads the table whenever a link connects
 * or pairs. The application posts the peer's identity and the waiter it wants woken (post: 1, or -1 when the identity is not
 * one or a request is already under way); the owner serves it between its passes over the links (serve: the waiter of the
 * request it served, or NULL); the application takes the answer (finished: the answer is there; result: 0 not yet, else
 * BT_LE_BOND_*), which frees the mailbox for the next request. A request that no owner serves can be taken back (cancel: 1
 * taken back, 0 the owner has it). */
enum { BT_LE_BOND_REMOVED = 1, BT_LE_BOND_ABSENT, BT_LE_BOND_IN_USE /* a link to the peer is open */ };
int bt_le_security_remove_post(struct bt_le_security *, unsigned address_type, const uint8_t address[6], void *waiter);
void *bt_le_security_serve(struct bt_le_security *);
int bt_le_security_remove_finished(const struct bt_le_security *);
int bt_le_security_remove_result(struct bt_le_security *);
int bt_le_security_remove_cancel(struct bt_le_security *);
#endif
