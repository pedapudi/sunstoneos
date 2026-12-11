#ifndef SUNSTONE_PVR_JOB_SYNC_H
#define SUNSTONE_PVR_JOB_SYNC_H
/* Service-side sync payloads for Mesa's winsys. One GPU worker serializes
 * calls, including IRQ processing. Only it holds pointers to these records. */
#include "pvr_fw_heap.h"
#include "pvr_job_submit.h"

struct pvr_sync_block;
struct pvr_sync_join;
struct pvr_sync_payload;
struct pvr_job_sync_set {
    struct pvr_fw_heap *heap;
    struct pvr_ccb *queue;
    struct pvr_sync_block *blocks;
    struct pvr_sync_join *joins;
    void (*notify)(void *); /* advance the service event sequence and wake CPU waiters */
    void *context;
    int failed;
};
/* A handle owns one reference. Reset or move replaces its binary payload.
 * Captured job references keep the previous generation alive. */
struct pvr_job_sync { struct pvr_sync_payload *payload; };
enum pvr_sync_kind { PVR_SYNC_BINARY, PVR_SYNC_TIMELINE };
struct pvr_job_sync_point { struct pvr_job_sync sync; uint64_t value; };
struct pvr_job_sync_refs {
    struct pvr_job_sync wait, signal;
    struct pvr_job_sync *destination;
    /* Optional owner of the destination handle storage, released on either
     * acceptance or retirement of a staged binding. Payloads remain captured. */
    void (*release_destination)(void *);
    void *destination_owner;
};

int pvr_job_sync_create(struct pvr_job_sync_set *, struct pvr_job_sync *, enum pvr_sync_kind, uint64_t initial);
void pvr_job_sync_drop(struct pvr_job_sync *);
int pvr_job_sync_reset(struct pvr_job_sync *);
int pvr_job_sync_move(struct pvr_job_sync *dst, struct pvr_job_sync *src);
uint64_t pvr_job_sync_value(struct pvr_job_sync);

/* Bind binary Mesa DM syncs to a stage with id and done already filled. An
 * empty handle omits its command. Complete the heap's map publication and
 * MMU flush before binding. Keep refs across AGAIN and any uncertain kick.
 * accepted() installs a replacement binary generation when the kick succeeds.
 * Keep the destination stable between bind and acceptance. On certain
 * pre-publication refusal retire the references without accepting. */
int pvr_job_sync_bind(struct pvr_job_sync_set *, struct pvr_job_sync wait, struct pvr_job_sync *signal,
                      struct pvr_job_stage *, struct pvr_job_sync_refs *);
void pvr_job_sync_accepted(struct pvr_job_sync_refs *);
/* After the corresponding private completion UPDATE, confirm the GPU's
 * binary signal and publish it to CPU predicates. */
int pvr_job_sync_completed(struct pvr_job_sync_refs *);
void pvr_job_sync_retire(struct pvr_job_sync_refs *);

/* CPU signal and asynchronous null-job join, including wait-before-signal.
 * Mesa timeline values remain 64-bit. Binary waits ignore value. A CPU
 * waiter tests the same predicate between sampling the service event
 * sequence and sleeping until that sequence changes or its deadline. */
int pvr_job_sync_reached(struct pvr_job_sync_point);
int pvr_job_sync_signal(struct pvr_job_sync_set *, struct pvr_job_sync *dst, uint64_t value);
int pvr_job_sync_join(struct pvr_job_sync_set *, const struct pvr_job_sync_point *waits, size_t count,
                      struct pvr_job_sync *dst, uint64_t value);
int pvr_job_sync_progress(struct pvr_job_sync_set *); /* worker on completion IRQ */

/* Mark unused blocks for removal; call again after the ordinary heap flush
 * to return their host metadata. After firmware STOP and heap reset_stopped,
 * abandon handles and references and release all remaining host records. */
int pvr_job_sync_collect(struct pvr_job_sync_set *);
int pvr_job_sync_finish_stopped(struct pvr_job_sync_set *);

/* After a CPU store into an NC sync word, order it before an uncounted GP
 * MTS kick so firmware rechecks queues stalled on a FENCE. */
int pvr_job_sync_wake_firmware(struct pvr_ccb *);
#endif
