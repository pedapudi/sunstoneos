#ifndef SUNSTONE_OS_VIDEO_UNIT_H
#define SUNSTONE_OS_VIDEO_UNIT_H
/* What the video decoder and encoder services (apps/os/video_decode.c, apps/os/video_encode.c) have in common, as a
 * device owner (apps/os/device-owner.h) runs it: the fault and the phase, the leases of the rail, the clocks and the
 * PCK600 bus, the wait for the power-domain row during the open, and the binding's close. A service gives the
 * parameters in which the two differ: its domain, its fault steps and site, its PCK client, the clock scopes of its
 * PLL, and the binding's open, cancel and close (the registers, PLL and interrupt stay in the bindings,
 * drivers/video/a733_video_platform.c and a733_video_encode_platform.c, and in the service's own interrupt). */
#include <stdatomic.h>
#include <stdint.h>
#include "a733_power_domains.h"
#include "a733_video_unit.h"
#include "device-owner.h"
#include "os.h"

/* The fault steps both services report (ss_video_decode_fault, ss_video_encode_fault); the rest are the service's. Steps
 * below the service's first write-step write nothing, so a refusal there leaves the unit as it was. */
enum {
    VU_STEP_NONE, VU_STEP_RAIL, VU_STEP_CLOCK, VU_STEP_PCK, VU_STEP_SUPPLY, VU_STEP_CONFIG, VU_STEP_ENTRY_WORDS, VU_STEP_ENTRY,
    VU_STEP_ROW, VU_STEP_ROW_TIMEOUT
};
/* The service's phase. A FAULT service gets one close; the close returns it to CLOSED, or leaves it FAULT. */
enum { VU_CLOSED, VU_OPEN, VU_FAULT };
/* The block after the binding gives up on a busy registry or register lock. */
#define VU_BUSY_US 500u

/* The binding's open, cancel and close, on the service's decoder or encoder (include/a733_video_platform.h). */
struct video_unit_calls {
    int (*open)(void *binding, uint64_t deadline);
    int (*cancel)(void *binding);
    int (*close)(void *binding, uint64_t deadline, unsigned faulted);
};
struct video_unit {
    struct os_owner_domain domain;           /* the PCK600 domain's row and the rail token the binding is given */
    struct os_owner *owner;
    void *binding;                           /* the service's decoder or encoder */
    const struct video_unit_calls *calls;
    const struct a733_video_unit *core;      /* the binding's unit core, whose failed flag the open reads */
    const unsigned *cold_step;               /* and its cold start's step */
    unsigned site, cold_fault, close_fault;  /* the board fault site; the service's steps for a cold start and a close that failed */
    unsigned pck_client;
    atomic_uint phase;                       /* VU_*: the owner task writes it, an application task may read it */
    unsigned close_started;                  /* a close has begun since the open; a FAULT service gets one */
    _Atomic uint64_t fault;                  /* step << 32 | value of the first fault since the open */
    uint32_t fault_order;
    enum a733_power_row_state row_state;     /* the row's state at the latest pass of the open */
    uint64_t supply_bound, verified_bound;   /* the open's row bounds, each taken once */
};

/* Before the scheduler: the owner's registration for its stop and the domain's row; 1 done. */
int video_unit_register(struct video_unit *, struct os_owner *, enum os_quiesce_owner, enum os_service, unsigned domain,
    uint64_t owner_id);

/* The fault. A refusal is made before any write: it records the step and value and leaves the phase to the caller (-1). A
 * failure keeps the first fault and enters FAULT (-1); outside a stop the OS records it at once, which makes the service
 * unavailable (os_quiesce_fault_at), and in a stop the service's close follows and reports it only if the close does not
 * return the service to CLOSED: a close that failed, or the refusal of a unit whose failure was uncertain, which no close
 * settles. */
void video_unit_clear(struct video_unit *);
int video_unit_refuse(struct video_unit *, unsigned step, uint32_t value);
int video_unit_fail(struct video_unit *, unsigned step, uint32_t value);
static inline uint32_t video_unit_fault_step(const struct video_unit *u){return (uint32_t)(atomic_load(&u->fault)>>32);}
static inline uint32_t video_unit_fault_value(const struct video_unit *u){return (uint32_t)atomic_load(&u->fault);}
static inline int video_unit_stopping(const struct video_unit *u){return os_quiesce_requested(&u->owner->quiesce);}
/* An open service, or a FAULT one whose close has not started. */
int video_unit_closable(const struct video_unit *);
/* A FAULT service outside a stop, whose close the owner runs at once so that its block is in reset with its clocks gated. */
int video_unit_contained(const struct video_unit *);
/* The result of a stop's close: 1 when the service is CLOSED, otherwise the fault of the service's site is reported (0). */
int video_unit_stopped(struct video_unit *);

/* The leases the open takes before the binding's: the DCDC2 rail, the clock scopes (shared and exclusive) into clock, and the
 * PCK600 bus for the service's PCK client, whose lease and client go to the binding's configuration. 1 held; -1 refused or
 * (a PCK manager in FAULT) failed, with the step and value recorded. */
int video_unit_leases(struct video_unit *, enum os_pck_media_client, a733_clock_mask_t shared, a733_clock_mask_t exclusive,
    struct a733_clock_token *clock, struct a733_gpu_resource_lease *pck, unsigned *power_client);

/* The open. video_unit_open_begin starts a fault lifetime. Each pass calls the binding's open once and waits for the row's
 * answer or the registry's release, bounded as include/a733_power_domains.h says and by the open's limit: 1 open, 0 call again,
 * -1 refused (nothing written, the unit as it was), -2 failed after a write (FAULT). */
void video_unit_open_begin(struct video_unit *);
int video_unit_open_pass(struct video_unit *, uint64_t limit);
/* The close: it begins (1 when the service was FAULT), the binding's close runs until it ends, and the service is CLOSED. */
unsigned video_unit_close_begin(struct video_unit *);
int video_unit_close_binding(struct video_unit *, uint64_t limit, unsigned faulted);
void video_unit_closed(struct video_unit *);

/* The application's memory that holds a job's extent: one it took with ss_memory_acquire, named by its base address, readable
 * (and writable when write) and holding bytes at offset. NULL when it holds none. */
struct video_unit_slot {uint64_t base,bytes;unsigned access;};
const struct video_unit_slot *video_unit_region(uint64_t base,uint64_t offset,uint32_t bytes,int write,struct video_unit_slot *);

/* The binding's time and register-lock callbacks, and the lease clock the open's deadlines are read on. */
uint64_t video_unit_lease_now(void);
uint64_t video_unit_owner_us(void);
int video_unit_timely(uint64_t limit);
int video_unit_now(void *, uint64_t *);
int video_unit_spin_now(void *, uint64_t *);
int video_unit_enter(void *, uint64_t);
int video_unit_leave(void *);
#endif
