#ifndef SUNSTONE_GPU_QUEUE_PEER_H
#define SUNSTONE_GPU_QUEUE_PEER_H
#include "sunstone_app.h"
void gpu_queue_peer_main(const struct ss_grant *);
void gpu_queue_peer_release(void);
/* 1 once the peer owns an accepted queue slot; 0 on timeout. */
int gpu_queue_peer_accepted(uint32_t wait_ticks);
/* 1 after the peer verified and collected its job; 0 when the wait expires. */
int gpu_queue_peer_wait(uint32_t wait_ticks);
/* 1 when a reset failed the peer's first job and it resubmitted, else 0. */
unsigned gpu_queue_peer_resets(void);
/* The peer's task: priority 2, the owner's default, and a 4096-byte stack. */
#define GPU_QUEUE_PEER_COMPOSITION(shared_program) \
    const struct ss_gpu_share ss_gpu_share = { \
        "gpu-queue-peer", 2u, 4096u, gpu_queue_peer_main, &(shared_program) }
#endif
