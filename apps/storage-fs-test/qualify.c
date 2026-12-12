#include "qualify.h"
#include <sunstone_stack_callbacks.h>
#include <errno.h>
#include <string.h>

/* --- the data: a stream that any byte of can be computed from its seed and offset ------------------------------------------ */
static uint64_t mix(uint64_t x)
{
    x ^= x >> 30; x *= UINT64_C(0xbf58476d1ce4e5b9); x ^= x >> 27; x *= UINT64_C(0x94d049bb133111eb); x ^= x >> 31;
    return x;
}
/* Byte i of stream `seed` is byte (i mod 8) of mix((i / 8) + seed * 0x9e3779b97f4a7c15), little-endian (host.py:stream_bytes). */
void sfq_fill(uint8_t *out, uint64_t seed, uint64_t offset, size_t n)
{
    for (size_t k = 0; k < n;) {
        uint64_t pos = offset + k, w = mix((pos >> 3) + seed * UINT64_C(0x9e3779b97f4a7c15));
        for (unsigned sh = (unsigned)(pos & 7); sh < 8 && k < n; ++sh) out[k++] = (uint8_t)(w >> (8 * sh));
    }
}

/* --- SHA-256 (FIPS 180-4) --------------------------------------------------------------------------------------------------- */
static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
struct sha { uint32_t h[8]; uint64_t bytes; uint8_t block[64]; };
static void compress(uint32_t h[8], const uint8_t m[64])
{
    uint32_t w[64];
    for (unsigned i = 0; i < 16; ++i) w[i] = (uint32_t)m[4 * i] << 24 | (uint32_t)m[4 * i + 1] << 16 | (uint32_t)m[4 * i + 2] << 8 | m[4 * i + 3];
    for (unsigned i = 16; i < 64; ++i) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
static void sha_init(struct sha *s)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof iv); s->bytes = 0;
}
static void sha_add(struct sha *s, const uint8_t *p, size_t n)
{
    size_t fill = (size_t)(s->bytes & 63);
    s->bytes += n;
    if (fill) {
        size_t take = 64 - fill < n ? 64 - fill : n;
        memcpy(s->block + fill, p, take); p += take; n -= take;
        if (fill + take < 64) return;
        compress(s->h, s->block);
    }
    for (; n >= 64; p += 64, n -= 64) compress(s->h, p);
    memcpy(s->block, p, n);
}
static void sha_end(struct sha *s, uint8_t out[32])
{
    uint64_t bits = s->bytes * 8;
    uint8_t pad[72] = {0x80};
    size_t fill = (size_t)(s->bytes & 63), padlen = (fill < 56 ? 56 : 120) - fill;
    for (unsigned i = 0; i < 8; ++i) pad[padlen + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_add(s, pad, padlen + 8);
    for (unsigned i = 0; i < 8; ++i) { out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16); out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i]; }
}
void sfq_sha256(const uint8_t *data, size_t n, uint8_t out[32]) { struct sha s; sha_init(&s); sha_add(&s, data, n); sha_end(&s, out); }

/* --- helpers ----------------------------------------------------------------------------------------------------------------- */
#define SEED_FUNC 0x46u          /* the functional file */
#define SEED_REPL 0x52u          /* the file that replaces it */
#define SEED_RATE 0x54u          /* a throughput file (plus the step index) */
#define SEED_CUT 0x43u           /* the file of the power-loss test */
static const size_t FIRST_PIECES[] = {1, 511, 512, 513, 4096, 65536, 100003, 1048576, 1048583};   /* odd sizes and an unaligned total: 3,531,258 bytes in all */
static const size_t SECOND_PIECES[] = {777, 3, 262144, 1000003};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define REPL_BYTES 100000u

static void tick(struct sfq_env *e)
{
    void (*progress)(void) = SS_STACK_LOAD(sfq_env.progress, e->progress);
    if (progress) progress();
}

static uint64_t ticks(struct sfq_env *e)
{
    return SS_STACK_LOAD(sfq_env.ticks, e->ticks)();
}
static size_t half(const struct sfq_env *e) { return e->buffer_bytes / 2; }
static uint8_t *src(struct sfq_env *e) { return e->buffer; }
static uint8_t *dst(struct sfq_env *e) { return e->buffer + half(e); }

/* A failing step of the functional pass: the first one is kept. rc is a negated errno value. */
#define FAIL(step, rc) do { r->func_step = (step); r->func_errno = (uint64_t)(rc < 0 ? -(int64_t)(rc) : (int64_t)(rc)); return; } while (0)
#define NEED(step, call) do { long rc_ = (long)(call); if (rc_ < 0) FAIL(step, rc_); } while (0)
#define EXPECT(step, cond) do { if (!(cond)) FAIL(step, 0); } while (0)

static int write_all(struct sfq_env *e, int fd, uint64_t seed, uint64_t offset, size_t n)
{
    sfq_fill(src(e), seed, offset, n);
    ssize_t w = ss_write(e->fs, fd, src(e), n);
    tick(e);
    return w < 0 ? (int)w : w == (ssize_t)n ? 0 : -EIO;
}

/* Reads the whole file, hashes what it read and counts the bytes that differ from the stream. When requested, records the
 * time spent reading data, excluding verification and the EOF check. */
static int read_check_sized(struct sfq_env *e, const char *path, uint64_t seed, uint64_t *size, uint8_t hash[32],
                            uint64_t *mismatches, uint64_t *first, size_t request, uint64_t *read_ticks)
{
    int fd = ss_open(e->fs, path, SS_O_RDONLY);
    if (fd < 0) return fd;
    struct sha s; sha_init(&s);
    uint64_t off = 0, bad = 0;
    for (;;) {
        uint64_t t0 = read_ticks ? ticks(e) : 0;
        ssize_t got = ss_read(e->fs, fd, dst(e), request);
        if (got < 0) { (void)ss_close(e->fs, fd); return (int)got; }
        if (!got) break;
        if (read_ticks) *read_ticks += ticks(e) - t0;
        sha_add(&s, dst(e), (size_t)got);
        sfq_fill(src(e), seed, off, (size_t)got);
        if (memcmp(src(e), dst(e), (size_t)got))
            for (ssize_t i = 0; i < got; ++i) if (src(e)[i] != dst(e)[i]) { if (!bad++ && first) *first = off + (uint64_t)i; }
        off += (uint64_t)got;
        tick(e);
    }
    sha_end(&s, hash);
    if (size) *size = off;
    if (mismatches) *mismatches += bad;
    return ss_close(e->fs, fd);
}

static int read_check(struct sfq_env *e, const char *path, uint64_t seed, uint64_t *size, uint8_t hash[32], uint64_t *mismatches, uint64_t *first)
{ return read_check_sized(e, path, seed, size, hash, mismatches, first, 65536, NULL); }

static int size_is(struct sfq_env *e, const char *path, uint64_t want)
{
    struct ss_stat st;
    return ss_stat(e->fs, path, &st) == 0 && !st.is_directory && st.size == want;
}
static int gone(struct sfq_env *e, const char *path) { struct ss_stat st; return ss_stat(e->fs, path, &st) == -ENOENT; }
static int remount(struct sfq_env *e)
{
    int (*mount)(void *) = SS_STACK_LOAD(sfq_env.remount, e->remount);
    return mount ? mount(e->remount_context) : 0;
}

void sfq_functional(struct sfq_env *e, struct sfq_result *r)
{
    static const char tmp[] = SFQ_DIR "/func.tmp", bin[] = SFQ_DIR "/func.bin", repl[] = SFQ_DIR "/repl.new";
    uint64_t t1 = 0, t2 = 0, size, mism = 0, first;
    uint8_t hash[32];
    for (unsigned i = 0; i < COUNT(FIRST_PIECES); ++i) t1 += FIRST_PIECES[i];
    for (unsigned i = 0; i < COUNT(SECOND_PIECES); ++i) t2 += SECOND_PIECES[i];
    int rc = ss_mkdir(e->fs, SFQ_DIR);
    if (rc && rc != -EEXIST) FAIL(1, rc);
    const char *old[] = {tmp, bin, repl};                             /* the files of an earlier, interrupted pass */
    for (unsigned i = 0; i < 3; ++i) { rc = ss_unlink(e->fs, old[i]); if (rc && rc != -ENOENT) FAIL(2, rc); }

    /* create, write in odd pieces, fsync, close */
    int fd = ss_open(e->fs, tmp, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    NEED(3, fd);
    uint64_t off = 0;
    for (unsigned i = 0; i < COUNT(FIRST_PIECES); ++i) { NEED(3, write_all(e, fd, SEED_FUNC, off, FIRST_PIECES[i])); off += FIRST_PIECES[i]; }
    NEED(3, ss_fsync(e->fs, fd));
    struct ss_stat st;
    NEED(3, ss_fstat(e->fs, fd, &st));
    EXPECT(3, st.size == t1);
    NEED(3, ss_close(e->fs, fd));
    EXPECT(4, ss_open(e->fs, tmp, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL) == -EEXIST);          /* exclusive create refuses an existing file */
    EXPECT(4, size_is(e, tmp, t1));

    /* reopen for append, write more, fsync, close */
    fd = ss_open(e->fs, tmp, SS_O_WRONLY | SS_O_APPEND);
    NEED(5, fd);
    for (unsigned i = 0; i < COUNT(SECOND_PIECES); ++i) { NEED(5, write_all(e, fd, SEED_FUNC, off, SECOND_PIECES[i])); off += SECOND_PIECES[i]; }
    NEED(5, ss_fsync(e->fs, fd));
    NEED(5, ss_close(e->fs, fd));
    EXPECT(5, off == t1 + t2 && size_is(e, tmp, off));
    r->func_bytes = off;

    /* read back by hash, then through seeks */
    NEED(6, read_check(e, tmp, SEED_FUNC, &size, r->func_hash, &mism, &first));
    EXPECT(6, size == off && !mism);
    fd = ss_open(e->fs, tmp, SS_O_RDONLY);
    NEED(7, fd);
    EXPECT(7, ss_lseek(e->fs, fd, 1000, SS_SEEK_SET) == 1000);
    EXPECT(7, ss_read(e->fs, fd, dst(e), 5000) == 5000);
    sfq_fill(src(e), SEED_FUNC, 1000, 5000);
    EXPECT(7, !memcmp(src(e), dst(e), 5000));
    EXPECT(7, ss_lseek(e->fs, fd, 0, SS_SEEK_END) == (int64_t)off);
    EXPECT(7, ss_read(e->fs, fd, dst(e), 10) == 0);
    NEED(7, ss_close(e->fs, fd));

    /* unmount and mount again: the file is as it was */
    if (e->remount) {
        NEED(8, remount(e));
        r->func_remounts++;
        EXPECT(8, size_is(e, tmp, off));
        NEED(8, read_check(e, tmp, SEED_FUNC, &size, hash, &mism, &first));
        EXPECT(8, size == off && !mism && !memcmp(hash, r->func_hash, 32));
    }

    /* rename to a new name */
    NEED(9, ss_rename(e->fs, tmp, bin));
    EXPECT(9, gone(e, tmp) && size_is(e, bin, off));
    NEED(9, read_check(e, bin, SEED_FUNC, &size, hash, &mism, &first));
    EXPECT(9, size == off && !mism && !memcmp(hash, r->func_hash, 32));

    /* rename over an existing file replaces it */
    fd = ss_open(e->fs, repl, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    NEED(10, fd);
    NEED(10, write_all(e, fd, SEED_REPL, 0, REPL_BYTES));
    NEED(10, ss_fsync(e->fs, fd));
    NEED(10, ss_close(e->fs, fd));
    NEED(10, ss_rename(e->fs, repl, bin));
    EXPECT(10, gone(e, repl) && size_is(e, bin, REPL_BYTES));
    mism = 0;
    NEED(10, read_check(e, bin, SEED_REPL, &size, r->func_repl_hash, &mism, &first));
    EXPECT(10, size == REPL_BYTES && !mism);
    r->func_repl_bytes = REPL_BYTES;
    if (e->remount) {
        NEED(11, remount(e));
        r->func_remounts++;
        EXPECT(11, size_is(e, bin, REPL_BYTES));
        NEED(11, read_check(e, bin, SEED_REPL, &size, hash, &mism, &first));
        EXPECT(11, !mism && !memcmp(hash, r->func_repl_hash, 32));
    }

    /* delete */
    NEED(12, ss_unlink(e->fs, bin));
    EXPECT(12, gone(e, bin));
    EXPECT(12, ss_unlink(e->fs, bin) == -ENOENT);
    EXPECT(13, ss_open(e->fs, bin, SS_O_RDONLY) == -ENOENT);
    tick(e);
}

static int64_t limit_result(struct sfq_env *e, struct sfq_limit_result *r,
                            enum sfq_limit_operation op, uint64_t start, int64_t rc)
{
    uint64_t elapsed = ticks(e) - start;
    struct sfq_limit_timing *timing = &r->timing[op];
    ++timing->calls;
    timing->ticks += elapsed;
    if (elapsed > timing->max_ticks) timing->max_ticks = elapsed;
    tick(e);
    return rc;
}

static int io_size(ssize_t actual, size_t expected)
{
    return actual < 0 ? (int)actual : (size_t)actual != expected ? -EIO : 0;
}

#define TIMED(op, call) (start = ticks(e), limit_result(e, r, op, start, (call)))
#define TRY(op, call) do { \
    rc = (int)TIMED(op, call); \
    if (rc < 0) { r->error_operation = (op) + 1; goto cleanup; } \
} while (0)

int sfq_limits(struct sfq_env *e, struct sfq_limit_result *r)
{
    static const char root[] = "/sdk-limit-check";
    static const char file[] = "/a.bin";
    enum { COMPONENT_BYTES = 255 };
    char path[sizeof root + COMPONENT_BYTES + sizeof file];
    char *suffix = path + sizeof root + COMPONENT_BYTES;
    memcpy(path, root, sizeof root - 1);
    path[sizeof root - 1] = '/';
    memset(path + sizeof root, 'd', COMPONENT_BYTES);
    memcpy(suffix, file, sizeof file);
    r->path_bytes = strlen(path);
    _Static_assert(sizeof path - 1 > 256, "exercise a path beyond the old SDK limit");

    int fd[SFQ_LIMIT_FILES];
    for (unsigned j = 0; j < SFQ_LIMIT_FILES; ++j) fd[j] = -1;
    unsigned i = 0;
    int root_created = 0, child_created = 0, rc;
    uint64_t start;
    TRY(SFQ_LIMIT_MKDIR, ss_mkdir(e->fs, root));
    root_created = 1;
    *suffix = '\0';
    TRY(SFQ_LIMIT_MKDIR, ss_mkdir(e->fs, path));
    child_created = 1;
    *suffix = '/';
    for (i = 0; i < SFQ_LIMIT_FILES; ++i) {
        suffix[1] = (char)('a' + i);
        TRY(SFQ_LIMIT_OPEN, ss_open(e->fs, path, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL));
        fd[i] = rc;
        ++r->writers;
    }
    for (i = 0; i < SFQ_LIMIT_FILES; ++i) {
        size_t n = i ? FWR_SECTOR : SFQ_LIMIT_BYTES;
        sfq_fill(src(e), i, 0, n);
        TRY(SFQ_LIMIT_WRITE, io_size(ss_write(e->fs, fd[i], src(e), n), n));
        r->written_bytes += n;
        TRY(SFQ_LIMIT_SYNC, ss_fsync(e->fs, fd[i]));
    }
    for (i = 0; i < SFQ_LIMIT_FILES; ++i) {
        int closing = fd[i];
        fd[i] = -1;
        TRY(SFQ_LIMIT_CLOSE, ss_close(e->fs, closing));
    }
    TRY(SFQ_LIMIT_REMOUNT, remount(e));
    for (i = 0; i < SFQ_LIMIT_FILES; ++i) {
        suffix[1] = (char)('a' + i);
        TRY(SFQ_LIMIT_REOPEN, ss_open(e->fs, path, SS_O_RDONLY));
        fd[i] = rc;
        ++r->readers;
    }
    for (i = 0; i < SFQ_LIMIT_FILES; ++i) {
        size_t n = i ? FWR_SECTOR : SFQ_LIMIT_BYTES;
        TRY(SFQ_LIMIT_READ, io_size(ss_read(e->fs, fd[i], dst(e), n), n));
        sfq_fill(src(e), i, 0, n);
        if (memcmp(src(e), dst(e), n)) {
            r->error_operation = SFQ_LIMIT_READ + 1;
            rc = -EIO;
            goto cleanup;
        }
        r->read_bytes += n;
        TRY(SFQ_LIMIT_EOF, io_size(ss_read(e->fs, fd[i], dst(e), 1), 0));
    }
    rc = 0;
cleanup:
    if (rc) {
        r->error_file = i;
        r->error_errno = (uint64_t)-rc;
        if (r->error_operation == SFQ_LIMIT_REMOUNT + 1) return rc;
    }
    for (i = 0; i < SFQ_LIMIT_FILES; ++i) {
        if (fd[i] < 0) continue;
        int closed = (int)TIMED(SFQ_LIMIT_READ_CLOSE, ss_close(e->fs, fd[i]));
        if (!rc && closed < 0) {
            r->error_operation = SFQ_LIMIT_READ_CLOSE + 1;
            r->error_file = i;
            r->error_errno = (uint64_t)-closed;
            rc = closed;
        }
    }
    int unlink_error = 0;
    for (i = 0; i < r->writers; ++i) {
        suffix[1] = (char)('a' + i);
        int unlinked = (int)TIMED(SFQ_LIMIT_UNLINK, ss_unlink(e->fs, path));
        if (!unlink_error && unlinked < 0) unlink_error = unlinked;
    }
    *suffix = '\0';
    if (child_created) {
        int unlinked = (int)TIMED(SFQ_LIMIT_UNLINK, ss_unlink(e->fs, path));
        if (!unlink_error && unlinked < 0) unlink_error = unlinked;
    }
    if (root_created) {
        int unlinked = (int)TIMED(SFQ_LIMIT_UNLINK, ss_unlink(e->fs, root));
        if (!unlink_error && unlinked < 0) unlink_error = unlinked;
    }
    if (!rc && unlink_error) {
        r->error_operation = SFQ_LIMIT_UNLINK + 1;
        r->error_errno = (uint64_t)-unlink_error;
        rc = unlink_error;
    }
    return rc;
}
#undef TRY
#undef TIMED

/* --- throughput -------------------------------------------------------------------------------------------------------------- */
static uint32_t latency[SFQ_MAX_REQUESTS];
static void sort_ticks(uint32_t *v, unsigned n)
{
    for (unsigned gap = n / 2; gap; gap /= 2)
        for (unsigned i = gap; i < n; ++i) { uint32_t t = v[i]; unsigned j = i; for (; j >= gap && v[j - gap] > t; j -= gap) v[j] = v[j - gap]; v[j] = t; }
}

static void rate_step(struct sfq_env *e, struct sfq_rate *s, unsigned index, uint64_t request, uint64_t total, uint64_t period,
                      uint64_t deadline, uint64_t *odd_read_ticks)
{
    char path[] = SFQ_DIR "/rate-0.bin";
    path[sizeof path - 6] = (char)('0' + index + (period ? 3 : 0));
    s->request_bytes = request; s->total_bytes = total; s->period_ticks = period;
    size_t read_request = odd_read_ticks ? SFQ_ODD_READ_REQUEST : 65536;
    if (!request || request > half(e) || read_request > half(e) || total % request || total / request > SFQ_MAX_REQUESTS) {
        s->status = (uint64_t)EINVAL; return;
    }
    if (deadline && ticks(e) >= deadline) { s->status = (uint64_t)ETIMEDOUT; return; }
    int rc = ss_mkdir(e->fs, SFQ_DIR);
    if (rc && rc != -EEXIST) { s->status = (uint64_t)-rc; return; }
    rc = ss_unlink(e->fs, path);
    if (rc && rc != -ENOENT) { s->status = (uint64_t)-rc; return; }
    int fd = ss_open(e->fs, path, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    if (fd < 0) { s->status = (uint64_t)-fd; return; }
    const uint64_t n = total / request, seed = SEED_RATE + index + (period ? 3 : 0);
    uint64_t due = ticks(e);                                          /* when the next request is due, for a paced producer */
    for (uint64_t i = 0; i < n; ++i) {
        sfq_fill(src(e), seed, i * request, (size_t)request);                  /* not timed: the caller's data exists before the call */
        while (period && ticks(e) < due) tick(e);
        uint64_t t0 = ticks(e);
        ssize_t w = ss_write(e->fs, fd, src(e), (size_t)request);
        uint64_t t1 = ticks(e), dt = t1 - t0;
        if (w != (ssize_t)request) { s->status = (uint64_t)(w < 0 ? -w : EIO); (void)ss_close(e->fs, fd); return; }
        latency[i] = dt > UINT32_MAX ? UINT32_MAX : (uint32_t)dt;
        s->write_ticks += dt; ++s->requests;
        if (dt > 5 * 24000u) { if (s->slow_calls < 4) { s->slow_at[s->slow_calls] = i; s->slow_ticks[s->slow_calls] = dt; } ++s->slow_calls; }
        due += period;
        if (period && t1 > due) ++s->overruns;
        tick(e);
    }
    uint64_t t0 = ticks(e);
    rc = ss_fsync(e->fs, fd);
    s->fsync_ticks = ticks(e) - t0;
    t0 = ticks(e);
    int rc2 = ss_close(e->fs, fd);
    s->close_ticks = ticks(e) - t0;
    if (rc || rc2) { s->status = (uint64_t)-(rc ? rc : rc2); return; }
    sort_ticks(latency, (unsigned)n);
    s->p50 = latency[n / 2];
    s->p99 = latency[n * 99 / 100 < n ? n * 99 / 100 : n - 1];
    s->p999 = latency[n * 999 / 1000 < n ? n * 999 / 1000 : n - 1];
    s->max = latency[n - 1];
    uint8_t hash[32]; uint64_t size = 0, first = 0;
    rc = read_check_sized(e, path, seed, &size, hash, &s->mismatches, &first, read_request, odd_read_ticks);
    if (rc) { s->status = (uint64_t)-rc; return; }
    if (size != total) { s->status = (uint64_t)EIO; return; }
    rc = ss_unlink(e->fs, path);
    if (rc) s->status = (uint64_t)-rc;
}
void sfq_rate(struct sfq_env *e, struct sfq_result *r, unsigned index, uint64_t request, uint64_t total, uint64_t deadline)
{ rate_step(e, &r->rate[index], index, request, total, 0, deadline, NULL); }
void sfq_paced(struct sfq_env *e, struct sfq_result *r, unsigned index, uint64_t request, uint64_t total, uint64_t period, uint64_t deadline)
{ rate_step(e, &r->paced[index], index, request, total, period, deadline, NULL); }
void sfq_odd(struct sfq_env *e, struct sfq_result *r, uint64_t period, uint64_t deadline)
{ rate_step(e, &r->rate[0], SFQ_RATES, SFQ_ODD_WRITE_REQUEST, SFQ_ODD_WRITE_REQUEST * SFQ_MAX_REQUESTS, period, deadline, &r->odd_read_ticks); }

/* --- power loss -------------------------------------------------------------------------------------------------------------- */
struct mark { uint64_t size, check; };

int sfq_cut_writer(struct sfq_env *e, uint64_t cap, uint64_t sync_every)
{
    int rc = ss_mkdir(e->fs, SFQ_DIR);
    if (rc && rc != -EEXIST) return rc;
    rc = ss_unlink(e->fs, SFQ_CUT_LOG); if (rc && rc != -ENOENT) return rc;
    rc = ss_unlink(e->fs, SFQ_CUT_MARK); if (rc && rc != -ENOENT) return rc;
    int log = ss_open(e->fs, SFQ_CUT_LOG, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    if (log < 0) return log;
    int mark = ss_open(e->fs, SFQ_CUT_MARK, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    if (mark < 0) return mark;
    uint64_t synced = 0;
    for (uint64_t off = 0; off < cap; off += SFQ_CUT_CHUNK) {
        rc = write_all(e, log, SEED_CUT, off, SFQ_CUT_CHUNK);
        if (rc) return rc;
        if (off + SFQ_CUT_CHUNK - synced >= sync_every) {
            rc = ss_fsync(e->fs, log);                                  /* the data is durable once this returns ... */
            if (rc) return rc;
            synced = off + SFQ_CUT_CHUNK;
            struct mark m = {synced, synced ^ SFQ_MARK_MAGIC};          /* ... and only then is the marker written */
            ssize_t w = ss_write(e->fs, mark, &m, sizeof m);
            if (w != (ssize_t)sizeof m) return w < 0 ? (int)w : -EIO;
            rc = ss_fsync(e->fs, mark);
            if (rc) return rc;
        }
        tick(e);
    }
    return 0;
}

#define CUT_NO_LOG 0x10u
#define CUT_NO_MARKS 0x11u
#define CUT_LOST 0x12u            /* the data file is shorter than a size that an fsync had made durable */
#define CUT_MISMATCH 0x13u
#define CUT_BAD_MARK 0x14u
#define CUT_WRITE 0x15u

void sfq_cut_check(struct sfq_env *e, struct sfq_result *r)
{
    struct ss_stat st;
    r->status = 0;
    /* the markers: each is a size that an fsync of the data file had completed before the marker was written */
    uint64_t marker = 0, records = 0, bad = 0;
    int fd = ss_open(e->fs, SFQ_CUT_MARK, SS_O_RDONLY);
    if (fd >= 0) {
        for (;;) {
            ssize_t got = ss_read(e->fs, fd, dst(e), (half(e) / sizeof(struct mark)) * sizeof(struct mark));
            if (got <= 0) { if (got < 0) ++bad; break; }
            for (size_t i = 0; i + sizeof(struct mark) <= (size_t)got; i += sizeof(struct mark)) {
                struct mark m; memcpy(&m, dst(e) + i, sizeof m);
                if (m.check != (m.size ^ SFQ_MARK_MAGIC) || m.size < marker) ++bad; else marker = m.size;
                ++records;
            }
            if (got % (ssize_t)sizeof(struct mark)) ++bad;
        }
        (void)ss_close(e->fs, fd);
    }
    r->cut_marker = marker; r->cut_records = records; r->cut_bad_records = bad;
    if (ss_stat(e->fs, SFQ_CUT_LOG, &st) < 0) { r->status = records ? CUT_LOST : CUT_NO_LOG; return; }     /* a marker promised the file */
    r->cut_size = st.size;
    if (!records) { r->status = CUT_NO_MARKS; return; }
    if (bad) { r->status = CUT_BAD_MARK; return; }
    if (st.size < marker) { r->status = CUT_LOST; return; }
    /* every byte that the volume holds is the stream: sizes grow only at an fsync, so none is torn */
    uint8_t hash[32]; uint64_t size = 0, first = 0, mism = 0;
    if (read_check(e, SFQ_CUT_LOG, SEED_CUT, &size, hash, &mism, &first) || size != st.size) { r->status = CUT_MISMATCH; r->cut_first_mismatch = size; return; }
    r->cut_mismatches = mism; r->cut_first_mismatch = first;
    if (mism) { r->status = CUT_MISMATCH; return; }
    /* the volume takes new writes after recovery */
    const size_t more = 1u << 20 < half(e) ? 1u << 20 : half(e);
    fd = ss_open(e->fs, SFQ_CUT_LOG, SS_O_WRONLY | SS_O_APPEND);
    if (fd < 0 || write_all(e, fd, SEED_CUT, st.size, more) || ss_fsync(e->fs, fd) || ss_close(e->fs, fd)) { r->status = CUT_WRITE; return; }
    mism = 0;
    if (read_check(e, SFQ_CUT_LOG, SEED_CUT, &size, hash, &mism, &first) || size != st.size + more || mism) { r->status = CUT_WRITE; return; }
    r->cut_post_write = 1;
    (void)ss_unlink(e->fs, SFQ_CUT_LOG);
    (void)ss_unlink(e->fs, SFQ_CUT_MARK);
    if (!gone(e, SFQ_CUT_LOG) || !gone(e, SFQ_CUT_MARK)) r->status = CUT_WRITE;
}
