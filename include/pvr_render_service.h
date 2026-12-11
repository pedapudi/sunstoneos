#ifndef SUNSTONE_PVR_RENDER_SERVICE_H
#define SUNSTONE_PVR_RENDER_SERVICE_H
#include "pvr_render_job.h"
#include "pvr_render_texture.h"
#include <stdatomic.h>
struct a733_gpu_graphics_memory;
struct pvr_gpu_service;
enum pvr_render_service_phase { PVR_RENDER_SERVICE_NEW, PVR_RENDER_SERVICE_BOUND,
    PVR_RENDER_SERVICE_READY, PVR_RENDER_SERVICE_FORMAT_GEOMETRY,
    PVR_RENDER_SERVICE_FORMAT_FRAGMENT, PVR_RENDER_SERVICE_SUBMIT,
    PVR_RENDER_SERVICE_TIMELINES, PVR_RENDER_SERVICE_INVALIDATE,
    PVR_RENDER_SERVICE_OUTPUT, PVR_RENDER_SERVICE_COMPLETE, PVR_RENDER_SERVICE_FAILED,
    PVR_RENDER_SERVICE_TEXTURE_PREPARE, PVR_RENDER_SERVICE_CLEANUP, PVR_RENDER_SERVICE_CLEANED };
enum pvr_render_service_error { PVR_RENDER_SERVICE_NO_ERROR, PVR_RENDER_SERVICE_ADMISSION,
    PVR_RENDER_SERVICE_CLOCK, PVR_RENDER_SERVICE_QUEUE, PVR_RENDER_SERVICE_TIMELINE,
    PVR_RENDER_SERVICE_RESULT, PVR_RENDER_SERVICE_MEMORY, PVR_RENDER_SERVICE_RESET };
/* Embedded in the actual native graphics owner. No arbitrary provider binds
 * this object. Every request is serialized by the privileged GPU service.
 * Fixed clear runs once; draw frames reuse only completed retained contexts.
 * Fault or completion retains all native parents. */
struct pvr_render_service {
    struct a733_gpu_graphics_memory *owner;
    struct pvr_cccb geometry, fragment;
    struct pvr_cccb_pair pair;
    struct pvr_render_job_image image;
    struct pvr_render_program_image programs;
    uint64_t epoch, deadline, last_now;
    uint32_t phase, error, checked, sequence;
    atomic_uint draw_state; /* 0 free, 1 copying, 2 queued; scoped producer storage. */
    uint64_t draw_ticket,draw_epoch;
    uint32_t draw_client,draw_count,draw_bytes,draw_accepted,draw_previous;
    unsigned char draw_copy[PVR_RENDER_DRAW_BYTES];
    /* Copied output becomes readable only at COMPLETE, after both timelines,
     * coherent reads, every pixel/guard and the final deadline observation. */
    uint32_t pixels[PVR_RENDER_WIDTH*PVR_RENDER_HEIGHT];
    /* Texture profiles: WRITE places each upload byte in the vertex, index or
     * texture area while no frame is in flight. Batch records occupy the tail
     * of the command region until the worker encodes the VDM and PPP state.
     * PRESENT and READ use the output frame in place. */
    atomic_uint texture_state,texture_output_state;
    struct pvr_render_texture_request texture_request;
    struct pvr_render_texture_input texture_input;
    struct pvr_render_texture_layout texture_layout;
    uint32_t payload_checked; /* The payload mapping was translated at the first BEGIN. */
    uint64_t texture_ticket,texture_epoch,texture_generation,texture_draft_deadline;
    uint64_t texture_output_ticket;
    uint32_t texture_client,texture_output_client,texture_output_frame;
    uint32_t texture_received,texture_total,texture_previous,texture_cursor,texture_render_state;
    uint32_t texture_draft,texture_preparing,texture_output_offset,texture_output_bytes;
};
int pvr_render_service_begin(struct pvr_render_service *, uint64_t deadline);
/* Worker only: validate the complete copied input before touching backing.
 * Return 1 accepted,0 invalid,-1 retained memory/submission failure. */
int pvr_render_service_draw(struct pvr_render_service *,const void *,size_t,uint32_t,uint64_t deadline);
int pvr_render_service_draw_next(struct pvr_render_service *,uint32_t previous,
    const void *,size_t,uint32_t,uint64_t deadline);
/* Internal worker only: validate unused/completed context and initialize unused
 * rings without a job. format performs one existing ring-format step. */
int pvr_render_service_cleanup_prepare(struct pvr_render_service *,uint64_t);
int pvr_render_service_cleanup_format(struct pvr_render_service *);
int pvr_render_service_poll(struct pvr_render_service *);
void pvr_render_service_abort(struct pvr_render_service *, unsigned error);
int pvr_render_service_texture_request(struct pvr_render_service *,uint64_t deadline);
#endif
