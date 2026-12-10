/* Hash_DRBG with SHA-256 (NIST SP 800-90A Rev. 1 section 10.1.1). No OS dependency. The SSH service seeds it from
 * the board's entropy sources and draws the engine's entropy from it (docs/designs/ssh.md 5). The caller reseeds
 * long before the specification's limit of 2^48 requests. */
#ifndef SUNSTONE_SSH_DRBG_H
#define SUNSTONE_SSH_DRBG_H

#include "a733_storage_digest.h"

#include <stddef.h>
#include <stdint.h>

#define SSH_DRBG_SEED 55u    /* seedlen, 440 bits */

struct ssh_drbg {
    uint8_t v[SSH_DRBG_SEED], c[SSH_DRBG_SEED];
    uint64_t reseed_counter;
};

void ssh_drbg_instantiate(struct ssh_drbg *d, const uint8_t *entropy, size_t entropy_len, const uint8_t *nonce,
                          size_t nonce_len, const uint8_t *personal, size_t personal_len);
void ssh_drbg_reseed(struct ssh_drbg *d, const uint8_t *entropy, size_t entropy_len, const uint8_t *additional,
                     size_t additional_len);
void ssh_drbg_generate(struct ssh_drbg *d, uint8_t *out, size_t n, const uint8_t *additional, size_t additional_len);

#endif
