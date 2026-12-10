/* Selected additions to the actual FreeRTOS GPU queue service fixture. No model
 * inference: one admitted synthetic job checks slot reuse after RELEASE. */
static StaticTask_t perf_task;
static StackType_t perf_stack[4096];
static atomic_uint perf_go, perf_done, perf_held, perf_observed;
static unsigned perf_rate=1008000000, perf_mv=960, perf_action, perf_value, perf_commands;
static uint64_t perf_end, perf_limit, perf_elapsed[6];
static int perf_kick(void *ctx,unsigned next,unsigned slot,unsigned char *cmd)
{
    const unsigned type=(unsigned)word(cmd,4),request=(unsigned)word(cmd+12,4);
    if(type!=(PVR_CCB_MAGIC|204u) && !(type==(PVR_CCB_MAGIC|107u) &&
        service.performance.clock.phase!=PVR_GPU_CLOCK_NEW && service.performance.clock.phase!=PVR_GPU_CLOCK_READY))return 0;
    callback(ctx);++perf_commands;
    if(type==(PVR_CCB_MAGIC|204u)) {
        configASSERT(word(cmd+8,4)==perf_rate && word(resource(PVR_FW_RUNTIME_CONFIG)+12,4)==perf_rate);
        configASSERT(word(resource(PVR_FW_UTILIZATION)+10240,4)==1);
    } else {
        configASSERT(word(cmd+8,4)==2 && (request==1 || request==2) && !word(resource(PVR_FW_POWER_SYNC),4));
        if(!((gpu_queue_case==27 && request==1) || (gpu_queue_case==28 && request==2)))
            put(resource(PVR_FW_POWER_SYNC),4,1);
        put(resource(PVR_FW_SYSTEM_DATA)+8,4,request==1?2:3);
    }
    put(resource(0)+128,4,next);put(resource(2)+slot*4,4,1);fixture_executed();return 1;
}
static int perf_state(void *ctx,uint32_t *value)
{callback(ctx);return a733_gpu_memory_power_state(&memory,value);}
static int perf_publish(void *ctx,uint32_t hz)
{
    callback(ctx);configASSERT(hz==perf_rate);
    uint64_t ns=now_us()*1000;
    configASSERT(a733_gpu_memory_clock(&memory,hz,ns,123456));
    const unsigned char *entry=resource(PVR_FW_UTILIZATION)+40;
    configASSERT(word(entry,8)==ns && word(entry+8,8)==ns && word(entry+16,8)==123456 &&
        word(entry+24,8)==(UINT64_C(256000000)<<20)/(hz/1000) && word(entry+32,4)==hz && !word(entry+36,4));
    return 1;
}
static int perf_begin(void *ctx,enum a733_perf_action action,uint32_t value,uint64_t deadline)
{
    callback(ctx);configASSERT(now_us()<deadline && (action==A733_PERF_READ || service.performance.clock.phase==PVR_GPU_CLOCK_HELD));
    perf_action=action;perf_value=value;perf_end=deadline;return 1;
}
static int perf_poll(void *ctx,struct a733_perf_point *point)
{
    callback(ctx);configASSERT(now_us()<perf_end);
    if(perf_action==A733_PERF_RATE) {configASSERT(perf_value==600 || perf_mv==960);perf_rate=perf_value*1000000;}
    if(perf_action==A733_PERF_VOLTAGE){configASSERT(perf_value==960 || perf_rate==600000000);perf_mv=perf_value;}
    *point=(struct a733_perf_point){perf_rate/1000000,perf_mv};return 1;
}
static uint32_t perf_current(void *ctx){callback(ctx);return perf_rate;}
static enum a733_perf_status perf_request(enum a733_perf_action action,unsigned value)
{
    uint64_t started=now_us();
    uint64_t ticket,end=started+(gpu_queue_case==29 && action==A733_PERF_HOLD?10000:50000);
    if(action==A733_PERF_HOLD)perf_limit=end+150000;
    if(!perf_limit)perf_limit=end;
    configASSERT(pvr_gpu_service_performance(&service,action,value,end,perf_limit,&ticket));
    struct pvr_gpu_service_reply reply;
    while(!pvr_gpu_service_collect(&service,ticket,&reply,1)) {
        configASSERT(now_us()<end+20000);
        if((gpu_queue_case==26 || gpu_queue_case==30) && action==A733_PERF_HOLD && atomic_load(&hold_completion) && end-now_us()<40000) {
            configASSERT(!perf_commands && compute->phase==PVR_COMPUTE_QUEUE_IN_FLIGHT);
            configASSERT(service.performance.ticket==ticket && service.performance.stage==1);
            atomic_store(&hold_completion,0);
        }
    }
    perf_elapsed[action]=now_us()-started;
    if(gpu_queue_case==30) {
        configASSERT(reply.result==PVR_GPU_SERVICE_FAULT && reply.phase==PVR_GPU_SERVICE_FAILED &&
            reply.error==PVR_GPU_SERVICE_COMPUTATION && service.error==PVR_GPU_SERVICE_COMPUTATION);
        configASSERT(!service.performance.ticket && !service.performance.stage && !perf_commands);
        configASSERT(!service.clients[1].pending && !uxQueueMessagesWaiting(service.clients[1].replies));
    }
    return reply.performance_status;
}
static void performance_owner(void *arg)
{
    (void)arg;while(!atomic_load(&perf_go))vTaskDelay(1);
    enum a733_perf_status held=perf_request(A733_PERF_HOLD,0);
    if(gpu_queue_case==27 || gpu_queue_case==30)configASSERT(held==A733_PERF_FAILED);
    else if(gpu_queue_case==29) {
        configASSERT(held==A733_PERF_EXPIRED && !perf_commands && perf_request(A733_PERF_RELEASE,0)==A733_PERF_DONE);
    } else {
        configASSERT(held==A733_PERF_DONE);atomic_store(&perf_held,1);
        /* No pending mailbox request remains. The service must still enforce
         * the forced-idle limit while the direct queue has no jobs. */
        if(gpu_queue_case==68)vTaskSuspend(NULL);
        while(!atomic_load(&perf_observed))vTaskDelay(1);
        configASSERT(perf_request(A733_PERF_RATE,600)==A733_PERF_DONE);
        configASSERT(perf_request(A733_PERF_VOLTAGE,800)==A733_PERF_DONE);
        atomic_store(&perf_held,0);
        configASSERT(perf_request(A733_PERF_RELEASE,0)==(gpu_queue_case==28?A733_PERF_FAILED:A733_PERF_DONE));
        if(gpu_queue_case!=28)configASSERT(perf_request(A733_PERF_READ,0)==A733_PERF_DONE);
    }
    atomic_store(&perf_done,1);vTaskSuspend(NULL);
}
static void performance_client(void)
{
    const struct gpu_queue_job job=make_job(0);
    configASSERT(pvr_gpu_service_performance_state(&service)==(PVR_GPU_PERF_OWNER|PVR_GPU_PERF_READY));
    if(gpu_queue_case==29)atomic_store(&compute->clients[0].slot_state,PVR_COMPUTE_QUEUE_RESERVED);
    if(gpu_queue_case==26 || gpu_queue_case==30) {
        atomic_store(&hold_completion,1);
        configASSERT(submit(&job)==1);
        while(compute->phase!=PVR_COMPUTE_QUEUE_IN_FLIGHT)vTaskDelay(1);
    }
    atomic_store(&perf_go,1);
    if(gpu_queue_case==26 || gpu_queue_case==30) {
        if(gpu_queue_case==30)(void)retained_failure();
        else {struct gpu_queue_record record=receive();
            configASSERT(record.result==GPU_QUEUE_OK && record.sequence==1 && sums_equal(0,1));}
        completed=1;
    }
    unsigned held_job_sent=0;
    while(!atomic_load(&perf_done)) {
        if(atomic_load(&perf_held)) {
            const struct gpu_queue_job held_job=make_job(gpu_queue_case==26?1:0);
            if(!held_job_sent){configASSERT(submit(&held_job)==1);held_job_sent=1;}
            else configASSERT(gpu_queue_submit(context,&held_job)==GPU_QUEUE_BUSY);
            configASSERT(atomic_load(&compute->clients[0].slot_state)==PVR_COMPUTE_QUEUE_SUBMITTED);
            configASSERT(close_reply().result==PVR_GPU_SERVICE_BUSY);
            atomic_store(&perf_observed,1);
        }
        vTaskDelay(1);
    }
    if(gpu_queue_case==27 || gpu_queue_case==28 || gpu_queue_case==30) {
        configASSERT(!service.performance.ticket && !service.performance.stage);
        struct pvr_gpu_service_reply extra;
        configASSERT(xQueueReceive(service.clients[1].replies,&extra,0)==pdFALSE);
        struct device_memory_extent extent; enum device_memory_state state;
        configASSERT(device_memory_describe((void *)session.payload_lease.pool,session.payload_lease,&extent,&state));
        configASSERT(state!=DEVICE_MEMORY_FREE);
        configASSERT(device_memory_describe((void *)session.table_lease.pool,session.table_lease,&extent,&state));
        configASSERT(state!=DEVICE_MEMORY_FREE && service.firmware_fixture_owner==0 && !isolated);
        configASSERT(service.phase==PVR_GPU_SERVICE_FAILED && atomic_load(&compute->lost));
        configASSERT(atomic_load(&compute->clients[0].slot_state)==(gpu_queue_case==27?PVR_COMPUTE_QUEUE_IDLE:
            gpu_queue_case==28?PVR_COMPUTE_QUEUE_SUBMITTED:PVR_COMPUTE_QUEUE_TAKEN));
        if(gpu_queue_case!=27)configASSERT(atomic_load(&compute->clients[0].client_owed) && !uxQueueMessagesWaiting(compute->clients[0].completions));
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_FAULT);
        configASSERT(pvr_gpu_service_performance_state(&service)==(PVR_GPU_PERF_OWNER|PVR_GPU_PERF_FAILED));
        configASSERT(close_reply().result==PVR_GPU_SERVICE_FAULT);
    } else {
        if(gpu_queue_case==29)atomic_store(&compute->clients[0].slot_state,PVR_COMPUTE_QUEUE_IDLE);
        if(held_job_sent){struct gpu_queue_record record=receive();
            configASSERT(record.result==GPU_QUEUE_OK && record.sequence==(gpu_queue_case==26?2u:1u));
            completed=record.sequence;
        }else configASSERT(grid_job(gpu_queue_case==26?1:0));
        closed();
        configASSERT(pvr_gpu_service_performance_state(&service)==PVR_GPU_PERF_OWNER);
        configASSERT(reopen_reply(service.epoch).result==PVR_GPU_SERVICE_OK);
        configASSERT(compute->phase==PVR_COMPUTE_QUEUE_READY && compute->sequence==(gpu_queue_case==26?2u:1u));
        configASSERT(pvr_gpu_service_performance_state(&service)==(PVR_GPU_PERF_OWNER|PVR_GPU_PERF_READY));
    }
    vTaskSuspend(service.worker);
    size_t untouched=0;
    while(untouched<sizeof(service.worker_stack) && ((const unsigned char *)service.worker_stack)[untouched]==0xa5)++untouched;
    metric("worker-stack-bytes",sizeof(service.worker_stack));metric("worker-stack-untouched",untouched);
    metric("service-bytes",sizeof(service));metric("request-queue-bytes",PVR_GPU_SERVICE_REQUESTS(service.client_count) * sizeof(struct pvr_gpu_service_message));
    metric("performance-hold-us",perf_elapsed[A733_PERF_HOLD]);metric("performance-rate-us",perf_elapsed[A733_PERF_RATE]);
    metric("performance-voltage-us",perf_elapsed[A733_PERF_VOLTAGE]);metric("performance-release-us",perf_elapsed[A733_PERF_RELEASE]);
    metric("performance-read-us",perf_elapsed[A733_PERF_READ]);
    platform_puts("PASS GPU queue case ");platform_hex(gpu_queue_case);
    platform_puts("; GPU performance mailbox, slot ownership, native memory publication and retained lifecycle\n");platform_exit(0);
}
