/* Real FreeRTOS service and native firmware memory; supply-end is a modeled
 * callback boundary, covered with the actual provider in gpu-return-supply.c. */
static unsigned park_calls;
static uint64_t park_deadline;
static int final_park(void *ctx,uint64_t deadline)
{
    callback(ctx);
    configASSERT(service.phase==PVR_GPU_SERVICE_PARKING &&
                 __wrap_a733_gpu_backend_stopped(NULL,&service));
    if(park_calls++)configASSERT(deadline==park_deadline);
    park_deadline=deadline;
    return gpu_queue_case==33 ? -1 : park_calls==2;
}
/* Exercise service ownership and IRQ wakeup with a render completion supplied by
 * the fixture. The compute queue remains BOUND throughout both epochs. */
#include "a733_gpu_render.h"
static struct a733_gpu_render render_fixture;
int a733_gpu_render_objects_live(const struct a733_gpu_render *r)
{ return atomic_load(&r->targets_live) != 0; }
int a733_gpu_render_active(const struct a733_gpu_render *r)
{ return atomic_load(&r->state) == A733_GPU_RENDER_RUNNING; }
int a733_gpu_render_busy(const struct a733_gpu_render *r)
{ (void)r; return 0; }
uint64_t a733_gpu_render_wake(const struct a733_gpu_render *r, uint64_t now)
{ (void)r; return now + 1000000; }
void a733_gpu_render_interrupt(struct a733_gpu_render *r)
{ atomic_fetch_add(&r->interrupts, 1); }
int a733_gpu_render_poll(struct a733_gpu_render *r)
{
    if (a733_gpu_render_active(r) && atomic_load(&r->interrupts)) {
        atomic_fetch_add(&r->completed, 1);
        atomic_store(&r->state, A733_GPU_RENDER_IDLE);
        return 1;
    }
    return 0;
}
static void render_open_client(void)
{
    configASSERT(request(PVR_GPU_SERVICE_OPEN, 1000000).result == PVR_GPU_SERVICE_INVALID);
    atomic_store(&compute->create_pending, 1);
    configASSERT(request(PVR_GPU_SERVICE_RENDER_OPEN, 1000000).result == PVR_GPU_SERVICE_INVALID);
    atomic_store(&compute->create_pending, 0);
    configASSERT(!service.epoch && !enabled && !service.render_only);
    configASSERT(request(PVR_GPU_SERVICE_RENDER_OPEN, 1000000).result == PVR_GPU_SERVICE_OK);
    configASSERT(wait_phase(PVR_GPU_SERVICE_READY).epoch == 1 && service.render_only);
    atomic_store(&render_fixture.targets_live, 1);
    configASSERT(close_reply().result == PVR_GPU_SERVICE_BUSY);
    atomic_store(&render_fixture.state, A733_GPU_RENDER_RUNNING);
    set(&gpu_status, 1);
    *(volatile uint32_t *)(uintptr_t)(GICD + 0x200 + 4 * (95 / 32)) = 1u << (95 % 32);
    __asm__ volatile("dsb sy" ::: "memory");
    TickType_t start = xTaskGetTickCount();
    while (!atomic_load(&render_fixture.completed)) {
        configASSERT(xTaskGetTickCount() - start < 1000); vTaskDelay(1);
    }
    configASSERT(atomic_load(&render_fixture.interrupts) == 1);
    atomic_store(&render_fixture.targets_live, 0);
    closed();
    configASSERT(reopen_reply(service.epoch).epoch == 2);
    configASSERT(service.phase == PVR_GPU_SERVICE_READY && service.render_only);
    configASSERT(!compute->create_done && !compute->completed_jobs &&
                 compute->phase == PVR_COMPUTE_QUEUE_BOUND && !session.table_lease.generation);
    configASSERT(pvr_gpu_service_quiesce(&service, now_us() + 1000000) == 1);
    while (atomic_load(&service.quiesce.state) == 1) {
        configASSERT(xTaskGetTickCount() - start < 2000); vTaskDelay(1);
    }
    configASSERT(atomic_load(&service.quiesce.state) == 2 && service.phase == PVR_GPU_SERVICE_PARKED &&
                 park_calls == 2 && isolated == 2 && pvr_compute_queue_clients_idle(compute));
    platform_puts("PASS GPU queue case "); platform_hex(gpu_queue_case);
    platform_puts("; graphics-only firmware OPEN, IRQ completion, object lifetime, reopen and PARK\n");
    platform_exit(0);
}
static void failure_return_client(unsigned c)
{
    unsigned submitted=c==70||c==73;
    if(submitted){
        struct gpu_queue_job job=c==73?fast_job(1,0):make_job(0);
        if(c==73)atomic_store(&hold_completion,1);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK);
        if(c==70){
            TickType_t start=xTaskGetTickCount();
            while(compute->phase!=PVR_COMPUTE_QUEUE_READY || !uxQueueMessagesWaiting(compute->clients[0].completions)){
                configASSERT(xTaskGetTickCount()-start<1000);vTaskDelay(1);
            }
        }
    }
    if(c==71)atomic_store(&compute->clients[0].slot_state,PVR_COMPUTE_QUEUE_RESERVED);
    if(c==74)atomic_store(&compute->lost,1);
    if(c==75)atomic_store(&compute->fast.locked,1);
    uint64_t end=now_us()+((c==71||c==75)?10000:3000000);
    configASSERT(pvr_gpu_service_quiesce(&service,end)==1);
    unsigned again=pvr_gpu_service_quiesce(&service,end+1000000);
    configASSERT((again==1||again==2||(c==74&&again==3)) && service.quiesce.deadline==end);
    if(c==73){
        vTaskDelay(1);
        configASSERT(atomic_load(&service.quiesce.state)==1 && !park_calls && compute->fast.used==1);
        atomic_store(&hold_completion,0);
    }
    while(atomic_load_explicit(&service.quiesce.state,memory_order_acquire)==1){
        configASSERT(now_us()<end+10000);vTaskDelay(1);
    }
    if(c==75){
        configASSERT(atomic_load(&service.quiesce.state)==3 && !park_calls &&
            atomic_load(&compute->fast.locked) && !atomic_load(&compute->lost));
    }else if(c==71||c==74){
        configASSERT(atomic_load(&service.quiesce.state)==3 && !park_calls &&
            service.phase==PVR_GPU_SERVICE_FAILED && atomic_load(&compute->lost));
        if(c==71)configASSERT(atomic_load(&compute->clients[0].slot_state)==PVR_COMPUTE_QUEUE_RESERVED);
    }else if(c==72){
        configASSERT(atomic_load(&service.quiesce.state)==2 && service.phase==PVR_GPU_SERVICE_COLD && !enabled && !park_calls);
    }else{
        configASSERT(atomic_load(&service.quiesce.state)==2 && service.phase==PVR_GPU_SERVICE_PARKED &&
            park_calls==2 && isolated && pvr_compute_queue_clients_idle(compute) &&
            service.quiesce.abandoned==submitted && compute->completed_jobs==submitted);
    }
    platform_puts("PASS GPU queue case ");platform_hex(c);
    platform_puts("; worker failure return preserves unfinished ownership and drains completed outputs\n");platform_exit(0);
}
static void return_client(void)
{
    configASSERT(grid_job(0));closed();
    if(gpu_queue_case==32){
        configASSERT(reopen_reply(service.epoch).result==PVR_GPU_SERVICE_OK);
        configASSERT(compute->phase==PVR_COMPUTE_QUEUE_READY);
        configASSERT(grid_job(1));closed();
    }
    struct pvr_gpu_service_request request={PVR_GPU_SERVICE_PARK,1000000};
    struct pvr_gpu_service_reply reply;uint64_t ticket;
    configASSERT(pvr_gpu_service_send(&service,&request,10,&ticket));
    while(!pvr_gpu_service_collect(&service,ticket,&reply,1)){}
    configASSERT(reply.result==PVR_GPU_SERVICE_OK);
    while(service.phase==PVR_GPU_SERVICE_PARKING)vTaskDelay(1);
    if(gpu_queue_case==33){
        configASSERT(service.phase==PVR_GPU_SERVICE_FAILED && service.error==PVR_GPU_SERVICE_STOP && park_calls==1);
    }else{
        configASSERT(service.phase==PVR_GPU_SERVICE_PARKED && park_calls==2 &&
                     __wrap_a733_gpu_backend_stopped(NULL,&service));
        const enum pvr_gpu_service_operation refused[]={PVR_GPU_SERVICE_OPEN,PVR_GPU_SERVICE_PARK};
        for(unsigned i=0;i<sizeof refused/sizeof *refused;++i){
            request.operation=refused[i];
            configASSERT(pvr_gpu_service_send(&service,&request,10,&ticket));
            while(!pvr_gpu_service_collect(&service,ticket,&reply,1)){}
            configASSERT(reply.result!=PVR_GPU_SERVICE_OK && park_calls==2);
        }
        configASSERT(!service.clients[0].pending && !uxQueueMessagesWaiting(service.requests) &&
                     !uxQueueMessagesWaiting(compute->clients[0].completions));
    }
    vTaskSuspend(service.worker);
    platform_puts("PASS GPU queue case ");platform_hex(gpu_queue_case);
    platform_puts("; final PARK after acknowledged GPU OFF, thermal reopen and retained callback fault\n");platform_exit(0);
}
