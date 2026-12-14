/* hello-compute: the smallest application on the SunstoneOS interface
 * (docs/designs/app-abi.md). It computes the Adler-32 checksum (RFC 1950)
 * of its one input, the file /input/data on the volume, and returns it with
 * ss_finish. It uses no device beyond the volume. With a second input,
 * /input/block, it instead waits inside an OS call until a stop suspends it:
 * the stop's application step on the board (docs/board-runner.md). Built with
 * SUNSTONE_HELLO_CLUSTER=a76 (cmake/a733-os.cmake) its main task runs on
 * core 6, a Cortex-A76. It runs on the host model in
 * checks/sunstone-app-abi.py and links into the hello-compute OS image, the
 * control image of tools/dev-run.py; apps/hello-compute/host.py decodes its
 * result. */
#include "sunstone_app.h"

void hello_compute_main(void);

#ifdef HELLO_COMPUTE_A76
void hello_compute_init(void);
void hello_compute_init(void)
{
    ss_main_task(2, 4096, SS_CORE(6));
}
#endif

/* The result that ss_finish returns, little-endian. */
struct hello_compute_result {
    uint32_t adler32;
    uint32_t reserved;
    uint64_t bytes;
};
/* 16 bytes fit the 48 of the OS's fixed result record, so the application declares no result size (ss_result_bytes). */
_Static_assert(sizeof(struct hello_compute_result) <= 48, "hello-compute result fits the fixed result record");

/* 5552 is the largest count for which the sums cannot overflow 32 bits
 * before the modular reduction (RFC 1950, zlib NMAX). The file is read
 * twelve blocks at a time, about 64 KiB, and progress is reported after each
 * read, far inside the 1 s window. */
#define BLOCK 5552u
#define BLOCKS_PER_READ 12u

void hello_compute_main(void)
{
    static uint8_t buffer[BLOCK * BLOCKS_PER_READ];
    /* One descriptor, read only: no writer needs a flush buffer beyond the smallest. */
    if (ss_storage_files(1, 512) < 0) ss_fail(2);
    const int fd = ss_file_open("/input/data", SS_FILE_READ);
    if (fd < 0) ss_fail(2);
    uint32_t a = 1, b = 0;
    uint64_t bytes = 0;
    for (;;) {
        const long got = ss_file_read(fd, bytes, buffer, sizeof buffer);
        if (got < 0) ss_fail(3);
        if (!got) break;
        const uint8_t *p = buffer;
        for (size_t left = (size_t)got; left;) {
            const size_t n = left < BLOCK ? left : BLOCK;
            for (size_t i = 0; i < n; ++i) {
                a += p[i];
                b += a;
            }
            a %= 65521u;
            b %= 65521u;
            p += n;
            left -= n;
        }
        bytes += (uint64_t)got;
        if (ss_stop_requested()) ss_fail(1);
        ss_progress();
    }
    (void)ss_file_close(fd);
    const int block = ss_file_open("/input/block", SS_FILE_READ);
    if (block >= 0) {
        (void)ss_file_close(block);
        for (;;) ss_wait_until(UINT64_MAX);
    }
    const struct hello_compute_result result = {b << 16 | a, 0, bytes};
    ss_finish(&result, sizeof(result));
}
