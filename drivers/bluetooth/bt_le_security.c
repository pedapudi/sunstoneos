// SPDX-License-Identifier: Apache-2.0
#include "bt_le_security.h"
#include "bt_smp.h"
#include "bt_smp_crypto.h"
#include <stdatomic.h>
#include <string.h>

/* Core 5.4 Vol 4 Part E 7.7 and 7.8. */
enum {
    LE_RAND = 0x2018, LE_START_ENCRYPTION = 0x2019, LE_LTK_REPLY = 0x201a, LE_LTK_NEGATIVE = 0x201b,
    LE_PUBLIC_KEY = 0x2025, LE_DHKEY = 0x2026,
    EVT_ENCRYPTION = 0x08, EVT_COMMAND_COMPLETE = 0x0e, EVT_COMMAND_STATUS = 0x0f,
    EVT_KEY_REFRESH = 0x30, EVT_LE_META = 0x3e,
    EVT_LTK = 0x05, EVT_PUBLIC_KEY = 0x08, EVT_DHKEY = 0x09,
    HCI_INVALID_PARAMETERS = 0x12, HCI_KEY_MISSING = 0x06, HCI_TIMEOUT = 0x22,
};
enum { RESTORE_NONE, RESTORE_SEND, RESTORE_WAIT };
enum { NO_LTK_REQUEST, PAIR_LTK, STORED_LTK, REJECT_LTK };
enum { SEC_BUSY = SS_BLE_AUTHENTICATED + 1u, ACTION_LTK = 0x100, ACTION_RESTORE };
#define NO_PEER UINT32_MAX
#define REPLY_POSTED (1u << 31)
#define REPLY_ACCEPT (1u << 30)
#define SC_TIMEOUT_US UINT64_C(30000000)

struct link_security {
    struct bt_smp smp;
    atomic_uint requested, token, reply;
    unsigned reply_token;
    unsigned generation, bond, replacement, expected_level, restore, ltk_request;
    unsigned result, result_pending, result_restored, snapshot;
    uint64_t encryption_by;
    uint8_t random[16];
    unsigned random_used, controller_status;
};
_Static_assert(sizeof(struct link_security) == SS_BLE_SECURITY_BYTES, "declared security storage must match link state");

static struct link_security *security_at(const struct bt_le_security *host, unsigned index)
{
    return (void *)((uint8_t *)host->app->security_storage + (size_t)index * SS_BLE_SECURITY_BYTES);
}

static void erase(void *data, size_t length)
{
    volatile uint8_t *p = data;
    while (length--)
        *p++ = 0;
}

static unsigned get16(const uint8_t *p) { return p[0] | ((unsigned)p[1] << 8); }

static void put16(uint8_t *p, unsigned value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static int all_zero(const uint8_t *p, size_t length)
{
    unsigned any = 0;
    for (size_t i = 0; i < length; ++i)
        any |= p[i];
    return !any;
}

static int address_is_identity(unsigned type, const uint8_t address[6])
{
    return type == 0 || (type == 1 && (address[5] & 0xc0u) == 0xc0u);
}

static unsigned identity_slot(const struct ss_ble *app, unsigned type, const uint8_t address[6])
{
    for (unsigned i = 0; i < app->bonds; ++i) {
        const struct ss_ble_bond *bond = &app->bond_storage[i];
        if (bond->level && bond->address_type == type && !memcmp(bond->address, address, 6))
            return i;
    }
    return NO_PEER;
}

static unsigned peer_slot(const struct ss_ble *app, unsigned type, const uint8_t address[6])
{
    if (address_is_identity(type, address))
        return identity_slot(app, type, address);
    if (type != 1 || (address[5] & 0xc0u) != 0x40u)
        return NO_PEER;
    unsigned match = NO_PEER;
    for (unsigned i = 0; i < app->bonds; ++i) {
        const struct ss_ble_bond *bond = &app->bond_storage[i];
        if (bond->level && bond->has_irk && bt_smp_resolves(bond->irk, address)) {
            if (match != NO_PEER)
                return NO_PEER;
            match = i;
        }
    }
    return match;
}

static uint8_t *bond_ccc(const struct ss_ble *app, unsigned index)
{
    return app->bond_ccc + (size_t)index * app->attribute_count;
}
static uint8_t *link_ccc(const struct ss_ble *app, unsigned index)
{
    return app->ccc_storage + (size_t)index * app->attribute_count;
}

static int bond_valid(const struct ss_ble_bond *bond)
{
    return address_is_identity(bond->address_type, bond->address) && !all_zero(bond->address, 6) &&
           bond->level >= SS_BLE_ENCRYPTED && bond->level <= SS_BLE_AUTHENTICATED && bond->has_irk <= 1 &&
           !all_zero(bond->ltk, sizeof(bond->ltk));
}

static int ccc_valid(const struct ss_ble *app, unsigned handle, unsigned bits)
{
    if (handle < 2 || handle > app->attribute_count || app->attributes[handle - 1].kind != SS_BLE_CCC)
        return 0;
    const unsigned properties = app->attributes[handle - 2].properties;
    const unsigned mask = ((properties & SS_BLE_PROP_NOTIFY) ? 1u : 0u) |
                          ((properties & SS_BLE_PROP_INDICATE) ? 2u : 0u);
    return !(bits & ~mask);
}

static unsigned free_slot(const struct ss_ble *app)
{
    for (unsigned i = 0; i < app->bonds; ++i)
        if (!app->bond_storage[i].level)
            return i;
    return NO_PEER;
}

static void store_key(const struct ss_ble *app, unsigned index, const struct ss_ble_bond *bond)
{
    app->bond_storage[index] = *bond;
    if (app->attribute_count)
        memset(bond_ccc(app, index), 0, app->attribute_count);
}

void bt_le_security_clear(const struct ss_ble *app)
{
    if (!app->bonds)
        return;
    erase(app->bond_storage, app->bonds * sizeof(*app->bond_storage));
    if (app->attribute_count)
        memset(app->bond_ccc, 0, (size_t)app->bonds * app->attribute_count);
}

int bt_le_security_import(const struct ss_ble *app, const struct ss_ble_bond_record *record)
{
    const struct ss_ble_bond *bond = &record->bond;
    if (!bond_valid(bond))
        return -1;
    unsigned index = identity_slot(app, bond->address_type, bond->address);
    if (record->ccc_handle) {
        if (index == NO_PEER || !ccc_valid(app, record->ccc_handle, record->ccc_bits) ||
            memcmp(bond, &app->bond_storage[index], sizeof(*bond)))
            return -1;
        bond_ccc(app, index)[record->ccc_handle - 1u] = record->ccc_bits;
    } else {
        if (record->ccc_bits)
            return -1;
        if (index == NO_PEER)
            index = free_slot(app);
        if (index == NO_PEER)
            return 0;
        store_key(app, index, bond);
    }
    return 1;
}

/* The mailbox: IDLE, FILLING while the application writes the identity, POSTED, SERVING while the owner works, DONE. */
enum { REMOVE_IDLE, REMOVE_FILLING, REMOVE_POSTED, REMOVE_SERVING, REMOVE_DONE };

int bt_le_security_remove_post(struct bt_le_security *host, unsigned address_type, const uint8_t address[6], void *waiter)
{
    unsigned idle = REMOVE_IDLE;
    if (!address_is_identity(address_type, address) || all_zero(address, 6) ||
        !atomic_compare_exchange_strong_explicit(&host->removal, &idle, REMOVE_FILLING, memory_order_acq_rel,
                                                 memory_order_acquire))
        return -1;
    host->removal_type = address_type;
    memcpy(host->removal_address, address, 6);
    host->removal_waiter = waiter;
    atomic_store_explicit(&host->removal, REMOVE_POSTED, memory_order_release);
    return 1;
}

/* The key is erased where it stands, so that no other slot moves: a link holds the slot of its own peer (sec->bond,
 * sec->replacement) and would follow it to another peer's key. A link to the peer itself may be using the key (a restore, a
 * stored LTK reply, a CCC to save), so that one is refused. */
static unsigned remove_bond(struct bt_le_security *host)
{
    const struct ss_ble *app = host->app;
    const unsigned slot = identity_slot(app, host->removal_type, host->removal_address);
    if (slot == NO_PEER)
        return BT_LE_BOND_ABSENT;
    for (unsigned link = 0; link < host->le->count; ++link) {
        const struct link_security *sec = security_at(host, link);
        if (sec->generation && (sec->bond == slot || sec->replacement == slot))
            return BT_LE_BOND_IN_USE;
    }
    erase(&app->bond_storage[slot], sizeof(app->bond_storage[slot]));
    if (app->attribute_count)
        memset(bond_ccc(app, slot), 0, app->attribute_count);
    return BT_LE_BOND_REMOVED;
}

void *bt_le_security_serve(struct bt_le_security *host)
{
    unsigned posted = REMOVE_POSTED;
    if (!atomic_compare_exchange_strong_explicit(&host->removal, &posted, REMOVE_SERVING, memory_order_acq_rel,
                                                 memory_order_acquire))
        return NULL;
    host->removal_result = remove_bond(host);
    /* The waiter is read first: once DONE is stored the application may post the next request over it. */
    void *const waiter = host->removal_waiter;
    atomic_store_explicit(&host->removal, REMOVE_DONE, memory_order_release);
    return waiter;
}

int bt_le_security_remove_finished(const struct bt_le_security *host)
{
    return atomic_load_explicit(&host->removal, memory_order_acquire) == REMOVE_DONE;
}

int bt_le_security_remove_result(struct bt_le_security *host)
{
    if (atomic_load_explicit(&host->removal, memory_order_acquire) != REMOVE_DONE)
        return 0;
    const unsigned result = host->removal_result;
    atomic_store_explicit(&host->removal, REMOVE_IDLE, memory_order_release);
    return (int)result;
}

int bt_le_security_remove_cancel(struct bt_le_security *host)
{
    unsigned posted = REMOVE_POSTED;
    return atomic_compare_exchange_strong_explicit(&host->removal, &posted, REMOVE_IDLE, memory_order_acq_rel,
                                                   memory_order_acquire);
}

void bt_le_security_init(struct bt_le_security *host, struct bt_le *le, const struct ss_ble *app,
                         int (*publish)(unsigned, const struct bt_le_security_event *))
{
    /* The application's choice (ss_ble_pairable) and a request to forget a key outlive the controller. */
    uint8_t address[6];
    memcpy(address, host->removal_address, 6);
    *host = (struct bt_le_security){.le = le, .app = app, .publish = publish, .key_owner = NO_PEER,
                                    .refuse = atomic_load_explicit(&host->refuse, memory_order_acquire),
                                    .removal = atomic_load_explicit(&host->removal, memory_order_acquire),
                                    .removal_type = host->removal_type, .removal_result = host->removal_result,
                                    .removal_waiter = host->removal_waiter};
    memcpy(host->removal_address, address, 6);
}

static void init_smp(const struct bt_le_security *host, unsigned link)
{
    const struct bt_le_link *le = bt_le_link(host->le, link);
    struct bt_smp_config config = {
        .peer = {le->peer_type}, .peripheral = le->peripheral, .io = (uint8_t)host->app->io,
        .bonding = host->app->bonds != 0,
    };
    memcpy(config.peer + 1, le->peer, 6);
    memcpy(config.local + 1, host->le->hci->identity.address, 6);
    bt_smp_init(&security_at(host, link)->smp, &config);
}

void bt_le_security_connect(struct bt_le_security *host, unsigned link)
{
    struct link_security *sec = security_at(host, link);
    const struct bt_le_link *le = bt_le_link(host->le, link);
    if (sec->generation)
        return;
    if (!++host->generation)
        ++host->generation;
    sec->generation = host->generation;
    sec->bond = NO_PEER;
    sec->replacement = peer_slot(host->app, le->peer_type, le->peer);
    if (host->app->attribute_count)
        memset(link_ccc(host->app, link), 0, host->app->attribute_count);
    init_smp(host, link);
}

void bt_le_security_end(struct bt_le_security *host, unsigned link)
{
    struct link_security *sec = security_at(host, link);
    if (host->key_owner == link && !host->ecc.kind &&
        host->command.kind != BT_SMP_PUBLIC_KEY && host->command.kind != BT_SMP_DHKEY)
        host->key_owner = NO_PEER;
    erase(&sec->smp, sizeof(sec->smp));
    erase(sec->random, sizeof(sec->random));
    sec->random_used = sec->restore = sec->snapshot = sec->ltk_request = sec->result_pending = 0;
    sec->expected_level = 0;
    sec->controller_status = 0;
    sec->encryption_by = 0;
    sec->generation = 0;
    atomic_store_explicit(&sec->token, 0, memory_order_release);
    atomic_store_explicit(&sec->reply, 0, memory_order_release);
    atomic_store_explicit(&sec->requested, 0, memory_order_release);
}

static void result(struct link_security *sec, unsigned status, unsigned restored)
{
    sec->result = status;
    sec->result_restored = restored;
    sec->result_pending = 1;
    atomic_store_explicit(&sec->token, 0, memory_order_release);
}

static int submit(struct bt_le_security *host, unsigned link, unsigned kind,
                  unsigned opcode, const uint8_t *p, size_t length, uint64_t now)
{
    if (host->command.kind)
        return 0;
    const uint8_t empty = 0;
    const int sent = bt_hci_request(host->le->hci, (uint16_t)opcode, length ? p : &empty, length,
                                    now + host->le->command_timeout_us);
    if (sent == 1) {
        host->command.kind = kind;
        host->command.opcode = opcode;
        host->command.link = link;
        host->command.generation = security_at(host, link)->generation;
        host->command.tag = host->le->hci->command_tag;
    }
    return sent;
}

static struct link_security *command_link(struct bt_le_security *host, unsigned link, unsigned generation)
{
    struct link_security *sec = security_at(host, link);
    return generation && sec->generation == generation && bt_le_link(host->le, link)->state == BT_LE_CONNECTED ?
           sec : NULL;
}

static void complete(struct link_security *sec, unsigned kind, unsigned status,
                     const uint8_t *bytes, size_t length, uint64_t now)
{
    if (!sec)
        return;
    const struct bt_smp_action *action = bt_smp_next(&sec->smp, now);
    if (action && action->kind == kind) {
        if (status)
            sec->controller_status = status;
        bt_smp_complete(&sec->smp, status, bytes, length, now);
    }
}

static void command_complete(struct bt_le_security *host, const uint8_t *p, uint64_t now)
{
    const unsigned kind = host->command.kind, link = host->command.link, generation = host->command.generation;
    const unsigned status = p[0] == EVT_COMMAND_COMPLETE ? p[5] : p[2];
    struct link_security *sec = command_link(host, link, generation);
    host->command.kind = 0;
    switch (kind) {
    case BT_SMP_PUBLIC_KEY:
    case BT_SMP_DHKEY:
        if (!status && p[0] == EVT_COMMAND_STATUS) {
            host->ecc.kind = kind;
            host->ecc.link = link;
            host->ecc.generation = generation;
            host->ecc.deadline = now + SC_TIMEOUT_US;
        } else {
            host->key_owner = NO_PEER;
            complete(sec, kind, status ? status : HCI_INVALID_PARAMETERS, NULL, 0, now);
        }
        return;
    case BT_SMP_RANDOM:
        if (sec && !status && p[0] == EVT_COMMAND_COMPLETE && p[1] == 12) {
            const struct bt_smp_action *action = bt_smp_next(&sec->smp, now);
            if (action && action->kind == kind && sec->random_used < sizeof(sec->random)) {
                memcpy(sec->random + sec->random_used, p + 6, 8);
                sec->random_used += 8;
                if (action->length <= sec->random_used) {
                    bt_smp_complete(&sec->smp, 0, sec->random, action->length, now);
                    sec->random_used = 0;
                    erase(sec->random, sizeof(sec->random));
                }
            }
        } else {
            complete(sec, kind, status ? status : HCI_INVALID_PARAMETERS, NULL, 0, now);
        }
        return;
    case ACTION_LTK:
        if (!sec || !status)
            return;
        if (sec->restore == RESTORE_WAIT)
            result(sec, SS_BLE_SECURITY_HCI | status, 0);
        else
            bt_smp_encrypted(&sec->smp, 0, now);
        sec->encryption_by = 0;
        sec->restore = RESTORE_NONE;
        return;
    case ACTION_RESTORE:
        if (sec && status) {
            result(sec, SS_BLE_SECURITY_HCI | status, 0);
            sec->encryption_by = 0;
            sec->restore = RESTORE_NONE;
        }
        return;
    default:
        complete(sec, kind, status, NULL, 0, now);
    }
}

static void encryption_event(struct bt_le_security *host, unsigned link, const uint8_t *p, uint64_t now)
{
    struct link_security *sec = security_at(host, link);
    struct bt_le_link *le = bt_le_link(host->le, link);
    const unsigned status = p[2], enabled = !status && (p[0] == EVT_KEY_REFRESH || p[5] == 1u);
    sec->encryption_by = 0;
    if (sec->restore == RESTORE_WAIT) {
        if (enabled && sec->replacement != NO_PEER) {
            sec->bond = sec->replacement;
            le->security = host->app->bond_storage[sec->bond].level;
            if (host->app->attribute_count)
                memcpy(link_ccc(host->app, link), bond_ccc(host->app, sec->bond), host->app->attribute_count);
            init_smp(host, link); /* The stored key answered a peripheral's Security Request. */
            result(sec, 0, 1);
        } else {
            result(sec, SS_BLE_SECURITY_HCI | (status ? status : HCI_KEY_MISSING), 0);
        }
        sec->restore = RESTORE_NONE;
    } else if (bt_smp_active(&sec->smp)) {
        if (enabled && bt_smp_ltk(&sec->smp))
            le->security = SS_BLE_ENCRYPTED;
        bt_smp_encrypted(&sec->smp, (int)enabled, now);
    } else if (!enabled && le->security) {
        result(sec, SS_BLE_SECURITY_HCI | (status ? status : HCI_KEY_MISSING), 0);
    }
    if (!enabled && le->security) {
        le->security = SS_BLE_OPEN;
        (void)bt_le_disconnect(host->le, link);
    }
}

static void ltk_event(struct bt_le_security *host, unsigned link, const uint8_t *p)
{
    struct link_security *sec = security_at(host, link);
    sec->ltk_request = REJECT_LTK;
    /* LE Secure Connections uses zero Rand and EDIV for a new or stored LTK. */
    if (!bt_le_link(host->le, link)->peripheral || !all_zero(p + 5, 10))
        return;
    if (bt_smp_ltk(&sec->smp)) {
        sec->ltk_request = PAIR_LTK;
    } else if (sec->replacement != NO_PEER &&
               host->app->bond_storage[sec->replacement].level >= sec->expected_level &&
               bt_smp_can_restore(&sec->smp)) {
        sec->ltk_request = STORED_LTK;
    }
}

int bt_le_security_record(struct bt_le_security *host, const struct bt_h4_record *record, uint64_t now)
{
    if (record->type != 4 || record->length < 2)
        return 0;
    const uint8_t *p = record->storage.bytes;
    const unsigned length = p[1];
    if (record->length != length + 2u)
        return 0;
    if (host->command.kind && record->tag == host->command.tag &&
        ((p[0] == EVT_COMMAND_COMPLETE && length >= 4u && get16(p + 3) == host->command.opcode) ||
         (p[0] == EVT_COMMAND_STATUS && length == 4u && get16(p + 4) == host->command.opcode))) {
        command_complete(host, p, now);
        return 1;
    }
    if (p[0] == EVT_LE_META && length >= 2 && (p[2] == EVT_PUBLIC_KEY || p[2] == EVT_DHKEY)) {
        const unsigned kind = p[2] == EVT_PUBLIC_KEY ? BT_SMP_PUBLIC_KEY : BT_SMP_DHKEY;
        if (host->ecc.kind == kind) {
            struct link_security *sec = command_link(host, host->ecc.link, host->ecc.generation);
            host->ecc.kind = 0;
            const unsigned expected = kind == BT_SMP_PUBLIC_KEY ? 64u : 32u;
            const unsigned status = length == expected + 2u ? p[3] : HCI_INVALID_PARAMETERS;
            if (kind == BT_SMP_DHKEY || !sec || status)
                host->key_owner = NO_PEER;
            complete(sec, kind, status, p + 4, length - 2u, now);
        }
        return 1;
    }
    const int encrypt = (p[0] == EVT_ENCRYPTION && length == 4u) || (p[0] == EVT_KEY_REFRESH && length == 3u);
    const int ltk = p[0] == EVT_LE_META && length == 13u && p[2] == EVT_LTK;
    if (!encrypt && !ltk)
        return 0;
    const unsigned handle = get16(p + 3) & 0xfffu;
    for (unsigned link = 0; link < host->le->count; ++link) {
        const struct bt_le_link *le = bt_le_link(host->le, link);
        if (le->state != BT_LE_CONNECTED || le->handle != handle)
            continue;
        if (encrypt)
            encryption_event(host, link, p, now);
        else
            ltk_event(host, link, p);
        return 1;
    }
    return ltk; /* an encryption change of no LE link is a Classic one's */
}

static int start_encryption(struct bt_le_security *host, unsigned link, unsigned kind,
                            const uint8_t key[16], uint64_t now)
{
    uint8_t p[28] = {0}; /* handle, zero Rand and EDIV, then LTK */
    put16(p, bt_le_link(host->le, link)->handle);
    memcpy(p + 12, key, 16);
    const int sent = submit(host, link, kind, LE_START_ENCRYPTION, p, sizeof(p), now);
    erase(p, sizeof(p));
    return sent;
}

static void send_ltk(struct bt_le_security *host, unsigned link, uint64_t now)
{
    struct link_security *sec = security_at(host, link);
    uint8_t p[18] = {0};
    put16(p, bt_le_link(host->le, link)->handle);
    const uint8_t *key = NULL;
    if (sec->ltk_request == PAIR_LTK)
        key = bt_smp_ltk(&sec->smp);
    else if (sec->ltk_request == STORED_LTK)
        key = host->app->bond_storage[sec->replacement].ltk;
    if (key)
        memcpy(p + 2, key, 16);
    const int sent = submit(host, link, ACTION_LTK, key ? LE_LTK_REPLY : LE_LTK_NEGATIVE,
                            p, key ? sizeof(p) : 2, now);
    erase(p, sizeof(p));
    if (sent == 1) {
        if (sec->ltk_request == STORED_LTK)
            sec->restore = RESTORE_WAIT;
        if (key)
            sec->encryption_by = now + SC_TIMEOUT_US;
        sec->ltk_request = NO_LTK_REQUEST;
    }
}

static int publish_bond(struct bt_le_security *host, unsigned link, unsigned status,
                        const struct ss_ble_bond_record *record, const struct ss_ble_bond *saved)
{
    return host->publish(link, &(struct bt_le_security_event){
        .type = SS_BLE_EVENT_BONDED, .status = status, .record = record, .saved = saved,
    });
}

static int publish_ccc(struct bt_le_security *host, unsigned link, unsigned handle, unsigned bits)
{
    const unsigned bond = security_at(host, link)->bond;
    struct ss_ble_bond_record record = {
        .bond = host->app->bond_storage[bond], .ccc_handle = (uint16_t)handle, .ccc_bits = (uint8_t)bits,
    };
    const int published = publish_bond(host, link, 0, &record, &record.bond);
    erase(&record, sizeof(record));
    if (published)
        bond_ccc(host->app, bond)[handle - 1u] = (uint8_t)bits;
    return published;
}

int bt_le_security_ccc(struct bt_le_security *host, unsigned link, unsigned handle, unsigned bits, unsigned security)
{
    const struct link_security *sec = security_at(host, link);
    if (!security || sec->bond == NO_PEER || !bt_le_link(host->le, link)->security)
        return 1;
    if (sec->snapshot)
        return 0;
    return bond_ccc(host->app, sec->bond)[handle - 1u] == bits || publish_ccc(host, link, handle, bits);
}

static int paired(struct bt_le_security *host, unsigned link)
{
    struct link_security *sec = security_at(host, link);
    const struct bt_smp_bond *bond = bt_smp_bond(&sec->smp);
    struct ss_ble_bond_record record = {.bond = {
        .address_type = bond->identity[0], .level = bond->level, .has_irk = bond->has_irk,
    }};
    memcpy(record.bond.address, bond->identity + 1, 6);
    memcpy(record.bond.irk, bond->irk, 16);
    memcpy(record.bond.ltk, bond->ltk, 16);
    unsigned index = identity_slot(host->app, record.bond.address_type, record.bond.address);
    unsigned status = 0;
    if (index != NO_PEER && (index != sec->bond || record.bond.level < host->app->bond_storage[index].level))
        status = SS_BLE_BOND_EXISTS;
    else if (!bond_valid(&record.bond))
        status = SS_BLE_SECURITY_HCI | HCI_KEY_MISSING;
    else if (index == NO_PEER && (index = free_slot(host->app)) == NO_PEER)
        status = SS_BLE_BOND_FULL;
    const int sent = publish_bond(host, link, status, status ? NULL : &record, !status ? &record.bond :
                                  status == SS_BLE_BOND_EXISTS ? &host->app->bond_storage[index] : NULL);
    if (sent && !status) {
        store_key(host->app, index, &record.bond);
        sec->bond = index;
        sec->snapshot = host->app->attribute_count ? 1u : 0u;
    }
    erase(&record, sizeof(record));
    return sent;
}

static int pairing_prompt(struct bt_le_security *host, unsigned link, const struct bt_smp_action *action)
{
    struct link_security *sec = security_at(host, link);
    const unsigned type = action->kind == BT_SMP_PASSKEY_DISPLAY ? SS_BLE_EVENT_PASSKEY_DISPLAY :
                          action->kind == BT_SMP_PASSKEY_REQUEST ? SS_BLE_EVENT_PASSKEY_REQUEST :
                          SS_BLE_EVENT_NUMERIC_COMPARE;
    if (!++host->next_token)
        ++host->next_token;
    const unsigned token = host->next_token;
    if (type != SS_BLE_EVENT_PASSKEY_DISPLAY)
        atomic_store_explicit(&sec->token, token, memory_order_release);
    const int sent = host->publish(link, &(struct bt_le_security_event){
        .type = type, .token = token, .passkey = action->value,
    });
    if (!sent)
        atomic_store_explicit(&sec->token, 0, memory_order_release);
    return sent;
}

static void handle_action(struct bt_le_security *host, unsigned link, uint64_t now)
{
    struct link_security *sec = security_at(host, link);
    struct bt_le_link *le = bt_le_link(host->le, link);
    const struct bt_smp_action *action = bt_smp_next(&sec->smp, now);
    if (!action)
        return;
    int done = 0;
    switch (action->kind) {
    case BT_SMP_SEND:
        done = bt_le_send(host->le, link, BT_LE_CID_SMP, 0, action->data, action->length);
        if (done == 1)
            ++le->smp_replies;
        break;
    case BT_SMP_RANDOM:
        if (submit(host, link, action->kind, LE_RAND, NULL, 0, now) < 0)
            done = -1;
        break;
    case BT_SMP_PUBLIC_KEY:
        if (host->ecc_failed)
            done = -1;
        else if (host->key_owner == NO_PEER && !host->ecc.kind) {
            const int sent = submit(host, link, action->kind, LE_PUBLIC_KEY, NULL, 0, now);
            if (sent == 1)
                host->key_owner = link;
            else if (sent < 0)
                done = -1;
        }
        break;
    case BT_SMP_DHKEY:
        if (host->ecc_failed || host->key_owner != link)
            done = -1;
        else if (!host->ecc.kind && submit(host, link, action->kind, LE_DHKEY, action->data, 64, now) < 0)
            done = -1;
        break;
    case BT_SMP_ENCRYPT:
        if (!sec->encryption_by) {
            const int sent = start_encryption(host, link, action->kind, action->data, now);
            if (sent == 1)
                sec->encryption_by = now + SC_TIMEOUT_US;
            else if (sent < 0)
                done = -1;
        }
        break;
    case BT_SMP_PASSKEY_DISPLAY:
    case BT_SMP_PASSKEY_REQUEST:
    case BT_SMP_NUMERIC_COMPARE:
        done = pairing_prompt(host, link, action);
        break;
    case BT_SMP_RESULT:
        if (!action->status)
            le->security = (uint8_t)action->value;
        sec->encryption_by = 0;
        const unsigned status = action->status && sec->controller_status ?
                                SS_BLE_SECURITY_HCI | sec->controller_status : action->status;
        result(sec, status, 0);
        sec->controller_status = 0;
        done = 1;
        break;
    case BT_SMP_BONDED:
        done = paired(host, link);
        break;
    }
    if (done) {
        bt_smp_complete(&sec->smp, done < 0 ? HCI_INVALID_PARAMETERS : 0, NULL, 0, now);
        ++host->progress;
    }
}

static void secure_start(struct bt_le_security *host, unsigned link, unsigned level, uint64_t now)
{
    struct link_security *sec = security_at(host, link);
    const struct bt_le_link *le = bt_le_link(host->le, link);
    sec->expected_level = level;
    if (le->security >= level) {
        result(sec, 0, 0);
        return;
    }
    const unsigned bond = sec->replacement;
    if (!le->peripheral && bond != NO_PEER && host->app->bond_storage[bond].level >= level) {
        sec->restore = RESTORE_SEND;
        sec->encryption_by = now + SC_TIMEOUT_US;
    } else if (bt_smp_start(&sec->smp, level, now) < 0) {
        result(sec, 0x05u, 0); /* Pairing Not Supported */
    }
}

void bt_le_security_expire(struct bt_le_security *host, uint64_t now)
{
    if (!host->ecc.kind || now < host->ecc.deadline)
        return;
    complete(command_link(host, host->ecc.link, host->ecc.generation), host->ecc.kind, HCI_TIMEOUT, NULL, 0, now);
    host->ecc.kind = 0;
    /* A handle-less late completion cannot be attributed to a new procedure. */
    host->ecc_failed = 1;
    host->key_owner = NO_PEER;
}

void bt_le_security_step(struct bt_le_security *host, unsigned link, uint64_t now)
{
    struct link_security *sec = security_at(host, link);
    struct bt_le_link *le = bt_le_link(host->le, link);
    if (sec->encryption_by && now >= sec->encryption_by) {
        if (sec->restore != RESTORE_NONE)
            result(sec, SS_BLE_SECURITY_HCI | HCI_TIMEOUT, 0);
        else
            bt_smp_encrypted(&sec->smp, 0, now);
        sec->restore = RESTORE_NONE;
        sec->encryption_by = 0;
    }
    if (sec->ltk_request)
        send_ltk(host, link, now);

    const unsigned request = atomic_load_explicit(&sec->requested, memory_order_acquire);
    if (request && request < SEC_BUSY) {
        atomic_store_explicit(&sec->requested, SEC_BUSY, memory_order_release);
        secure_start(host, link, request, now);
    }
    const unsigned reply = atomic_load_explicit(&sec->reply, memory_order_acquire);
    if (reply) {
        if (sec->reply_token == atomic_load_explicit(&sec->token, memory_order_acquire) &&
            bt_smp_reply(&sec->smp, !!(reply & REPLY_ACCEPT), reply & ~(REPLY_POSTED | REPLY_ACCEPT)) == 1)
            atomic_store_explicit(&sec->token, 0, memory_order_release);
        atomic_store_explicit(&sec->reply, 0, memory_order_release);
    }
    for (size_t length; !sec->result_pending;) {
        unsigned security;
        const uint8_t *p = bt_le_receive_smp(host->le, link, &length, &security);
        if (!p)
            break;
        /* Identity information belongs to phase 3 and must arrive encrypted. */
        if (length && (p[0] == 0x08u || p[0] == 0x09u) && !security) {
            bt_le_receive_smp_release(host->le, link);
            continue;
        }
        const unsigned incoming = length == 2 && p[0] == 0x0bu && !le->peripheral;
        if (incoming && !bt_smp_active(&sec->smp) && sec->restore == RESTORE_NONE) {
            unsigned idle = 0;
            if (atomic_compare_exchange_strong_explicit(&sec->requested, &idle, SEC_BUSY, memory_order_acq_rel,
                                                        memory_order_acquire))
                secure_start(host, link, (p[1] & 0x04u) ? SS_BLE_AUTHENTICATED : SS_BLE_ENCRYPTED, now);
        } else if (!incoming && sec->restore == RESTORE_NONE) {
            sec->smp.config.refuse = atomic_load_explicit(&host->refuse, memory_order_acquire) != 0;
            bt_smp_input(&sec->smp, p, length, now);
            unsigned idle = 0;
            if (bt_smp_active(&sec->smp))
                (void)atomic_compare_exchange_strong_explicit(&sec->requested, &idle, SEC_BUSY, memory_order_acq_rel,
                                                              memory_order_acquire);
        }
        bt_le_receive_smp_release(host->le, link);
        handle_action(host, link, now);
    }
    if (sec->restore == RESTORE_SEND) {
        const int sent = start_encryption(host, link, ACTION_RESTORE, host->app->bond_storage[sec->replacement].ltk, now);
        if (sent == 1)
            sec->restore = RESTORE_WAIT;
        else if (sent < 0) {
            result(sec, SS_BLE_SECURITY_HCI | HCI_INVALID_PARAMETERS, 0);
            sec->encryption_by = 0;
            sec->restore = RESTORE_NONE;
        }
    }
    if (!sec->result_pending)
        handle_action(host, link, now);
    if (sec->result_pending && host->publish(link, &(struct bt_le_security_event){
            .type = SS_BLE_EVENT_ENCRYPTED, .status = sec->result, .level = le->security,
            .restored = sec->result_restored,
            .saved = sec->result_restored ? &host->app->bond_storage[sec->bond] : NULL,
        })) {
        sec->result_pending = 0;
        if (sec->result && le->security)
            (void)bt_le_disconnect(host->le, link);
    }
    if (!bt_smp_active(&sec->smp) && !sec->result_pending && sec->restore == RESTORE_NONE) {
        unsigned busy = SEC_BUSY;
        (void)atomic_compare_exchange_strong_explicit(&sec->requested, &busy, 0, memory_order_acq_rel,
                                                      memory_order_acquire);
        if (host->key_owner == link && !host->ecc.kind &&
            host->command.kind != BT_SMP_PUBLIC_KEY && host->command.kind != BT_SMP_DHKEY)
            host->key_owner = NO_PEER;
    }
    if (sec->snapshot) {
        const uint8_t *ccc = link_ccc(host->app, link);
        while (sec->snapshot <= host->app->attribute_count && !ccc[sec->snapshot - 1u])
            ++sec->snapshot;
        if (sec->snapshot > host->app->attribute_count)
            sec->snapshot = 0;
        else if (publish_ccc(host, link, sec->snapshot, ccc[sec->snapshot - 1u]))
            ++sec->snapshot;
    }
}

uint64_t bt_le_security_deadline(const struct bt_le_security *host, unsigned link, uint64_t until)
{
    const struct link_security *sec = security_at(host, link);
    if (sec->encryption_by && sec->encryption_by < until)
        until = sec->encryption_by;
    return bt_smp_deadline(&sec->smp, until);
}

int bt_le_security_request(struct bt_le_security *host, unsigned link, unsigned level)
{
    struct link_security *sec = security_at(host, link);
    unsigned idle = 0;
    return atomic_compare_exchange_strong_explicit(&sec->requested, &idle, level, memory_order_acq_rel,
                                                    memory_order_acquire);
}

int bt_le_security_reply(struct bt_le_security *host, unsigned link, unsigned token, unsigned accept, unsigned passkey)
{
    struct link_security *sec = security_at(host, link);
    if (!token || token != atomic_load_explicit(&sec->token, memory_order_acquire))
        return -1;
    if (atomic_load_explicit(&sec->reply, memory_order_acquire))
        return 0;
    sec->reply_token = token;
    atomic_store_explicit(&sec->reply, REPLY_POSTED | (accept ? REPLY_ACCEPT : 0u) | passkey, memory_order_release);
    return 1;
}
