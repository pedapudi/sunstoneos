#ifndef SUNSTONE_CE_H
#define SUNSTONE_CE_H
/* Hashes, HMACs and AES on the Crypto Engine. The engine's OS owner (apps/os/ce.c), which also keeps the OS entropy
 * reservoir, runs each call as engine tasks between its refills; the calling task sleeps until the call is done. Each
 * call returns 1 done or -1 refused or failed. A failure inside the engine leaves it out of service until the next boot,
 * for these calls and for the reservoir. The buffers stay valid and unchanged, apart from the outputs, until the call
 * returns; input and output may be the same buffer. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* The engine's hash methods: digest bytes 16, 20, 28, 32, 48, 64 and 32. */
enum ss_ce_hash_method { SS_CE_MD5 = 0, SS_CE_SHA1 = 1, SS_CE_SHA224 = 2, SS_CE_SHA256 = 3, SS_CE_SHA384 = 4,
    SS_CE_SHA512 = 5, SS_CE_SM3 = 6 };
#define SS_CE_HMAC_KEY_MAX 1024u
/* The digest of bytes of data, or with key_bytes > 0 its HMAC (RFC 2104) under the key, into digest; digest_bytes must
 * be the method's digest size. */
int ss_ce_hash(unsigned method, const void *key, size_t key_bytes, const void *data, size_t bytes,
    uint8_t *digest, size_t digest_bytes);

enum ss_ce_cipher_mode { SS_CE_ECB = 0, SS_CE_CBC = 1, SS_CE_CTR = 2 };
/* AES with a 16-, 24- or 32-byte key over bytes of input, a nonzero multiple of 16. CBC takes the IV and CTR the
 * initial counter block (incremented as one 128-bit big-endian number) in iv, and leaves there the value that continues
 * the stream: the last ciphertext block for CBC, the next counter for CTR. ECB takes no iv. CTR ignores decrypt. */
int ss_ce_cipher(unsigned mode, unsigned decrypt, const uint8_t *key, size_t key_bytes, uint8_t iv[16],
    const void *input, void *output, size_t bytes);

#ifdef __cplusplus
}
#endif
#endif
