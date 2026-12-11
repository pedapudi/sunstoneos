#ifndef SUNSTONE_STORAGE_FS_QUALIFY_H
#define SUNSTONE_STORAGE_FS_QUALIFY_H
/* The qualification steps of the SDK file API (include/sunstone_fs.h), written only against that API so that the
 * same code runs on the board (apps/storage-fs-test/main.c) and on a host card model (checks/storage-fs-qualify.c).
 * A step reports through struct sfq_result, which the application returns whole and host.py decodes. */
#include <stddef.h>
#include <stdint.h>
#include "sunstone_fs.h"

#define SFQ_DIR "/sdk-test"
#define SFQ_CUT_LOG SFQ_DIR "/cut.log"
#define SFQ_CUT_MARK SFQ_DIR "/cut.mark"
#define SFQ_RATES 3u
#define SFQ_MAX_REQUESTS 8192u          /* the largest request count of one rate step: latency samples are kept for each */
#define SFQ_ODD_WRITE_REQUEST 1003u     /* consecutive calls change the destination alignment modulo eight */
#define SFQ_ODD_READ_REQUEST 1000003u   /* full sectors and a partial sector in a request spanning many clusters */
#define SFQ_CUT_CHUNK 65536u
#define SFQ_MARK_MAGIC UINT64_C(0x534651494d41524b)     /* "SFQIMARK" */
#define SFQ_RESULT_BYTES 2048u
#define SFQ_LIMIT_FILES 9u
#define SFQ_LIMIT_BYTES (512u * 1024u)

enum sfq_limit_operation {
    SFQ_LIMIT_MKDIR, SFQ_LIMIT_OPEN, SFQ_LIMIT_WRITE, SFQ_LIMIT_SYNC,
    SFQ_LIMIT_CLOSE, SFQ_LIMIT_REMOUNT, SFQ_LIMIT_REOPEN, SFQ_LIMIT_READ,
    SFQ_LIMIT_EOF, SFQ_LIMIT_READ_CLOSE, SFQ_LIMIT_UNLINK, SFQ_LIMIT_OPERATION_COUNT
};

struct sfq_limit_timing { uint64_t calls, ticks, max_ticks; };

struct sfq_limit_result {
    uint64_t card_sectors, partition_sectors, path_bytes, writers, readers;
    uint64_t written_bytes, read_bytes, error_operation, error_file, error_errno;
    uint64_t enable_ticks, mbr_ticks, mount_ticks, unmount_ticks, retire_ticks;
    struct sfq_limit_timing timing[SFQ_LIMIT_OPERATION_COUNT];
};

/* One sequential-write step: `total` bytes written through ss_write in requests of `request` bytes into a new file,
 * then one fsync and one close, then the file read back and compared with the stream. Latencies are the ticks one
 * ss_write call took, as the caller sees it. */
struct sfq_rate {
    uint64_t request_bytes, total_bytes, requests, write_ticks, fsync_ticks, close_ticks;
    uint64_t p50, p99, p999, max;               /* ticks per ss_write call */
    uint64_t mismatches, status;
    uint64_t period_ticks, overruns;            /* paced step: the spacing of requests, and the calls that ended after the next one was due */
    uint64_t slow_calls, slow_at[4], slow_ticks[4];   /* the calls that took more than 5 ms: their number, and the index and ticks of the first four */
};

struct sfq_result {
    uint64_t tag, mode, status, detail;
    uint64_t counter_hz, au_sectors, buffer_bytes, partition_base;
    /* the functional pass: the step that failed (0: none), the errno value it returned, the size and SHA-256 */
    uint64_t func_step, func_errno, func_bytes, func_repl_bytes, func_remounts;
    uint8_t func_hash[32], func_repl_hash[32];
    struct sfq_rate rate[SFQ_RATES], paced[SFQ_RATES];
    /* the card with no file system: runs of 4 MiB through write_start (the path the write-behind flush uses), and 128 KiB pieces one call each */
    uint64_t raw_start_sector, raw_run_bytes, raw_run_ticks, raw_run_max_ticks, raw_run_status, raw_piece_bytes, raw_piece_ticks, raw_piece_status;
    /* the power-loss check: the last size a completed fsync had published before the cut (the marker), the size
     * and content of the data file after recovery, and whether a write after recovery worked */
    uint64_t cut_marker, cut_size, cut_records, cut_bad_records, cut_mismatches, cut_first_mismatch, cut_post_write;
    uint64_t cut_recoveries, cut_recovered_clusters;
    uint64_t wear_bytes, wear_data_bytes, wear_metadata_bytes, wear_syncs, wear_flushes;
    uint64_t sdmode[5], diag[4];
    uint64_t cpu_hz, app_core, odd_read_ticks, reserved[5];
    struct sfq_limit_result limits;
};
_Static_assert(sizeof(struct sfq_result) <= SFQ_RESULT_BYTES, "the result fits the manifest's output_limit");

struct sfq_env {
    struct ss_fs *fs;
    uint64_t (*ticks)(void);                    /* the 24 MHz counter */
    void (*progress)(void);                     /* the application's supervision record */
    int (*remount)(void *);                     /* unmount and mount the volume and ss_fs_init again; all descriptors closed */
    void *remount_context;
    uint8_t *buffer;                            /* two halves of buffer_bytes / 2: a source and a read-back region */
    size_t buffer_bytes;
};

void sfq_fill(uint8_t *out, uint64_t seed, uint64_t offset, size_t n);
void sfq_sha256(const uint8_t *data, size_t n, uint8_t out[32]);

/* Create, append, fsync, close, reopen, read back by SHA-256, rename (over a file and to a new name), unlink. Writes under SFQ_DIR only. */
void sfq_functional(struct sfq_env *, struct sfq_result *);
/* Keep nine writers open on a path longer than 256 bytes, sync, remount,
 * reopen all nine and verify their data. Requires SFQ_LIMIT_BYTES per scratch half. */
int sfq_limits(struct sfq_env *, struct sfq_limit_result *);
/* One throughput step of `request` byte requests for `total` bytes, into slot `index` of the result. deadline is the counter tick at
 * which the step must not start any more (0: none). */
void sfq_rate(struct sfq_env *, struct sfq_result *, unsigned index, uint64_t request, uint64_t total, uint64_t deadline);
/* The same with a producer that issues one request every period_ticks of the counter (slot `index` of result->paced): the producer's
 * calls then show what the card's speed costs a caller that is slower than the card. */
void sfq_paced(struct sfq_env *, struct sfq_result *, unsigned index, uint64_t request, uint64_t total, uint64_t period_ticks, uint64_t deadline);
/* A paced step in rate[0] whose read-back uses odd requests. */
void sfq_odd(struct sfq_env *, struct sfq_result *, uint64_t period_ticks, uint64_t deadline);
/* The writer of the power-loss test: stream into SFQ_CUT_LOG, an fsync every `sync_every` bytes and after it a marker record of the
 * size just made durable, appended to SFQ_CUT_MARK and fsynced. Returns when `cap` bytes are written, or at the first error. */
int sfq_cut_writer(struct sfq_env *, uint64_t cap, uint64_t sync_every);
/* The check after the cut and the recovery: every byte the volume holds is the stream, the data file is at least as long as the last
 * marker, a write works, and the test files are removed. */
void sfq_cut_check(struct sfq_env *, struct sfq_result *);
#endif
