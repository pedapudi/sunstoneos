/* Receive reordering per TID (reorder.h). */
#include "reorder.h"

#include <string.h>

#define SN_MASK 0xfffu
#define SN_HALF 0x800u

static uint16_t sn_diff(uint16_t a, uint16_t b) { return (uint16_t)((a - b) & SN_MASK); }

void reorder_init(struct reorder *r, uint32_t hold_us, uint32_t frame_max, reorder_deliver *deliver, void *ctx,
                  void *(*alloc)(void *, size_t), void (*release)(void *, void *, size_t))
{
    memset(r, 0, sizeof *r);
    r->hold_us = hold_us;
    r->frame_max = frame_max;
    r->deliver = deliver;
    r->ctx = ctx;
    r->alloc = alloc;
    r->release = release;
}

void reorder_fini(struct reorder *r)
{
    for (unsigned i = 0; i < REORDER_TIDS; i++)
        if (r->tid[i].store)
            r->release(r->ctx, r->tid[i].store, (size_t)REORDER_WINDOW * r->frame_max);
}

/* Deliver the held frames from the window start while they are in sequence. */
static void release_run(struct reorder *r, struct reorder_tid *t, uint64_t now)
{
    for (;;) {
        unsigned slot = t->start % REORDER_WINDOW;
        if (!t->len[slot])
            break;
        size_t len = t->len[slot];
        t->len[slot] = 0;
        t->held--;
        t->start = (uint16_t)((t->start + 1) & SN_MASK);
        r->deliver(r->ctx, t->store + (size_t)slot * r->frame_max, len);
    }
    if (t->held)
        t->gap_since = now; /* The next gap waits from now, as the vendor re-arms its timer. */
}

/* Move the window start to `to`, delivering held frames below it in order and skipping the gaps between them. */
static void advance_to(struct reorder *r, struct reorder_tid *t, uint16_t to)
{
    while (t->start != to && t->held) {
        unsigned slot = t->start % REORDER_WINDOW;
        if (t->len[slot]) {
            size_t len = t->len[slot];
            t->len[slot] = 0;
            t->held--;
            r->deliver(r->ctx, t->store + (size_t)slot * r->frame_max, len);
        } else {
            r->skipped_gaps++;
        }
        t->start = (uint16_t)((t->start + 1) & SN_MASK);
    }
    t->start = to;
}

void reorder_rx(struct reorder *r, unsigned tid, uint16_t seq, const uint8_t *frame, size_t len, uint64_t now)
{
    if (tid >= REORDER_TIDS) {
        r->deliver(r->ctx, frame, len);
        return;
    }
    struct reorder_tid *t = &r->tid[tid];
    seq &= SN_MASK;
    if (!t->started) {
        t->started = true;
        t->start = seq;
    }
    uint16_t d = sn_diff(seq, t->start);
    if (d == 0 && !t->held) {
        t->start = (uint16_t)((seq + 1) & SN_MASK);
        r->deliver(r->ctx, frame, len);
        return;
    }
    if (d >= SN_HALF) {
        r->late_frames++;
        r->deliver(r->ctx, frame, len);
        return;
    }
    if (d >= REORDER_WINDOW) {
        advance_to(r, t, (uint16_t)((seq - (REORDER_WINDOW - 1)) & SN_MASK));
        d = REORDER_WINDOW - 1;
    }
    if (d == 0) {
        if (now - t->gap_since > r->fill_wait_max_us)
            r->fill_wait_max_us = (uint32_t)(now - t->gap_since);
        t->start = (uint16_t)((seq + 1) & SN_MASK);
        r->deliver(r->ctx, frame, len);
        release_run(r, t, now);
        return;
    }
    if (len > r->frame_max) {
        r->deliver(r->ctx, frame, len); /* Larger than any frame the device delivers; nothing to hold it in. */
        return;
    }
    if (!t->store) {
        t->store = r->alloc(r->ctx, (size_t)REORDER_WINDOW * r->frame_max);
        if (!t->store) {
            r->dropped_no_memory++;
            r->deliver(r->ctx, frame, len);
            return;
        }
    }
    unsigned slot = seq % REORDER_WINDOW;
    if (t->len[slot]) {
        r->duplicates++;
        return;
    }
    memcpy(t->store + (size_t)slot * r->frame_max, frame, len);
    t->len[slot] = (uint16_t)len;
    if (!t->held++)
        t->gap_since = now;
    r->held_frames++;
    if (t->len[t->start % REORDER_WINDOW])
        release_run(r, t, now); /* A window moved by this frame may now start at a held one. */
}

void reorder_flush(struct reorder *r, unsigned tid)
{
    if (tid >= REORDER_TIDS || !r->tid[tid].started)
        return;
    struct reorder_tid *t = &r->tid[tid];
    for (unsigned i = 0; i < REORDER_WINDOW && t->held; i++) {
        unsigned slot = (t->start + i) % REORDER_WINDOW;
        if (t->len[slot]) {
            size_t len = t->len[slot];
            t->len[slot] = 0;
            t->held--;
            r->deliver(r->ctx, t->store + (size_t)slot * r->frame_max, len);
        }
    }
    t->started = false;
    r->flushes++;
}

uint64_t reorder_deadline(const struct reorder *r)
{
    uint64_t d = UINT64_MAX;
    for (unsigned i = 0; i < REORDER_TIDS; i++)
        if (r->tid[i].held && r->tid[i].gap_since + r->hold_us < d)
            d = r->tid[i].gap_since + r->hold_us;
    return d;
}

void reorder_timers(struct reorder *r, uint64_t now)
{
    for (unsigned i = 0; i < REORDER_TIDS; i++) {
        struct reorder_tid *t = &r->tid[i];
        if (!t->held || now < t->gap_since + r->hold_us)
            continue;
        /* The gap is given up: skip to the first held frame and deliver from there. */
        r->expired_holds++;
        uint16_t to = t->start;
        while (!t->len[to % REORDER_WINDOW]) {
            to = (uint16_t)((to + 1) & SN_MASK);
            r->skipped_gaps++;
        }
        t->start = to;
        release_run(r, t, now);
    }
}
