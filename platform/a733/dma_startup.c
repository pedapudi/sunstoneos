#include "a733_dma_startup.h"
#include "sunstone_stack_callbacks.h"
#include "a733_dma_platform_native.h"
#include "a733_dma_controller.h"
#include "a733_task_context.h"

static int privileged(void)
{
    uint64_t level;__asm__ volatile("mrs %0, CurrentEL" : "=r"(level));return level==4;
}
static int exact(const struct a733_dma_platform_config *a,const struct a733_dma_platform_config *b)
{
    for(unsigned i=0;i<3;++i) if(a->fabric[i]!=b->fabric[i] || a->rate_hz[i]!=b->rate_hz[i]) return 0;
    return a->expected_cpu==b->expected_cpu && a->expected_mcu==b->expected_mcu &&
        a->desired_cpu==b->desired_cpu && a->desired_mcu==b->desired_mcu &&
        a->route_change_mask==b->route_change_mask && a->owner==b->owner &&
        a->handoff==b->handoff && a->deadline_us==b->deadline_us && a->cold==b->cold;
}
static int same_token(const struct a733_clock_token *a,const struct a733_clock_token *b)
{return a->id==b->id && a->owner==b->owner && a->shared==b->shared && a->exclusive==b->exclusive;}
static int task_owner(struct a733_dma_startup *b)
{
    return b && b->initialized && !b->failed && privileged() && b->task &&
        xTaskGetSchedulerState()==taskSCHEDULER_RUNNING && xTaskGetCurrentTaskHandle()==b->task;
}
static int register_context(struct a733_dma_startup *b)
{
    if(!task_owner(b)||!a733_task_context_any_no_el_check()||
       atomic_load_explicit(&b->clock->failed,memory_order_acquire)||
       atomic_load_explicit(&b->registry->failed,memory_order_acquire)||
       (atomic_load_explicit(&b->locks->retained,memory_order_acquire)&(1u<<A733_PLATFORM_REGISTER_LOCK)))return 0;
    for(unsigned i=0;i<A733_PLATFORM_LOCK_COUNT;++i)
        if(xSemaphoreGetMutexHolder(b->locks->mutex[i])==b->task)return 0;
    return 1;
}
static enum a733_dma_platform_result acquire(void *cookie,const struct a733_dma_platform_config *c,
    a733_clock_mask_t shared,struct a733_clock_token *out)
{
    struct a733_dma_startup *b=cookie;a733_clock_mask_t expected;
    if(!task_owner(b) || b->register_held || !c || !out || !exact(c,&b->handoff.allowed) ||
        !a733_dma_platform_scopes(&b->handoff.allowed,&expected) || shared!=expected ||
        b->handoff.controller!=0x04601000 || b->handoff.evidence!=c->handoff ||
        b->handoff.owned_channels!=0xffff || b->handoff.established!=(b->supervised?A733_DMA_HANDOFF_SUPERVISED:A733_DMA_HANDOFF_REQUIRED)) {
        if(b) b->failed=1;
        return A733_DMA_PLATFORM_RETAINED;
    }
    if(out->id || b->token.id) {
        if(!out->id || !same_token(out,&b->token)) {b->failed=1;return A733_DMA_PLATFORM_RETAINED;}
        return A733_DMA_PLATFORM_READY;
    }
    enum a733_clock_result r=a733_clock_acquire(b->registry,c->owner,shared,A733_CLOCK_DMA0,c->deadline_us,&b->token);
    if(r==A733_CLOCK_BUSY || r==A733_CLOCK_EXPIRED) return A733_DMA_PLATFORM_BUSY;
    if(r!=A733_CLOCK_OK) {b->failed=1;return A733_DMA_PLATFORM_RETAINED;}
    *out=b->token;return A733_DMA_PLATFORM_READY;
}
static int enter(void *cookie,uint64_t deadline)
{
    struct a733_dma_startup *b=cookie;
    if(!register_context(b) || b->register_held || !b->token.id ||
        !same_token(&b->token,&b->platform.token) ||
        deadline!=(b->retire_deadline?b->retire_deadline:b->handoff.allowed.deadline_us)) return -1;
    uint64_t before,limit=atomic_load_explicit(&b->return_deadline,memory_order_acquire);
    if(!a733_counter_clock_now(b->clock,&before))return -1;
    if(limit&&limit<deadline)deadline=limit;
    if(before>=deadline)return 0;
    /* A return can arrive during an older startup wait. Slice its deadline
     * one scheduler tick ahead so the next poll observes the new bound.
     * Dispatch can occur later; the common lock refuses late ownership. This
     * limits a wait attempt, not the complete startup transaction. */
    const uint64_t tick_us=(1000000u+configTICK_RATE_HZ-1u)/configTICK_RATE_HZ;
    if(deadline-before>tick_us)deadline=before+tick_us;
    if(!a733_platform_lock_enter(b->locks,A733_PLATFORM_REGISTER_LOCK,deadline))
        return register_context(b)?0:-1;
    b->register_held=1;return 1;
}
static void leave(void *cookie)
{
    struct a733_dma_startup *b=cookie;
    configASSERT(b && b->register_held && xTaskGetCurrentTaskHandle()==b->task);
    a733_platform_lock_leave(b->locks,A733_PLATFORM_REGISTER_LOCK);b->register_held=0;
}
static int now(void *cookie,uint64_t *out)
{
    struct a733_dma_startup *b=cookie;
    if(!task_owner(b)||!a733_counter_clock_now(b->clock,out))return 0;
    uint64_t limit=atomic_load_explicit(&b->return_deadline,memory_order_acquire);
    return !limit||*out<limit;
}
static int read_reg(void *cookie,uintptr_t address,uint32_t *out)
{
    struct a733_dma_startup *b=cookie;
    int result=task_owner(b) && b->register_held && a733_dma_platform_native_read(0,address,out);
    if(b->retire_deadline&&!b->retire_fault){
        b->retire_read_address=address;b->retire_read_result=result;
        b->retire_read_value=result==1?*out:0;
    }
    return result;
}
static int write_reg(void *cookie,uintptr_t address,uint32_t value)
{
    struct a733_dma_startup *b=cookie;
    return task_owner(b) && b->register_held && a733_dma_platform_native_write(0,address,value);
}
static int initialize(struct a733_dma_startup *b,const struct a733_dma_handoff *h,
    struct a733_counter_clock *clock,struct a733_clock_leases *registry,struct a733_platform_locks *locks,unsigned supervised)
{
    a733_clock_mask_t shared;
    if(!privileged() || xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED || !b || b->initialized ||
        !h || !clock || !registry || !locks || !clock->initialized || !registry->initialized || !locks->initialized ||
        !a733_ranges_disjoint_nonempty(b,sizeof(*b),h,sizeof(*h)) || !a733_ranges_disjoint_nonempty(b,sizeof(*b),clock,sizeof(*clock)) ||
        !a733_clock_storage_disjoint(registry,b,sizeof(*b)) || !a733_ranges_disjoint_nonempty(b,sizeof(*b),locks,sizeof(*locks)) ||
        !a733_ranges_disjoint_nonempty(h,sizeof(*h),clock,sizeof(*clock)) || !a733_clock_storage_disjoint(registry,h,sizeof(*h)) ||
        !a733_ranges_disjoint_nonempty(h,sizeof(*h),locks,sizeof(*locks)) ||
        !a733_clock_storage_disjoint(registry,clock,sizeof(*clock)) || !a733_ranges_disjoint_nonempty(clock,sizeof(*clock),locks,sizeof(*locks)) ||
        !a733_clock_storage_disjoint(registry,locks,sizeof(*locks)) ||
        registry->now!=a733_counter_clock_now || registry->context!=clock ||
        locks->now!=a733_counter_clock_now || locks->context!=clock ||
        h->controller!=0x04601000 || h->owned_channels!=0xffff || !h->service_channels ||
        (h->service_channels&~h->allowed.desired_cpu) || h->evidence!=h->allowed.handoff ||
        h->established!=(supervised?A733_DMA_HANDOFF_SUPERVISED:A733_DMA_HANDOFF_REQUIRED) || !a733_dma_platform_scopes(&h->allowed,&shared)) return 0;
    b->supervised=supervised;b->handoff=*h;b->clock=clock;b->registry=registry;b->locks=locks;
    b->operations=(struct a733_dma_platform_operations){
        .acquire=SS_STACK_BIND(a733_dma_platform_operations.acquire, acquire),
        .enter=SS_STACK_BIND(a733_dma_platform_operations.enter, enter),
        .leave=SS_STACK_BIND(a733_dma_platform_operations.leave, leave),
        .now_us=SS_STACK_BIND(a733_dma_platform_operations.now_us, now),
        .read=SS_STACK_BIND(a733_dma_platform_operations.read, read_reg),
        .write=SS_STACK_BIND(a733_dma_platform_operations.write, write_reg),
    };
    if(!a733_dma_platform_init(&b->platform,&h->allowed,&b->operations,b)) return 0;
    atomic_init(&b->return_deadline,0);b->initialized=1;return 1;
}
int a733_dma_startup_init(struct a733_dma_startup *b,const struct a733_dma_handoff *h,
    struct a733_counter_clock *clock,struct a733_clock_leases *registry,struct a733_platform_locks *locks)
{return initialize(b,h,clock,registry,locks,0);}
int a733_dma_startup_supervised_init(struct a733_dma_startup *b,const struct a733_dma_handoff *h,
    struct a733_counter_clock *clock,struct a733_clock_leases *registry,struct a733_platform_locks *locks)
{return initialize(b,h,clock,registry,locks,1);}
int a733_dma_startup_bind_task(struct a733_dma_startup *b,TaskHandle_t task)
{
    if(!b || !b->initialized || b->failed || b->task || !task || !privileged() ||
        xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED) return 0;
    b->task=task;return 1;
}
enum a733_dma_platform_result a733_dma_startup_poll(struct a733_dma_startup *b)
{
    if(!b || !b->initialized || b->failed || b->retired || !privileged() ||
        xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING) return A733_DMA_PLATFORM_RETAINED;
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
    if(!self || !b->task || b->task!=self) return A733_DMA_PLATFORM_RETAINED;
    enum a733_dma_platform_result r=a733_dma_platform_poll(&b->platform);
    if(r==A733_DMA_PLATFORM_RETAINED) b->failed=1;
    return r;
}
int a733_dma_startup_ready(const struct a733_dma_startup *b)
{return b && b->initialized && !b->failed && !b->retired && a733_dma_platform_ready(&b->platform);}
enum a733_dma_platform_result a733_dma_startup_retire(
    struct a733_dma_startup *b,uint64_t deadline)
{
    if(!task_owner(b)||!deadline||!exact(&b->platform.config,&b->handoff.allowed)||
       !same_token(&b->token,&b->platform.token)||
       (b->retire_deadline&&b->retire_deadline!=deadline))return A733_DMA_PLATFORM_RETAINED;
    if(b->retired)return A733_DMA_PLATFORM_READY;
    b->retire_deadline=deadline;
    if(!a733_counter_clock_now(b->clock,&b->retire_now)){
        b->retire_fault=1;b->failed=1;return A733_DMA_PLATFORM_RETAINED;
    }
    uint64_t limit=atomic_load_explicit(&b->return_deadline,memory_order_acquire);
    if(b->retire_now>=deadline||(limit&&deadline>limit)){
        b->retire_fault=2;b->failed=1;return A733_DMA_PLATFORM_RETAINED;
    }
    enum a733_clock_result token=a733_clock_token_status(b->registry,&b->token);
    b->retire_token_result=token;
    if(token==A733_CLOCK_BUSY)return A733_DMA_PLATFORM_BUSY;
    if(token!=A733_CLOCK_OK){b->retire_fault=3;b->failed=1;return A733_DMA_PLATFORM_RETAINED;}
    enum a733_dma_platform_result r=a733_dma_platform_verify_retired(&b->platform,deadline);
    if(r==A733_DMA_PLATFORM_RETAINED){b->retire_fault=4;b->failed=1;}
    if(r==A733_DMA_PLATFORM_READY)b->retired=1;
    return r;
}
enum a733_dma_platform_result a733_dma_startup_retire_adopted(
    struct a733_dma_startup *b,uint64_t deadline)
{
    if(!b||b->handoff.allowed.cold)return A733_DMA_PLATFORM_RETAINED;
    return a733_dma_startup_retire(b,deadline);
}

int a733_dma_startup_prepared(void *cookie,uintptr_t controller,uint16_t channels)
{
    struct a733_dma_startup *b=cookie;
    if(!task_owner(b)) return -1;
    if(controller!=b->handoff.controller || channels!=b->handoff.service_channels ||
        !exact(&b->platform.config,&b->handoff.allowed) ||
        b->platform.failed || atomic_load_explicit(&b->clock->failed,memory_order_acquire) ||
        atomic_load_explicit(&b->locks->retained,memory_order_acquire) ||
        (b->token.id && !same_token(&b->token,&b->platform.token))) {
        b->failed=1;return -1;
    }
    if(b->token.id) {
        enum a733_clock_result status=a733_clock_token_status(b->registry,&b->token);
        if(status==A733_CLOCK_BUSY) return 0;
        if(status!=A733_CLOCK_OK) {b->failed=1;return -1;}
    }
    return a733_dma_startup_ready(b) ? 1 : 0;
}
