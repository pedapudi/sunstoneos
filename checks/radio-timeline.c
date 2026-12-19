/* The radio's event timeline (include/radio_timeline.h): silences found only inside a phase, the events either side
 * kept, the longest kept when there are more, a long span cut at its middle, and the section encoded whole. Writes
 * the encoded section to the file named by its argument for the decoder (checks/radio-timeline.py). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "radio_timeline.h"

static uint64_t clock_us = 1000000u;
static uint64_t fake_now(void) { return clock_us; }
/* The IP task's time running, ready and blocked: half the clock running and a quarter ready. */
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
    assert(t.silences == 1 && t.capture != NULL);
    const struct radio_timeline_gap *g = kept((uint32_t)rx_start);
    assert(g && g->head.direction == 0 && g->head.phase == 1 && g->head.end_us == us && g->head.cut == RADIO_TIMELINE_NO_CUT);
    /* It holds the read that began the silence, the 64 events before it, and the read that ended it. */
    assert(g->event[RADIO_TIMELINE_BEFORE].kind == RADIO_TL_RX_READ && g->event[RADIO_TIMELINE_BEFORE].us == rx_start);
    assert(g->event[g->head.events - 1].kind == RADIO_TL_RX_READ && g->event[g->head.events - 1].us == us);
    const unsigned before_after = g->head.events;
    for (unsigned i = 0; i < RADIO_TIMELINE_AFTER + 5; ++i) { us += 100; at(us, RADIO_TL_CREDIT, 100, 1); }
    assert(!t.capture && g->head.events == before_after + RADIO_TIMELINE_AFTER);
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
    /* Echoes are followed in the current-flow uploads alone: one outside them is in neither the list nor a window. */
    at(us += 1000, RADIO_TL_ECHO_RX, 1, 0); at(us += 1000, RADIO_TL_ECHO_WRITE, 1, 0);
    at(us += 100, RADIO_TL_TX_START, 1, 100); at(us += 100, RADIO_TL_TX_END, 1, 0);
    assert(t.echo_logged == 0 && !t.echo_window[0].head.events);
    /* Four echoes of 20 to 50 ms on the board, the 50 ms one replied to after the 40 ms one; reads and writes every
     * 5 ms so no silence falls among them. The three longest are kept, each from its request to the write that ended
     * after its reply was taken. */
    at(us += 1000, RADIO_TL_PHASE, RADIO_TIMELINE_ECHO_PHASE, 0);
    const unsigned span_ms[4] = { 20, 30, 50, 40 };
    for (unsigned e = 0; e < 4; ++e) {
        const uint64_t rx = us += 1000;
        at(rx, RADIO_TL_ECHO_RX, 10 + e, 3);
        at(rx + 200, RADIO_TL_ECHO_TAKE, 10 + e, 0);
        at(rx + 300, RADIO_TL_ECHO_REPLY, 10 + e, 1);
        for (uint64_t x = rx + 5000; x < rx + span_ms[e] * 1000u - 1000u; x += 5000) {
            at(x, RADIO_TL_RX_READ, 1, 128); at(x + 10, RADIO_TL_TX_START, 4, 1400); at(x + 20, RADIO_TL_TX_END, 4, 0);
        }
        /* The reply is taken while a write is in flight: the write after it carries the reply. */
        const uint64_t end = rx + span_ms[e] * 1000u;
        at(end - 900, RADIO_TL_TX_START, 4, 1400); at(end - 800, RADIO_TL_ECHO_WRITE, 10 + e, 7);
        at(end - 700, RADIO_TL_TX_END, 4, 0);
        assert(t.open[0].state + t.open[1].state + t.open[2].state + t.open[3].state > 0);
        at(end - 100, RADIO_TL_TX_START, 2, 600); at(end, RADIO_TL_TX_END, 2, 0);
        us = end;
    }
    /* Each echo lists its five steps. */
    assert(t.echo_logged == 4u * 5u && t.echo[4].kind == RADIO_TL_ECHO_SENT && t.echo[4].a == 10 && t.echo[4].b == 2);
    unsigned echo_ms = 0;
    for (unsigned i = 0; i < RADIO_TIMELINE_ECHO_WINDOWS; ++i) {
        const struct radio_timeline_echo_window *w = &t.echo_window[i];
        assert(w->head.direction == RADIO_TIMELINE_ECHO && w->head.phase == RADIO_TIMELINE_ECHO_PHASE);
        assert(w->event[RADIO_TIMELINE_BEFORE].kind == RADIO_TL_ECHO_RX && w->event[RADIO_TIMELINE_BEFORE].us == w->head.start_us);
        echo_ms += (w->head.end_us - w->head.start_us) / 1000u;
    }
    assert(echo_ms == 30 + 40 + 50);
    printf("echoes: %u events listed, the three longest of four kept\n", t.echo_logged);
    /* The owner's passes by what they did, and its waits: a 30 us pass with a write, a 20 us pass with a status read
     * alone, a 10 us empty pass, and the waits between them. */
    const struct radio_timeline_passes before = t.passes[RADIO_TIMELINE_ECHO_PHASE];
    at(us += 100, RADIO_TL_WAKE, 0, 0); at(us + 10, RADIO_TL_TX_START, 1, 100); at(us += 30, RADIO_TL_SLEEP, 0, 0);
    at(us += 50, RADIO_TL_WAKE, 0, 0); at(us + 5, RADIO_TL_RX_STATUS, 0, 0); at(us += 20, RADIO_TL_SLEEP, 0, 0);
    at(us += 40, RADIO_TL_WAKE, 0, 0); at(us += 10, RADIO_TL_SLEEP, 0, 0);
    const struct radio_timeline_passes *after = &t.passes[RADIO_TIMELINE_ECHO_PHASE];
    assert(after->n[RADIO_PASS_DATA] == before.n[RADIO_PASS_DATA] + 1 && after->us[RADIO_PASS_DATA] == before.us[RADIO_PASS_DATA] + 30);
    assert(after->n[RADIO_PASS_REGISTERS] == before.n[RADIO_PASS_REGISTERS] + 1 &&
           after->us[RADIO_PASS_REGISTERS] == before.us[RADIO_PASS_REGISTERS] + 20);
    assert(after->n[RADIO_PASS_EMPTY] == before.n[RADIO_PASS_EMPTY] + 1 && after->us[RADIO_PASS_EMPTY] == before.us[RADIO_PASS_EMPTY] + 10);
    assert(after->n[RADIO_PASS_WAIT] == before.n[RADIO_PASS_WAIT] + 2 && after->us[RADIO_PASS_WAIT] == before.us[RADIO_PASS_WAIT] + 90);
    /* The owner's interrupt wakes by interrupt-to-running time in the phase 2 (the echo phase here): 90 of 100 us, 9 of
     * 400 us and one of 5,000 us, then listed as the phase ends; the decoder's bounds for each bucket must hold the time (checks/radio-timeline.py). */
    const uint32_t wake[] = {100, 400, 5000};
    const unsigned wakes[] = {90, 9, 1};
    for (unsigned k = 0; k < 3; ++k)
        for (unsigned i = 0; i < wakes[k]; ++i) radio_timeline_irq_run(&t, wake[k] + (i % 3));
    assert(radio_irq_run_bucket(0) == 0 && radio_irq_run_bucket(3) == 3 && radio_irq_run_bucket(4) == 4 &&
           radio_irq_run_bucket(8) == 8 && radio_irq_run_bucket(9) == 8 && radio_irq_run_bucket(10) == 9 &&
           radio_irq_run_bucket(114688) == 63 && radio_irq_run_bucket(UINT32_MAX) == 63);
    assert(t.irq_run[RADIO_TIMELINE_ECHO_PHASE].max_us == 5000);
    radio_timeline_irq_run_list(&t, RADIO_TIMELINE_ECHO_PHASE);
    assert(!t.irq_run[RADIO_TIMELINE_ECHO_PHASE].max_us);
    radio_timeline_finish(&t);
    assert(!t.capture);
    const size_t bytes = radio_timeline_bytes(&t);
    uint8_t *out = malloc(bytes);
    assert(out && radio_timeline_encode(&t, out) == out + bytes);
    FILE *f = fopen(argv[1], "wb");
    assert(f && fwrite(out, 1, bytes, f) == bytes && !fclose(f));
    free(out);
    printf("timeline: %u events logged, %u silences, %zu bytes encoded\n", t.head, t.silences, bytes);
    return 0;
}
