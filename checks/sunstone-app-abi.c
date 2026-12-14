/* Host model of the SunstoneOS application calls for hello-compute
 * (checks/sunstone-app-abi.py). It grants the one input from a file, runs
 * hello_compute_main, and writes the OS result record that ss_finish
 * produces, with the payload capacity of a session's default result size.
 * Device calls refuse; liveness is always 1. */
#include "sunstone_app.h"
#include "sunstone_session.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void hello_compute_main(const struct ss_grant *grant);

/* The default --result-bytes of tools/session.py. */
#define RESULT_BYTES 48u

static struct ss_grant grant;
static unsigned long progress;
static const char *result_path;

const struct ss_grant *ss_grant(void) { return &grant; }
int ss_live(void) { return 1; }
void ss_progress(void) { ++progress; }
int ss_throttled(void) { return 0; }
uint64_t ss_session_epoch(void) { return 0; }
int ss_clock_ready(void) { return 1; }
int ss_capture(uint32_t sequence, void **pcm, size_t *bytes)
{ (void)sequence; (void)pcm; (void)bytes; return -1; }
int ss_host_recv(struct ss_host_request *request, uint32_t wait_us) { (void)request; (void)wait_us; return 0; }
int ss_host_send(const struct ss_host_reply *reply) { (void)reply; return -1; }
int ss_storage_read(uint64_t sector, uint8_t data[512]) { (void)sector; (void)data; return -1; }
int ss_key_report(struct ss_key_report *report) { (void)report; return -1; }

_Noreturn void ss_fail(uint32_t detail)
{
    fprintf(stderr, "ss_fail %u\n", (unsigned)detail);
    exit(3);
}
_Noreturn void ss_finish(const void *result, size_t bytes)
{
    if (bytes > RESULT_BYTES) ss_fail(0x100);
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
    result_path = argv[2];
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    /* The session's input is as long as the file. */
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    uint8_t *data = malloc(size > 0 ? (size_t)size : 1);
    size_t n = data && size > 0 ? fread(data, 1, (size_t)size, f) : 0;
    fclose(f);
    if (!data || (size > 0 && n != (size_t)size)) return 2;
    static struct ss_span spans[1];
    spans[0] = (struct ss_span){data, n};
    grant.region_count = 1;
    grant.regions = spans;
    hello_compute_main(&grant);
    return 6;
}
