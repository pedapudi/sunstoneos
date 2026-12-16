/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *  http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

/* The association tables and confirmation rules come from NimBLE 1.8.0
 * ble_sm_sc.c. Advance one operation at a time on the HCI owner's task. */
#include "bt_smp.h"
#include "bt_smp_crypto.h"
#include "a733_range.h"

#include <string.h>

#define SMP_TIMEOUT_US UINT64_C(30000000)
#define SMP_KEY_BYTES 16u
#define SMP_PASSKEY_ROUNDS 20u
#define SMP_PASSKEY_LIMIT 1000000u

enum pdu {
    PAIR_REQUEST = 1, PAIR_RESPONSE, PAIR_CONFIRM, PAIR_RANDOM, PAIR_FAILED,
    PAIR_ENCRYPTION_INFO, PAIR_CENTRAL_ID, PAIR_IRK, PAIR_IDENTITY, PAIR_SIGNING_INFO,
    SECURITY_REQUEST, PAIR_PUBLIC_KEY, PAIR_DHKEY_CHECK, PAIR_KEYPRESS,
};

enum smp_error {
    PASSKEY_FAILED = 0x01, OOB_UNAVAILABLE = 0x02, AUTH_REQUIREMENTS = 0x03,
    CONFIRM_FAILED = 0x04, PAIRING_UNSUPPORTED = 0x05, KEY_SIZE = 0x06,
    FAILURE_UNSPECIFIED = 0x08, INVALID_PARAMETERS = 0x0a, DHCHECK_FAILED = 0x0b,
    COMPARISON_FAILED = 0x0c, KEY_REJECTED = 0x0f,
};

enum pairing_field { CODE, IO_CAPABILITY, OOB_FLAG, AUTH_REQUIREMENT, MAX_KEY_SIZE,
    INITIATOR_KEYS, RESPONDER_KEYS };
enum { AUTH_BOND = 1u, AUTH_MITM = 4u, AUTH_SC = 8u, DIST_IRK = 2u };
enum { JUST_WORKS, DISPLAY, INPUT, COMPARE };

/* Row is responder I/O capability, column is initiator I/O capability. */
static const uint8_t initiator_method[5][5] = {
    {JUST_WORKS, JUST_WORKS, INPUT, JUST_WORKS, INPUT},
    {JUST_WORKS, COMPARE,    INPUT, JUST_WORKS, COMPARE},
    {DISPLAY,    DISPLAY,    INPUT, JUST_WORKS, DISPLAY},
    {JUST_WORKS, JUST_WORKS, JUST_WORKS, JUST_WORKS, JUST_WORKS},
    {DISPLAY,    COMPARE,    INPUT, JUST_WORKS, COMPARE},
};
static const uint8_t responder_method[5][5] = {
    {JUST_WORKS, JUST_WORKS, DISPLAY, JUST_WORKS, DISPLAY},
    {JUST_WORKS, COMPARE,    DISPLAY, JUST_WORKS, COMPARE},
    {INPUT,      INPUT,      INPUT,   JUST_WORKS, INPUT},
    {JUST_WORKS, JUST_WORKS, JUST_WORKS, JUST_WORKS, JUST_WORKS},
    {INPUT,      COMPARE,    DISPLAY, JUST_WORKS, COMPARE},
};

static const uint8_t pdu_length[] = {
    [PAIR_REQUEST] = 7, [PAIR_RESPONSE] = 7, [PAIR_CONFIRM] = 17,
    [PAIR_RANDOM] = 17, [PAIR_FAILED] = 2, [PAIR_ENCRYPTION_INFO] = 17,
    [PAIR_CENTRAL_ID] = 11, [PAIR_IRK] = 17, [PAIR_IDENTITY] = 8,
    [PAIR_SIGNING_INFO] = 17, [SECURITY_REQUEST] = 2, [PAIR_PUBLIC_KEY] = 65,
    [PAIR_DHKEY_CHECK] = 17, [PAIR_KEYPRESS] = 2,
};

enum phase {
    IDLE, SEND_REQUEST, SEND_SECURITY_REQUEST, WAIT_REQUEST, WAIT_RESPONSE,
    SEND_RESPONSE, GET_PUBLIC_KEY, SEND_PUBLIC_KEY, WAIT_PUBLIC_KEY, GET_DHKEY,
    GET_PASSKEY_RANDOM, DISPLAY_PASSKEY, PROMPT_PASSKEY, WAIT_PASSKEY,
    GET_NONCE, SEND_CONFIRM, WAIT_CONFIRM, SEND_RANDOM, WAIT_RANDOM,
    PREPARE_CHECKS, PROMPT_COMPARISON, WAIT_COMPARISON, SEND_CHECK, WAIT_CHECK,
    BEGIN_ENCRYPTION, WAIT_ENCRYPTION, SEND_IRK, SEND_IDENTITY, WAIT_PEER_IDENTITY,
    SEND_FAILURE, REPORT_BOND, REPORT_RESULT,
};

static int equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t difference = 0;
    for (size_t i = 0; i < len; ++i)
        difference |= a[i] ^ b[i];
    return difference == 0;
}

static int filled_with(const uint8_t *p, size_t len, uint8_t value)
{
    uint8_t difference = 0;
    for (size_t i = 0; i < len; ++i)
        difference |= p[i] ^ value;
    return difference == 0;
}

static int identity_valid(const uint8_t *addr)
{
    if (addr[0] == 0)
        return !filled_with(addr + 1, 6, 0);
    if (addr[0] != 1 || (addr[6] & 0xc0) != 0xc0)
        return 0;
    /* Core 5.4 Vol 6 Part B 1.3.2.1 requires both bit values in the random part. */
    return !(addr[6] == 0xc0 && filled_with(addr + 1, 5, 0)) &&
           !(addr[6] == 0xff && filled_with(addr + 1, 5, 0xff));
}

static void restart_timer(struct bt_smp *s, uint64_t now)
{
    s->deadline = a733_deadline_after_saturating(now, SMP_TIMEOUT_US);
}

static void failed(struct bt_smp *s, unsigned status, int notify_peer)
{
    if (s->phase == SEND_FAILURE || s->phase == REPORT_RESULT)
        return;
    bt_smp_wipe(&s->action, sizeof(s->action));
    s->ltk_ready = 0;
    s->failure = (uint16_t)status;
    s->expected = 0;
    s->phase = notify_peer ? SEND_FAILURE : REPORT_RESULT;
    if (!notify_peer)
        s->deadline = 0;
}

static int expired(struct bt_smp *s, uint64_t now)
{
    if (s->deadline && now >= s->deadline) {
        s->timed_out = 1;
        if (s->phase == SEND_FAILURE) {
            /* A backpressured failure need not reach the peer after timeout. */
            bt_smp_wipe(&s->action, sizeof(s->action));
            s->phase = REPORT_RESULT;
            s->deadline = 0;
        } else {
            failed(s, BT_SMP_TIMEOUT, 0);
        }
    }
    return s->timed_out;
}

static int passkey_method(const struct bt_smp *s)
{
    return s->method == DISPLAY || s->method == INPUT;
}

static uint8_t auth(const struct bt_smp *s)
{
    return AUTH_SC | (s->config.bonding ? AUTH_BOND : 0) |
           (s->minimum_level == 2 ? AUTH_MITM : 0);
}

static int config_valid(const struct bt_smp_config *c)
{
    return c->io < 5 && c->local[0] <= 1 && c->peer[0] <= 1 &&
           (!c->local_irk || (identity_valid(c->local) && !filled_with(c->local_irk, 16, 0)));
}

void bt_smp_init(struct bt_smp *s, const struct bt_smp_config *config)
{
    bt_smp_wipe(s, sizeof(*s));
    s->config = *config;
}

static void feature_message(struct bt_smp *s, uint8_t *p, unsigned code)
{
    p[CODE] = (uint8_t)code;
    p[IO_CAPABILITY] = s->config.io;
    p[OOB_FLAG] = 0;
    p[AUTH_REQUIREMENT] = auth(s);
    p[MAX_KEY_SIZE] = SMP_KEY_BYTES;
    p[INITIATOR_KEYS] = s->config.bonding && (s->config.peripheral || s->config.local_irk) ? DIST_IRK : 0;
    p[RESPONDER_KEYS] = s->config.bonding && (!s->config.peripheral || s->config.local_irk) ? DIST_IRK : 0;
}

int bt_smp_start(struct bt_smp *s, unsigned level, uint64_t now)
{
    if ((level != 1 && level != 2) || expired(s, now) || !config_valid(&s->config))
        return -1;
    if (s->phase != IDLE)
        return 0;
    s->minimum_level = (uint8_t)level;
    restart_timer(s, now);
    if (s->config.peripheral) {
        s->phase = SEND_SECURITY_REQUEST;
        s->expected = PAIR_REQUEST;
    } else {
        feature_message(s, s->request, PAIR_REQUEST);
        s->phase = SEND_REQUEST;
    }
    return 1;
}

static void features_received(struct bt_smp *s, const uint8_t *p)
{
    uint8_t *local = s->config.peripheral ? s->response : s->request;
    uint8_t *remote = s->config.peripheral ? s->request : s->response;
    memcpy(remote, p, sizeof(s->request));
    if (s->config.peripheral && s->config.refuse) {
        failed(s, PAIRING_UNSUPPORTED, 1);
        return;
    }
    if (s->config.peripheral)
        feature_message(s, local, PAIR_RESPONSE);
    if (!(remote[AUTH_REQUIREMENT] & AUTH_SC)) {
        failed(s, AUTH_REQUIREMENTS, 1);
        return;
    }
    if (remote[MAX_KEY_SIZE] != SMP_KEY_BYTES) {
        failed(s, KEY_SIZE, 1);
        return;
    }
    if (remote[IO_CAPABILITY] >= 5 || remote[OOB_FLAG] > 1) {
        failed(s, INVALID_PARAMETERS, 1);
        return;
    }
    if (remote[OOB_FLAG]) {
        failed(s, OOB_UNAVAILABLE, 1);
        return;
    }
    s->bonding = (local[AUTH_REQUIREMENT] & remote[AUTH_REQUIREMENT] & AUTH_BOND) != 0;
    if (s->config.peripheral) {
        s->response[INITIATOR_KEYS] &= s->request[INITIATOR_KEYS];
        s->response[RESPONDER_KEYS] &= s->request[RESPONDER_KEYS];
        if (!s->bonding) {
            s->response[INITIATOR_KEYS] = 0;
            s->response[RESPONDER_KEYS] = 0;
        }
    }
    const unsigned keys = s->bonding ? DIST_IRK : 0;
    const unsigned initiator_keys = s->request[INITIATOR_KEYS] & s->response[INITIATOR_KEYS] & keys;
    const unsigned responder_keys = s->request[RESPONDER_KEYS] & s->response[RESPONDER_KEYS] & keys;
    s->local_keys = s->config.peripheral ? responder_keys : initiator_keys;
    s->peer_keys = s->config.peripheral ? initiator_keys : responder_keys;
    if ((local[AUTH_REQUIREMENT] | remote[AUTH_REQUIREMENT]) & AUTH_MITM) {
        const unsigned responder = s->response[IO_CAPABILITY];
        const unsigned initiator = s->request[IO_CAPABILITY];
        s->method = s->config.peripheral ? responder_method[responder][initiator] :
                                           initiator_method[responder][initiator];
    }
    if (s->minimum_level == 2 && s->method == JUST_WORKS) {
        failed(s, AUTH_REQUIREMENTS, 1);
        return;
    }
    s->phase = s->config.peripheral ? SEND_RESPONSE : GET_PUBLIC_KEY;
}

static void pairing_done(struct bt_smp *s)
{
    s->deadline = 0;
    s->bond.level = s->method == JUST_WORKS ? 1 : 2;
    if (!s->bond.has_irk)
        memcpy(s->bond.identity, s->config.peer, sizeof(s->bond.identity));
    s->phase = s->bonding && identity_valid(s->bond.identity) ? REPORT_BOND : REPORT_RESULT;
}

static void wait_for_identity(struct bt_smp *s)
{
    s->expected = PAIR_IRK;
    s->phase = WAIT_PEER_IDENTITY;
}

static void key_distribution(struct bt_smp *s)
{
    /* The responder sends both identity PDUs before the initiator sends its own. */
    if (s->config.peripheral && s->local_keys)
        s->phase = SEND_IRK;
    else if (s->peer_keys)
        wait_for_identity(s);
    else if (s->local_keys)
        s->phase = SEND_IRK;
    else
        pairing_done(s);
}

void bt_smp_input(struct bt_smp *s, const uint8_t *p, size_t len, uint64_t now)
{
    if (!len || !p || expired(s, now) || !p[0] || p[0] >= sizeof(pdu_length))
        return;
    const uint8_t op = p[0];
    if (s->phase == IDLE) {
        if (op == SECURITY_REQUEST && !s->config.peripheral) {
            if (!config_valid(&s->config) || len != pdu_length[op]) {
                restart_timer(s, now);
                failed(s, len == pdu_length[op] ? PAIRING_UNSUPPORTED : INVALID_PARAMETERS, 1);
            } else {
                (void)bt_smp_start(s, (p[1] & AUTH_MITM) ? 2 : 1, now);
            }
            return;
        }
        if (op != PAIR_REQUEST || !s->config.peripheral)
            return;
        restart_timer(s, now);
        if (!config_valid(&s->config)) {
            failed(s, PAIRING_UNSUPPORTED, 1);
            return;
        }
        s->expected = PAIR_REQUEST;
        s->minimum_level = 1;
    } else if (op == SECURITY_REQUEST || op == PAIR_KEYPRESS) {
        /* Security Request can race a local request. Keypress was not negotiated. */
        return;
    } else if (op == PAIR_FAILED) {
        failed(s, len == pdu_length[op] && p[1] ? p[1] : FAILURE_UNSPECIFIED, 0);
        return;
    }
    if (s->phase >= SEND_FAILURE)
        return;
    if (op != s->expected || len != pdu_length[op]) {
        failed(s, op == s->expected ? INVALID_PARAMETERS : FAILURE_UNSPECIFIED, 1);
        return;
    }
    s->expected = 0;
    switch (op) {
    case PAIR_REQUEST:
        restart_timer(s, now);
        /* This may cross the peripheral's Security Request before it is queued. */
        s->action.kind = BT_SMP_NONE;
        features_received(s, p);
        break;
    case PAIR_RESPONSE:
        features_received(s, p);
        break;
    case PAIR_PUBLIC_KEY:
        memcpy(s->peer_public, p + 1, 64);
        s->got_public = 1;
        if (!s->config.peripheral && !passkey_method(s))
            s->expected = PAIR_CONFIRM;
        break;
    case PAIR_CONFIRM:
        memcpy(s->peer_confirm, p + 1, 16);
        s->got_confirm = 1;
        break;
    case PAIR_RANDOM:
        memcpy(s->peer_nonce, p + 1, 16);
        s->got_random = 1;
        break;
    case PAIR_DHKEY_CHECK:
        memcpy(s->peer_check, p + 1, 16);
        s->got_check = 1;
        break;
    case PAIR_IRK:
        memcpy(s->bond.irk, p + 1, 16);
        s->expected = PAIR_IDENTITY;
        break;
    case PAIR_IDENTITY:
        if (!identity_valid(p + 1)) {
            failed(s, KEY_REJECTED, 1);
            return;
        }
        memcpy(s->bond.identity, p + 1, 7);
        s->bond.has_irk = !filled_with(s->bond.irk, 16, 0);
        if (!s->config.peripheral && s->local_keys)
            s->phase = SEND_IRK;
        else
            pairing_done(s);
        break;
    default:
        break;
    }
}

static void set_action(struct bt_smp *s, unsigned kind, const uint8_t *p, size_t n)
{
    s->action.kind = (uint8_t)kind;
    s->action.length = (uint8_t)n;
    if (p)
        memcpy(s->action.data, p, n);
}

static void send(struct bt_smp *s, unsigned opcode, const uint8_t *parameters)
{
    set_action(s, BT_SMP_SEND, NULL, pdu_length[opcode]);
    s->action.data[0] = (uint8_t)opcode;
    if (parameters)
        memcpy(s->action.data + 1, parameters, s->action.length - 1u);
}

static uint8_t ri(const struct bt_smp *s)
{
    return passkey_method(s) ? (uint8_t)(0x80u | ((s->passkey >> s->round) & 1u)) : 0;
}

static void round_done(struct bt_smp *s)
{
    if (passkey_method(s) && ++s->round < SMP_PASSKEY_ROUNDS) {
        s->got_confirm = s->got_random = 0;
        s->phase = GET_NONCE;
        if (s->config.peripheral)
            s->expected = PAIR_CONFIRM;
    } else {
        s->phase = PREPARE_CHECKS;
        if (s->config.peripheral)
            s->expected = PAIR_DHKEY_CHECK;
    }
}

static int valid_peer_random(const struct bt_smp *s)
{
    if (s->config.peripheral && !passkey_method(s))
        return 1;
    uint8_t confirm[16];
    int rc = bt_smp_f4(s->peer_public, s->local_public, s->peer_nonce, ri(s), confirm);
    if (rc)
        return -1;
    const int valid = equal(confirm, s->peer_confirm, sizeof(confirm));
    bt_smp_wipe(confirm, sizeof(confirm));
    return valid;
}

static void advance_to_check(struct bt_smp *s)
{
    s->phase = s->config.peripheral ? WAIT_CHECK : SEND_CHECK;
}

static void compute_checks(struct bt_smp *s)
{
    const int peripheral = s->config.peripheral;
    const uint8_t *na = peripheral ? s->peer_nonce : s->nonce;
    const uint8_t *nb = peripheral ? s->nonce : s->peer_nonce;
    const uint8_t *aa = peripheral ? s->config.peer : s->config.local;
    const uint8_t *ab = peripheral ? s->config.local : s->config.peer;
    const uint8_t *local_io = (peripheral ? s->response : s->request) + IO_CAPABILITY;
    const uint8_t *peer_io = (peripheral ? s->request : s->response) + IO_CAPABILITY;
    uint8_t tk[16] = {0}, mackey[16];
    if (passkey_method(s)) {
        for (unsigned i = 0; i < sizeof(s->passkey); ++i)
            tk[i] = (uint8_t)(s->passkey >> (8u * i));
    }
    const int rc = bt_smp_f5(s->dhkey, na, nb, aa, ab, mackey, s->bond.ltk) ||
                   bt_smp_f6(mackey, s->nonce, s->peer_nonce, tk, local_io,
                             s->config.local, s->config.peer, s->local_check) ||
                   bt_smp_f6(mackey, s->peer_nonce, s->nonce, tk, peer_io,
                             s->config.peer, s->config.local, s->expected_check);
    bt_smp_wipe(tk, sizeof(tk));
    bt_smp_wipe(mackey, sizeof(mackey));
    bt_smp_wipe(s->dhkey, sizeof(s->dhkey));
    if (rc) {
        failed(s, FAILURE_UNSPECIFIED, 1);
    } else if (s->method == COMPARE) {
        const uint8_t *pka = peripheral ? s->peer_public : s->local_public;
        const uint8_t *pkb = peripheral ? s->local_public : s->peer_public;
        if (bt_smp_g2(pka, pkb, na, nb, &s->passkey))
            failed(s, FAILURE_UNSPECIFIED, 1);
        else
            s->phase = PROMPT_COMPARISON;
    } else {
        advance_to_check(s);
    }
}

static int valid_peer_public(const struct bt_smp *s)
{
    /* Reject the Core Vol 3 Part H 2.3.5.6.1 debug key and its reflected point.
     * The controller validates the curve point before returning the DHKey. */
    static const uint8_t debug_x[32] = {
        0xe6, 0x9d, 0x35, 0x0e, 0x48, 0x01, 0x03, 0xcc, 0xdb, 0xfd, 0xf4, 0xac, 0x11, 0x91, 0xf4, 0xef,
        0xb9, 0xa5, 0xf9, 0xe9, 0xa7, 0x83, 0x2c, 0x5e, 0x2c, 0xbe, 0x97, 0xf2, 0xd2, 0x03, 0xb0, 0x20,
    };
    return !equal(s->local_public, s->peer_public, 32) && !equal(s->peer_public, debug_x, 32);
}

const struct bt_smp_action *bt_smp_next(struct bt_smp *s, uint64_t now)
{
    (void)expired(s, now);
    while (!s->action.kind) {
        switch (s->phase) {
        case SEND_REQUEST:
            send(s, PAIR_REQUEST, s->request + 1);
            break;
        case SEND_SECURITY_REQUEST: {
            const uint8_t request = auth(s);
            send(s, SECURITY_REQUEST, &request);
            break;
        }
        case SEND_RESPONSE:
            send(s, PAIR_RESPONSE, s->response + 1);
            break;
        case GET_PUBLIC_KEY:
            set_action(s, BT_SMP_PUBLIC_KEY, NULL, 0);
            break;
        case SEND_PUBLIC_KEY:
            send(s, PAIR_PUBLIC_KEY, s->local_public);
            break;
        case WAIT_PUBLIC_KEY:
            if (!s->got_public)
                return NULL;
            s->phase = s->config.peripheral ? GET_PUBLIC_KEY : GET_DHKEY;
            break;
        case GET_DHKEY:
            if (valid_peer_public(s))
                set_action(s, BT_SMP_DHKEY, s->peer_public, 64);
            else
                failed(s, INVALID_PARAMETERS, 1);
            break;
        case GET_PASSKEY_RANDOM:
            set_action(s, BT_SMP_RANDOM, NULL, sizeof(s->passkey));
            break;
        case DISPLAY_PASSKEY:
            set_action(s, BT_SMP_PASSKEY_DISPLAY, NULL, 0);
            s->action.value = s->passkey;
            break;
        case PROMPT_PASSKEY:
            set_action(s, BT_SMP_PASSKEY_REQUEST, NULL, 0);
            break;
        case GET_NONCE:
            set_action(s, BT_SMP_RANDOM, NULL, sizeof(s->nonce));
            break;
        case SEND_CONFIRM:
            send(s, PAIR_CONFIRM, NULL);
            if (bt_smp_f4(s->local_public, s->peer_public, s->nonce, ri(s), s->action.data + 1))
                failed(s, FAILURE_UNSPECIFIED, 1);
            break;
        case WAIT_CONFIRM:
            if (!s->got_confirm)
                return NULL;
            s->phase = s->config.peripheral ? SEND_CONFIRM : SEND_RANDOM;
            break;
        case SEND_RANDOM:
            send(s, PAIR_RANDOM, s->nonce);
            break;
        case WAIT_RANDOM: {
            if (!s->got_random)
                return NULL;
            const int valid = valid_peer_random(s);
            if (valid <= 0)
                failed(s, valid ? FAILURE_UNSPECIFIED : CONFIRM_FAILED, 1);
            else if (s->config.peripheral)
                s->phase = SEND_RANDOM;
            else
                round_done(s);
            break;
        }
        case PREPARE_CHECKS:
            compute_checks(s);
            break;
        case PROMPT_COMPARISON:
            set_action(s, BT_SMP_NUMERIC_COMPARE, NULL, 0);
            s->action.value = s->passkey;
            break;
        case WAIT_CHECK:
            if (!s->got_check)
                return NULL;
            if (!equal(s->expected_check, s->peer_check, sizeof(s->peer_check))) {
                failed(s, DHCHECK_FAILED, 1);
                break;
            }
            s->ltk_ready = 1;
            s->phase = s->config.peripheral ? SEND_CHECK : BEGIN_ENCRYPTION;
            break;
        case SEND_CHECK:
            send(s, PAIR_DHKEY_CHECK, s->local_check);
            break;
        case BEGIN_ENCRYPTION:
            set_action(s, BT_SMP_ENCRYPT, s->bond.ltk, sizeof(s->bond.ltk));
            s->phase = WAIT_ENCRYPTION;
            break;
        case SEND_IRK:
            send(s, PAIR_IRK, s->config.local_irk);
            break;
        case SEND_IDENTITY:
            send(s, PAIR_IDENTITY, s->config.local);
            break;
        case SEND_FAILURE: {
            const uint8_t reason = (uint8_t)s->failure;
            send(s, PAIR_FAILED, &reason);
            break;
        }
        case REPORT_RESULT:
            set_action(s, BT_SMP_RESULT, NULL, 0);
            s->action.status = s->failure;
            s->action.value = s->failure ? 0 : s->bond.level;
            break;
        case REPORT_BOND:
            set_action(s, BT_SMP_BONDED, NULL, 0);
            break;
        default:
            return NULL;
        }
    }
    return &s->action;
}

static void send_complete(struct bt_smp *s, uint64_t now)
{
    restart_timer(s, now);
    switch (s->phase) {
    case SEND_REQUEST:
        s->expected = PAIR_RESPONSE;
        s->phase = WAIT_RESPONSE;
        break;
    case SEND_SECURITY_REQUEST:
        s->phase = WAIT_REQUEST;
        break;
    case SEND_RESPONSE:
        s->expected = PAIR_PUBLIC_KEY;
        s->phase = WAIT_PUBLIC_KEY;
        break;
    case SEND_PUBLIC_KEY:
        if (s->config.peripheral) {
            s->phase = GET_DHKEY;
            if (passkey_method(s))
                s->expected = PAIR_CONFIRM;
        } else {
            s->expected = PAIR_PUBLIC_KEY;
            s->phase = WAIT_PUBLIC_KEY;
        }
        break;
    case SEND_CONFIRM:
        s->expected = s->config.peripheral ? PAIR_RANDOM : PAIR_CONFIRM;
        s->phase = s->config.peripheral ? WAIT_RANDOM : WAIT_CONFIRM;
        break;
    case SEND_RANDOM:
        if (s->config.peripheral) {
            round_done(s);
        } else {
            s->expected = PAIR_RANDOM;
            s->phase = WAIT_RANDOM;
        }
        break;
    case SEND_CHECK:
        if (s->config.peripheral) {
            s->phase = WAIT_ENCRYPTION;
        } else {
            s->expected = PAIR_DHKEY_CHECK;
            s->phase = WAIT_CHECK;
        }
        break;
    case SEND_IRK:
        s->phase = SEND_IDENTITY;
        break;
    case SEND_IDENTITY:
        if (s->config.peripheral && s->peer_keys)
            wait_for_identity(s);
        else
            pairing_done(s);
        break;
    case SEND_FAILURE:
        s->phase = REPORT_RESULT;
        s->deadline = 0;
        break;
    default:
        break;
    }
}

static void random_complete(struct bt_smp *s, const uint8_t *random)
{
    if (s->phase == GET_PASSKEY_RANDOM) {
        const uint32_t n = (uint32_t)random[0] | ((uint32_t)random[1] << 8) |
                           ((uint32_t)random[2] << 16) | ((uint32_t)random[3] << 24);
        /* Discard the incomplete range to produce a uniform six-digit passkey. */
        if (n < UINT32_MAX - UINT32_MAX % SMP_PASSKEY_LIMIT) {
            s->passkey = n % SMP_PASSKEY_LIMIT;
            s->phase = DISPLAY_PASSKEY;
        }
    } else {
        memcpy(s->nonce, random, sizeof(s->nonce));
        s->phase = s->config.peripheral != passkey_method(s) ? SEND_CONFIRM : WAIT_CONFIRM;
    }
}

void bt_smp_complete(struct bt_smp *s, unsigned status, const uint8_t *p, size_t len, uint64_t now)
{
    (void)expired(s, now);
    const unsigned kind = s->action.kind;
    if (!kind)
        return;
    const size_t expected = kind == BT_SMP_RANDOM ? s->action.length :
                            kind == BT_SMP_PUBLIC_KEY ? 64 : kind == BT_SMP_DHKEY ? 32 : 0;
    bt_smp_wipe(&s->action, sizeof(s->action));
    if (kind == BT_SMP_RESULT) {
        const struct bt_smp_config config = s->config;
        const unsigned timed_out = s->timed_out;
        bt_smp_init(s, &config);
        s->timed_out = (uint8_t)timed_out;
        return;
    }
    if (status || len != expected || (len && !p)) {
        if (s->phase == SEND_FAILURE) {
            s->phase = REPORT_RESULT;
            s->deadline = 0;
        } else {
            /* A failed HCI command may arrive after a contradictory success event. */
            if (s->phase == REPORT_RESULT)
                s->phase = WAIT_ENCRYPTION;
            failed(s, FAILURE_UNSPECIFIED, kind != BT_SMP_SEND);
        }
        return;
    }
    switch (kind) {
    case BT_SMP_SEND:
        send_complete(s, now);
        break;
    case BT_SMP_RANDOM:
        random_complete(s, p);
        break;
    case BT_SMP_PUBLIC_KEY:
        memcpy(s->local_public, p, sizeof(s->local_public));
        s->phase = SEND_PUBLIC_KEY;
        break;
    case BT_SMP_DHKEY:
        /* HCI 7.7.65.9 marks an invalid remote public key with all 0xff. */
        if (filled_with(p, len, 0xff) || filled_with(p, len, 0)) {
            failed(s, INVALID_PARAMETERS, 1);
            break;
        }
        memcpy(s->dhkey, p, sizeof(s->dhkey));
        s->phase = s->method == DISPLAY ? GET_PASSKEY_RANDOM :
                   s->method == INPUT ? PROMPT_PASSKEY : GET_NONCE;
        break;
    case BT_SMP_PASSKEY_DISPLAY:
        s->phase = GET_NONCE;
        break;
    case BT_SMP_PASSKEY_REQUEST:
        s->phase = WAIT_PASSKEY;
        break;
    case BT_SMP_NUMERIC_COMPARE:
        s->phase = WAIT_COMPARISON;
        break;
    case BT_SMP_BONDED:
        s->phase = REPORT_RESULT;
        break;
    default:
        break;
    }
}

int bt_smp_reply(struct bt_smp *s, int accept, unsigned passkey)
{
    switch (s->phase) {
    case WAIT_PASSKEY:
        if (accept && passkey >= SMP_PASSKEY_LIMIT)
            return -1;
        if (accept) {
            s->passkey = passkey;
            s->phase = GET_NONCE;
        } else {
            failed(s, PASSKEY_FAILED, 1);
        }
        return 1;
    case WAIT_COMPARISON:
        if (accept)
            advance_to_check(s);
        else
            failed(s, COMPARISON_FAILED, 1);
        return 1;
    default:
        return -1;
    }
}

void bt_smp_encrypted(struct bt_smp *s, int enabled, uint64_t now)
{
    if (expired(s, now))
        return;
    if (s->phase == WAIT_ENCRYPTION && enabled)
        key_distribution(s);
    else if (!enabled && s->phase >= WAIT_ENCRYPTION && s->phase <= WAIT_PEER_IDENTITY)
        failed(s, FAILURE_UNSPECIFIED, 1);
}

int bt_smp_active(const struct bt_smp *s)
{
    return s->phase != IDLE;
}

int bt_smp_can_restore(const struct bt_smp *s)
{
    return s->phase == IDLE || s->phase == SEND_SECURITY_REQUEST || s->phase == WAIT_REQUEST;
}

uint64_t bt_smp_deadline(const struct bt_smp *s, uint64_t until)
{
    return s->deadline && s->deadline < until ? s->deadline : until;
}

const uint8_t *bt_smp_ltk(const struct bt_smp *s)
{
    return s->ltk_ready ? s->bond.ltk : NULL;
}

const struct bt_smp_bond *bt_smp_bond(const struct bt_smp *s)
{
    return s->phase == REPORT_BOND ? &s->bond : NULL;
}
