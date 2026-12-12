/* Provisioned SSH identity stored on the FAT32 volume (docs/designs/ssh.md, sections 5 and 6). */
#include "ssh_files.h"
#include "ssh_internal.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"

#include <errno.h>

static int load_file(struct ssh_files *f, const char *path, uint8_t **data, size_t *bytes)
{
    struct ss_stat st;
    int rc = ss_stat(f->volume, path, &st);
    if (rc < 0) return rc;
    if (st.is_directory || !st.size || st.size > PTRDIFF_MAX) return -EINVAL;
    const size_t size = (size_t)st.size;
    uint8_t *p = SS_STACK_CALL(ssh_env.alloc, f->env->alloc)(f->env->ctx, size);
    if (!p) return -ENOMEM;
    /* The security metadata has its own read cursor on the same mounted volume. Clients may hold every
     * public file descriptor during a transfer. */
    struct fwr_cursor cursor = {0};
    size_t got = 0;
    if (fwr_read_cursor(f->volume->volume, &cursor, path, 0, p, size, &got) || got != size) {
        crypto_wipe(p, size);
        SS_STACK_CALL(ssh_env.release, f->env->release)(f->env->ctx, p, size);
        return -EIO;
    }
    *data = p;
    *bytes = size;
    return 0;
}

static bool line_end(uint8_t c) { return c == '\r' || c == '\n'; }

/* Strip the OpenSSH armor in place before decoding the base64 body. */
static long unarmor(uint8_t *p, size_t n)
{
    static const char begin[] = "-----BEGIN OPENSSH PRIVATE KEY-----";
    static const char end[] = "-----END OPENSSH PRIVATE KEY-----";
    const size_t first = sizeof begin - 1u, last = sizeof end - 1u;
    while (n && line_end(p[n - 1u])) --n;
    if (n <= first + last + 2u || memcmp(p, begin, first) || !line_end(p[first]) ||
        memcmp(p + n - last, end, last) || !line_end(p[n - last - 1u])) return -1;
    size_t body = 0;
    for (size_t i = first + 1u; i < n - last; ++i)
        if (!line_end(p[i])) p[body++] = p[i];
    return ssh_base64_decode(p, body, p, body);
}

static bool private_seed(const uint8_t *p, size_t n, uint8_t seed[32], uint8_t pub[32])
{
    /* OpenSSH PROTOCOL.key, one unencrypted key. The magic includes its terminating NUL. */
    static const char magic[] = "openssh-key-v1";
    if (n < sizeof magic || memcmp(p, magic, sizeof magic)) return false;
    struct ssh_rd r = {p + sizeof magic, n - sizeof magic, false};
    if (!ssh_get_is(&r, "none") || !ssh_get_is(&r, "none") || !ssh_get_is(&r, "") || ssh_get_u32(&r) != 1u)
        return false;
    size_t public_bytes, private_bytes;
    const uint8_t *public_blob = ssh_get_string(&r, &public_bytes);
    const uint8_t *private_blob = ssh_get_string(&r, &private_bytes);
    if (r.bad || r.n || private_bytes % 8u) return false;
    const uint8_t *outside = ssh_ed25519_key(public_blob, public_bytes);
    if (!outside) return false;

    struct ssh_rd k = {private_blob, private_bytes, false};
    const uint32_t check = ssh_get_u32(&k);
    if (ssh_get_u32(&k) != check || !ssh_get_is(&k, "ssh-ed25519")) return false;
    size_t pub_bytes, secret_bytes, comment_bytes;
    const uint8_t *inside = ssh_get_string(&k, &pub_bytes);
    const uint8_t *secret = ssh_get_string(&k, &secret_bytes);
    (void)ssh_get_string(&k, &comment_bytes);
    if (k.bad || pub_bytes != 32u || secret_bytes != 64u || k.n >= 8u ||
        memcmp(outside, inside, 32u) || memcmp(outside, secret + 32u, 32u)) return false;
    for (size_t i = 0; i < k.n; ++i)
        if (k.p[i] != i + 1u) return false;

    uint8_t copy[32], expanded[64];
    memcpy(copy, secret, sizeof copy);
    crypto_ed25519_key_pair(expanded, pub, copy);
    crypto_wipe(expanded, sizeof expanded);
    if (memcmp(pub, outside, 32u)) return false;
    memcpy(seed, secret, 32u);
    return true;
}

static bool public_matches(const uint8_t *p, size_t n, const uint8_t pub[32])
{
    static const char prefix[] = "ssh-ed25519 ";
    const size_t start = sizeof prefix - 1u;
    if (n <= start || memcmp(p, prefix, start)) return false;
    size_t end = start;
    while (end < n && p[end] != ' ' && p[end] != '\t' && !line_end(p[end])) ++end;
    uint8_t decoded[4u + 11u + 4u + 32u];
    const long got = ssh_base64_decode(p + start, end - start, decoded, sizeof decoded);
    const uint8_t *key = got >= 0 ? ssh_ed25519_key(decoded, (size_t)got) : NULL;
    return key && !memcmp(key, pub, 32u);
}

static int legacy_identity(struct ssh_files *f, uint8_t seed[32])
{
    uint8_t *raw, pub[32];
    size_t n;
    int rc = load_file(f, "/ssh/host_ed25519", &raw, &n);
    struct fwr_volume *volume = f->volume->volume;
    crypto_wipe(volume->cfg.cluster_buffer, volume->csize);
    if (rc < 0) return rc;
    const long decoded = unarmor(raw, n);
    const bool valid = decoded > 0 && private_seed(raw, (size_t)decoded, seed, pub);
    crypto_wipe(raw, n);
    SS_STACK_CALL(ssh_env.release, f->env->release)(f->env->ctx, raw, n);
    if (!valid) return -EINVAL;
    rc = load_file(f, "/ssh/host_ed25519.pub", &raw, &n);
    if (!rc) {
        if (!public_matches(raw, n, pub)) rc = -EINVAL;
        SS_STACK_CALL(ssh_env.release, f->env->release)(f->env->ctx, raw, n);
    }
    if (rc < 0) {
        crypto_wipe(seed, 32u);
        return rc;
    }
    return 0;
}

static int directory(struct ssh_files *f, const char *path, uint32_t *cluster)
{
    struct ss_dir dir;
    int rc = ss_opendir(f->volume, path, &dir);
    if (rc == -ENOENT) return 0;
    if (rc < 0) return rc;
    if (dir.position.first == f->volume->volume->root) return -EINVAL;
    *cluster = dir.position.first;
    return 0;
}

static int card_seed(struct ssh_files *f, bool writable, uint8_t seed[32])
{
    static const char path[] = "/sunstone/ssh/host_key";
    static const char temp[] = "/sunstone/ssh/host_key.tmp";
    struct ss_stat st;
    int rc = ss_stat(f->volume, path, &st);
    if (!rc) {
        if (st.is_directory || st.size != 32) return -EINVAL;
        struct fwr_cursor cursor = {0};
        size_t n = 0;
        return !fwr_read_cursor(f->volume->volume, &cursor, path, 0, seed, 32, &n) && n == 32 ? 0 : -EIO;
    }
    if (rc != -ENOENT) return rc;
    if (!writable) return -EROFS;
    if (!f->env->entropy ||
        SS_STACK_CALL(ssh_env.entropy, f->env->entropy)(f->env->ctx, seed) != 1) return -EIO;
    int fd = ss_open(f->volume, temp, SS_O_CREAT | SS_O_WRONLY | SS_O_TRUNC);
    if (fd < 0) return fd;
    ssize_t written = ss_write(f->volume, fd, seed, 32);
    rc = ss_close(f->volume, fd); /* close flushes the file before rename publishes it */
    if (written != 32) return written < 0 ? (int)written : -EIO;
    return rc < 0 ? rc : ss_rename(f->volume, temp, path);
}

int ssh_files_find_identity(struct ssh_files *f)
{
    int rc = directory(f, "/ssh", &f->legacy_dir);
    if (!rc) rc = directory(f, "/sunstone", &f->config_dir);
    if (!rc && f->config_dir) rc = directory(f, "/sunstone/ssh", &f->identity_dir);
    return rc;
}

int ssh_files_identity(struct ssh_files *f, uint8_t seed[32], bool writable)
{
    int rc;
    if (!f->identity_dir && f->legacy_dir) return legacy_identity(f, seed);
    if (!f->identity_dir) {
        if (!writable) return -EROFS;
        if (!f->config_dir) {
            rc = ss_mkdir(f->volume, "/sunstone");
            if (rc < 0) return rc;
            if ((rc = directory(f, "/sunstone", &f->config_dir)) < 0) return rc;
        }
        if ((rc = ss_mkdir(f->volume, "/sunstone/ssh")) < 0 ||
            (rc = directory(f, "/sunstone/ssh", &f->identity_dir)) < 0) return rc;
    }
    rc = card_seed(f, writable, seed);
    struct fwr_volume *v = f->volume->volume;
    crypto_wipe(v->cfg.cluster_buffer, v->csize);
    /* At startup no request owns a file. The first writer used the first pool buffer. */
    if (f->volume->pool_buffers) crypto_wipe(f->volume->pool, 32);
    if (rc < 0) crypto_wipe(seed, 32);
    return rc;
}

void ssh_files_forget_keys(struct ssh_files *f)
{
    if (!f->login_keys) return;
    SS_STACK_CALL(ssh_env.release, f->env->release)(f->env->ctx, f->login_keys, f->login_keys_bytes);
    f->login_keys = NULL;
    f->login_keys_bytes = 0;
}

int ssh_files_login_keys(struct ssh_files *f, const uint8_t **keys, size_t *bytes)
{
    ssh_files_forget_keys(f);
    const char *path = f->identity_dir ? "/sunstone/ssh/authorized_keys" : "/ssh/authorized_keys";
    if (load_file(f, path, &f->login_keys, &f->login_keys_bytes) < 0) return 0;
    *keys = f->login_keys;
    *bytes = f->login_keys_bytes;
    return 1;
}
