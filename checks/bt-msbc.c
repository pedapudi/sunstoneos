/* SPDX-License-Identifier: Apache-2.0 */
/* The HFP wideband receive path (drivers/bluetooth/bt_msbc.c) against frames
 * the pinned libsbc encodes: a tone decodes across arbitrary HCI packet
 * boundaries after leading garbage, a lost packet costs exactly the frames it
 * touches, a skipped frame is one loss and costs no other, and a broken
 * alignment is one loss before the decoder locks again. */
#include "bt_msbc.h"
#include <assert.h>
#include <math.h>
#include <sbc/sbc.h>
#include <stdio.h>
#include <string.h>

enum { FRAMES = 64 };
static const uint8_t h2[4] = {0x08, 0x38, 0xc8, 0xf8};
static uint8_t stream[FRAMES * BT_MSBC_FRAME];

static void encode(void)
{
    sbc_t encoder;
    assert(!sbc_init_msbc(&encoder, 0));
    encoder.endian = SBC_LE;
    for (unsigned f = 0; f < FRAMES; ++f) {
        int16_t pcm[120];
        for (unsigned i = 0; i < 120; ++i)
            pcm[i] = (int16_t)lround(8192 * sin(2 * M_PI * 1000.0 * (f * 120 + i) / 16000.0));
        uint8_t *unit = stream + f * BT_MSBC_FRAME;
        ssize_t written = 0;
        assert(sbc_encode(&encoder, pcm, sizeof(pcm), unit + 2, 57, &written) == 240 && written == 57);
        unit[0] = 1, unit[1] = h2[f & 3], unit[59] = 0;
    }
    sbc_finish(&encoder);
}

/* Feeds bytes in packets of `packet` bytes; damaged marks packet index `lost`. */
static void feed(struct bt_msbc *c, const uint8_t *bytes, size_t length, size_t packet, long lost,
                 unsigned *decoded, unsigned *missing, double *energy)
{
    uint8_t pcm[BT_MSBC_PCM];
    for (size_t i = 0; i < length; ++i) {
        const int r = bt_msbc_receive(c, bytes[i], (long)(i / packet) == lost, pcm);
        assert(r >= 0 && r <= 3);
        if (r & 1) {
            ++*decoded;
            for (unsigned j = 0; j < 120; ++j) {
                const int16_t v = (int16_t)(pcm[2 * j] | pcm[2 * j + 1] << 8);
                *energy += (double)v * v;
            }
        }
        if (r & 2) ++*missing;
    }
}

int main(void)
{
    encode();
    struct bt_msbc *c = bt_msbc_create();
    assert(c);
    uint8_t silence[BT_MSBC_FRAME], second[BT_MSBC_FRAME];
    bt_msbc_silence(c, silence);
    bt_msbc_silence(c, second);
    assert(silence[0] == 1 && silence[1] == h2[0] && second[1] == h2[1] && silence[59] == 0 &&
           !memcmp(silence + 2, second + 2, 57));

    /* Leading garbage that ends in two headers no frame follows, then the stream in 49-byte packets. */
    uint8_t joined[11 + sizeof(stream)] = {0x55, 0x01, 0x99, 0x00, 0x13, 0x08, 0x77, 0x01, 0x08, 0x01, 0x38};
    memcpy(joined + 11, stream, sizeof(stream));
    unsigned decoded = 0, missing = 0;
    double energy = 0;
    feed(c, joined, sizeof(joined), 49, -1, &decoded, &missing, &energy);
    assert(decoded == FRAMES && missing == 0);
    const double rms = sqrt(energy / (FRAMES * 120.0));
    assert(rms > 4000 && rms < 7500);     /* the tone's RMS is 8192 / sqrt(2), about 5793 */

    /* The next headset starts in silence, even after the previous one sent a tone. */
    bt_msbc_resync(c);
    decoded = missing = 0;
    energy = 0;
    feed(c, silence, sizeof(silence), 48, -1, &decoded, &missing, &energy);
    assert(decoded == 1 && missing == 0 && energy == 0);

    /* A lost 24-byte packet inside frame 10 costs that frame only. */
    bt_msbc_resync(c);
    decoded = missing = 0;
    feed(c, stream, sizeof(stream), 24, 10 * BT_MSBC_FRAME / 24 + 1, &decoded, &missing, &energy);
    assert(decoded == FRAMES - 1 && missing == 1);

    /* A frame skipped by the radio: one loss, and every frame that arrived. */
    bt_msbc_resync(c);
    decoded = missing = 0;
    feed(c, stream, 5 * BT_MSBC_FRAME, 60, -1, &decoded, &missing, &energy);
    feed(c, stream + 6 * BT_MSBC_FRAME, sizeof(stream) - 6 * BT_MSBC_FRAME, 60, -1, &decoded, &missing, &energy);
    assert(decoded == FRAMES - 1 && missing == 1);

    /* 17 bytes dropped mid-frame: the broken frame, the misaligned one after it, then lock again. */
    bt_msbc_resync(c);
    decoded = missing = 0;
    feed(c, stream, 3 * BT_MSBC_FRAME + 20, 60, -1, &decoded, &missing, &energy);
    feed(c, stream + 3 * BT_MSBC_FRAME + 37, sizeof(stream) - 3 * BT_MSBC_FRAME - 37, 60, -1,
         &decoded, &missing, &energy);
    /* 2.7 frames of time are gone: two marked, the rest passed over in the search. */
    assert(missing == 2 && decoded == FRAMES - 3);

    /* The search passes over a frame of time, and the byte at its end starts the next frame. That byte came in a
     * damaged packet, so the frame is reported lost. */
    bt_msbc_resync(c);
    decoded = missing = 0;
    feed(c, stream, 3 * BT_MSBC_FRAME, 60, -1, &decoded, &missing, &energy);
    uint8_t noise[2 * BT_MSBC_FRAME] = {[2 * BT_MSBC_FRAME - 1] = 1}, pcm[BT_MSBC_PCM];
    feed(c, noise, sizeof(noise), 60, -1, &decoded, &missing, &energy);
    assert(decoded == 3 && missing == 1);
    assert(bt_msbc_receive(c, stream[3 * BT_MSBC_FRAME], 1, pcm) == 2);
    int last = 0;
    for (size_t i = 1; i < BT_MSBC_FRAME; ++i) last = bt_msbc_receive(c, stream[3 * BT_MSBC_FRAME + i], 0, pcm);
    assert(last == 2);
    printf("PASS mSBC receive: %d frames across packet boundaries, loss marks only the touched frames\n", FRAMES);
    return 0;
}
