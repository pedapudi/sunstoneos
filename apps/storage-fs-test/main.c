/* storage-fs-test: qualifies the storage service's file calls (include/sunstone_storage.h) on the volume, through the same
 * code that a host card model runs (qualify.c). It writes only below SFQ_DIR and /sdk-limit-check. The volume is the card's
 * FAT32 partition on a card boot (the qualification's subject) and the runner's RAM volume on a bench boot.
 * The name of its one input selects a mode (host.py MODES and mode_input): the storage service sizes the flush buffers at
 * the first declaration, before any file can be read, so the mode the declaration depends on is in the name:
 *   1  /input/functional: the functional pass (create, write, close, reopen to append, SHA-256 read-back, rename, replace, remove), then
 *      sequential writes at three request sizes with their latencies; every file is read back and removed;
 *   2  /input/cut-write: the power-loss writer (the file's little-endian u32, when nonzero, is the bytes between durable points): stream into
 *      SFQ_CUT_LOG with a durable point (close and reopen) every SYNC_EVERY bytes and a marker after each, until the cap. The cut
 *      comes from outside: a reset or a power removal while it writes. A stop of the OS does not end the writer, so a reboot
 *      goes ahead without it. No result is returned;
 *   3  /input/cut-check: the power-loss check on the next boot, after the storage service's mount has recovered the volume: read the markers and
 *      the data file back, write again, remove the test files and report.
 *   4  /input/limits: file operations with nine open files and a 278-byte path, verified after the files are closed and reopened.
 *   5  /input/paced: measure paced writes, including 1,003-byte records, and read them back with 1,000,003-byte requests.
 * The result is struct sfq_result (qualify.h), 2,048 bytes (ss_result_bytes), decoded by host.py. Rates are figures only for
 * an image at the approved top points. */
#include "sunstone_app.h"
#include "qualify.h"
#include <sunstone_stack_callbacks.h>
#include <errno.h>
#include <string.h>

#define MIB (UINT64_C(1) << 20)
#define COUNTER_HZ UINT64_C(24000000)
#define TAG UINT64_C(0x5346515445535421)                  /* "SFQTEST!" */
#define BUFFER_BYTES (16 * MIB)                           /* one file's flush buffer: a 4 MiB unit in flight and 12 MiB behind it, 1.5 s of an 8 MB/s producer */
#define WRITE_BUFFERS 2u                                  /* the cut workload writes its log and marker concurrently */
#define SCRATCH_BYTES (4 * MIB)                           /* the source and read-back halves of qualify.c */
#ifndef SYNC_EVERY
#define SYNC_EVERY MIB
#endif
#define PACED_BYTES_PER_SECOND UINT64_C(8000000)
enum { OK = 0, E_DECLARE = 2, E_VOLUME = 5, E_FS = 8, E_MODE = 9, E_FUNCTIONAL = 0x20, E_RATE = 0x21, E_LIMITS = 0x22 };
static const char *const MODES[] = {NULL, "/input/functional", "/input/cut-write", "/input/cut-check", "/input/limits", "/input/paced"};

const uint32_t ss_result_bytes = SFQ_RESULT_BYTES;
static union { struct sfq_result r; uint8_t raw[SFQ_RESULT_BYTES]; } out;
#define r out.r
static int activity;
static void finish_report(void)
{
    if (activity) { ss_activity_end(r.status == 0); activity = 0; }
    (void)ss_storage_mode(r.sdmode);
    (void)ss_storage_diagnostic(r.diag);
    ss_finish(out.raw, sizeof out.raw);
}

static uint64_t cpu_cycles_per_second(void)
{
    const uint64_t loops = 20000000u;                       /* 64 dependent adds each, timed against the 24 MHz counter */
    uint64_t t0 = ss_counter_ticks(), x = 0, n = loops;
    __asm__ volatile(
        "1:\n" ".rept 64\n" "add %[x], %[x], #1\n" ".endr\n" "subs %[n], %[n], #1\n" "b.ne 1b\n"
        : [x] "+r"(x), [n] "+r"(n) : : "cc");
    uint64_t t1 = ss_counter_ticks();
    return x == loops * 64 && t1 > t0 ? loops * 64 * COUNTER_HZ / (t1 - t0) : 0;
}

/* The mode whose input exists; 0 unless exactly one does. */
static unsigned selected_mode(void)
{
    unsigned mode = 0;
    for (unsigned i = 1; i < sizeof MODES / sizeof MODES[0]; ++i) {
        uint64_t size = 0;
        int directory = 0;
        if (ss_file_stat(MODES[i], &size, &directory)) continue;
        if (mode || directory) return 0;
        mode = i;
    }
    return mode;
}

/* Mode 2's interval between durable points: the input's u32, or SYNC_EVERY when it is zero or absent. */
static uint64_t sync_interval(void)
{
    uint8_t m[4] = {0};
    const int fd = ss_file_open(MODES[2], SS_FILE_READ);
    if (fd < 0) return SYNC_EVERY;
    const long got = ss_file_read(fd, 0, m, sizeof m);
    (void)ss_file_close(fd);
    const uint64_t every = got == (long)sizeof m ? (uint64_t)(m[0] | m[1] << 8 | m[2] << 16 | (uint32_t)m[3] << 24) : 0;
    return every ? every : SYNC_EVERY;
}

void storage_fs_main(void);
void storage_fs_init(void);

/* The main task on an A76 core (core 6) with a 64 KiB stack, and a 2 s progress window. */
void storage_fs_init(void)
{
    ss_main_task(2, 65536, SS_CORE(6));
    ss_progress_window(2000000);
}

void storage_fs_main(void)
{
    const unsigned mode_id = selected_mode();
    r.tag = TAG; r.mode = mode_id; r.counter_hz = COUNTER_HZ;
    if (!mode_id) { r.status = E_MODE; finish_report(); }
    const int mounted = ss_storage_mounted();
    if (mounted != 2) { r.status = E_VOLUME; r.detail = (uint64_t)(int64_t)mounted; finish_report(); }
    const unsigned files = mode_id == 4 ? SFQ_LIMIT_FILES : WRITE_BUFFERS;
    r.buffer_bytes = mode_id == 4 ? SFQ_LIMIT_BYTES : BUFFER_BYTES;
    int rc = ss_storage_files(files, (size_t)r.buffer_bytes);
    if (rc) { r.status = E_DECLARE; r.detail = (uint64_t)-rc; finish_report(); }
    void *scratch;
    if (ss_memory_acquire(SCRATCH_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &scratch) != SS_MEMORY_OK) ss_fail(0x5f2);
    while (!ss_clock_ready()) ss_progress();
    r.cpu_hz = cpu_cycles_per_second();
    ss_progress();
    ss_activity_begin(); activity = 1;

    struct sfq_env env = {
        .ticks = SS_STACK_BIND(sfq_env.ticks, ss_counter_ticks),
        .progress = SS_STACK_BIND(sfq_env.progress, ss_progress),
        .buffer = scratch,
        .buffer_bytes = SCRATCH_BYTES,
    };
    if (mode_id == 4) {
        if (sfq_limits(&env, &r.limits)) {
            r.status = E_LIMITS;
            r.detail = r.limits.error_operation;
        }
        finish_report();
    }
    if (mode_id == 1 || mode_id == 5) {
        static const struct { uint64_t request, total; } plan[SFQ_RATES] = {{4096, 16 * MIB}, {65536, 32 * MIB}, {MIB, 64 * MIB}};
        if (mode_id == 1) {
            sfq_functional(&env, &r);
            if (r.func_step) { r.status = E_FUNCTIONAL; r.detail = r.func_step; }
        }
        if (!r.status) {
            /* Unpaced steps show the card as the slower side. Paced steps use a producer slower than the card's measured 12 MB/s.
             * A stop of the OS ends the run between steps. */
            if (mode_id == 1) {
                for (unsigned i = 0; i < SFQ_RATES && !ss_stop_requested(); ++i) {
                    sfq_rate(&env, &r, i, plan[i].request, plan[i].total);
                    if ((r.rate[i].status || r.rate[i].mismatches) && !r.status) { r.status = E_RATE; r.detail = i; }
                    ss_progress();
                }
            }
            for (unsigned i = 0; i < SFQ_RATES && !ss_stop_requested(); ++i) {
                sfq_paced(&env, &r, i, plan[i].request, 24 * MIB, plan[i].request * COUNTER_HZ / PACED_BYTES_PER_SECOND);
                if ((r.paced[i].status || r.paced[i].mismatches) && !r.status) { r.status = E_RATE; r.detail = 3 + i; }
                ss_progress();
            }
            if (mode_id == 5 && !ss_stop_requested()) {
                sfq_odd(&env, &r, SFQ_ODD_WRITE_REQUEST * COUNTER_HZ / PACED_BYTES_PER_SECOND);
                if ((r.rate[0].status || r.rate[0].mismatches) && !r.status) { r.status = E_RATE; r.detail = 6; }
            }
        }
        finish_report();
    }
    if (mode_id == 3) {
        sfq_cut_check(&env, &r);
        finish_report();
    }
    /* mode 2: the writer, until the cap or the cut */
    rc = sfq_cut_writer(&env, 512 * MIB, sync_interval());
    if (rc) { r.status = E_FS; r.detail = (uint64_t)-rc; finish_report(); }       /* an error before the cut: report it */
    /* The cap came first: nothing was cut. The stop's finish closes the files. */
    while (!ss_stop_requested()) { ss_progress(); ss_wait_until(UINT64_MAX); }
    finish_report();
}
