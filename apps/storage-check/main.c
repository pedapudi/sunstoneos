/* storage-check: the storage service (apps/os/storage.c) as an application without a network sees it. The OS mounted the
 * card's FAT32 partition before this application started, under the session's first input as the write bounds. The
 * application reads a one-byte boot count from /storage-check (absent: 0), writes the count plus one beside it and
 * renames it over the old file, reads it back, and finishes; the service unmounts the volume in ss_finish. Two sessions
 * in a row, two card boots for instance, show the write persisting: the second reads what the first wrote.
 *
 * The result's first word survives a watchdog reset (sunstone_crumb_result), which ends a bounded card boot, so it
 * carries the whole verdict (host.py): byte 0 the tag 0xc5, byte 1 the mount (2 writable, 1 read-only, 0x80 | step when
 * the mount failed), byte 2 the count read, byte 3 the first failed step (0 none). */
#include "sunstone_app.h"
#include "sunstone_storage.h"
#include <errno.h>
#include <stdint.h>

void storage_check_main(const struct ss_grant *grant);
void storage_check_init(void);

#define TAG 0xc5u
#define PATH "/storage-check"
#define TEMP "/storage-check.tmp"
enum { OK, E_MOUNT, E_DECLARE, E_STAT, E_READ, E_CREATE, E_WRITE, E_CLOSE, E_RENAME, E_VERIFY };

struct storage_check_result {
    uint32_t word;      /* the verdict, as above */
    int32_t mounted;    /* ss_storage_mounted */
    int32_t failure;    /* the failed step's call result */
    uint32_t written;   /* the count written, 0 when nothing was */
};
_Static_assert(sizeof(struct storage_check_result) == 16, "host.py RESULT");

static struct storage_check_result result;

static _Noreturn void finish(unsigned step, int value, unsigned before)
{
    const int m = result.mounted;
    const unsigned mount = m > 0 ? (unsigned)m : 0x80u | (((unsigned)-m >> 8) & 0x7fu);
    result.word = TAG | mount << 8 | (before & 0xffu) << 16 | step << 24;
    result.failure = step ? value : 0;
    ss_finish(&result, sizeof result);
}

void storage_check_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void storage_check_main(const struct ss_grant *grant)
{
    (void)grant;
    result.mounted = ss_storage_mounted();
    if (result.mounted != 2) finish(E_MOUNT, result.mounted, 0);
    /* One writer at a time, with a 4 KiB flush buffer: the file is one byte. */
    int rc = ss_storage_files(1, 4096);
    if (rc) finish(E_DECLARE, rc, 0);
    uint64_t size = 0;
    int directory = 0;
    uint8_t count = 0;
    rc = ss_file_stat(PATH, &size, &directory);
    if (!rc) {
        if (directory || size != 1) finish(E_STAT, -1, 0);
        int fd = ss_file_open(PATH, SS_FILE_READ);
        if (fd < 0) finish(E_READ, fd, 0);
        long got = ss_file_read(fd, 0, &count, 1);
        rc = ss_file_close(fd);
        if (got != 1 || rc) finish(E_READ, got != 1 ? (int)got : rc, 0);
    } else if (rc != -ENOENT) finish(E_STAT, rc, 0);
    const uint8_t next = (uint8_t)(count + 1u);
    int fd = ss_file_open(TEMP, SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE);
    if (fd < 0) finish(E_CREATE, fd, count);
    long put = ss_file_write(fd, 0, &next, 1);
    rc = ss_file_close(fd);   /* the close puts the byte on the card */
    if (put != 1) finish(E_WRITE, (int)put, count);
    if (rc) finish(E_CLOSE, rc, count);
    if ((rc = ss_file_rename(TEMP, PATH))) finish(E_RENAME, rc, count);
    result.written = next;
    uint8_t back = 0;
    fd = ss_file_open(PATH, SS_FILE_READ);
    if (fd < 0) finish(E_VERIFY, fd, count);
    long got = ss_file_read(fd, 0, &back, 1);
    rc = ss_file_close(fd);
    if (got != 1 || rc || back != next) finish(E_VERIFY, got != 1 ? (int)got : rc ? rc : back, count);
    finish(OK, 0, count);
}
