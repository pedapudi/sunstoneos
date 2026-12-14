/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_msbc.h"
#include "sunstone_stack_callbacks.h"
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
/* HFP 1.9 Table 5.3: the H2 header's second byte for sequence numbers 0..3. */
static const uint8_t sequence[4] = {0x08, 0x38, 0xc8, 0xf8};

struct bt_msbc *bt_msbc_create(void)
{
    /* The pinned libsbc calls through the function pointers sbc_init_msbc and
     * sbc_init_primitives install: the mSBC frame packer and unpacker and the
     * generic C primitives (no SIMD variant is built). The task stack analysis
     * resolves those calls to these targets and rejects the declaration if the
     * linked library takes any other function's address. */
    SS_STACK_EXTERNAL_UNITS("sbc.c sbc_primitives.c",
        "sbc_init_msbc sbc_encode sbc_decode sbc_finish",
        "msbc_pack_frame@sbc.c msbc_unpack_frame@sbc.c "
        "sbc_analyze_4b_4s_simd@sbc_primitives.c sbc_analyze_4b_8s_simd@sbc_primitives.c "
        "sbc_analyze_1b_8s_simd_odd@sbc_primitives.c sbc_analyze_1b_8s_simd_even@sbc_primitives.c "
        "sbc_enc_process_input_4s_le@sbc_primitives.c sbc_enc_process_input_4s_be@sbc_primitives.c "
        "sbc_enc_process_input_8s_le@sbc_primitives.c sbc_enc_process_input_8s_be@sbc_primitives.c "
        "sbc_calc_scalefactors@sbc_primitives.c sbc_calc_scalefactors_j@sbc_primitives.c");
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
    /* Without a lock, slide until two header bytes appear; the frame then fills. */
    if (!c->locked && (c->used == 0 ? byte != 1 : c->used == 1 && header((uint8_t[]){1, byte}) == 4)) {
        const unsigned passed = c->used + (byte != 1);
        c->used = c->damaged = 0;
        if (c->searching && (c->skipped += passed) >= BT_MSBC_FRAME) {
            c->skipped -= BT_MSBC_FRAME;
            if (byte == 1) c->frame[c->used++] = byte;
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
    const unsigned in_order = !c->locked || seq == c->sequence;
    c->locked = 1;
    c->searching = c->skipped = 0;
    c->sequence = (seq + 1) & 3;
    size_t written = 0;
    if (was_damaged || !in_order || c->frame[59] != 0 ||
        sbc_decode(&c->decoder, c->frame + 2, 57, pcm, BT_MSBC_PCM, &written) != 57 || written != BT_MSBC_PCM)
        return 2;
    return 1;
}
