/* A device's fault releases exactly its own clock claims (a733_clock_retain and a733_clock_retain_token are one
 * operation): the registry and every other token keep working, and the faulted device acquires again to restart. */
#include "a733_clock_leases.h"
#include <assert.h>
#include <stdio.h>

static int now(void *cookie, uint64_t *out) { (void)cookie; *out = 1; return 1; }
int main(void)
{
    struct a733_clock_leases r = {0};
    struct a733_clock_token sd, ths, other, again;
    static struct a733_clock_holder clock_holders[3];
    assert(a733_clock_leases_init(&r, now, NULL,A733_CLOCK_HOLDERS(clock_holders)));
    assert(a733_clock_acquire(&r, 10, A733_CLOCK_FABRIC, A733_CLOCK_SDC0, 100, &sd) == A733_CLOCK_OK); /* the SD0 binding */
    assert(a733_clock_acquire(&r, 11, A733_CLOCK_FABRIC, A733_CLOCK_THS, 100, &ths) == A733_CLOCK_OK); /* the thermal service */
    /* The SD0 device faults: its claims go, nothing else changes. */
    assert(a733_clock_retain(&r, &sd) == A733_CLOCK_OK && !atomic_load(&r.failed));
    assert(a733_clock_token_status(&r, &sd) == A733_CLOCK_INVALID);
    assert(a733_clock_retain_token(&r, &sd) == A733_CLOCK_INVALID);                          /* once only */
    assert(a733_clock_token_status(&r, &ths) == A733_CLOCK_OK);                              /* the second client works */
    assert(a733_clock_acquire(&r, 12, 0, A733_CLOCK_I2S0, 100, &other) == A733_CLOCK_OK);    /* and new clients */
    assert(a733_clock_release(&r, &other, 100) == A733_CLOCK_OK);
    /* SD0 restarts after resetting its block: its exclusive scope is free again. */
    assert(a733_clock_acquire(&r, 10, A733_CLOCK_FABRIC, A733_CLOCK_SDC0, 100, &again) == A733_CLOCK_OK);
    /* A second fault, through the other name, is as local. */
    assert(a733_clock_retain_token(&r, &ths) == A733_CLOCK_OK && a733_clock_token_status(&r, &again) == A733_CLOCK_OK);
    struct a733_clock_token forged = {.id = 77, .owner = 1};
    assert(a733_clock_retain(&r, &forged) == A733_CLOCK_INVALID);
    puts("PASS: a client's clock fault releases its own claims; the registry and the other clients keep working");
    return 0;
}
