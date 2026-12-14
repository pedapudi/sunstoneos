#ifndef SUNSTONE_QEMU_TEST_MODE_H
#define SUNSTONE_QEMU_TEST_MODE_H
/* The mode of a test application of checks/qemu-os-boot.py: the first eight bytes of /input/mode on the bench volume,
 * little-endian, which the check writes for each case as the runner writes an application's inputs. A run without the
 * file is mode 0. Called from the main task, after the storage service has mounted the volume. */
#include "sunstone_app.h"
static inline uint64_t qemu_test_mode(void)
{
    uint64_t mode = 0;
    if (ss_storage_files(1, 512) < 0) ss_fail(0xe7f0);
    const int fd = ss_file_open("/input/mode", SS_FILE_READ);
    if (fd < 0) return 0;
    if (ss_file_read(fd, 0, &mode, sizeof mode) != (long)sizeof mode) ss_fail(0xe7f1);
    (void)ss_file_close(fd);
    return mode;
}
#endif
