/* Host model of the SunstoneOS application calls for hello-compute
 * (checks/sunstone-app-abi.py). The file /input/data is a host file, read
 * through the storage calls of include/sunstone_storage.h; the model runs
 * hello_compute_main and writes the OS result record that ss_finish produces,
 * with the payload capacity of the OS's fixed result record. No stop is
 * requested. */
#include "sunstone_app.h"
#include "sunstone_host.h"
#include "sunstone_storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void hello_compute_main(void);

/* The fixed result record's payload (include/sunstone_app.h, ss_result_bytes): an application that declares no larger
 * result has 48 bytes. */
#define RESULT_BYTES 48u

static unsigned long progress;
static const char *input_path, *result_path;
static FILE *input;

int ss_stop_requested(void) { return 0; }
/* hello-compute waits here only when /input/block exists, which the model never opens. */
void ss_wait_until(uint64_t absolute_us) { (void)absolute_us; fprintf(stderr, "ss_wait_until\n"); exit(4); }
void ss_progress(void) { ++progress; }
int ss_file_open(const char *path, unsigned flags)
{
    if (input || flags != SS_FILE_READ || strcmp(path, "/input/data")) return -1;
    input = fopen(input_path, "rb");
    return input ? 3 : -1;
}
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes)
{
    if (fd != 3 || !input || fseek(input, (long)offset, SEEK_SET)) return -1;
    size_t n = fread(data, 1, bytes, input);
    return ferror(input) ? -1 : (long)n;
}
int ss_file_close(int fd)
{
    if (fd != 3 || !input) return -1;
    fclose(input);
    input = NULL;
    return 0;
}

_Noreturn void ss_fail(uint32_t detail)
{
    fprintf(stderr, "ss_fail %u\n", (unsigned)detail);
    exit(3);
}
_Noreturn void ss_finish(const void *result, size_t bytes)
{
    if (bytes > RESULT_BYTES) ss_fail(0x100);
    if (input) ss_fail(0x101);                      /* the application closes its file before it finishes */
    static uint8_t record[sizeof(struct ss_result) + RESULT_BYTES];
    struct ss_result header = {SS_RESULT_MAGIC, SS_RESULT_VERSION, sizeof(struct ss_result) + RESULT_BYTES,
                               0, 0, SS_RESULT_FINISHED, bytes};
    memcpy(record, &header, sizeof(header));
    memcpy(record + sizeof(header), result, bytes);
    FILE *f = fopen(result_path, "wb");
    if (!f || fwrite(record, 1, sizeof(record), f) != sizeof(record) || fclose(f)) exit(4);
    fprintf(stderr, "progress %lu\n", progress);
    exit(0);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    input_path = argv[1];
    result_path = argv[2];
    hello_compute_main();
    return 6;
}
