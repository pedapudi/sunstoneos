/* hello-compute: the smallest application on the SunstoneOS interface
 * (docs/designs/app-abi.md). It computes the Adler-32 checksum (RFC 1950)
 * of its one input and returns it with ss_finish. It uses no device: the run
 * description gives the input, which the host places, and the grant lists it
 * first (include/sunstone_session.h). Built with SUNSTONE_HELLO_CLUSTER=a76
 * (cmake/a733-os.cmake) its main task runs on core 6, a Cortex-A76.
 * It runs on the host model in checks/sunstone-app-abi.py and links into the
 * hello-compute OS image; built with the CPU-return lifetime, that image is
 * the control image of tools/dev-run.py, and apps/hello-compute/host.py
 * decodes its result. */
#include "sunstone_app.h"

void hello_compute_main(const struct ss_grant *grant);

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
/* 16 bytes fit the 48 that a session grants by default (--result-bytes of tools/session.py). */
_Static_assert(sizeof(struct hello_compute_result) <= 48, "hello-compute result fits the default result size");

/* 5552 is the largest count for which the sums cannot overflow 32 bits
 * before the modular reduction (RFC 1950, zlib NMAX). Twelve blocks are
 * about 64 KiB, so progress is reported far inside the 1 s window. */
#define BLOCK 5552u
#define BLOCKS_PER_PROGRESS 12u

void hello_compute_main(const struct ss_grant *grant)
{
    if (grant->region_count < 1) ss_fail(2);
    const struct ss_span *input = &grant->regions[0];
    const uint8_t *p = input->base;
    size_t left = input->bytes;
    uint32_t a = 1, b = 0;
    for (unsigned block = 0; left; ++block) {
        size_t n = left < BLOCK ? left : BLOCK;
        for (size_t i = 0; i < n; ++i) {
            a += p[i];
            b += a;
        }
        a %= 65521u;
        b %= 65521u;
        p += n;
        left -= n;
        if (block % BLOCKS_PER_PROGRESS == 0) {
            if (ss_live() < 0) ss_fail(1);
            ss_progress();
        }
    }
    const struct hello_compute_result result = {b << 16 | a, 0, input->bytes};
    ss_finish(&result, sizeof(result));
}
