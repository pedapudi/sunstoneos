/* What the video decoder and encoder services have in common (apps/os/video-unit.h). */
#include "video-unit.h"
#include "app_large.h"
#include "board.h"
#include "a733_fault_order.h"
#include "a733_gpu_resources.h"
#include "a733_platform_locks.h"
#include "a733_pmic.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "sunstone_stack_callbacks.h"

uint64_t video_unit_lease_now(void){uint64_t t=0;return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;}
uint64_t video_unit_owner_us(void){uint64_t t=0;return a733_pmic_now(&providers.shared.pmic,&t)==1?t:0;}
int video_unit_timely(uint64_t limit){const uint64_t t=video_unit_lease_now();return t&&t<limit&&board_live(NULL);}
int video_unit_now(void *cookie,uint64_t *out){(void)cookie;*out=video_unit_lease_now();return *out?1:-1;}
/* The PLL lock-wait gaps: this core's counter, read without the shared clock's compare-and-swap. The task is pinned to one
 * core, so the reads are monotonic. */
int video_unit_spin_now(void *cookie,uint64_t *out){(void)cookie;*out=os_owner_now_us();return 1;}
int video_unit_enter(void *cookie,uint64_t d)
{(void)cookie;return a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,d)==1?1:0;}
int video_unit_leave(void *cookie){(void)cookie;a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 1;}

int video_unit_register(struct video_unit *u,struct os_owner *owner,enum os_quiesce_owner who,enum os_service service,
    unsigned domain,uint64_t owner_id)
{
    u->owner=owner;
    return os_owner_register(owner,who,service)&&os_owner_domain_register(&u->domain,owner,domain,owner_id);
}

/* --- the fault ------------------------------------------------------------------------------------------------- */
void video_unit_clear(struct video_unit *u){atomic_store(&u->fault,0);}
int video_unit_refuse(struct video_unit *u,unsigned step,uint32_t value){atomic_store(&u->fault,(uint64_t)step<<32|value);return -1;}
/* The fault record the quiesce reports: this service's site, the first fault's step and value. */
static void report(struct video_unit *u)
{
    (void)os_quiesce_fault_at(&u->owner->quiesce,u->fault_order,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|u->site,
        video_unit_fault_step(u)<<24|(video_unit_fault_value(u)&0xffffff),SUNSTONE_CRUMB_HERE());
}
int video_unit_fail(struct video_unit *u,unsigned step,uint32_t value)
{
    uint64_t none=0;
    (void)atomic_compare_exchange_strong(&u->fault,&none,(uint64_t)step<<32|value);
    atomic_store(&u->phase,VU_FAULT);
    (void)a733_fault_order_take(&u->fault_order);
    if(!os_quiesce_stopping(&u->owner->quiesce))report(u);
    return -1;
}
int video_unit_closable(const struct video_unit *u)
{
    const unsigned phase=atomic_load(&u->phase);
    return phase==VU_OPEN||(phase==VU_FAULT&&!u->close_started);
}
int video_unit_contained(const struct video_unit *u)
{return atomic_load(&u->phase)==VU_FAULT&&!u->close_started&&!os_quiesce_stopping(&u->owner->quiesce);}
int video_unit_stopped(struct video_unit *u)
{
    if(atomic_load(&u->phase)==VU_CLOSED)return 1;
    report(u);
    return 0;
}

/* --- the leases ------------------------------------------------------------------------------------------------ */
int video_unit_leases(struct video_unit *u,enum os_pck_media_client role,a733_clock_mask_t shared,a733_clock_mask_t exclusive,
    struct a733_clock_token *clock,struct a733_gpu_resource_lease *pck,unsigned *power_client)
{
    uint32_t detail;
    if(!os_owner_domain_rail(&u->domain,&detail))return video_unit_refuse(u,VU_STEP_RAIL,detail&0xffffff);
    if(!clock->id&&!os_owner_clock(u->domain.row.owner,shared,exclusive,clock))return video_unit_refuse(u,VU_STEP_CLOCK,0);
    u->pck_client=os_pck_media_client(role);
    if(!os_owner_domain_pck(&u->domain,u->pck_client,&detail)){
        const uint32_t r=(detail&0xffffff)|u->pck_client<<8;
        return (detail&0xffffff)==A733_GPU_RESOURCE_FAULT?video_unit_fail(u,VU_STEP_PCK,r):video_unit_refuse(u,VU_STEP_PCK,r);
    }
    *power_client=u->pck_client;
    *pck=(struct a733_gpu_resource_lease){u->domain.pck_token,A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,A733_GPU_RESOURCE_STABLE};
    return 1;
}

/* --- the open -------------------------------------------------------------------------------------------------- */
void video_unit_open_begin(struct video_unit *u){u->close_started=0;u->supply_bound=u->verified_bound=0;video_unit_clear(u);}
/* The bound on the owner's answer to the row (include/a733_power_domains.h): the supply deadline until verification ends
 * with DCDC2 verified or the done bit, then the row deadline from the first time this task saw verification ended. Each
 * is taken once, when its wait begins, and clipped to the open's limit. */
static uint64_t row_bound(struct video_unit *u,uint64_t limit)
{
    const unsigned w=a733_power_authority_load(&providers.shared.rails.authority);
    if(w&(A733_POWER_SUPPLY_DONE|A733_POWER_DCDC2_VERIFIED)){
        if(!u->verified_bound)u->verified_bound=a733_power_row_deadline(&providers.domains,video_unit_owner_us(),limit);
        return u->verified_bound;
    }
    if(!u->supply_bound)u->supply_bound=a733_power_supply_deadline(&providers.domains,limit);
    return u->supply_bound;
}
int video_unit_open_pass(struct video_unit *u,uint64_t limit)
{
    const struct video_unit_calls *const c=u->calls;
    const unsigned cold=*u->cold_step;
    /* A stop ends the open at its next pass: cancelled if nothing was written, else the unit's close ends it. */
    if(video_unit_stopping(u)){
        if(SS_STACK_CALL(video_unit.cancel,c->cancel)(u->binding)!=A733_VIDEO_OPEN_REFUSED){
            (void)video_unit_fail(u,u->cold_fault,cold);
            return -2;
        }
        video_unit_refuse(u,VU_STEP_ROW_TIMEOUT,cold);
        return -1;
    }
    const int r=SS_STACK_CALL(video_unit.open,c->open)(u->binding,limit);
    const enum a733_power_row_state s=a733_power_domain_state(&u->domain.row);
    u->row_state=s;
    if(r==1)return 1;
    if(r==A733_VIDEO_OPEN_REFUSED){
        /* Nothing written: the unit is as it was. A refusal at the binding's deadline leaves it not failed; with the row still
         * pending, that is the row's timeout, as at the service's own bound below. */
        video_unit_refuse(u,s==A733_POWER_ROW_IDLE?VU_STEP_ENTRY:s==A733_POWER_ROW_PENDING&&!u->core->failed?VU_STEP_ROW_TIMEOUT:VU_STEP_ROW,
            cold|s<<8);
        return -1;
    }
    if(r<0){(void)video_unit_fail(u,u->cold_fault,cold|s<<8);return -2;}
    if(s!=A733_POWER_ROW_PENDING){
        /* A busy registry or register lock after the binding's own bounded retry: block, then call again. */
        os_owner_sleep_us(VU_BUSY_US);
        return 0;
    }
    const uint64_t bound=row_bound(u,limit),t=video_unit_owner_us();
    /* The row is requested only after the entry hold, which writes nothing, and the unit writes only after the ON answer: an
     * unanswered row leaves nothing to close. The binding drops the open's deadline, so a later open starts with its own. */
    if(t>=bound){
        video_unit_refuse(u,VU_STEP_ROW_TIMEOUT,cold|s<<8);
        if(SS_STACK_CALL(video_unit.cancel,c->cancel)(u->binding)!=A733_VIDEO_OPEN_REFUSED){
            (void)video_unit_fail(u,u->cold_fault,cold|s<<8);
            return -2;
        }
        return -1;
    }
    /* The row's wake, which the power-domain owner also gives when verification ends, notifies this task. */
    const uint64_t at=video_unit_lease_now();
    uint64_t wait=bound-t;
    if(at>=limit)wait=0;else if(limit-at<wait)wait=limit-at;
    (void)sunstone_deadline_wait_until(os_owner_now_us()+wait);
    return 0;
}

/* --- the close ------------------------------------------------------------------------------------------------- */
unsigned video_unit_close_begin(struct video_unit *u)
{
    const unsigned faulted=atomic_load(&u->phase)==VU_FAULT;
    u->close_started=1;
    return faulted;
}
int video_unit_close_binding(struct video_unit *u,uint64_t limit,unsigned faulted)
{
    const struct video_unit_calls *const c=u->calls;
    for(;;){
        const int r=SS_STACK_CALL(video_unit.close,c->close)(u->binding,limit,faulted);
        if(r==1)return 1;
        if(r<0||!video_unit_timely(limit))return video_unit_fail(u,u->close_fault,(uint32_t)r);
        if(faulted)os_owner_sleep_us(VU_BUSY_US);
    }
}
void video_unit_closed(struct video_unit *u){atomic_store(&u->phase,VU_CLOSED);}

const struct video_unit_slot *video_unit_region(uint64_t base,uint64_t offset,uint32_t bytes,int write,struct video_unit_slot *l)
{
    if(!base||!os_large_extent(base,&l->base,&l->bytes,&l->access)||l->base!=base||!(l->access&SS_ACCESS_READ)||
       (write&&!(l->access&SS_ACCESS_WRITE))||!bytes)
        return NULL;
    return offset<=l->bytes&&bytes<=l->bytes-offset?l:NULL;
}
