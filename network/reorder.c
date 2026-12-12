/* Receive reordering per TID (reorder.h). */
#include "reorder.h"
#include "../include/sunstone_stack_callbacks.h"

#include <string.h>

#define SN_MASK 0xfffu
#define SN_HALF 0x800u

static uint16_t sn_diff(uint16_t a, uint16_t b) { return (uint16_t)((a - b) & SN_MASK); }

/* The window start moves past one number, which was delivered or skipped. */
static void pass(struct reorder_tid *t, bool delivered)
{
    const uint64_t bit = (uint64_t)1 << (t->start % REORDER_WINDOW);
    t->passed = delivered ? t->passed | bit : t->passed & ~bit;
    t->start = (uint16_t)((t->start + 1) & SN_MASK);
}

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
        if (r->tid[i].store) {
            SS_STACK_CALL(reorder.release, r->release)(r->ctx, r->tid[i].store, (size_t)REORDER_WINDOW * r->frame_max);
            r->tid[i].store = NULL;
        }
}

void reorder_reset(struct reorder *r)
{
    for (unsigned i = 0; i < REORDER_TIDS; i++) {
        struct reorder_tid *t = &r->tid[i];
        if (t->store)
            SS_STACK_CALL(reorder.release, r->release)(r->ctx, t->store, (size_t)REORDER_WINDOW * r->frame_max);
        memset(t, 0, sizeof *t);
    }
    r->open = false;
    r->release_after = false;
    r->bytes = 0;
}

/* A slot holds its MPDU's subframes one after another, each as a 2-byte length and its bytes. */
static uint8_t *slot_at(const struct reorder *r, const struct reorder_tid *t, unsigned slot)
{
    return t->store + (size_t)slot * r->frame_max;
}

/* Delivers the MPDU held in `slot` and empties it. */
static void deliver_slot(struct reorder *r, struct reorder_tid *t, unsigned slot)
{
    const uint8_t *p = slot_at(r, t, slot);
    const size_t bytes = t->len[slot];
    t->len[slot] = 0;
    t->held--;
    for (size_t at = 0; at + 2 <= bytes;) {
        const size_t len = (size_t)p[at] | (size_t)p[at + 1] << 8;
        SS_STACK_CALL(reorder.deliver, r->deliver)(r->ctx, p + at + 2, len);
        at += 2 + len;
    }
}

/* Deliver the held MPDUs from the window start while they are in sequence. */
static void release_run(struct reorder *r, struct reorder_tid *t, uint64_t now)
{
    for (;;) {
        unsigned slot = t->start % REORDER_WINDOW;
        if (!t->len[slot])
            break;
        pass(t, true);
        deliver_slot(r, t, slot);
    }
    if (t->held)
        t->gap_since = now; /* The next gap waits from now, as the vendor re-arms its timer. */
}

/* Move the window start to `to`, delivering held MPDUs below it in order and skipping the gaps between them. */
static void advance_to(struct reorder *r, struct reorder_tid *t, uint16_t to)
{
    while (t->start != to && t->held) {
        unsigned slot = t->start % REORDER_WINDOW;
        if (t->len[slot]) {
            pass(t, true);
            deliver_slot(r, t, slot);
        } else {
            r->skipped_gaps++;
            pass(t, false);
        }
    }
    /* The numbers left before `to` were never received. */
    if (sn_diff(to, t->start) >= REORDER_WINDOW)
        t->passed = 0, t->start = to;
    while (t->start != to)
        pass(t, false);
}

static enum reorder_verdict decide(struct reorder *r, unsigned tid, uint16_t seq, uint64_t now)
{
    if (tid >= REORDER_TIDS)
        return REORDER_PASS;
    struct reorder_tid *t = &r->tid[tid];
    seq &= SN_MASK;
    if (!t->started) {
        t->started = true;
        t->start = seq;
        t->passed = 0;
    }
    uint16_t d = sn_diff(seq, t->start);
    if (d == 0 && !t->held) {
        pass(t, true);
        return REORDER_PASS;
    }
    if (d >= SN_HALF) {
        const uint64_t bit = (uint64_t)1 << (seq % REORDER_WINDOW);
        if (sn_diff(t->start, seq) <= REORDER_WINDOW && (t->passed & bit)) {
            r->delivered_duplicates++;
            return REORDER_DROP;
        }
        r->late_frames++;
        if (sn_diff(t->start, seq) <= REORDER_WINDOW)
            t->passed |= bit; /* A second copy of this late MPDU is a duplicate. */
        return REORDER_PASS;
    }
    if (d >= REORDER_WINDOW) {
        advance_to(r, t, (uint16_t)((seq - (REORDER_WINDOW - 1)) & SN_MASK));
        d = REORDER_WINDOW - 1;
    }
    if (d == 0) {
        uint64_t wait = now >= t->gap_since ? now - t->gap_since : 0;
        uint32_t wait32 = wait > UINT32_MAX ? UINT32_MAX : (uint32_t)wait;
        if (wait32 > r->fill_wait_max_us)
            r->fill_wait_max_us = wait32;
        r->filled_gaps++;
        r->fill_wait_us += wait;
        pass(t, true);
        r->release_after = true; /* The held MPDUs that follow go after this one's subframes. */
        return REORDER_PASS;
    }
    if (!t->store) {
        t->store = SS_STACK_CALL(reorder.alloc, r->alloc)(r->ctx, (size_t)REORDER_WINDOW * r->frame_max);
        if (!t->store) {
            r->dropped_no_memory++;
            return REORDER_PASS;
        }
    }
    unsigned slot = seq % REORDER_WINDOW;
    if (t->len[slot]) {
        r->duplicates++;
        return REORDER_DROP;
    }
    r->slot = (uint16_t)slot;
    return REORDER_HOLD;
}

enum reorder_verdict reorder_begin(struct reorder *r, unsigned tid, uint16_t seq, uint64_t now)
{
    if (r->open)
        reorder_end(r, now);
    r->open = true;
    r->release_after = false;
    r->bytes = 0;
    r->open_tid = (uint8_t)(tid < REORDER_TIDS ? tid : REORDER_NO_TID);
    r->verdict = (uint8_t)decide(r, tid, seq, now);
    return (enum reorder_verdict)r->verdict;
}

void reorder_add(struct reorder *r, const uint8_t *frame, size_t len)
{
    if (!r->open || r->verdict == REORDER_DROP)
        return;
    if (r->verdict == REORDER_HOLD) {
        struct reorder_tid *t = &r->tid[r->open_tid];
        uint8_t *p = slot_at(r, t, r->slot);
        if (r->bytes + 2 + len <= r->frame_max) {
            p[r->bytes] = (uint8_t)len, p[r->bytes + 1] = (uint8_t)(len >> 8);
            memcpy(p + r->bytes + 2, frame, len);
            r->bytes += 2 + (uint32_t)len;
            return;
        }
        /* Larger than a slot: the subframes so far and the rest go at once, out of order but none lost, and the
         * number stays a gap until the hold gives it up. */
        r->overflows++;
        r->verdict = REORDER_PASS;
        for (size_t at = 0; at + 2 <= r->bytes;) {
            const size_t n = (size_t)p[at] | (size_t)p[at + 1] << 8;
            SS_STACK_CALL(reorder.deliver, r->deliver)(r->ctx, p + at + 2, n);
            at += 2 + n;
        }
    }
    SS_STACK_CALL(reorder.deliver, r->deliver)(r->ctx, frame, len);
}

void reorder_end(struct reorder *r, uint64_t now)
{
    if (!r->open)
        return;
    r->open = false;
    if (r->open_tid >= REORDER_TIDS)
        return;
    struct reorder_tid *t = &r->tid[r->open_tid];
    if (r->verdict == REORDER_HOLD && r->bytes) {
        t->len[r->slot] = (uint16_t)r->bytes;
        if (!t->held++)
            t->gap_since = now;
        r->held_frames++;
        if (t->len[t->start % REORDER_WINDOW])
            release_run(r, t, now); /* A window moved by this MPDU may now start at a held one. */
    } else if (r->release_after) {
        release_run(r, t, now);
    }
}

void reorder_rx(struct reorder *r, unsigned tid, uint16_t seq, const uint8_t *frame, size_t len, uint64_t now)
{
    reorder_begin(r, tid, seq, now);
    reorder_add(r, frame, len);
    reorder_end(r, now);
}

void reorder_flush(struct reorder *r, unsigned tid)
{
    if (tid >= REORDER_TIDS || !r->tid[tid].started)
        return;
    struct reorder_tid *t = &r->tid[tid];
    for (unsigned i = 0; i < REORDER_WINDOW && t->held; i++) {
        unsigned slot = (t->start + i) % REORDER_WINDOW;
        if (t->len[slot])
            deliver_slot(r, t, slot);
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
        /* The gap is given up: skip to the first held MPDU and deliver from there. */
        r->expired_holds++;
        while (!t->len[t->start % REORDER_WINDOW]) {
            pass(t, false);
            r->skipped_gaps++;
        }
        release_run(r, t, now);
    }
}
