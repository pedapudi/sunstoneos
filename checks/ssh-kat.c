/* Known-answer tests of the SSH server's primitives (docs/designs/ssh.md 10), each against its specification's
 * published vector, and of the random generator's key erasure. */
#include "../network/ssh/ssh_internal.h"

#include "monocypher.h"
#include "monocypher-ed25519.h"

#include <stdio.h>
#include <stdlib.h>

static int failures;

static void hex(const char *s, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        sscanf(s + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static void expect(const char *name, const char *section, const uint8_t *got, const char *want_hex, size_t n)
{
    uint8_t want[128];
    hex(want_hex, want, n);
    bool ok = !memcmp(got, want, n);
    printf("%s %s (%s)\n", ok ? "PASS" : "FAIL", name, section);
    failures += !ok;
}

int main(void)
{
    uint8_t out[64], a[32], b[32];

    storage_digest_bytes("abc", 3, out);
    expect("SHA-256 of \"abc\"", "FIPS 180-4 example, NIST CSRC SHA256.pdf", out,
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32);

    hex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4", a, 32);
    hex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c", b, 32);
    crypto_x25519(out, a, b);
    expect("X25519", "RFC 7748 5.2, first vector", out,
           "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552", 32);

    uint8_t seed[32], secret[64], pub[32];
    hex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", seed, 32);
    crypto_ed25519_key_pair(secret, pub, seed);
    expect("Ed25519 public key", "RFC 8032 7.1, TEST 1", pub,
           "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", 32);
    crypto_ed25519_sign(out, secret, NULL, 0);
    expect("Ed25519 signature", "RFC 8032 7.1, TEST 1", out,
           "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
           64);
    bool valid = !crypto_ed25519_check(out, pub, NULL, 0);
    out[0] ^= 1;
    bool forged = !crypto_ed25519_check(out, pub, NULL, 0);
    printf("%s Ed25519 check accepts the signature and refuses it altered\n", valid && !forged ? "PASS" : "FAIL");
    failures += !(valid && !forged);

    uint8_t key[32] = { 0 }, nonce[8] = { 0 };
    crypto_chacha20_djb(out, NULL, 64, key, nonce, 0);
    expect("ChaCha20 block, zero key and nonce", "RFC 8439 A.1, test vector 1", out,
           "76b8e0ada0f13d90405d6ae55386bd28bdd219b8a08ded1aa836efcc8b770dc7da41597c5157488d7724e03fb8d84a376a43b8f41518a11cc387b669b2ee6586",
           64);

    const char msg[] = "Cryptographic Forum Research Group";
    hex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b", key, 32);
    crypto_poly1305(out, (const uint8_t *)msg, sizeof msg - 1, key);
    expect("Poly1305", "RFC 8439 2.5.2", out, "a8061dc1305136c6c22b8baf0c0127a9", 16);

    /* The generator: output differs between calls, and the key after a call is not the key before it. */
    struct ssh_rng g = { 0 };
    uint8_t s0[32] = { 1 }, k0[32], r1[48], r2[48];
    ssh_rng_mix(&g, s0);
    memcpy(k0, g.key, 32);
    ssh_rng_bytes(&g, r1, sizeof r1);
    ssh_rng_bytes(&g, r2, sizeof r2);
    bool erased = memcmp(k0, g.key, 32) && memcmp(r1, r2, sizeof r1);
    printf("%s generator replaces its key at each call\n", erased ? "PASS" : "FAIL");
    failures += !erased;

    /* mpint encoding (RFC 4251 5 examples): 0x80 needs a zero byte before it; leading zeros are dropped. */
    uint8_t buf[16];
    struct ssh_wr w = { buf, 0, sizeof buf, false };
    const uint8_t v1[] = { 0x00, 0x80 }, v2[] = { 0x09, 0xa3, 0x78, 0xf9, 0xb2, 0xe3, 0x32, 0xa7 };
    ssh_put_mpint(&w, v1, sizeof v1);
    expect("mpint 0x80", "RFC 4251 5", buf, "000000020080", 6);
    w.n = 0;
    ssh_put_mpint(&w, v2, sizeof v2);
    expect("mpint 0x9a378f9b2e332a7", "RFC 4251 5", buf, "0000000809a378f9b2e332a7", 12);

    printf("%s\n", failures ? "FAIL" : "PASS all");
    return failures != 0;
}
