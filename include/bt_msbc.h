/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_MSBC_H
#define SUNSTONE_BT_MSBC_H
#include <stdint.h>

/* The HFP wideband speech codec, mSBC (HFP 1.9 section 5.7 and appendix A):
 * 16 kHz mono SBC in 57-byte frames of 120 samples, each carried in a 60-byte
 * transparent eSCO unit that starts with the H2 synchronization header (0x01
 * and one of four sequence bytes) and ends with one pad byte. The codec is the
 * pinned libsbc (drivers/bluetooth/msbc-source.json).
 * The decoder follows the byte stream, not the HCI packet boundaries: it
 * locks onto the first valid header that a frame's first byte follows, and
 * while locked every 60 bytes are one frame. A frame that carries a byte from
 * a packet the controller marked lost, whose header differs, or that does not
 * decode is reported lost; a wrong header also ends the lock, and the search
 * starts again at the next byte. A sequence number that jumps says that frames
 * before this one never arrived: one loss is reported, with this frame. */
#define BT_MSBC_FRAME 60u
#define BT_MSBC_PCM 240u    /* 120 signed 16-bit little-endian samples */
#define BT_MSBC_FRAME_US 7500u
struct bt_msbc;
/* Allocates the codec state with libsbc's allocator, once per owner; NULL when it cannot. */
struct bt_msbc *bt_msbc_create(void);
/* Feed one received byte; damaged is nonzero when its HCI packet status was
 * not 0. Returns 0 while a frame is incomplete or no header is found, else
 * bit 1 (2) when one frame was lost and bit 0 (1) when pcm holds one decoded
 * frame; with both, the loss comes before the frame. */
int bt_msbc_receive(struct bt_msbc *, uint8_t byte, unsigned damaged, uint8_t pcm[BT_MSBC_PCM]);
/* Forget the partial frame and the lock, at the start of each audio
 * connection; the synthesis history is kept. */
void bt_msbc_resync(struct bt_msbc *);
/* One transmit unit of encoded silence with the next sequence header. */
void bt_msbc_silence(struct bt_msbc *, uint8_t frame[BT_MSBC_FRAME]);
#endif
