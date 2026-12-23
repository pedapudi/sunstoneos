/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_SECURITY_H
#define SUNSTONE_BT_SECURITY_H
#include "bt_acl.h"
#include "bt_security_port.h"
#include "sunstone_classic.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#define BT_SECURITY_COMMANDS 8u
struct bt_security_command {uint16_t opcode;uint8_t bytes[32];unsigned length;};
struct bt_security_policy {
    uint8_t peer[6],pin[17];
    unsigned allow_just_works,minimum_level;
    uint64_t deadline;
    unsigned report_refusal;
    /* 1: enable page scan (Write Scan Enable 0x02) as the last configuration
     * command, for a host that accepts incoming connections. The controller
     * refuses Write Secure Connections Host Support while page scanning
     * (Core 5.4 Vol 4 Part E 7.3.92), so scan follows it. */
    unsigned page_scan;
};
struct bt_security {
    const struct bt_security *self;
    struct bt_acl *acl;
    TaskHandle_t owner;
    atomic_uint *recovery;
    struct bt_security_policy policy;
    struct ss_classic_pairing_trace trace;
    struct bt_conn *connections;
    struct bt_keys_link_key *keys;
    unsigned key_count;
    struct bt_security_command commands[BT_SECURITY_COMMANDS];
    struct net_buf allocation;
    uint64_t firmware_generation,uart_generation,now,tag,command_deadline;
    uint64_t deadline,timeout_us;
    unsigned first,count,allocated,pending,configuration_stage,configured,fatal,entered;
    unsigned pairing_complete,secure_supported,extended_pages;
    unsigned stopping;
    unsigned bound; /* The policy names a peer: bt_security_init or bt_security_bind, until bt_security_unbind. */
    /* Encryption Change and Encryption Key Refresh Complete events since the init, saturating. */
    uint16_t encryption_changes,encryption_refreshes;
};
/* One native controller, one owner task and application-sized RAM keys.
 * The owner neither retries automatically nor falls back to unencrypted service.
 * Policy copies one actual admitted peer and explicit pairing consent/PIN.
 * Upstream SSP supplies pairing policy; copied command admission does not
 * establish success. Exact tagged completion, authentication, encryption and
 * key-size observations establish service security together. */
int bt_security_init(struct bt_security *,struct bt_acl *,TaskHandle_t,
                     atomic_uint *recovery,const struct bt_security_policy *,uint64_t timeout_us,
                     struct bt_conn *,struct bt_keys_link_key *,unsigned key_count);
/* Apply one candidate from the application task's persistent store. Call on
 * the owner task before reserving any ACL link. Returns 1, 0 if the declared
 * table is full, or -1 for invalid state or input. */
int bt_security_import_bond(struct bt_security *,const struct ss_classic_bond *);
/* Forget the policy's peer and every link key, and stop page scan, once no ACL link, connection or command of it remains:
 * 1 begun, 0 something remains, -1 invalid state. It is done when configured is 1 again. Bind then names the next peer as
 * init named the first and configures page scan if needed. After a pairing timeout,
 * unbind can lift the security stop only while ACL service remains active. */
int bt_security_unbind(struct bt_security *);
void bt_security_abandon(struct bt_security *);
int bt_security_bind(struct bt_security *,const struct bt_security_policy *);
/* Copy a bond for this verified live ACL generation to the owner caller.
 * 'restored' is set after a previously cached key was supplied. Returns 1,
 * 0 when there is no verified bond, or -1 for invalid state or outputs. */
int bt_security_bond(struct bt_security *,uint64_t acl_generation,
                     struct ss_classic_bond *,unsigned *restored);
/* Attach a reserved actual ACL generation before lower connection polling.
 * Handles are borrowed only from that exact connected slot. Key slots
 * remain reserved until unbind. The peer is attached
 * again after its earlier attempt closed before any handle existed, with no
 * key, borrow, result or queued command, or after bt_security_detach. Each reserved ACL
 * slot has a security connection in the declared storage. */
int bt_security_attach(struct bt_security *,uint64_t acl_generation);
/* Detach an ended generation (its ACL CLOSED, or an unanswered incoming
 * reservation) before the ACL slot is retired, so the slot's next generation
 * attaches with fresh connection state. Link keys stay in the key table: the
 * peer's next connection in this owner lifetime restores its key with Link Key
 * Request Reply and needs no new pairing. Exact1 detached,0 a command is
 * still queued or acknowledged,-1 refusal. */
int bt_security_detach(struct bt_security *,uint64_t acl_generation);
/* One ACL/HCI step, then at most one queued command submission. */
int bt_security_step(struct bt_security *,unsigned budget,uint64_t deadline);
/* Upper HFP/SCO workers already advance ACL: this only pumps copied security
 * command work after their step, never advances HCI a second time. */
int bt_security_service(struct bt_security *,uint64_t deadline);
int bt_security_start(struct bt_security *,uint64_t acl_generation);
/* The peer opened this link and secures it: encryption that it starts with the link's key authorizes the link. Two
 * sides that authenticate at once can stop each other until the link manager's 30 s limit ends the link. */
int bt_security_expect(struct bt_security *,uint64_t acl_generation);
/* Auth/pairing HCI status for the attached generation once commands retire.
 * Zero while pending or absent. A negative return means owner or link fault. */
int bt_security_refusal(struct bt_security *,uint64_t acl_generation);
/* Close new pairing/configuration admission without dropping copied commands,
 * accepted acknowledgements or keys. Existing service/ACL callbacks drain
 * accepted work under the earlier of this bound and their original deadlines.
 * A new pairing request after closure is a retained fault. Stop returns1 or-1;
 * quiescent returns1 only with no command/borrow and every attached ACL terminal,
 * 0 pending,-1 fault. Keys and connection metadata remain allocated. */
int bt_security_stop(struct bt_security *,uint64_t deadline);
int bt_security_quiescent(const struct bt_security *);
/* Read-only owner query; output secure_connections comes actual AES-CCM mode.
 * Generation is the exact authenticated ACL lifetime, not a readiness flag. */
int bt_security_authorized(struct bt_security *,uint64_t acl_generation,uint64_t *generation,unsigned *secure_connections);
/* Metadata-only irreversible revocation; shared recovery closes before fatal
 * publication. Pending controller ownership and key bytes remain retained. */
int bt_security_retain(struct bt_security *);
#endif
