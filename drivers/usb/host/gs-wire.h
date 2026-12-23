#ifndef SUNSTONE_GS_WIRE_H
#define SUNSTONE_GS_WIRE_H

#include "sunstone_can.h"
#include <stddef.h>
#include <stdint.h>

/* Nine little-endian words starting with fclk_can, followed by the eight
 * nominal or data phase limits. Returns 1 for an exact bitrate. */
int gs_timing(const uint8_t *limits, uint32_t bitrate, uint8_t out[20]);

/* Without timestamps. fd selects the negotiated port mode.
 * Encoding returns the transfer size or zero. Decoding returns 1 on success.
 * UINT32_MAX identifies an incoming CAN frame, all other IDs are TX echoes. */
int gs_encode(uint8_t *out, const struct ss_can_frame *frame, uint32_t echo, int fd, uint8_t channel);
int gs_decode(struct ss_can_frame *frame, uint32_t *echo, const uint8_t *in,
              size_t bytes, int fd, uint8_t channel);

#endif
