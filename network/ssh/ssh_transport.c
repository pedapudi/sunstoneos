/* The SSH transport (RFC 4253) with curve25519-sha256 (RFC 8731), ssh-ed25519 (RFC 8709), chacha20-poly1305@openssh.com
 * and OpenSSH's strict key exchange (docs/designs/ssh.md 3, 4). */
#include "ssh_internal.h"

#include "monocypher.h"
#include "monocypher-ed25519.h"


/* mlkem768x25519-sha256 (draft-ietf-sshm-mlkem-hybrid-kex) first, OpenSSH 10's default, then X25519 alone for
 * clients without it. */
static const char KEX_HYBRID[] = "mlkem768x25519-sha256";
static const char KEX_NAMES[] = "mlkem768x25519-sha256,curve25519-sha256,curve25519-sha256@libssh.org";
static const char KEX_STRICT[] = "kex-strict-s-v00@openssh.com";
static const char KEX_STRICT_CLIENT[] = "kex-strict-c-v00@openssh.com";
static const char HOSTKEY_NAME[] = "ssh-ed25519";
static const char CIPHER_NAME[] = "chacha20-poly1305@openssh.com";
/* Never selected: every cipher offered authenticates its packets, and OpenSSH negotiates no MAC for one. The list must
 * not be empty (design section 3). */
static const char MAC_NAME[] = "hmac-sha2-256";

/* Authentication prepends the session ID as an SSH string to the request's signed fields (RFC 4252 7). */
#define SSH_AUTH_PREFIX_BYTES (4u + sizeof((struct ssh_conn){0}.session_id))

/* Packets in either direction after which the server starts a new key exchange, so the 32-bit sequence number that is
 * the cipher's nonce never repeats under one key (RFC 4344 3.1): half the sequence space leaves the exchange room. */
#define REKEY_PACKETS (1ull << 31)

void ssh_log(struct ssh_conn *c, const char *line)
{
    if (c->server->env.log) SS_STACK_CALL(ssh_env.log, c->server->env.log)(c->server->env.ctx, line);
}

static void *zalloc(struct ssh_server *s, size_t n) { return SS_STACK_CALL(ssh_env.alloc, s->env.alloc)(s->env.ctx, n); }
static void release(struct ssh_server *s, void *p, size_t n) { if (p) SS_STACK_CALL(ssh_env.release, s->env.release)(s->env.ctx, p, n); }

static bool reseed(struct ssh_server *s)
{
    uint8_t seed[32];
    if (SS_STACK_CALL(ssh_env.entropy, s->env.entropy)(s->env.ctx, seed) != 1) return false;
    ssh_rng_mix(&s->rng, seed);
    crypto_wipe(seed, sizeof seed);
    return true;
}

struct ssh_server *ssh_server_create(const struct ssh_env *env, const struct ssh_config *config)
{
    if (!env || !env->alloc || !env->release || !env->entropy || !config) return NULL;
    const uint32_t packet = config->packet_bytes ? config->packet_bytes : SSH_MIN_PACKET_BYTES;
    if (packet < SSH_MIN_PACKET_BYTES || (uint64_t)packet + SSH_AUTH_PREFIX_BYTES > SIZE_MAX) return NULL;
    const uint32_t output_minimum = 2u * SSH_WIRE(SSH_MIN_PAYLOAD_BYTES);
    struct ssh_server *s = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, sizeof *s);
    if (!s) return NULL;
    s->env = *env;
    s->config = *config;
    s->config.packet_bytes = packet;
    if (!s->config.channel_window) s->config.channel_window = SSH_MIN_PAYLOAD_BYTES;
    if (config->fs && s->config.channel_window < SFTP_MESSAGE_MAX) s->config.channel_window = SFTP_MESSAGE_MAX;
    if (!s->config.line_bytes) s->config.line_bytes = 4096;
    if (s->config.out_bytes < output_minimum) s->config.out_bytes = output_minimum;
    if (!s->config.login_grace_us) s->config.login_grace_us = 120000000;
    if (!s->config.max_auth_tries) s->config.max_auth_tries = 6;
    if (!reseed(s)) { SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, s, sizeof *s); return NULL; }
    uint8_t seed[32];
    if (config->host_seed) memcpy(seed, config->host_seed, 32);
    else ssh_rng_bytes(&s->rng, seed, 32);
    s->config.host_seed = NULL;
    crypto_ed25519_key_pair(s->host_secret, s->host_public, seed);   /* Wipes the seed. */
    return s;
}

struct ssh_server *ssh_server_create_local(const struct ssh_env *env, const struct ssh_config *config)
{
    if (!env || !env->alloc || !env->release || !config) return NULL;
    struct ssh_server *s = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, sizeof *s);
    if (!s) return NULL;
    s->env = *env;
    s->config = *config;
    s->config.host_seed = NULL;
    s->config.fs = NULL;
    s->config.files = NULL;
    if (!s->config.channel_window) s->config.channel_window = SSH_MIN_PAYLOAD_BYTES;
    if (!s->config.line_bytes) s->config.line_bytes = 4096;
    if (!s->config.out_bytes) s->config.out_bytes = SSH_MIN_PAYLOAD_BYTES;
    s->local = true;
    return s;
}

struct ssh_conn *ssh_local_open(struct ssh_server *s)
{
    if (!s || !s->local) return NULL;
    struct ssh_conn *c = zalloc(s, sizeof *c);
    if (!c) return NULL;
    c->server = s;
    c->phase = PH_PACKETS;
    c->out_cap = s->config.out_bytes;
    c->out = zalloc(s, c->out_cap);
    if (!c->out) { ssh_conn_free(c); return NULL; }
    return c;
}

void ssh_server_destroy(struct ssh_server *s)
{
    if (!s) return;
    struct ssh_env env = s->env;
    crypto_wipe(s, sizeof *s);
    SS_STACK_CALL(ssh_env.release, env.release)(env.ctx, s, sizeof *s);
}

void ssh_server_host_key(const struct ssh_server *s, uint8_t public_key[32]) { memcpy(public_key, s->host_public, 32); }

/* Output. */

static size_t out_free(struct ssh_conn *c, size_t need)
{
    if (c->out_head && c->out_cap - c->out_len < need) {
        memmove(c->out, c->out + c->out_head, c->out_len - c->out_head);
        c->out_len -= c->out_head;
        c->out_head = 0;
    }
    return c->out_cap - c->out_len;
}

/* A local channel's output is the command's bytes, unframed. */
size_t ssh_local_room(const struct ssh_conn *c) { return c->out_cap - (c->out_len - c->out_head); }

size_t ssh_local_append(struct ssh_conn *c, const uint8_t *data, size_t n)
{
    size_t room = out_free(c, n);
    if (n > room) n = room;
    memcpy(c->out + c->out_len, data, n);
    c->out_len += n;
    return n;
}

size_t ssh_out_room(const struct ssh_conn *c)
{
    size_t free = c->out_cap - (c->out_len - c->out_head);
    if (free < SSH_WIRE(0)) return 0;
    free -= SSH_WIRE(0);
    /* The peer's receive budget is unknown above the payload size required by RFC 4253 6.1. */
    return free < SSH_MIN_PAYLOAD_BYTES ? free : SSH_MIN_PAYLOAD_BYTES;
}

bool ssh_can_send_data(const struct ssh_conn *c)
{
    return c->phase == PH_PACKETS && c->first_kex_done && !c->kexinit_sent;
}

static bool is_kex_message(uint8_t type)
{
    /* RFC 4253 7.1: during a key exchange only transport messages other than service requests, algorithm
     * negotiation other than KEXINIT, and key-exchange messages may be sent. */
    return (type >= 1 && type <= 4) || (type >= 20 && type <= 49);
}

static bool frame(struct ssh_conn *c, const uint8_t *payload, size_t len)
{
    if (SSH_WIRE(len) > out_free(c, SSH_WIRE(len))) return false;
    bool sealed = c->tx.cipher.on;
    size_t pad = 8 - ((sealed ? 1 : 5) + len) % 8;
    if (pad < 4) pad += 8;
    uint32_t packet_len = (uint32_t)(1 + len + pad);
    uint8_t *p = c->out + c->out_len;
    ssh_put_be32(p, packet_len);
    p[4] = (uint8_t)pad;
    memmove(p + 5, payload, len);
    ssh_rng_bytes(&c->server->rng, p + 5 + len, pad);
    if (sealed) ssh_cipher_seal(&c->tx.cipher, c->tx.seq, p, 4 + packet_len);
    c->out_len += 4 + packet_len + (sealed ? SSH_TAG : 0);
    c->tx.seq++;
    c->tx.packets_since_kex++;
    return true;
}

/* A message sent while a key exchange runs waits in the held list until the server's NEWKEYS. Only replies to
 * requests can be held: channel output checks ssh_can_send_data first. */
struct ssh_held { struct ssh_held *next; size_t len; uint8_t payload[]; };

bool ssh_send(struct ssh_conn *c, const uint8_t *payload, size_t len)
{
    if (c->phase != PH_PACKETS || !len) return false;
    if (c->kexinit_sent && !is_kex_message(payload[0])) {
        struct ssh_held *h = zalloc(c->server, sizeof *h + len);
        if (!h) { ssh_disconnect(c, SSH_DISCONNECT_BY_APPLICATION, "no memory for a held reply"); return false; }
        h->len = len;
        memcpy(h->payload, payload, len);
        struct ssh_held **tail = &c->held;
        while (*tail) tail = &(*tail)->next;
        *tail = h;
        return true;
    }
    return frame(c, payload, len);
}

static void flush_held(struct ssh_conn *c)
{
    while (c->held) {
        struct ssh_held *h = c->held;
        if (!frame(c, h->payload, h->len)) return;   /* Room returns as the caller takes output. */
        c->held = h->next;
        release(c->server, h, sizeof *h + h->len);
    }
}

void ssh_disconnect(struct ssh_conn *c, unsigned reason, const char *why)
{
    if (c->phase == PH_DONE) return;
    char line[160];
    struct ssh_text t;
    ssh_text_init(&t, line, sizeof line);
    ssh_text_str(&t, "disconnect ");
    ssh_text_u64(&t, reason, 0);
    ssh_text_str(&t, ": ");
    ssh_text_str(&t, why);
    ssh_log(c, line);
    if (c->phase == PH_PACKETS) {
        uint8_t b[128];
        struct ssh_wr w = { b, 0, sizeof b, false };
        ssh_put_u8(&w, SSH_MSG_DISCONNECT);
        ssh_put_u32(&w, reason);
        ssh_put_cstring(&w, why);
        ssh_put_cstring(&w, "");
        if (!w.bad) frame(c, b, w.n);
    }
    c->phase = PH_DONE;
    c->reason = reason;
}

/* Connections. */

struct ssh_conn *ssh_conn_open(struct ssh_server *s, uint64_t now_us)
{
    if (s->local) return NULL;
    struct ssh_conn *c = zalloc(s, sizeof *c);
    if (!c) return NULL;
    c->server = s;
    c->now = c->opened_us = now_us;
    c->in_cap = s->config.packet_bytes;
    c->out_cap = s->config.out_bytes;
    c->payload_cap = c->in_cap + SSH_AUTH_PREFIX_BYTES;
    c->in = zalloc(s, c->in_cap);
    c->out = zalloc(s, c->out_cap);
    c->payload = zalloc(s, c->payload_cap);
    if (!c->in || !c->out || !c->payload) { ssh_conn_free(c); return NULL; }
    memcpy(c->out, SSH_VERSION "\r\n", sizeof SSH_VERSION + 1);
    c->out_len = sizeof SSH_VERSION + 1;
    c->next_chan_id = 0;
    return c;
}

void ssh_conn_free(struct ssh_conn *c)
{
    if (!c) return;
    struct ssh_server *s = c->server;
    ssh_channels_free(c);
    while (c->held) { struct ssh_held *h = c->held; c->held = h->next; release(s, h, sizeof *h + h->len); }
    release(s, c->kexinit_ours, c->kexinit_ours_len);
    release(s, c->kexinit_peer, c->kexinit_peer_len);
    release(s, c->in, c->in_cap);
    release(s, c->out, c->out_cap);
    release(s, c->payload, c->payload_cap);
    crypto_wipe(c, sizeof *c);
    release(s, c, sizeof *c);
}

size_t ssh_conn_output(struct ssh_conn *c, const uint8_t **data)
{
    *data = c->out + c->out_head;
    return c->out_len - c->out_head;
}

void ssh_conn_sent(struct ssh_conn *c, size_t n)
{
    c->out_head += n;
    if (c->out_head == c->out_len) c->out_head = c->out_len = 0;
}

bool ssh_conn_authenticated(const struct ssh_conn *c) { return c->authenticated; }

bool ssh_conn_done(const struct ssh_conn *c) { return c->phase == PH_DONE; }
void ssh_conn_packets(const struct ssh_conn *c, uint32_t *received, uint32_t *sent) { *received = c->rx.seq; *sent = c->tx.seq; }
unsigned ssh_conn_reason(const struct ssh_conn *c) { return c->reason; }

void ssh_conn_eof(struct ssh_conn *c, uint64_t now_us)
{
    c->now = now_us;
    if (c->phase != PH_DONE) {
        ssh_log(c, "peer closed the connection");
        c->phase = PH_DONE;
    }
}

/* Key exchange. */

static bool send_kexinit(struct ssh_conn *c)
{
    uint8_t b[512];
    struct ssh_wr w = { b, 0, sizeof b, false };
    uint8_t cookie[16];
    ssh_rng_bytes(&c->server->rng, cookie, sizeof cookie);
    ssh_put_u8(&w, SSH_MSG_KEXINIT);
    ssh_put_bytes(&w, cookie, sizeof cookie);
    char kex[128];
    struct ssh_text t;
    ssh_text_init(&t, kex, sizeof kex);
    ssh_text_str(&t, KEX_NAMES);
    if (!c->first_kex_done) {
        ssh_text_str(&t, ",");
        ssh_text_str(&t, KEX_STRICT);
    }
    const char *lists[10] = { kex, HOSTKEY_NAME, CIPHER_NAME, CIPHER_NAME, MAC_NAME, MAC_NAME, "none", "none", "", "" };
    for (unsigned i = 0; i < 10; i++) ssh_put_cstring(&w, lists[i]);
    ssh_put_u8(&w, 0);
    ssh_put_u32(&w, 0);
    if (w.bad) return false;
    c->kexinit_ours = zalloc(c->server, w.n);
    if (!c->kexinit_ours) return false;
    memcpy(c->kexinit_ours, b, w.n);
    c->kexinit_ours_len = w.n;
    if (!frame(c, b, w.n)) return false;
    c->kexinit_sent = true;
    return true;
}

/* RFC 4253 7.1: the first algorithm on the client's list that is also on the server's. */
static bool negotiate(const uint8_t *client, size_t len, const char *server, const char **chosen)
{
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i != len && client[i] != ',') continue;
        const char *p = server;
        while (*p) {
            const char *e = strchr(p, ',');
            size_t k = e ? (size_t)(e - p) : strlen(p);
            if (k == i - start && !memcmp(client + start, p, k)) { *chosen = p; return true; }
            p += k + (e != NULL);
        }
        start = i + 1;
    }
    return false;
}

static bool first_name_is(const uint8_t *list, size_t len, const char *name)
{
    size_t k = 0;
    while (k < len && list[k] != ',') k++;
    return k == strlen(name) && !memcmp(list, name, k);
}

static bool handle_kexinit(struct ssh_conn *c, const uint8_t *payload, size_t len)
{
    if (c->kexinit_received) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "second KEXINIT"); return true; }
    struct ssh_rd r = { payload + 17, len >= 17 ? len - 17 : 0, len < 17 };
    const uint8_t *lists[10];
    size_t lens[10];
    for (unsigned i = 0; i < 10; i++) lists[i] = ssh_get_string(&r, &lens[i]);
    bool follows = ssh_get_bool(&r);
    (void)ssh_get_u32(&r);
    if (r.bad) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "malformed KEXINIT"); return true; }
    if (!c->first_kex_done && ssh_list_has(lists[0], lens[0], KEX_STRICT_CLIENT)) {
        c->strict = true;
        /* Strict key exchange: KEXINIT is the first packet of the connection. */
        if (c->rx.seq != 0) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "strict KEXINIT not first"); return true; }
    }
    const char *chosen;
    if (!negotiate(lists[0], lens[0], KEX_NAMES, &chosen) || !negotiate(lists[1], lens[1], HOSTKEY_NAME, &chosen) ||
        !negotiate(lists[2], lens[2], CIPHER_NAME, &chosen) || !negotiate(lists[3], lens[3], CIPHER_NAME, &chosen) ||
        !negotiate(lists[6], lens[6], "none", &chosen) || !negotiate(lists[7], lens[7], "none", &chosen)) {
        ssh_disconnect(c, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, "no common algorithm");
        return true;
    }
    negotiate(lists[0], lens[0], KEX_NAMES, &chosen);
    c->hybrid = !strncmp(chosen, KEX_HYBRID, sizeof KEX_HYBRID - 1) && chosen[sizeof KEX_HYBRID - 1] == ',';
    /* A guessed first key-exchange packet is ignored when the guess differs from the negotiated algorithms
     * (RFC 4253 7). The two X25519 names are one method. */
    if (follows && (c->hybrid ? !first_name_is(lists[0], lens[0], KEX_HYBRID)
                              : !(first_name_is(lists[0], lens[0], "curve25519-sha256") ||
                                  first_name_is(lists[0], lens[0], "curve25519-sha256@libssh.org"))))
        c->ignore_next = true;
    if (follows && !first_name_is(lists[1], lens[1], HOSTKEY_NAME)) c->ignore_next = true;
    c->kexinit_peer = zalloc(c->server, len);
    if (!c->kexinit_peer) { ssh_disconnect(c, SSH_DISCONNECT_BY_APPLICATION, "no memory"); return true; }
    memcpy(c->kexinit_peer, payload, len);
    c->kexinit_peer_len = len;
    c->kexinit_received = true;
    if (!c->kexinit_sent && !send_kexinit(c)) ssh_disconnect(c, SSH_DISCONNECT_BY_APPLICATION, "cannot send KEXINIT");
    return true;
}

/* K is the shared secret as the method encodes it (an mpint for X25519, RFC 8731 3.1; a string for the hybrid), H the
 * exchange hash. Output n bytes of key for one letter
 * (RFC 4253 7.2): K1 = HASH(K || H || X || session_id), Kn = HASH(K || H || K1 || ... || Kn-1). */
static void derive(const uint8_t *k, size_t klen, const uint8_t h[32], const uint8_t sid[32], char letter,
                   uint8_t *out, size_t n)
{
    uint8_t block[64];
    struct storage_digest d;
    storage_digest_init(&d);
    storage_digest_add(&d, k, klen);
    storage_digest_add(&d, h, 32);
    storage_digest_add(&d, &letter, 1);
    storage_digest_add(&d, sid, 32);
    storage_digest_end(&d, block);
    for (size_t have = 32; have < n; have += 32) {
        storage_digest_init(&d);
        storage_digest_add(&d, k, klen);
        storage_digest_add(&d, h, 32);
        storage_digest_add(&d, block, have);
        storage_digest_end(&d, block + have);
    }
    memcpy(out, block, n);
    crypto_wipe(block, sizeof block);
    crypto_wipe(&d, sizeof d);
}

static void host_key_blob(const struct ssh_server *s, struct ssh_wr *w)
{
    ssh_put_u32(w, 4 + sizeof HOSTKEY_NAME - 1 + 4 + 32);
    ssh_put_cstring(w, HOSTKEY_NAME);
    ssh_put_string(w, s->host_public, 32);
}

/* False when no entropy is ready; the packet is processed again later. The X25519 method (RFC 8731) and the hybrid
 * (draft-ietf-sshm-mlkem-hybrid-kex) share the message numbers and the reply's layout. In the hybrid, the client's
 * value is its ML-KEM-768 encapsulation key followed by its X25519 public key; the server's is the ciphertext followed by
 * its X25519 public key; K is SHA-256 of the ML-KEM shared secret followed by the X25519 one, encoded as a string. */
static bool handle_ecdh_init(struct ssh_conn *c, const uint8_t *payload, size_t len)
{
    struct ssh_rd r = { payload + 1, len - 1, false };
    size_t qlen;
    const uint8_t *q_c = ssh_get_string(&r, &qlen);
    const size_t kem = c->hybrid ? SSH_MLKEM768_PUBLIC : 0, kem_out = c->hybrid ? SSH_MLKEM768_CIPHERTEXT : 0;
    if (r.bad || qlen != kem + 32 || !c->kexinit_received || c->reply_sent) {
        ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "unexpected or malformed key exchange init");
        return true;
    }
    struct ssh_server *s = c->server;
    if (!reseed(s)) return false;
    uint8_t secret[32], q_s[SSH_MLKEM768_CIPHERTEXT + 32], shared[64], h[32];
    static const uint8_t zero[32];
    if (c->hybrid) {
        uint8_t random[32];
        ssh_rng_bytes(&s->rng, random, sizeof random);
        const bool valid = ssh_mlkem768_encapsulate(q_c, random, q_s, shared);
        crypto_wipe(random, sizeof random);
        if (!valid) {
            ssh_disconnect(c, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, "invalid ML-KEM-768 public key");
            return true;
        }
    }
    uint8_t *x25519 = shared + (c->hybrid ? 32 : 0);   /* the hybrid hashes ML-KEM's secret, then this one */
    ssh_rng_bytes(&s->rng, secret, 32);
    crypto_x25519_public_key(q_s + kem_out, secret);
    crypto_x25519(x25519, secret, q_c + kem);
    crypto_wipe(secret, sizeof secret);
    if (!crypto_verify32(x25519, zero)) {
        /* RFC 8731 3: a low-order point gives zero; refuse it. */
        crypto_wipe(shared, sizeof shared);
        ssh_disconnect(c, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, "X25519 result is zero");
        return true;
    }
    uint8_t kbuf[40];
    struct ssh_wr kw = { kbuf, 0, sizeof kbuf, false };
    if (c->hybrid) {
        uint8_t k[32];
        storage_digest_bytes(shared, 64, k);
        ssh_put_string(&kw, k, 32);
        crypto_wipe(k, sizeof k);
    } else {
        ssh_put_mpint(&kw, shared, 32);
    }
    crypto_wipe(shared, sizeof shared);
    const size_t qslen = kem_out + 32;

    uint8_t keyblob[64];
    struct ssh_wr bw = { keyblob, 0, sizeof keyblob, false };
    host_key_blob(s, &bw);

    struct storage_digest d;
    storage_digest_init(&d);
    ssh_sha256_string(&d, c->peer_version, c->peer_version_len);
    ssh_sha256_string(&d, SSH_VERSION, sizeof SSH_VERSION - 1);
    ssh_sha256_string(&d, c->kexinit_peer, c->kexinit_peer_len);
    ssh_sha256_string(&d, c->kexinit_ours, c->kexinit_ours_len);
    storage_digest_add(&d, keyblob, bw.n);
    ssh_sha256_string(&d, q_c, qlen);
    ssh_sha256_string(&d, q_s, qslen);
    storage_digest_add(&d, kbuf, kw.n);
    storage_digest_end(&d, h);
    if (!c->first_kex_done) memcpy(c->session_id, h, 32);

    uint8_t sig[64];
    crypto_ed25519_sign(sig, s->host_secret, h, 32);
    uint8_t b[256 + SSH_MLKEM768_CIPHERTEXT];
    struct ssh_wr w = { b, 0, sizeof b, false };
    ssh_put_u8(&w, SSH_MSG_KEX_ECDH_REPLY);
    ssh_put_bytes(&w, keyblob, bw.n);
    ssh_put_string(&w, q_s, qslen);
    ssh_put_u32(&w, 4 + sizeof HOSTKEY_NAME - 1 + 4 + 64);
    ssh_put_cstring(&w, HOSTKEY_NAME);
    ssh_put_string(&w, sig, 64);

    struct ssh_cipher tx = { .on = true };
    c->next_rx = (struct ssh_cipher){ .on = true };
    derive(kbuf, kw.n, h, c->session_id, 'C', c->next_rx.key, 64);
    derive(kbuf, kw.n, h, c->session_id, 'D', tx.key, 64);
    crypto_wipe(kbuf, sizeof kbuf);

    uint8_t nk = SSH_MSG_NEWKEYS;
    if (w.bad || !frame(c, b, w.n) || !frame(c, &nk, 1)) {
        ssh_disconnect(c, SSH_DISCONNECT_BY_APPLICATION, "no room for the key exchange reply");
        return true;
    }
    c->reply_sent = c->newkeys_sent = true;
    c->tx.cipher = tx;
    crypto_wipe(&tx, sizeof tx);
    if (c->strict) c->tx.seq = 0;
    c->tx.packets_since_kex = 0;
    c->kexinit_sent = false;           /* Data may flow again in this direction. */
    flush_held(c);
    return true;
}

static void handle_newkeys(struct ssh_conn *c)
{
    if (!c->newkeys_sent) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "NEWKEYS before the exchange"); return; }
    c->rx.cipher = c->next_rx;
    crypto_wipe(&c->next_rx, sizeof c->next_rx);
    c->rx.packets_since_kex = 0;
    c->first_kex_done = true;
    c->kexinit_received = c->reply_sent = c->newkeys_sent = false;
    release(c->server, c->kexinit_ours, c->kexinit_ours_len);
    release(c->server, c->kexinit_peer, c->kexinit_peer_len);
    c->kexinit_ours = c->kexinit_peer = NULL;
    c->kexinit_ours_len = c->kexinit_peer_len = 0;
}

/* Input. */

static void unimplemented(struct ssh_conn *c, uint32_t seq)
{
    uint8_t b[5] = { SSH_MSG_UNIMPLEMENTED };
    ssh_put_be32(b + 1, seq);
    ssh_send(c, b, sizeof b);
}

/* False: the packet waits and is processed again later. */
static bool dispatch(struct ssh_conn *c, const uint8_t *payload, size_t len, uint32_t seq)
{
    uint8_t type = payload[0];
    if (c->ignore_next) { c->ignore_next = false; return true; }
    bool in_first_kex = !c->first_kex_done;
    if (in_first_kex && type != SSH_MSG_KEXINIT && type != SSH_MSG_KEX_ECDH_INIT && type != SSH_MSG_NEWKEYS &&
        type != SSH_MSG_DISCONNECT && (c->strict || (type != SSH_MSG_IGNORE && type != SSH_MSG_DEBUG &&
                                                      type != SSH_MSG_UNIMPLEMENTED))) {
        ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "message before the first key exchange ended");
        return true;
    }
    switch (type) {
    case SSH_MSG_DISCONNECT: {
        struct ssh_rd r = { payload + 1, len - 1, false };
        c->reason = ssh_get_u32(&r);
        ssh_log(c, "peer disconnected");
        c->phase = PH_DONE;
        return true;
    }
    case SSH_MSG_IGNORE: case SSH_MSG_DEBUG: case SSH_MSG_UNIMPLEMENTED:
        return true;
    case SSH_MSG_KEXINIT:
        return handle_kexinit(c, payload, len);
    case SSH_MSG_KEX_ECDH_INIT:
        return handle_ecdh_init(c, payload, len);
    case SSH_MSG_NEWKEYS:
        handle_newkeys(c);
        return true;
    case SSH_MSG_SERVICE_REQUEST: {
        struct ssh_rd r = { payload + 1, len - 1, false };
        if (!ssh_get_is(&r, "ssh-userauth")) {
            ssh_disconnect(c, SSH_DISCONNECT_SERVICE_NOT_AVAILABLE, "only ssh-userauth is served");
            return true;
        }
        uint8_t b[64];
        struct ssh_wr w = { b, 0, sizeof b, false };
        ssh_put_u8(&w, SSH_MSG_SERVICE_ACCEPT);
        ssh_put_cstring(&w, "ssh-userauth");
        c->userauth_accepted = true;
        ssh_send(c, b, w.n);
        return true;
    }
    case SSH_MSG_USERAUTH_REQUEST:
        if (!c->userauth_accepted) {
            ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "authentication before the service request");
            return true;
        }
        if (c->authenticated) return true;   /* RFC 4252 5.1: ignored after success. */
        return ssh_userauth(c, payload, len);
    default:
        break;
    }
    if (type >= SSH_MSG_GLOBAL_REQUEST && type <= SSH_MSG_CHANNEL_FAILURE) {
        if (!c->authenticated) {
            ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "connection message before authentication");
            return true;
        }
        struct ssh_rd r = { payload + 1, len - 1, false };
        if (type == SSH_MSG_GLOBAL_REQUEST) return ssh_global_request(c, &r);
        return ssh_channel_message(c, type, &r);
    }
    unimplemented(c, seq);
    return true;
}

/* Reads the version line: up to 255 bytes with CR LF (RFC 4253 4.2). Lines before it that do not start with "SSH-"
 * are skipped. Returns the bytes used. */
static size_t take_version(struct ssh_conn *c, const uint8_t *data, size_t n)
{
    size_t used = 0;
    while (used < n && c->phase == PH_VERSION) {
        uint8_t ch = data[used++];
        if (ch != '\n') {
            if (c->peer_version_len >= sizeof c->peer_version - 1) {
                ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "version line too long");
                break;
            }
            c->peer_version[c->peer_version_len++] = (char)ch;
            continue;
        }
        size_t len = c->peer_version_len;
        if (len && c->peer_version[len - 1] == '\r') len--;
        c->peer_version_len = 0;
        if (len < 4 || memcmp(c->peer_version, "SSH-", 4)) continue;
        if (!(len >= 8 && !memcmp(c->peer_version, "SSH-2.0-", 8)) &&
            !(len >= 9 && !memcmp(c->peer_version, "SSH-1.99-", 9))) {
            ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "protocol version not 2.0");
            break;
        }
        c->peer_version_len = len;
        c->peer_version[len] = 0;
        c->phase = PH_PACKETS;
        if (!send_kexinit(c)) ssh_disconnect(c, SSH_DISCONNECT_BY_APPLICATION, "cannot send KEXINIT");
    }
    return used;
}

/* Processes the packet at the head of the input when it is complete. False when nothing more can be done now. */
static bool process_one(struct ssh_conn *c)
{
    bool sealed = c->rx.cipher.on;
    if (!c->in_plain) {
        if (c->in_len < 4) return false;
        if (!c->in_packet_len) {
            uint32_t len = sealed ? ssh_cipher_length(&c->rx.cipher, c->rx.seq, c->in) : ssh_be32(c->in);
            /* The length excludes itself; the encrypted part (the whole packet when unencrypted) is a whole number
             * of 8-byte blocks, and holds the padding length, at least one payload byte and 4 bytes of padding. */
            const size_t overhead = 4u + (sealed ? SSH_TAG : 0u);
            if (len < 8 || len > c->in_cap - overhead || (sealed ? len : len + 4) % 8) {
                ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "bad packet length");
                return false;
            }
            c->in_packet_len = len;
        }
        size_t total = 4 + c->in_packet_len + (sealed ? SSH_TAG : 0);
        if (c->in_len < total) return false;
        if (sealed && !ssh_cipher_open(&c->rx.cipher, c->rx.seq, c->in, 4 + c->in_packet_len)) {
            ssh_disconnect(c, SSH_DISCONNECT_MAC_ERROR, "packet authentication failed");
            return false;
        }
        c->in_plain = true;
    }
    uint32_t len = c->in_packet_len;
    uint8_t pad = c->in[4];
    if (pad < 4 || (size_t)pad + 2 > len) {
        ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "bad padding length");
        return false;
    }
    /* Replies to one packet are small; leave room for the largest, the key-exchange reply. */
    if (ssh_out_room(c) < 2048) return false;
    uint8_t type = c->in[5];
    if (!dispatch(c, c->in + 5, len - 1 - pad, c->rx.seq)) return false;
    size_t total = 4 + len + (sealed ? SSH_TAG : 0);
    memmove(c->in, c->in + total, c->in_len - total);
    c->in_len -= total;
    c->in_packet_len = 0;
    c->in_plain = false;
    c->rx.seq++;
    c->rx.packets_since_kex++;
    if (type == SSH_MSG_NEWKEYS && c->strict) c->rx.seq = 0;
    return c->phase == PH_PACKETS;
}

size_t ssh_conn_input(struct ssh_conn *c, const uint8_t *data, size_t n, uint64_t now_us)
{
    c->now = now_us;
    size_t used = 0;
    if (c->phase == PH_VERSION) used += take_version(c, data, n);
    while (c->phase == PH_PACKETS) {
        size_t take = c->in_cap - c->in_len;
        if (take > n - used) take = n - used;
        memcpy(c->in + c->in_len, data + used, take);
        c->in_len += take;
        used += take;
        while (c->phase == PH_PACKETS && process_one(c)) {}
        if (!take || used == n) break;
    }
    if (c->phase == PH_DONE) return n;
    return used;
}

uint64_t ssh_conn_poll(struct ssh_conn *c, uint64_t now_us)
{
    c->now = now_us;
    if (c->phase == PH_DONE) return UINT64_MAX;
    while (c->phase == PH_PACKETS && process_one(c)) {}   /* A packet that waited for room or entropy. */
    flush_held(c);
    uint64_t next = UINT64_MAX;
    if (!c->authenticated) {
        uint64_t end = c->opened_us + c->server->config.login_grace_us;
        if (now_us >= end) { ssh_disconnect(c, SSH_DISCONNECT_BY_APPLICATION, "login grace time ended"); return next; }
        next = end;
    }
    if (c->phase == PH_PACKETS && c->first_kex_done && !c->kexinit_sent &&
        (c->tx.packets_since_kex >= REKEY_PACKETS || c->rx.packets_since_kex >= REKEY_PACKETS))
        if (!send_kexinit(c)) ssh_disconnect(c, SSH_DISCONNECT_BY_APPLICATION, "cannot send KEXINIT");
    if (c->phase == PH_PACKETS && c->authenticated) ssh_channels_poll(c, &next);
    return next;
}
