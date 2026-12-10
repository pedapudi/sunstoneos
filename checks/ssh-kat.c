/* Known-answer tests of the SSH server's primitives (docs/designs/ssh.md 10), each against its specification's
 * published vector, and of the random generator's key erasure. */
#include "../network/ssh/ssh_internal.h"
#include "../network/ssh/ssh_drbg.h"

#include "monocypher.h"
#include "monocypher-ed25519.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

/* One NIST CAVP Hash_DRBG test (drbgtestvectors.zip, drbgvectors_pr_false/Hash_DRBG.rsp, [SHA-256], no prediction
 * resistance): instantiate, reseed, generate twice with the additional inputs; the second output is the answer. */
static void hex(const char *s, uint8_t *out, size_t n);
static void drbg_case(const char *name, const char *entropy, const char *nonce, const char *reseed,
                      const char *reseed_add, const char *add1, const char *add2, const char *want)
{
    uint8_t e[32], no[16], r[32], ra[32], a1[32], a2[32], out[128], w[128];
    size_t alen = strlen(add1) / 2;
    hex(entropy, e, 32); hex(nonce, no, 16); hex(reseed, r, 32);
    hex(reseed_add, ra, alen); hex(add1, a1, alen); hex(add2, a2, alen); hex(want, w, 128);
    struct ssh_drbg d;
    ssh_drbg_instantiate(&d, e, 32, no, 16, NULL, 0);
    ssh_drbg_reseed(&d, r, 32, ra, alen);
    ssh_drbg_generate(&d, out, 128, a1, alen);
    ssh_drbg_generate(&d, out, 128, a2, alen);
    bool ok = !memcmp(out, w, 128);
    printf("%s Hash_DRBG SHA-256, %s (NIST CAVP Hash_DRBG.rsp, COUNT 0)\n", ok ? "PASS" : "FAIL", name);
    failures += !ok;
}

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

static bool read_exact(const char *path, uint8_t *out, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t got = fread(out, 1, n, f);
    int extra = fgetc(f);
    fclose(f);
    return got == n && extra == EOF;
}

/* ssh-kat --mlkem EK RANDOM OUT: the engine's ML-KEM-768 encapsulation of the 1,184-byte encapsulation key EK with the
 * 32 bytes of RANDOM, written to OUT as the ciphertext followed by the shared secret; exit status 2 when the key fails
 * the modulus check. checks/ssh.py decapsulates OUT with OpenSSL, an independent implementation. */
static int mlkem(char **argv)
{
    uint8_t ek[SSH_MLKEM768_PUBLIC], random[32], out[SSH_MLKEM768_CIPHERTEXT + 32];
    if (!read_exact(argv[0], ek, sizeof ek) || !read_exact(argv[1], random, sizeof random)) return 1;
    if (!ssh_mlkem768_encapsulate(ek, random, out, out + SSH_MLKEM768_CIPHERTEXT)) return 2;
    FILE *f = fopen(argv[2], "wb");
    if (!f || fwrite(out, 1, sizeof out, f) != sizeof out) return 1;
    return fclose(f) ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "--mlkem")) return mlkem(argv + 2);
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

    drbg_case("no additional input", "63363377e41e86468deb0ab4a8ed683f6a134e47e014c700454e81e95358a569",
              "808aa38f2a72a62359915a9f8a04ca68", "e62b8a8ee8f141b6980566e3bfe3c04903dad4ac2cdf9f2280010a6739bc83d3",
              "", "", "",
              "04eec63bb231df2c630a1afbe724949d005a587851e1aa795e477347c8b056621c18bddcdd8d99fc5fc2b92053d8cfacfb0bb8831205"
              "fad1ddd6c071318a6018f03b73f5ede4d4d071f9de03fd7aea105d9299b8af99aa075bdb4db9aa28c18d174b56ee2a014d098896ff22"
              "82c955a81969e069fa8ce007a180183a07dfae17");
    drbg_case("256-bit additional input", "9cfb7ad03be487a3b42be06e9ae44f283c2b1458cec801da2ae6532fcb56cc4c",
              "a20765538e8db31295747ec922c13a69", "96bc8014f90ebdf690db0e171b59cc46c75e2e9b8e1dc699c65c03ceb2f4d7dc",
              "6fea0894052dab3c44d503950c7c72bd7b87de87cb81d3bb51c32a62f742286d",
              "d3467c78563b74c13db7af36c2a964820f2a9b1b167474906508fdac9b2049a6",
              "5840a11cc9ebf77b963854726a826370ffdb2fc2b3d8479e1df5dcfa3dddd10b",
              "71c1154a2a7a3552413970bf698aa02f14f8ea95e861f801f463be27868b1b14b1b4babd9eba5915a6414ab1104c8979b1918f3094"
              "925aeab0d07d2037e613b63cbd4f79d9f95c84b47ed9b77230a57515c211f48f4af6f5edb2c308b33905db308cf88f552c8912c49b"
              "34e66c026e67b302ca65b187928a1aba9a49edbfe190");

    printf("%s\n", failures ? "FAIL" : "PASS all");
    return failures != 0;
}
