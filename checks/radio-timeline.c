/* The radio's event timeline (include/radio_timeline.h): silences found only inside a phase, the events either side
 * kept, the longest kept when there are more, a long span cut at its middle, and the section encoded whole. Writes
 * the encoded section to the file named by its argument for the decoder (checks/radio-timeline.py). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "radio_timeline.h"

static uint64_t clock_us = 1000000u;
static uint64_t fake_now(void) { return clock_us; }
static struct radio_timeline t;
static void at(uint64_t us, unsigned kind, unsigned a, unsigned b)
{ clock_us = 1000000u + us; radio_timeline_log(&t, kind, a, b); }
static const struct radio_timeline_gap *kept(uint32_t start_us)
{
    for (unsigned i = 0; i < RADIO_TIMELINE_GAPS; ++i)
        if (t.gap[i].head.events && t.gap[i].head.start_us == start_us) return &t.gap[i];
    return NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    radio_timeline_start(&t, fake_now);
    /* Before any phase a long silence is not one. */
    at(0, RADIO_TL_RX_READ, 1, 128); at(500000, RADIO_TL_RX_READ, 1, 128);
    assert(t.silences == 0);
    /* Phase 1: receive reads every millisecond, then 150 ms of writes alone, then a read. */
    at(600000, RADIO_TL_PHASE, 1, 0);
    uint64_t us = 600000;
    for (unsigned i = 0; i < 50; ++i) { us += 1000; at(us, RADIO_TL_RX_READ, 2, 256); at(us + 10, RADIO_TL_TX_END, 1, 0); }
    const uint64_t rx_start = us;
    for (unsigned i = 0; i < 150; ++i) { us += 1000; at(us, RADIO_TL_TX_START, 1, 400); at(us + 10, RADIO_TL_TX_END, 1, 0); }
    us += 1000; at(us, RADIO_TL_RX_READ, 3, 384);
    assert(t.silences == 1 && t.capture >= 0);
    const struct radio_timeline_gap *g = kept((uint32_t)rx_start);
    assert(g && g->head.direction == 0 && g->head.phase == 1 && g->head.end_us == us && g->head.cut == RADIO_TIMELINE_NO_CUT);
    /* It holds the read that began the silence, the 64 events before it, and the read that ended it. */
    assert(g->event[RADIO_TIMELINE_BEFORE].kind == RADIO_TL_RX_READ && g->event[RADIO_TIMELINE_BEFORE].us == rx_start);
    assert(g->event[g->head.events - 1].kind == RADIO_TL_RX_READ && g->event[g->head.events - 1].us == us);
    const unsigned before_after = g->head.events;
    for (unsigned i = 0; i < RADIO_TIMELINE_AFTER + 5; ++i) { us += 100; at(us, RADIO_TL_CREDIT, 100, 1); }
    assert(t.capture < 0 && g->head.events == before_after + RADIO_TIMELINE_AFTER);
    printf("receive silence of %u ms kept with %u events\n", (unsigned)((g->head.end_us - g->head.start_us) / 1000u),
           g->head.events);
    /* A transmit silence of 300 ms whose span holds more events than a gap keeps: its first and last parts are kept
     * and cut marks the join. */
    at(us += 1000, RADIO_TL_TX_END, 1, 0);
    const uint64_t tx_start = us;
    for (unsigned i = 0; i < 3000; ++i) { us += 100; at(us, RADIO_TL_RX_STATUS, 0, 0); }
    at(us += 100, RADIO_TL_TX_END, 1, 0);
    g = kept((uint32_t)tx_start);
    assert(g && g->head.direction == 1 && g->head.cut != RADIO_TIMELINE_NO_CUT && g->head.events == RADIO_TIMELINE_GAP_EVENTS - RADIO_TIMELINE_AFTER);
    assert(g->event[RADIO_TIMELINE_BEFORE].us == tx_start && g->event[g->head.events - 1].us == us);
    assert(g->event[g->head.cut].us > g->event[g->head.cut - 1].us + 100u);
    printf("transmit silence of %u ms cut at event %u\n", (unsigned)((g->head.end_us - g->head.start_us) / 1000u), g->head.cut);
    /* Four more silences of 110 to 140 ms: the four longest of all six are kept. */
    for (unsigned k = 0; k < 4; ++k) {
        at(us += 1000, RADIO_TL_RX_READ, 1, 128); at(us + 1, RADIO_TL_TX_END, 1, 0);
        us += 110000u + k * 10000u; at(us, RADIO_TL_RX_READ, 1, 128); at(us + 1, RADIO_TL_TX_END, 1, 0);
    }
    assert(t.silences == 11); /* the receive silence spanning the transmit one ends at the first read here */
    unsigned shortest = UINT32_MAX;
    for (unsigned i = 0; i < RADIO_TIMELINE_GAPS; ++i) {
        const unsigned length = t.gap[i].head.end_us - t.gap[i].head.start_us;
        if (length < shortest) shortest = length;
    }
    assert(shortest >= 120000u);
    /* The phase ends inside a silence: it is closed at the phase's end. */
    at(us += 1000, RADIO_TL_RX_READ, 1, 128);
    at(us += 200000, RADIO_TL_PHASE, 5, 0);
    assert(t.phase == 0 && kept((uint32_t)(us - 200000)));
    radio_timeline_finish(&t);
    assert(t.capture < 0);
    const size_t bytes = radio_timeline_bytes(&t);
    uint8_t *out = malloc(bytes);
    assert(out && radio_timeline_encode(&t, out) == out + bytes);
    FILE *f = fopen(argv[1], "wb");
    assert(f && fwrite(out, 1, bytes, f) == bytes && !fclose(f));
    free(out);
    printf("timeline: %u events logged, %u silences, %zu bytes encoded\n", t.head, t.silences, bytes);
    return 0;
}
