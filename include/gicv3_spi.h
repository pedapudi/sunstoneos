#ifndef SUNSTONE_GICV3_SPI_H
#define SUNSTONE_GICV3_SPI_H
#include <stdint.h>

/* Immutable binding for one already-configured shared peripheral interrupt.
 * The platform owns its security group, route, level/edge mode and priority.
 * The distributor uses a mapped Device-nGnRnE address. Calls require EL1 and
 * external serialization with other users of this interrupt. SGIs/PPIs and
 * extended interrupt IDs are outside this interface.
 */
struct gicv3_spi { uintptr_t distributor; uint32_t intid; };

/* Bounded write + DSB, without an RWP spin loop. Success means the disable
 * command was issued, not that it propagated through the distributor. The
 * caller retains its own software mask until rearm finishes. MMIO aborts or
 * a stalled interconnect still require independent platform recovery.
 */
int gicv3_spi_mask(const struct gicv3_spi *);
/* One RWP read; returns 0 while propagation is pending, 1 after set-enable and
 * readback succeed, or -1 for an invalid binding/unwritable enable. A failed
 * readback issues disable before returning; its propagation can still require
 * platform recovery. Enable is not retried. The caller bounds deferred attempts.
 * Neither operation acknowledges, clears pending state, or sends EOI.
 */
int gicv3_spi_rearm(const struct gicv3_spi *);
/* Observe a prior disable: 0 while GICD_CTLR.RWP is set or while the interrupt
 * is still active (a handler taken before the disable has not finished, and may
 * run on another core), 1 after RWP clears, ISENABLER confirms disabled and
 * ISACTIVER is clear, -1 for invalid binding/still enabled. 1 means no handler
 * for this interrupt is running and none will start, so the caller may then
 * gate the device's clock or assert its reset. A pending bit does not stop it
 * (a disabled interrupt is not forwarded); a caller that must reopen without a
 * stale delivery clears it with GICD_ICPENDR once this returns 1.
 * The caller bounds deferred observations; this function issues no writes. */
int gicv3_spi_masked(const struct gicv3_spi *);
#endif
