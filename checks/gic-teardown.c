/* A device owner's close of an interrupt line (os_owner_gic_disable, apps/os/device-owner.c, over gicv3_spi_masked,
 * drivers/gpu/gicv3_spi.c) before it gates the device's clock: it returns success only when the line is disabled and no
 * handler is active for it, so a handler on another core is never left reading a device that has lost its clock.
 * The distributor is a page of memory. The disable write is not modelled: each case starts with ISENABLER clear, as if
 * the write had taken effect, and the "other core" is the sleep hook, which advances RWP and the handler. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gicv3_spi.h"

enum { ISENABLER = 0x100, ISPENDR = 0x200, ISACTIVER = 0x300 };
static uint32_t *gicd;
static unsigned sleeps, rwp_sleeps, active_sleeps;
static uint32_t active_intid;
static int handler_done;

#include "spi.inc"

static volatile uint32_t *word(unsigned offset, uint32_t intid) { return &gicd[(offset + 4 * (intid / 32)) / 4]; }
/* Each sleep is 10 us on the other core: RWP clears after rwp_sleeps, the handler returns after active_sleeps. */
static void os_owner_sleep_us(uint64_t us)
{
    assert(us == 10);
    ++sleeps;
    if (rwp_sleeps && !--rwp_sleeps) gicd[0] &= ~(UINT32_C(1) << 31);
    if (active_sleeps && !--active_sleeps) {
        *word(ISACTIVER, active_intid) &= ~(UINT32_C(1) << (active_intid % 32));
        handler_done = 1;
    }
}
#include "disable.inc"

static void reset(void)
{
    memset(gicd, 0, 0x10000);
    sleeps = rwp_sleeps = active_sleeps = handler_done = 0;
}
static void set(unsigned offset, const struct gicv3_spi *s) { *word(offset, s->intid) |= UINT32_C(1) << (s->intid % 32); }
/* returns_after 0: the handler never returns. */
static void active(const struct gicv3_spi *s, unsigned returns_after)
{
    set(ISACTIVER, s);
    active_intid = s->intid;
    active_sleeps = returns_after;
}

int main(void)
{
    gicd = aligned_alloc(0x10000, 0x10000);
    assert(gicd);
    const struct gicv3_spi irq = {(uintptr_t)gicd, 70}, other = {(uintptr_t)gicd, 71};

    reset();                                        /* masked, idle */
    assert(gicv3_spi_masked(&irq) == 1 && os_owner_gic_disable(&irq) == 1 && sleeps == 0);

    reset(); set(ISENABLER, &irq);                  /* still enabled: not masked */
    assert(gicv3_spi_masked(&irq) == -1 && os_owner_gic_disable(&irq) == 0 && sleeps == 0);

    reset(); active(&irq, 4);                       /* a handler is running: the close waits for it */
    assert(gicv3_spi_masked(&irq) == 0);
    assert(os_owner_gic_disable(&irq) == 1 && handler_done && sleeps == 4);
    assert(gicv3_spi_masked(&irq) == 1);

    reset(); active(&irq, 0);                       /* a handler that never returns: the close fails, bounded */
    assert(os_owner_gic_disable(&irq) == 0 && sleeps == 100 && !handler_done);

    reset(); set(ISPENDR, &irq);                    /* pending but disabled: nothing is forwarded, no wait */
    assert(gicv3_spi_masked(&irq) == 1 && os_owner_gic_disable(&irq) == 1 && sleeps == 0);

    reset(); active(&other, 0);                     /* another line's handler, same register word */
    assert(gicv3_spi_masked(&irq) == 1 && os_owner_gic_disable(&irq) == 1 && sleeps == 0);

    reset(); gicd[0] |= UINT32_C(1) << 31; rwp_sleeps = 2;   /* propagation pending, then a handler */
    active(&irq, 5);
    assert(os_owner_gic_disable(&irq) == 1 && handler_done && sleeps == 5);

    reset(); gicd[0] |= UINT32_C(1) << 31;          /* propagation never completes */
    assert(os_owner_gic_disable(&irq) == 0 && sleeps == 100);

    puts("PASS gic-teardown: a close returns only with the line disabled and no handler active");
    return 0;
}
