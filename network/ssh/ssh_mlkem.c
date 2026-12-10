/* ML-KEM-768 encapsulation (FIPS 203) for the hybrid key exchange mlkem768x25519-sha256. The implementation is
 * Cryspen's libcrux, C extracted from formally verified Rust, in the single header that OpenSSH 10.2p1 ships and uses
 * for the same exchange (third_party/libcrux-mlkem768, MIT licence beside it). The header includes nothing and calls
 * only memcpy, memset and memcmp; the four OpenSSH names it expects are defined below. The server only encapsulates:
 * the client's encapsulation key comes in its key exchange init, the ciphertext goes back in the reply. */
#include "ssh_internal.h"
#include "monocypher.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the byte-order conversions below assume a little-endian target"
#endif
/* The header expects OpenSSH's fatal_f and the <endian.h> conversions. Its fatal paths are the stubs of the NEON
 * variant, which the portable functions never call; reaching one is a defect, so it traps. */
static _Noreturn void mlkem_fatal(void) { __builtin_trap(); }
#define fatal_f(...) mlkem_fatal()
#define htole64(x) (x)
#define le64toh(x) (x)
#define le32toh(x) (x)
/* The header's generated code leaves parameters unused (the NEON stubs' among them). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "libcrux_mlkem768_sha3.h"
#pragma GCC diagnostic pop

_Static_assert(sizeof(libcrux_ml_kem_types_MlKemPublicKey_15) == SSH_MLKEM768_PUBLIC, "ML-KEM-768 public key size");

bool ssh_mlkem768_encapsulate(const uint8_t pk[SSH_MLKEM768_PUBLIC], const uint8_t random[32],
                              uint8_t ct[SSH_MLKEM768_CIPHERTEXT], uint8_t shared[32])
{
    libcrux_ml_kem_types_MlKemPublicKey_15 pub;
    memcpy(pub.value, pk, sizeof pub.value);
    /* FIPS 203 7.2: the encapsulation key's modulus check. */
    if (!libcrux_ml_kem_mlkem768_portable_validate_public_key(&pub)) return false;
    uint8_t r[32];
    memcpy(r, random, sizeof r);
    tuple_3c e = libcrux_ml_kem_mlkem768_portable_encapsulate(&pub, r);
    _Static_assert(sizeof e.fst.value == SSH_MLKEM768_CIPHERTEXT && sizeof e.snd == 32, "ML-KEM-768 output sizes");
    memcpy(ct, e.fst.value, sizeof e.fst.value);
    memcpy(shared, e.snd, sizeof e.snd);
    crypto_wipe(&e, sizeof e);
    crypto_wipe(r, sizeof r);
    return true;
}
