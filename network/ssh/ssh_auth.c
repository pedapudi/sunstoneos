/* Public-key authentication (RFC 4252 7) with ssh-ed25519 keys from an OpenSSH authorized_keys file
 * (docs/designs/ssh.md 6). */
#include "ssh_internal.h"

#include "monocypher.h"
#include "monocypher-ed25519.h"


static int b64_value(uint8_t ch)
{
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

/* Decodes base64 (RFC 4648 4) into out; returns the length, or -1 when the text is not base64 or does not fit. */
long ssh_base64_decode(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    uint32_t acc = 0;
    unsigned bits = 0;
    size_t len = 0, pads = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '=') { pads++; continue; }
        int v = b64_value(in[i]);
        if (v < 0 || pads) return -1;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (len == cap) return -1;
            out[len++] = (uint8_t)(acc >> bits);
        }
    }
    if ((n % 4) != 0 || pads > 2) return -1;
    return (long)len;
}

static bool is_space(uint8_t ch) { return ch == ' ' || ch == '\t'; }

/* True when one line of authorized_keys grants the blob. A line whose first word is not a key type has options, which
 * restrict the key; it grants nothing rather than more than its owner wrote. */
static bool line_grants(struct ssh_conn *c, const uint8_t *p, size_t n, const uint8_t *blob, size_t blob_len)
{
    size_t i = 0;
    while (i < n && is_space(p[i])) i++;
    if (i == n || p[i] == '#') return false;
    size_t type = i;
    while (i < n && !is_space(p[i])) i++;
    size_t type_len = i - type;
    static const char ed[] = "ssh-ed25519";
    bool known = (type_len > 4 && !memcmp(p + type, "ssh-", 4)) || (type_len > 6 && !memcmp(p + type, "ecdsa-", 6)) ||
                 (type_len > 3 && !memcmp(p + type, "sk-", 3));
    if (!known) { ssh_log(c, "authorized_keys: a line with options grants nothing"); return false; }
    if (type_len != sizeof ed - 1 || memcmp(p + type, ed, type_len)) return false;
    while (i < n && is_space(p[i])) i++;
    size_t key = i;
    while (i < n && !is_space(p[i])) i++;
    uint8_t decoded[64];
    long len = ssh_base64_decode(p + key, i - key, decoded, sizeof decoded);
    return len == (long)blob_len && !memcmp(decoded, blob, blob_len);
}

static bool authorized(struct ssh_conn *c, const uint8_t *blob, size_t blob_len)
{
    const struct ssh_env *env = &c->server->env;
    if (!env->authorized_keys) return false;
    uint8_t *data = NULL;
    size_t n = 0;
    enum ssh_keys keys = env->authorized_keys(env->ctx, &data, &n);
    if (keys == SSH_KEYS_NONE || !data) return false;
    bool granted = false;
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && data[i] != '\n') continue;
        size_t end = i;
        if (end > start && data[end - 1] == '\r') end--;
        granted = line_grants(c, data + start, end - start, blob, blob_len);
        if (granted) break;
        start = i + 1;
    }
    if (keys == SSH_KEYS_OWNED) env->release(env->ctx, data, n);
    return granted;
}

/* The key blob of an ssh-ed25519 key: string "ssh-ed25519", string key (32 bytes) (RFC 8709 4). */
const uint8_t *ssh_ed25519_key(const uint8_t *blob, size_t len)
{
    struct ssh_rd r = { blob, len, false };
    if (!ssh_get_is(&r, "ssh-ed25519")) return NULL;
    size_t klen;
    const uint8_t *k = ssh_get_string(&r, &klen);
    return r.bad || klen != 32 || r.n ? NULL : k;
}

static bool failure(struct ssh_conn *c, bool counts)
{
    if (counts && ++c->auth_failures >= c->server->config.max_auth_tries) {
        ssh_disconnect(c, SSH_DISCONNECT_NO_MORE_AUTH_METHODS_AVAILABLE, "too many authentication failures");
        return true;
    }
    uint8_t b[32];
    struct ssh_wr w = { b, 0, sizeof b, false };
    ssh_put_u8(&w, SSH_MSG_USERAUTH_FAILURE);
    ssh_put_cstring(&w, "publickey");
    ssh_put_u8(&w, 0);
    ssh_send(c, b, w.n);
    return true;
}

bool ssh_userauth(struct ssh_conn *c, const uint8_t *payload, size_t len)
{
    struct ssh_rd r = { payload + 1, len - 1, false };
    size_t user_len, service_len, method_len;
    const uint8_t *user = ssh_get_string(&r, &user_len);
    (void)user;
    const uint8_t *service = ssh_get_string(&r, &service_len);
    const uint8_t *method = ssh_get_string(&r, &method_len);
    if (r.bad) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "malformed authentication request"); return true; }
    if (service_len != 14 || memcmp(service, "ssh-connection", 14)) {
        ssh_disconnect(c, SSH_DISCONNECT_SERVICE_NOT_AVAILABLE, "only ssh-connection is served");
        return true;
    }
    if (method_len == 4 && !memcmp(method, "none", 4)) return failure(c, false);
    if (method_len != 9 || memcmp(method, "publickey", 9)) return failure(c, true);
    bool signed_request = ssh_get_bool(&r);
    size_t alg_len, blob_len;
    const uint8_t *alg = ssh_get_string(&r, &alg_len);
    const uint8_t *blob = ssh_get_string(&r, &blob_len);
    size_t signed_end = len - r.n;      /* The signature covers the request up to here. */
    if (r.bad) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "malformed public-key request"); return true; }
    const uint8_t *key = ssh_ed25519_key(blob, blob_len);
    if (alg_len != 11 || memcmp(alg, "ssh-ed25519", 11) || !key || !authorized(c, blob, blob_len))
        return failure(c, true);
    if (!signed_request) {
        /* RFC 4252 7: the key would be accepted; the client then signs. */
        uint8_t b[128];
        struct ssh_wr w = { b, 0, sizeof b, false };
        ssh_put_u8(&w, SSH_MSG_USERAUTH_PK_OK);
        ssh_put_string(&w, alg, alg_len);
        ssh_put_string(&w, blob, blob_len);
        if (!w.bad) ssh_send(c, b, w.n);
        return true;
    }
    size_t sig_len;
    const uint8_t *sig_blob = ssh_get_string(&r, &sig_len);
    struct ssh_rd s = { sig_blob, sig_len, r.bad };
    size_t raw_len;
    bool named = ssh_get_is(&s, "ssh-ed25519");
    const uint8_t *raw = ssh_get_string(&s, &raw_len);
    if (r.bad || r.n || s.bad || !named || raw_len != 64 || s.n) return failure(c, true);
    /* The signed data: string session identifier, then the request's fields up to the signature (RFC 4252 7). */
    struct ssh_wr w = { c->payload, 0, c->payload_cap, false };
    ssh_put_string(&w, c->session_id, 32);
    ssh_put_bytes(&w, payload, signed_end);
    if (w.bad || crypto_ed25519_check(raw, key, w.p, w.n)) return failure(c, true);
    c->authenticated = true;
    char line[96];
    struct ssh_text t;
    ssh_text_init(&t, line, sizeof line);
    ssh_text_str(&t, "authenticated with an ssh-ed25519 key after ");
    ssh_text_u64(&t, c->auth_failures, 0);
    ssh_text_str(&t, " failures");
    ssh_log(c, line);
    uint8_t ok = SSH_MSG_USERAUTH_SUCCESS;
    ssh_send(c, &ok, 1);
    return true;
}
