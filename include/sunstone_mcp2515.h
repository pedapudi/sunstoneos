#ifndef SUNSTONE_MCP2515_H
#define SUNSTONE_MCP2515_H

#include "sunstone_can.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One application task must reserve SPI3 and the optional INT pin for the
 * entire session. The OS open calls can reuse an existing port or pin.
 * Use CS 0 or 1 and the header position of INT (0 if unwired).
 * Supply the module's oscillator in Hz (8, 16 or 20 MHz). Only exact
 * classic bit rates are accepted. Listen-only mode is silent but can
 * deliver invalid traffic (MCP2515 data sheet section 10.3).
 * Open and close return 1 on success or -1 on failure. Close abandons any
 * pending transmission, which might already have reached the bus. A failed
 * open or close cannot establish that the external controller is silent. */
int ss_mcp2515_open(const struct ss_can_config *config, uint32_t oscillator_hz,
                    unsigned cs, unsigned int_pin);
int ss_mcp2515_close(void);

/* Read returns 1 for a frame or controller event, 0 if empty, -1 on
 * failure. SS_CAN_ERROR carries EFLG and CANINTF in data[0..1].
 * SS_CAN_OVERFLOW means that at least one receive buffer overran.
 * If RX1 fills during an RX0 read and RX0 refills before the next
 * status check, the controller gives no arrival order for that pair. */
int ss_mcp2515_read(struct ss_can_frame *frame);
/* Write returns 1 for one attempt. Read its result before the next write.
 * Result 1 means the controller reported successful transmission. Both
 * return 0 while busy and -1 on failure (including lost arbitration).
 * Bound the wait in the application. Close after a transport failure. */
int ss_mcp2515_write(const struct ss_can_frame *frame);
/* Same as write, with an absolute submission deadline (ss_counter_ticks()/24,
 * UINT64_MAX for no expiry). Checks before loading and before requesting
 * transmission. SS_CAN_EXPIRED leaves no result to collect for this frame.
 * The deadline does not bound SPI completion or bus arbitration. */
int ss_mcp2515_write_until(const struct ss_can_frame *frame, uint64_t deadline_us);
int ss_mcp2515_write_result(void);

/* With INT wired, drain reads and check any pending write result before
 * waiting. Returns 1 for active INT, 0 on timeout or another pin's wake,
 * -1 on failure. Recheck both directions even after a timeout. */
int ss_mcp2515_wait(uint32_t wait_us);

#ifdef __cplusplus
}
#endif
#endif
