/* Hash_DRBG with SHA-256 (NIST SP 800-90A Rev. 1 section 10.1.1), the generator that the SSH service seeds from the
 * board's entropy sources (docs/designs/ssh.md 5). seedlen is 440 bits for SHA-256 (table 2). */
#include "ssh_drbg.h"
#include "monocypher.h"

#include <string.h>

static void sha256_parts(const void *const *parts, const size_t *lens, unsigned count, uint8_t out[32])
{
    struct storage_digest h;
    storage_digest_init(&h);
    for (unsigned i = 0; i < count; i++)
        if (lens[i]) storage_digest_add(&h, parts[i], lens[i]);
    storage_digest_end(&h, out);
}

/* Hash_df (section 10.3.1) to seedlen bits: Hash(counter || 440 as 32 bits || input) for counter 1 and 2, truncated. */
static void hash_df(const void *const *parts, const size_t *lens, unsigned count, uint8_t out[SSH_DRBG_SEED])
{
    uint8_t block[64];
    const void *all[8];
    size_t all_lens[8];
    uint8_t head[5] = { 1, 0, 0, 0x01, 0xb8 };   /* 440 = 0x1b8 */
    all[0] = head;
    all_lens[0] = 5;
    for (unsigned i = 0; i < count; i++) { all[i + 1] = parts[i]; all_lens[i + 1] = lens[i]; }
    sha256_parts(all, all_lens, count + 1, block);
    head[0] = 2;
    sha256_parts(all, all_lens, count + 1, block + 32);
    memcpy(out, block, SSH_DRBG_SEED);
    crypto_wipe(block, sizeof block);
}

/* a = (a + b) mod 2^440, both big-endian; b may be shorter, aligned to the right. */
static void add_into(uint8_t a[SSH_DRBG_SEED], const uint8_t *b, size_t n)
{
    unsigned carry = 0;
    for (size_t i = 0; i < SSH_DRBG_SEED; i++) {
        size_t ai = SSH_DRBG_SEED - 1 - i;
        unsigned sum = a[ai] + carry + (i < n ? b[n - 1 - i] : 0);
        a[ai] = (uint8_t)sum;
        carry = sum >> 8;
    }
}

static void derive_c(struct ssh_drbg *d)
{
    static const uint8_t zero = 0;
    const void *parts[] = { &zero, d->v };
    const size_t lens[] = { 1, SSH_DRBG_SEED };
    hash_df(parts, lens, 2, d->c);
    d->reseed_counter = 1;
}

void ssh_drbg_instantiate(struct ssh_drbg *d, const uint8_t *entropy, size_t entropy_len, const uint8_t *nonce,
                          size_t nonce_len, const uint8_t *personal, size_t personal_len)
{
    const void *parts[] = { entropy, nonce, personal };
    const size_t lens[] = { entropy_len, nonce_len, personal_len };
    hash_df(parts, lens, 3, d->v);
    derive_c(d);
}

void ssh_drbg_reseed(struct ssh_drbg *d, const uint8_t *entropy, size_t entropy_len, const uint8_t *additional,
                     size_t additional_len)
{
    static const uint8_t one = 1;
    uint8_t v[SSH_DRBG_SEED];
    memcpy(v, d->v, sizeof v);
    const void *parts[] = { &one, v, entropy, additional };
    const size_t lens[] = { 1, SSH_DRBG_SEED, entropy_len, additional_len };
    hash_df(parts, lens, 4, d->v);
    crypto_wipe(v, sizeof v);
    derive_c(d);
}

void ssh_drbg_generate(struct ssh_drbg *d, uint8_t *out, size_t n, const uint8_t *additional, size_t additional_len)
{
    uint8_t w[32];
    if (additional_len) {
        static const uint8_t two = 2;
        const void *parts[] = { &two, d->v, additional };
        const size_t lens[] = { 1, SSH_DRBG_SEED, additional_len };
        sha256_parts(parts, lens, 3, w);
        add_into(d->v, w, 32);
    }
    /* Hashgen (section 10.1.1.4): Hash(data), Hash(data + 1), ... from data = V. */
    uint8_t data[SSH_DRBG_SEED];
    static const uint8_t one = 1;
    memcpy(data, d->v, sizeof data);
    for (size_t at = 0; at < n; at += 32) {
        const void *parts[] = { data };
        const size_t lens[] = { SSH_DRBG_SEED };
        sha256_parts(parts, lens, 1, w);
        memcpy(out + at, w, n - at < 32 ? n - at : 32);
        add_into(data, &one, 1);
    }
    static const uint8_t three = 3;
    const void *parts[] = { &three, d->v };
    const size_t lens[] = { 1, SSH_DRBG_SEED };
    sha256_parts(parts, lens, 2, w);
    add_into(d->v, w, 32);
    add_into(d->v, d->c, SSH_DRBG_SEED);
    uint8_t counter[8];
    for (unsigned i = 0; i < 8; i++) counter[i] = (uint8_t)(d->reseed_counter >> (56 - 8 * i));
    add_into(d->v, counter, 8);
    d->reseed_counter++;
    crypto_wipe(w, sizeof w);
    crypto_wipe(data, sizeof data);
}
