/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_msbc.h"
#include <sbc/sbc.h>
#include <stdlib.h>
#include <string.h>

struct bt_msbc {
    sbc_t decoder;
    uint8_t frame[BT_MSBC_FRAME], silence[BT_MSBC_FRAME];
    unsigned used, damaged, locked, sequence, tx_sequence;
    /* Bytes passed over while searching after a lock was lost: each 60 of
     * them is one frame's time and is reported as one lost frame. */
    unsigned searching, skipped;
};
/* The first byte of an mSBC frame (HFP 1.9 appendix A). */
#define MSBC_SYNC 0xadu
/* HFP 1.9 Table 5.3: the H2 header's second byte for sequence numbers 0..3. */
static const uint8_t sequence[4] = {0x08, 0x38, 0xc8, 0xf8};

struct bt_msbc *bt_msbc_create(void)
{
    struct bt_msbc *c = calloc(1, sizeof(*c));
    sbc_t encoder;
    if (!c) return NULL;
    if (sbc_init_msbc(&c->decoder, 0)) { free(c); return NULL; }
    c->decoder.endian = SBC_LE;
    /* The silence unit: one frame encoded from zero samples by a fresh encoder. */
    uint8_t zero[BT_MSBC_PCM] = {0};
    ssize_t bytes = 0;
    int ok = !sbc_init_msbc(&encoder, 0);
    if (ok) {
        encoder.endian = SBC_LE;
        ok = sbc_encode(&encoder, zero, sizeof(zero), c->silence + 2, 57, &bytes) == BT_MSBC_PCM && bytes == 57;
        sbc_finish(&encoder);
    }
    if (!ok) { sbc_finish(&c->decoder); free(c); return NULL; }
    c->silence[0] = 1;
    return c;
}

void bt_msbc_resync(struct bt_msbc *c)
{
    /* Pinned libsbc 2.0 clears the mSBC unpacker on reinit. Instead flush
     * its ten-block synthesis filter with one 15-block silence frame. A
     * non-null output enables synthesis and zero capacity skips the copy. */
    if (c->locked || c->searching)
        sbc_decode(&c->decoder, c->silence + 2, 57, c->frame, 0, NULL);
    c->used = c->damaged = c->locked = c->searching = c->skipped = 0;
}

void bt_msbc_silence(struct bt_msbc *c, uint8_t frame[BT_MSBC_FRAME])
{
    memcpy(frame, c->silence, BT_MSBC_FRAME);
    frame[1] = sequence[c->tx_sequence];
    c->tx_sequence = (c->tx_sequence + 1) & 3;
}

static unsigned header(const uint8_t *frame)
{
    if (frame[0] != 1) return 4;
    for (unsigned i = 0; i < 4; ++i)
        if (frame[1] == sequence[i]) return i;
    return 4;
}

int bt_msbc_receive(struct bt_msbc *c, uint8_t byte, unsigned damaged, uint8_t pcm[BT_MSBC_PCM])
{
    /* Without a lock, slide until the header's two bytes and the codec's synchronization byte appear; the frame then fills.
     * Neither the header's second byte nor that byte can start a header, so only the byte at hand can. */
    if (!c->locked && (c->used == 0 ? byte != 1 : c->used == 1 ? header((uint8_t[]){1, byte}) == 4 :
                       c->used == 2 && byte != MSBC_SYNC)) {
        const unsigned passed = c->used + (byte != 1);
        c->used = c->damaged = 0;
        if (c->searching && (c->skipped += passed) >= BT_MSBC_FRAME) {
            c->skipped -= BT_MSBC_FRAME;
            if (byte == 1) {
                c->frame[c->used++] = byte;
                c->damaged = damaged != 0;
            }
            return 2;
        }
        if (byte != 1) return 0;
    }
    c->frame[c->used++] = byte;
    c->damaged |= damaged != 0;
    if (c->used < BT_MSBC_FRAME) return 0;
    const unsigned seq = header(c->frame);
    const unsigned was_damaged = c->damaged;
    c->used = c->damaged = 0;
    if (seq == 4) {
        /* A locked stream lost its alignment: report the frame, then search again. */
        c->locked = 0;
        c->searching = 1;
        c->skipped = 0;
        return 2;
    }
    const unsigned gap = c->locked && seq != c->sequence ? 2u : 0u;
    c->locked = 1;
    c->searching = c->skipped = 0;
    c->sequence = (seq + 1) & 3;
    size_t written = 0;
    if (was_damaged || c->frame[59] != 0 ||
        sbc_decode(&c->decoder, c->frame + 2, 57, pcm, BT_MSBC_PCM, &written) != 57 || written != BT_MSBC_PCM)
        return 2;
    return (int)(gap | 1u);
}
