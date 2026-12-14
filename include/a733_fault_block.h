#ifndef SUNSTONE_A733_FAULT_BLOCK_H
#define SUNSTONE_A733_FAULT_BLOCK_H
/* What a device's fault path did to its own block: the controller's reset and its own bus and module clock gates.
 *
 * Purpose: releasing a faulted device's claims leaves its hardware running in an unknown state. The fault is contained
 * when that device's block is held in reset with its own clocks gated and no shared parent (a parent clock, PLL, fabric
 * register, rail or PMIC output) has been written, so every other device keeps what it uses; a restart is then the
 * driver's documented init from reset. A driver makes these writes once, at its first fault, with its own register
 * callbacks under the platform register lock, changing only its own bits of a shared word. Where it cannot (the lock
 * was not had in time, or a write was refused), it records UNKNOWN and stops: no retry and no loop on hardware.
 * A fault that comes before the driver has opened its block leaves the block as the driver found it. */
#include "a733_fault_order.h"
enum a733_fault_block {
    A733_FAULT_BLOCK_UNOPENED, /* no fault, or the fault came before the driver opened its block */
    A733_FAULT_BLOCK_OFF,      /* own reset asserted and own gates off */
    A733_FAULT_BLOCK_UNKNOWN,  /* the lock or a write failed: the block may still be clocked */
};
/* The fault path's wait for the register lock. Other holders keep it for one register sequence, microseconds long;
 * two scheduler ticks (1 ms each in the OS images) are a wide margin over that and short beside any service bound.
 * A holder that keeps it longer has stalled, and the fault records UNKNOWN rather than wait on it. Chosen, not
 * measured. */
#define A733_FAULT_LOCK_US UINT64_C(2000)
#endif
