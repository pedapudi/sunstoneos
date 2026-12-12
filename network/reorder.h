/* Receive reordering per traffic identifier (docs/designs/network-stack.md 3.4 step 3).
 *
 * Under a block-ack agreement, an 802.11 receiver must deliver each TID's MPDUs in sequence-number order; the
 * AIC8800's firmware does not, so the driver does. Sequence numbers are 12 bits. An A-MSDU is one MPDU with one
 * sequence number that carries several frames (its subframes): it is held, released and dropped as a unit, as the
 * vendor holds the whole MPDU and splits it only when it delivers it (vendor:rwnx_rx.c:1337-1338, 2242). Below, a
 * "frame" is an MPDU with all its subframes. Each TID keeps the next number it
 * expects (the window start) and a window of 64 numbers after it. The rules follow the vendor driver
 * (vendor:rwnx_rx.c:1398-1466, 1642-1665, aicwf_txrxif.h:191-193):
 *
 *  - A frame at the window start is delivered at once, with the held frames that follow it in sequence.
 *  - A frame inside the window is copied into the TID's store until the gap before it fills, or until `hold` has
 *    passed since the gap was first held; then the window skips to the first held frame.
 *  - A frame beyond the window moves the window so the frame is its last number, releasing the held frames below.
 *  - A frame behind the window start whose number was skipped, a retransmission that came after its gap was given up,
 *    is delivered at once: TCP takes a late segment, where dropping it would cost a retransmission.
 *  - A duplicate is dropped: a number already held, or one of the 64 numbers behind the window start that was
 *    delivered. 802.11's receive reordering discards every frame behind the window start; the vendor driver
 *    delivers them all (vendor:rwnx_rx.c:1588-1611, 1651-1653), which hands TCP a copy of each frame the access
 *    point resends after a lost block acknowledgement. Each TID keeps one bit per number behind its start to tell
 *    the two apart.
 *  - A QoS frame the firmware does not mark ends the TID's agreement: the held frames are delivered in sequence and
 *    the window starts again at the next marked frame (vendor:rwnx_rx.c:1210-1268, 2241-2245).
 *
 * An MPDU is given as reorder_begin, which decides from its number whether it passes, is held or is dropped, then
 * reorder_add for each subframe, then reorder_end; reorder_rx does the three for an MPDU of one frame. A passing
 * MPDU's subframes are delivered as they are added, with no copy. In order, an MPDU costs one comparison. The store,
 * 64 MPDUs of up to `frame_max` bytes (each subframe takes its length plus 2), is allocated at a TID's first gap.
 * MPDUs with no TID (non-QoS) pass straight through. */
#ifndef SUNSTONE_REORDER_H
#define SUNSTONE_REORDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REORDER_TIDS 8
#define REORDER_WINDOW 64
#define REORDER_NO_TID 0xff

typedef void reorder_deliver(void *ctx, const uint8_t *frame, size_t len);
enum reorder_verdict { REORDER_PASS, REORDER_HOLD, REORDER_DROP };

struct reorder_tid {
    bool started;
    uint16_t start;             /* Window start: the next sequence number to deliver. */
    uint16_t held;
    uint64_t gap_since;         /* When the oldest wait began, while frames are held. */
    uint16_t len[REORDER_WINDOW]; /* The bytes a held MPDU's subframes take in its slot; 0: empty slot. */
    /* Bit n % 64: the last number n the window start passed with that slot was delivered (not skipped). Together the
     * bits cover the 64 numbers behind the start. */
    uint64_t passed;
    uint8_t *store;
};

struct reorder {
    struct reorder_tid tid[REORDER_TIDS];
    uint32_t hold_us, frame_max;
    reorder_deliver *deliver;
    void *ctx;
    void *(*alloc)(void *ctx, size_t bytes);
    void (*release)(void *ctx, void *p, size_t bytes);
    uint64_t held_frames, late_frames, duplicates, dropped_no_memory;
    uint64_t delivered_duplicates; /* Frames behind the window start whose number was delivered, dropped. */
    uint64_t filled_gaps, fill_wait_us; /* Gaps whose frame arrived while later frames were held, and their total wait. */
    uint64_t skipped_gaps;      /* Sequence numbers given up, by the hold or by a frame beyond the window. */
    uint64_t expired_holds;     /* Gaps given up because `hold` passed. */
    uint64_t flushes;           /* Agreements ended by an unmarked frame (reorder_flush). */
    uint32_t fill_wait_max_us;  /* The longest a gap waited before its frame arrived. */
    uint64_t overflows;         /* Held MPDUs larger than a slot, delivered at once with their gap left open. */
    /* The MPDU between reorder_begin and reorder_end. */
    bool open, release_after;   /* release_after: it filled the gap at the window start, so held MPDUs follow it. */
    uint8_t verdict, open_tid;
    uint16_t slot;
    uint32_t bytes;
};

void reorder_init(struct reorder *r, uint32_t hold_us, uint32_t frame_max, reorder_deliver *deliver, void *ctx,
                  void *(*alloc)(void *, size_t), void (*release)(void *, void *, size_t));
void reorder_fini(struct reorder *r);
/* One MPDU of `tid` (REORDER_NO_TID for none) numbered `seq`: what becomes of the subframes reorder_add then gives.
 * A begin with an MPDU still open ends that one first. */
enum reorder_verdict reorder_begin(struct reorder *r, unsigned tid, uint16_t seq, uint64_t now);
void reorder_add(struct reorder *r, const uint8_t *frame, size_t len);
void reorder_end(struct reorder *r, uint64_t now);
/* An MPDU of one frame. */
void reorder_rx(struct reorder *r, unsigned tid, uint16_t seq, const uint8_t *frame, size_t len, uint64_t now);
/* Delivers tid's held frames in sequence and forgets its window, before an unmarked frame of that TID is delivered. */
void reorder_flush(struct reorder *r, unsigned tid);
/* Drops all held frames and resets every TID's window on link loss; keeps configuration and statistics. */
void reorder_reset(struct reorder *r);
/* The earliest moment a held frame must be released, or UINT64_MAX. */
uint64_t reorder_deadline(const struct reorder *r);
void reorder_timers(struct reorder *r, uint64_t now);

#endif
