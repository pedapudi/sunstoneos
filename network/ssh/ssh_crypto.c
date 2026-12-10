/* SSH data types, the random generator and the chacha20-poly1305@openssh.com cipher (docs/designs/ssh.md 4, 5). */
#include "ssh_internal.h"

#include "monocypher.h"

uint8_t ssh_get_u8(struct ssh_rd *r)
{
    if (r->bad || r->n < 1) { r->bad = true; return 0; }
    r->n--;
    return *r->p++;
}

uint32_t ssh_get_u32(struct ssh_rd *r)
{
    if (r->bad || r->n < 4) { r->bad = true; return 0; }
    uint32_t v = ssh_be32(r->p);
    r->p += 4; r->n -= 4;
    return v;
}

bool ssh_get_bool(struct ssh_rd *r) { return ssh_get_u8(r) != 0; }

const uint8_t *ssh_get_string(struct ssh_rd *r, size_t *len)
{
    uint32_t n = ssh_get_u32(r);
    if (r->bad || n > r->n) { r->bad = true; *len = 0; return (const uint8_t *)""; }
    const uint8_t *p = r->p;
    r->p += n; r->n -= n; *len = n;
    return p;
}

bool ssh_get_is(struct ssh_rd *r, const char *expected)
{
    size_t n;
    const uint8_t *p = ssh_get_string(r, &n);
    return !r->bad && n == strlen(expected) && !memcmp(p, expected, n);
}

void ssh_put_bytes(struct ssh_wr *w, const void *p, size_t n)
{
    if (w->bad || n > w->cap - w->n) { w->bad = true; return; }
    if (n) memcpy(w->p + w->n, p, n);
    w->n += n;
}

void ssh_put_u8(struct ssh_wr *w, uint8_t v) { ssh_put_bytes(w, &v, 1); }

void ssh_put_u32(struct ssh_wr *w, uint32_t v)
{
    uint8_t b[4];
    ssh_put_be32(b, v);
    ssh_put_bytes(w, b, 4);
}

void ssh_put_string(struct ssh_wr *w, const void *p, size_t n)
{
    ssh_put_u32(w, (uint32_t)n);
    ssh_put_bytes(w, p, n);
}

void ssh_put_cstring(struct ssh_wr *w, const char *s) { ssh_put_string(w, s, strlen(s)); }

void ssh_text_init(struct ssh_text *t, char *buf, size_t cap)
{
    t->p = buf;
    t->cap = cap;
    t->n = 0;
    if (cap) buf[0] = 0;
}
static void text_char(struct ssh_text *t, char ch)
{
    if (t->n + 1 >= t->cap) return;
    t->p[t->n++] = ch;
    t->p[t->n] = 0;
}
void ssh_text_strn(struct ssh_text *t, const char *s, size_t max)
{
    for (size_t i = 0; i < max && s[i]; i++) text_char(t, s[i]);
}
void ssh_text_str(struct ssh_text *t, const char *s) { ssh_text_strn(t, s, SIZE_MAX); }
void ssh_text_u64(struct ssh_text *t, uint64_t v, unsigned width)
{
    char digits[20];
    unsigned n = 0;
    do digits[n++] = (char)('0' + v % 10); while ((v /= 10));
    for (unsigned i = n; i < width; i++) text_char(t, ' ');
    while (n) text_char(t, digits[--n]);
}
void ssh_text_pad(struct ssh_text *t, size_t column)
{
    while (t->n < column && t->n + 1 < t->cap) text_char(t, ' ');
}

/* RFC 4251 5: two's complement, big-endian, no needless leading bytes, and a zero byte before a set high bit. */
void ssh_put_mpint(struct ssh_wr *w, const uint8_t *be, size_t n)
{
    while (n && !*be) { be++; n--; }
    bool pad = n && (*be & 0x80);
    ssh_put_u32(w, (uint32_t)(n + pad));
    if (pad) ssh_put_u8(w, 0);
    ssh_put_bytes(w, be, n);
}

bool ssh_list_has(const uint8_t *list, size_t len, const char *name)
{
    size_t k = strlen(name), start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || list[i] == ',') {
            if (i - start == k && !memcmp(list + start, name, k)) return true;
            start = i + 1;
        }
    }
    return false;
}

void ssh_sha256_string(struct storage_digest *d, const void *p, size_t n)
{
    uint8_t b[4];
    ssh_put_be32(b, (uint32_t)n);
    storage_digest_add(d, b, 4);
    storage_digest_add(d, p, n);
}

/* Fast key erasure: each call takes a fresh keystream under the current key, whose first 32 bytes become the next key
 * and the rest the output, so the key that produced earlier output no longer exists. */
static const uint8_t zero_nonce[8];

void ssh_rng_bytes(struct ssh_rng *g, void *out, size_t n)
{
    uint8_t *o = out;
    while (n) {
        uint8_t block[256];
        size_t take = n < sizeof block - 32 ? n : sizeof block - 32;
        crypto_chacha20_djb(block, NULL, 32 + take, g->key, zero_nonce, 0);
        memcpy(g->key, block, 32);
        memcpy(o, block + 32, take);
        crypto_wipe(block, sizeof block);
        o += take; n -= take;
    }
}

/* The new key is the keystream of (old key XOR seed), so the result is as unpredictable as either input. */
void ssh_rng_mix(struct ssh_rng *g, const uint8_t seed[32])
{
    uint8_t k[32];
    for (unsigned i = 0; i < 32; i++) k[i] = g->key[i] ^ seed[i];
    crypto_chacha20_djb(g->key, NULL, 32, k, zero_nonce, 0);
    crypto_wipe(k, sizeof k);
    g->seeded = true;
}

/* The nonce is the packet sequence number, big-endian in 8 bytes, as OpenSSH's chachapoly.c builds it. */
static void nonce_of(uint8_t nonce[8], uint32_t seq)
{
    memset(nonce, 0, 4);
    ssh_put_be32(nonce + 4, seq);
}

uint32_t ssh_cipher_length(const struct ssh_cipher *k, uint32_t seq, const uint8_t in[4])
{
    uint8_t nonce[8], out[4];
    nonce_of(nonce, seq);
    crypto_chacha20_djb(out, in, 4, k->key + 32, nonce, 0);
    return ssh_be32(out);
}

static void poly_key(const struct ssh_cipher *k, const uint8_t nonce[8], uint8_t key[32])
{
    crypto_chacha20_djb(key, NULL, 32, k->key, nonce, 0);
}

void ssh_cipher_seal(const struct ssh_cipher *k, uint32_t seq, uint8_t *packet, size_t len)
{
    uint8_t nonce[8], pk[32];
    nonce_of(nonce, seq);
    crypto_chacha20_djb(packet, packet, 4, k->key + 32, nonce, 0);
    crypto_chacha20_djb(packet + 4, packet + 4, len - 4, k->key, nonce, 1);
    poly_key(k, nonce, pk);
    crypto_poly1305(packet + len, packet, len, pk);
    crypto_wipe(pk, sizeof pk);
}

bool ssh_cipher_open(const struct ssh_cipher *k, uint32_t seq, uint8_t *packet, size_t len)
{
    uint8_t nonce[8], pk[32], tag[16];
    nonce_of(nonce, seq);
    poly_key(k, nonce, pk);
    crypto_poly1305(tag, packet, len, pk);
    crypto_wipe(pk, sizeof pk);
    if (crypto_verify16(tag, packet + len)) return false;
    crypto_chacha20_djb(packet + 4, packet + 4, len - 4, k->key, nonce, 1);
    return true;
}
