/* The card-write grant of the SD0 owner (apps/os/sd_owner.c), with its production gate compiled from the source by
 * checks/card-write-grant.py: the session decides whether the card is written, every image links the write path.
 * The hardware enable is a counted stub, the only path to the native filter's write bounds
 * (a733_mmc_platform_native_bind_bounds, reached from large_sd.c hw_enable_writes): a refused case must never reach it.
 * Case argument:
 *   0  the session grants card writes and the bounds are its first input: the owner enables writes once
 *   1  the session does not grant card writes: refused, with the bounds the runner would have admitted
 *   2  the grant, but other bounds than the first input (same length, one byte differs): refused
 *   3  the grant, but the first input differs from its sealed digest: refused
 *   4  the grant and no input: refused
 *   5  the grant, the bounds shorter than the first input: refused */
#include "sunstone_app.h"
#include "sunstone_session.h"
#include "a733_storage_digest.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t devices;
static struct ss_input_fact facts[1];
static unsigned fact_count;
uint32_t os_session_devices(void) { return devices; }
const struct ss_input_fact *os_session_inputs(unsigned *count) { *count = fact_count; return fact_count ? facts : NULL; }
uint64_t os_sd_diag[4];
static unsigned writes_enabled, hw_enables, retirement_enables;
static struct { uint32_t session; } transaction = {.session = 1};
static int hw_enable_writes(const void *blob, size_t bytes) { (void)blob; (void)bytes; ++hw_enables; return 1; }
static int retirement_enable(void) { ++retirement_enables; return 1; }
struct hw { int (*enable_writes)(const void *, size_t); };
static const struct hw hardware = {hw_enable_writes}, *hw = &hardware;
#define SS_STACK_CALL(tag, fn) (fn)
struct request { const void *source; size_t bytes; };

#include "card-write-grant-production.h"

int main(int argc, char **argv)
{
    assert(argc == 2);
    const int c = atoi(argv[1]);
    static const uint8_t bounds[80] = "SSBW0004 the runner's admitted bounds";
    static uint8_t other[80];
    memcpy(other, bounds, sizeof other);
    other[79] ^= 1;
    devices = c == 1 ? SS_DEVICE_RADIO : SS_DEVICE_CARD_WRITE | SS_DEVICE_RADIO;
    fact_count = c == 4 ? 0 : 1;
    facts[0] = (struct ss_input_fact){.address = (uintptr_t)bounds, .bytes = sizeof bounds};
    storage_digest_bytes(bounds, sizeof bounds, facts[0].sha256);
    if (c == 3) facts[0].sha256[0] ^= 1;
    struct request r = {.source = c == 2 ? other : bounds, .bytes = c == 5 ? sizeof bounds - 1 : sizeof bounds};
    const int ok = enable(&r);
    if (!c) {
        assert(ok && writes_enabled == 1 && hw_enables == 1 && retirement_enables == 1 && !os_sd_diag[0]);
        puts("PASS card-write grant: the session's bounds enable writes once");
    } else {
        assert(!ok && !writes_enabled && !hw_enables && !retirement_enables && os_sd_diag[0] == 26);
        printf("PASS card-write grant case %d: refused before the hardware enable\n", c);
    }
    return 0;
}
