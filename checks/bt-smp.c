/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_smp.h"
#include "bt_smp_crypto.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void little_endian(uint8_t *out, const char *hex, size_t n)
{
    assert(strlen(hex) == 2 * n);
    for (size_t i = 0; i < n; ++i) {
        unsigned byte;
        assert(sscanf(hex + 2 * i, "%2x", &byte) == 1);
        out[n - 1 - i] = (uint8_t)byte;
    }
}

static void check_bytes(const uint8_t *actual, const char *big_endian, size_t n)
{
    uint8_t expected[32];
    assert(n <= sizeof(expected));
    little_endian(expected, big_endian, n);
    assert(memcmp(actual, expected, n) == 0);
}

/* Bluetooth Core 5.4 Vol 3 Part H Appendix D.2–D.5. */
static void vectors(void)
{
    uint8_t u[32], v[32], w[32], x[16], y[16], r[16], io[3];
    uint8_t a1[7] = {0}, a2[7] = {0};
    uint8_t mac[16], key[16], check[16];
    uint32_t value;
    little_endian(u, "20b003d2f297be2c5e2c83a7e9f9a5b9eff49111acf4fddbcc0301480e359de6", sizeof(u));
    little_endian(v, "55188b3d32f6bb9a900afcfbeed4e72a59cb9ac2f19d7cfb6b4fdd49f47fc5fd", sizeof(v));
    little_endian(w, "ec0234a357c8ad05341010a60a397d9b99796b13b4f866f1868d34f373bfa698", sizeof(w));
    little_endian(x, "d5cb8454d177733effffb2ec712baeab", sizeof(x));
    little_endian(y, "a6e8e7cc25a75f6e216583f7ff3dc4cf", sizeof(y));
    little_endian(r, "12a3343bb453bb5408da42d20c2d0fc8", sizeof(r));
    little_endian(a1 + 1, "56123737bfce", 6);
    little_endian(a2 + 1, "a713702dcfc1", 6);
    little_endian(io, "010102", sizeof(io));
    assert(bt_smp_f4(u, v, x, 0, check) == 0);
    check_bytes(check, "f2c916f107a9bd1cf1eda1bea974872d", sizeof(check));
    assert(bt_smp_f5(w, x, y, a1, a2, mac, key) == 0);
    check_bytes(mac, "2965f176a1084a02fd3f6a20ce636e20", sizeof(mac));
    check_bytes(key, "6986791169d7cd23980522b594750a38", sizeof(key));
    assert(bt_smp_f6(mac, x, y, r, io, a1, a2, check) == 0);
    check_bytes(check, "e3c473989cd0e8c5d26c0b09da958f61", sizeof(check));
    assert(bt_smp_g2(u, v, x, y, &value) == 0 && value == 938554);

    /* Core Vol 3 Part H Appendix D.7, ah with prand 0x708194. */
    little_endian(key, "ec0234a357c8ad05341010a60a397d9b", 16);
    little_endian(a1 + 1, "7081940dfbaa", 6);
    assert(bt_smp_resolves(key, a1 + 1));
    a1[1] ^= 1;
    assert(!bt_smp_resolves(key, a1 + 1));
}

enum { P_REQUEST = 1, P_RESPONSE = 2, P_CONFIRM = 3, P_RANDOM = 4, P_FAILED = 5,
       P_IRK = 8, P_IDENTITY = 9, P_SECURITY = 11, P_PUBLIC = 12, P_CHECK = 13 };
enum { DISPLAY_ONLY, DISPLAY_YES_NO, KEYBOARD_ONLY, NO_IO, KEYBOARD_DISPLAY };
enum { CENTRAL, PERIPHERAL };
#define PASSKEY 123456u

struct peer {
    struct bt_smp smp;
    struct bt_smp_bond bond;
    unsigned pdus[P_CHECK + 1];
    unsigned randoms, prompt, value, compared, status, level, bonded, done;
};

struct pair {
    struct peer peers[2];
    uint64_t now;
    unsigned failed_random, inject_pdu, fail_encrypt, reject_comparison;
    unsigned allow_identity;
};

static void link_init(struct pair *p, unsigned central_io, unsigned peripheral_io,
                      int bonding, int private_peripheral, int irks)
{
    static const uint8_t identity_c[7] = {1, 1, 0, 0, 0, 0, 0xc2};
    static const uint8_t identity_p[7] = {1, 2, 0, 0, 0, 0, 0xc2};
    static const uint8_t private_p[7] = {1, 2, 0, 0, 0, 0, 0x42};
    static const uint8_t irk_c[16] = {0x32};
    static const uint8_t irk_p[16] = {0x64};
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t *peripheral_addr = private_peripheral ? private_p : identity_p;
        struct bt_smp_config cfg = {.peripheral = i, .io = i ? peripheral_io : central_io,
                                    .bonding = (uint8_t)bonding};
        memcpy(cfg.local, i ? peripheral_addr : identity_c, 7);
        memcpy(cfg.peer, i ? identity_c : peripheral_addr, 7);
        if (irks)
            cfg.local_irk = i ? irk_p : irk_c;
        bt_smp_init(&p->peers[i].smp, &cfg);
    }
}

static int step(struct pair *p, unsigned side)
{
    struct peer *a = &p->peers[side];
    struct peer *b = &p->peers[!side];
    struct bt_smp *s = &a->smp;
    uint8_t output[64] = {0};
    size_t size = 0;
    const struct bt_smp_action *next = bt_smp_next(s, p->now);
    if (!next)
        return 0;
    const struct bt_smp_action action = *next;
    unsigned status = 0;
    switch (action.kind) {
    case BT_SMP_SEND: {
        uint8_t wire[BT_SMP_PDU_MAX];
        memcpy(wire, action.data, action.length);
        assert(wire[0] && wire[0] <= P_CHECK);
        ++a->pdus[wire[0]];
        if (wire[0] == p->inject_pdu && side == PERIPHERAL) {
            wire[1] ^= 1;
            p->inject_pdu = 0;
        }
        if (wire[0] == P_IDENTITY) {
            assert(p->allow_identity);
            if (side == CENTRAL)
                assert(b->pdus[P_IDENTITY] == 1);
        }
        bt_smp_complete(s, 0, NULL, 0, p->now);
        bt_smp_input(&b->smp, wire, action.length, p->now);
        return 1;
    }
    case BT_SMP_RANDOM:
        size = action.length;
        if (size == 4) {
            if (p->failed_random) {
                p->failed_random = 0;
                memset(output, 0xff, size);
            } else {
                for (unsigned i = 0; i < size; ++i)
                    output[i] = (uint8_t)(PASSKEY >> (8u * i));
            }
        } else {
            assert(size == 16);
            for (unsigned i = 0; i < size; ++i)
                output[i] = (uint8_t)(i + 16 * a->randoms + side);
            ++a->randoms;
        }
        break;
    case BT_SMP_PUBLIC_KEY:
        size = 64;
        output[0] = (uint8_t)(side + 1);
        break;
    case BT_SMP_DHKEY:
        assert(action.length == 64 && action.data[0] == (!side) + 1);
        size = 32;
        output[3] = 0x21;
        break;
    case BT_SMP_PASSKEY_DISPLAY:
        assert(action.value == PASSKEY);
        a->value = action.value;
        break;
    case BT_SMP_PASSKEY_REQUEST:
        a->prompt = 1;
        break;
    case BT_SMP_NUMERIC_COMPARE:
        assert(action.value < 1000000);
        a->compared = 1;
        a->value = action.value;
        a->prompt = 1;
        break;
    case BT_SMP_ENCRYPT:
        assert(side == CENTRAL && action.length == 16 && bt_smp_ltk(s) && bt_smp_ltk(&b->smp));
        assert(memcmp(bt_smp_ltk(s), bt_smp_ltk(&b->smp), 16) == 0);
        assert(memcmp(bt_smp_ltk(s), action.data, 16) == 0);
        status = p->fail_encrypt;
        if (!status) {
            /* Preserve a controller event arriving before command completion. */
            bt_smp_encrypted(&b->smp, 1, p->now);
            bt_smp_encrypted(s, 1, p->now);
        }
        break;
    case BT_SMP_BONDED:
        assert(bt_smp_bond(s));
        a->bond = *bt_smp_bond(s);
        a->bonded = 1;
        break;
    case BT_SMP_RESULT:
        a->status = action.status;
        a->level = action.value;
        a->done = 1;
        break;
    default:
        assert(0);
    }
    bt_smp_complete(s, status, size ? output : NULL, size, p->now);
    return 1;
}

static void run(struct pair *p, unsigned starter, unsigned level)
{
    assert(bt_smp_start(&p->peers[starter].smp, level, p->now) == 1);
    while (!(p->peers[0].done && p->peers[1].done)) {
        int progress = step(p, CENTRAL);
        progress |= step(p, PERIPHERAL);
        for (unsigned i = 0; i < 2; ++i) {
            struct peer *a = &p->peers[i];
            const struct peer *b = &p->peers[!i];
            if (a->prompt && (!a->compared || (b->compared && (i == CENTRAL || b->pdus[P_CHECK])))) {
                if (a->compared)
                    assert(a->value == b->value);
                assert(bt_smp_reply(&a->smp, !p->reject_comparison || i == CENTRAL, PASSKEY) == 1);
                a->prompt = 0;
                progress = 1;
            }
        }
        assert(progress);
        ++p->now;
    }
    for (unsigned i = 0; i < 2; ++i) {
        assert(!bt_smp_active(&p->peers[i].smp));
        assert(!bt_smp_ltk(&p->peers[i].smp));
    }
}

static void success(const struct pair *p, unsigned level, unsigned rounds, int bonded)
{
    for (unsigned i = 0; i < 2; ++i) {
        const struct peer *a = &p->peers[i];
        assert(a->status == 0 && a->level == level && a->bonded == (unsigned)bonded);
        assert(a->pdus[P_PUBLIC] == 1 && a->pdus[P_CHECK] == 1 && a->pdus[P_FAILED] == 0);
        assert(a->randoms == rounds && a->pdus[P_RANDOM] == rounds);
        assert(a->pdus[P_CONFIRM] == (rounds == 1 && i == CENTRAL ? 0 : rounds));
    }
    if (bonded)
        assert(memcmp(p->peers[0].bond.ltk, p->peers[1].bond.ltk, 16) == 0);
}

static void reject(const struct pair *p, unsigned status)
{
    for (unsigned i = 0; i < 2; ++i)
        assert(p->peers[i].status == status && p->peers[i].level == 0 && !p->peers[i].bonded);
}

static void flows(void)
{
    struct pair p = {0};
    link_init(&p, NO_IO, NO_IO, 1, 0, 0);
    run(&p, CENTRAL, 1);
    success(&p, 1, 1, 1);
    assert(!p.peers[CENTRAL].bond.has_irk && p.peers[CENTRAL].bond.identity[6] == 0xc2);

    p = (struct pair){.allow_identity = 1};
    link_init(&p, DISPLAY_YES_NO, KEYBOARD_DISPLAY, 1, 0, 1);
    run(&p, PERIPHERAL, 2);
    success(&p, 2, 1, 1);
    assert(p.peers[PERIPHERAL].pdus[P_SECURITY] == 1);
    assert(p.peers[CENTRAL].bond.has_irk && p.peers[CENTRAL].bond.irk[0] == 0x64);
    assert(p.peers[PERIPHERAL].bond.has_irk && p.peers[PERIPHERAL].bond.irk[0] == 0x32);

    p = (struct pair){.failed_random = 1};
    link_init(&p, DISPLAY_ONLY, KEYBOARD_ONLY, 0, 0, 0);
    run(&p, CENTRAL, 2);
    success(&p, 2, 20, 0);

    p = (struct pair){0};
    link_init(&p, KEYBOARD_ONLY, DISPLAY_ONLY, 0, 0, 0);
    run(&p, CENTRAL, 2);
    success(&p, 2, 20, 0);

    p = (struct pair){0};
    link_init(&p, NO_IO, NO_IO, 1, 1, 0);
    run(&p, CENTRAL, 1);
    assert(p.peers[CENTRAL].level == 1 && !p.peers[CENTRAL].bonded);
    assert(p.peers[PERIPHERAL].level == 1 && p.peers[PERIPHERAL].bonded);

    p = (struct pair){.reject_comparison = 1};
    link_init(&p, DISPLAY_YES_NO, DISPLAY_YES_NO, 1, 0, 0);
    run(&p, CENTRAL, 2);
    reject(&p, 0x0c);

    p = (struct pair){.inject_pdu = P_CONFIRM};
    link_init(&p, NO_IO, NO_IO, 1, 0, 0);
    run(&p, CENTRAL, 1);
    reject(&p, 0x04);

    p = (struct pair){.inject_pdu = P_CHECK};
    link_init(&p, NO_IO, NO_IO, 1, 0, 0);
    run(&p, CENTRAL, 1);
    reject(&p, 0x0b);

    p = (struct pair){.fail_encrypt = 0x0c};
    link_init(&p, NO_IO, NO_IO, 1, 0, 0);
    run(&p, CENTRAL, 1);
    reject(&p, 0x08);

    p = (struct pair){0};
    link_init(&p, NO_IO, NO_IO, 1, 0, 0);
    run(&p, CENTRAL, 2);
    reject(&p, 0x03);

    /* A peripheral that refuses pairing answers a request, its own Security Request's too, before any key is made. */
    for (unsigned starter = CENTRAL; starter <= PERIPHERAL; ++starter) {
        p = (struct pair){0};
        link_init(&p, NO_IO, NO_IO, 1, 0, 0);
        p.peers[PERIPHERAL].smp.config.refuse = 1;
        run(&p, starter, 1);
        reject(&p, 0x05);
        assert(p.peers[PERIPHERAL].pdus[P_FAILED] == 1 && !p.peers[PERIPHERAL].pdus[P_PUBLIC] && !p.peers[CENTRAL].pdus[P_PUBLIC]);
        assert(bt_smp_can_restore(&p.peers[PERIPHERAL].smp));
    }
}

static void invalid_input(void)
{
    struct pair p = {0};
    link_init(&p, NO_IO, NO_IO, 1, 0, 0);
    struct bt_smp *s = &p.peers[PERIPHERAL].smp;
    const uint8_t short_request[] = {1, NO_IO};
    const uint8_t legacy_request[] = {1, NO_IO, 0, 1, 16, 0, 0};
    const uint8_t short_key[] = {1, NO_IO, 0, 9, 7, 0, 0};
    const uint8_t *requests[] = {short_request, legacy_request, short_key};
    const size_t sizes[] = {sizeof(short_request), sizeof(legacy_request), sizeof(short_key)};
    const unsigned reasons[] = {0x0a, 0x03, 0x06};
    for (unsigned i = 0; i < 3; ++i) {
        bt_smp_input(s, requests[i], sizes[i], 1);
        const struct bt_smp_action *a = bt_smp_next(s, 2);
        assert(a && a->kind == BT_SMP_SEND && a->length == 2 && a->data[0] == P_FAILED && a->data[1] == reasons[i]);
        bt_smp_complete(s, 0, NULL, 0, 2);
        a = bt_smp_next(s, 2);
        assert(a && a->kind == BT_SMP_RESULT && a->status == reasons[i]);
        bt_smp_complete(s, 0, NULL, 0, 2);
    }
    assert(bt_smp_start(s, 1, 1) == 1);
    const uint64_t deadline = bt_smp_deadline(s, UINT64_MAX);
    assert(deadline == 30000001);
    const struct bt_smp_action *a = bt_smp_next(s, deadline - 1);
    assert(a && a->kind == BT_SMP_SEND && a->data[0] == P_SECURITY);
    a = bt_smp_next(s, deadline);
    assert(a && a->kind == BT_SMP_RESULT && a->status == BT_SMP_TIMEOUT);
    bt_smp_complete(s, 0, NULL, 0, deadline);
    assert(bt_smp_start(s, 1, deadline + 1) == -1);
    assert(bt_smp_next(s, deadline + 1) == NULL);
}

int main(void)
{
    vectors();
    flows();
    invalid_input();
    puts("LE SMP Core vectors, both roles, passkey rounds, identity distribution and refusal cases passed");
    return 0;
}
