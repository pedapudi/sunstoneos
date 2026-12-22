/* Firmware timing model for the actual public API called from EL1t tasks,
 * retained native memory and GIC interrupt path. No GPU shader is executed. */
struct fast_model_job {
    uint32_t serial, cccb, kccb;
    int first_in_chain, last_in_chain, last_in_kick;
    unsigned char *page;
    struct pvr_compute_queue *queue;
    unsigned char snapshot[512];
    uint64_t doorbell;
};
static struct fast_model_job fast_jobs[FAST_MODEL_JOBS];
static atomic_uint fast_produced;
static atomic_uint fast_unlock_request;
static unsigned fast_recovery_contention, fast_doorbells;
static unsigned fast_recovery_interleave;
void __real_pvr_compute_fast_unlock(struct pvr_compute_queue *);
void __wrap_pvr_compute_fast_unlock(struct pvr_compute_queue *q)
{
    if (gpu_queue_case==56 && !fast_recovery_interleave && xTaskGetCurrentTaskHandle()==service.worker &&
        atomic_load(&q->clients[0].fault_through)) {
        fast_recovery_interleave=1;
        /* Fixture-only preemption point: preserve the transport lock while
         * the notified owner observes BUSY and registers its second wait. */
        vTaskDelay(1);
    }
    __real_pvr_compute_fast_unlock(q);
}
int __real_pvr_compute_fast_collect(struct pvr_compute_queue *,unsigned,uint32_t,uint32_t,struct gpu_queue_record *);
int __wrap_pvr_compute_fast_collect(struct pvr_compute_queue *q,unsigned client,uint32_t serial,uint32_t sequence,
    struct gpu_queue_record *record)
{
    if (gpu_queue_case==56 && atomic_load(&q->fast.locked) && atomic_load(&q->clients[client].fault_through))
        ++fast_recovery_contention;
    return __real_pvr_compute_fast_collect(q,client,serial,sequence,record);
}
static const unsigned char *fast_command(struct pvr_compute_queue *queue, uint32_t *cursor,
    uint32_t type, uint32_t bytes)
{
    const unsigned char *ring = queue->firmware[3].storage.cpu;
    const unsigned char *header = ring + *cursor;
    configASSERT(*cursor <= FIXTURE_RING_BYTES - PVR_CCCB_HEADER_BYTES);
    if (word(header, 4) == (PVR_CCB_MAGIC | 221u)) {
        configASSERT(word(header + 4, 4) == FIXTURE_RING_BYTES - *cursor - PVR_CCCB_HEADER_BYTES);
        *cursor = 0;
        header = ring;
    }
    configASSERT(word(header, 4) == type && word(header + 4, 4) == bytes &&
        *cursor + PVR_CCCB_HEADER_BYTES + bytes <= FIXTURE_RING_BYTES);
    *cursor += PVR_CCCB_HEADER_BYTES + bytes;
    return header;
}
static int fast_kick(void *ctx,unsigned offset,unsigned value,unsigned char *command)
{
    configASSERT(ctx==&config && offset==0xb00 && !value && running && level()==4);
    struct pvr_compute_queue *queue = compute;
    while (queue && queue->firmware_address[0] != word(command+8,4)) queue = pvr_compute_queue_next(queue);
    configASSERT(queue);
    const uint32_t tail = (uint32_t)word(command+12,4);
    configASSERT(tail < FIXTURE_RING_BYTES && word(command+16,4) == FIXTURE_RING_BYTES-1);
    uint32_t cursor = queue->client.write;
    uint32_t remaining = (tail - cursor) & (FIXTURE_RING_BYTES-1);
    const uint64_t doorbell = now_us();
    unsigned produced = atomic_load(&fast_produced);
    ++fast_doorbells;
    do {
        const uint32_t first = cursor;
        const unsigned char *cdm = fast_command(queue, &cursor, PVR_CCB_MAGIC|PVR_CCCB_TASK|205u, 96);
        const unsigned char *update = fast_command(queue, &cursor, PVR_CCB_MAGIC|213u, 8);
        const uint32_t used = (cursor - first) & (FIXTURE_RING_BYTES-1);
        configASSERT(used && used <= remaining);
        remaining -= used;
        configASSERT(word(update+40,4) == queue->firmware_address[5]);
        uint32_t last_serial = (uint32_t)word(update+44,4);
        uint64_t cdm_address = word(cdm+80,8);
        unsigned chain = 0;
        for (;;) {
            configASSERT(cdm_address >= queue->job_gpu+PVR_COMPUTE_QUEUE_CDM && chain < queue->fast.capacity);
            uint64_t slot = cdm_address - queue->job_gpu - PVR_COMPUTE_QUEUE_CDM;
            configASSERT(!(slot % queue->job_stride) && slot < queue->fast.capacity * queue->job_stride);
            const unsigned char *page = queue->job_cpu + slot;
            const uint32_t link0 = (uint32_t)word(page + PVR_COMPUTE_QUEUE_CDM + 28, 4);
            const int linked = (link0 >> 30) == 1u;
            if (!linked) configASSERT((word(page + PVR_COMPUTE_QUEUE_CDM + 56, 4) >> 30) == 2u);
            configASSERT(produced-atomic_load(&fast_consumed)<FAST_MODEL_JOBS);
            struct fast_model_job *j = &fast_jobs[produced % FAST_MODEL_JOBS];
            *j = (struct fast_model_job){.serial=0,.cccb=cursor,.kccb=(uint32_t)word(resource(0),4),
                .first_in_chain=!chain,.last_in_chain=!linked,.last_in_kick=!linked && !remaining,
                .page=queue->job_cpu+slot,.queue=queue,.doorbell=doorbell};
            configASSERT(queue->job_stride <= sizeof(j->snapshot));
            memcpy(j->snapshot,j->page,queue->job_stride);
            ++produced;
            ++chain;
            if (!linked) {
                j->serial = last_serial;
                configASSERT(gpu_queue_case>=79 || last_serial==produced);
                break;
            }
            const uint32_t link1 = (uint32_t)word(page + PVR_COMPUTE_QUEUE_CDM + 32, 4);
            cdm_address = (((uint64_t)(link0 & 0xffu)) << 32) | (link1 & ~UINT64_C(3));
        }
    } while (remaining);
    configASSERT(cursor == tail);
    atomic_store_explicit(&fast_produced,produced,memory_order_release);
    return gpu_queue_case!=61 && gpu_queue_case!=67;
}
static void fast_model(void *unused)
{
    (void)unused;
    for (;;) {
        if (atomic_exchange(&fast_unlock_request,0)) {
            uint64_t deadline=now_us()+100000;
            while (!atomic_load(&compute->clients[0].lock_waiter)) configASSERT(now_us()<deadline);
            pvr_compute_fast_unlock(compute);
        }
        unsigned consumed=atomic_load_explicit(&fast_consumed,memory_order_relaxed);
        if (consumed==atomic_load_explicit(&fast_produced,memory_order_acquire)) continue;
        struct fast_model_job *j=&fast_jobs[consumed%FAST_MODEL_JOBS];
        /* Model firmware command acquisition 3 us after the doorbell. Old
         * read offsets remain visible until that acquisition completes. */
        if (j->first_in_chain) {
            while (now_us()<j->doorbell+3) {}
            put(j->queue->firmware[2].storage.cpu,4,j->cccb);
            put((unsigned char *)j->queue->firmware[2].storage.cpu+4,4,j->cccb%FIXTURE_RING_BYTES);
            set((uint32_t *)(resource(0)+128),j->kccb);
            fixture_executed();
        }
        if (gpu_queue_case == 80 && (consumed == 1 || consumed == 2)) {
            /* The first job completes. Hold both context timelines even though firmware consumed both
             * KCCB records. The secondary's shorter deadline is the cause. */
            atomic_store_explicit(&fast_consumed,consumed+1,memory_order_release);
            continue;
        }
        /* Execution and publication take a further 17 us. The payload must
         * stay unchanged through completion, including pipelined jobs. */
        if (j->first_in_chain) while (now_us()<j->doorbell+20 || atomic_load(&hold_completion)) {}
        configASSERT(!memcmp(j->page,j->snapshot,j->queue->job_stride));
        uint64_t output=word(j->page+96,8);
        uint32_t argument=(uint32_t)word(j->page+PVR_COMPUTE_QUEUE_ARGUMENTS+8,4);
        configASSERT(output>=FIXTURE_OUTPUT && output+4<=FIXTURE_OUTPUT+FIXTURE_OUTPUT_BYTES);
        put((void *)(uintptr_t)output,4,argument);
        if (!j->last_in_chain || (gpu_queue_case==85 && j->serial==2)) {
            atomic_store_explicit(&fast_consumed,consumed+1,memory_order_release);
            continue;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        set(j->queue->firmware[5].storage.cpu,j->serial+(gpu_queue_case==58));
        /* Model 2 us from timeline publication to level interrupt assertion. */
        uint64_t published=now_us();
        while (now_us()<published+2) {}
        atomic_store_explicit(&fast_consumed,consumed+1,memory_order_release);
        if (direct_recovery() || (gpu_queue_case==56 && j->serial==1) || (gpu_queue_case==62 && !j->last_in_kick)) continue;
        set(&gpu_status,1);
        *(volatile uint32_t *)(uintptr_t)(GICD+0x200+4*(95/32))=1u<<(95%32);
        __asm__ volatile("dsb sy" ::: "memory");
    }
}
static struct gpu_queue_job fast_job(unsigned sequence,unsigned slot)
{
    struct gpu_queue_job job={.sequence=sequence,.bindings=2,.argument_bytes=4,.groups={1,1,1}};
    job.binding[0]=(struct gpu_queue_binding){.lease=0,.address=slot*128,.sync_offset=slot*128,.sync_bytes=64};
    job.binding[1]=(struct gpu_queue_binding){.lease=3,.address=slot*64,.sync_offset=slot*64,.sync_bytes=64};
    memcpy(job.arguments,&sequence,4);
    return job;
}
static void independent_cases(const struct gpu_queue_context_config *creation)
{
    const uint64_t epoch = service.epoch;
    struct gpu_queue_context second, recreated;
    /* Both contexts share an output under different lease indices. */
    struct gpu_queue_context_config reordered = *creation;
    reordered.lease[0] = creation->lease[1];
    reordered.lease[1] = creation->lease[0];
    configASSERT(gpu_queue_context_create(&reordered, 3000, &second, NULL) == GPU_QUEUE_OK);
    configASSERT(second.generation > context.generation && service.epoch == epoch);
    const struct gpu_queue_job first = fast_job(1, 0);
    struct gpu_queue_job next = fast_job(7, 0);
    next.binding[0].lease = 1;
    struct gpu_queue_fence main_fence, other_fence;
    atomic_store(&hold_completion, 1);
    configASSERT(gpu_queue_submit_fence(context, &first, &main_fence) == GPU_QUEUE_OK);
    configASSERT(gpu_queue_submit_fence(second, &next, &other_fence) == GPU_QUEUE_BUSY && !other_fence.serial);
    next = fast_job(7, 1);
    next.binding[0].lease = 1;
    configASSERT(gpu_queue_submit_fence(second, &next, &other_fence) == GPU_QUEUE_OK);
    configASSERT(main_fence.serial == 1 && other_fence.serial == 1);
    atomic_store(&hold_completion, 0);
    struct gpu_queue_record record;
    configASSERT(gpu_queue_wait_fence(other_fence, &record, 3000) == GPU_QUEUE_OK && record.sequence == 7);
    configASSERT(gpu_queue_wait_fence(main_fence, &record, 3000) == GPU_QUEUE_OK && record.sequence == 1);
    configASSERT(word((void *)(uintptr_t)FIXTURE_OUTPUT,4) == 1);
    configASSERT(word((void *)(uintptr_t)(FIXTURE_OUTPUT + 128),4) == 7);
    configASSERT(compute->completed_jobs == 2);
    pvr_compute_queue_read_enter(compute);
    configASSERT(gpu_queue_context_destroy(second, 10) == GPU_QUEUE_TIMEOUT);
    configASSERT(atomic_load(&compute->attach.phase) == PVR_COMPUTE_ATTACH_DRAIN_READERS);
    configASSERT(!pvr_compute_queue_next(compute) && compute->attach.candidate->owner->host_memory.cell);
    configASSERT(gpu_queue_submit(second, &next) == GPU_QUEUE_REFUSED);
    pvr_compute_queue_read_leave(compute, NULL);
    configASSERT(gpu_queue_context_destroy(second, 3000) == GPU_QUEUE_OK);
    configASSERT(gpu_queue_context_create(creation, 3000, &recreated, NULL) == GPU_QUEUE_OK);
    configASSERT(recreated.generation > second.generation && service.epoch == epoch);
    next = fast_job(9, 2);
    configASSERT(gpu_queue_submit(second, &next) == GPU_QUEUE_REFUSED);
    configASSERT(gpu_queue_submit(recreated, &next) == GPU_QUEUE_OK);
    configASSERT(gpu_queue_wait(recreated, &record, 3000) == GPU_QUEUE_OK && record.sequence == 9);
    configASSERT(gpu_queue_context_destroy(recreated, 3000) == GPU_QUEUE_OK);
    configASSERT(compute->completed_jobs == 3 && live_cleanups == 2 && live_cleanup_busy == 1 && !umem_check(&live_ledger));
    platform_puts("PASS GPU queue case ");platform_hex(79);
    platform_puts("; independent compute contexts share IRQs and power, isolate writable ranges and retire stale handles\n");
    platform_exit(0);
}

static void independent_recovery(const struct gpu_queue_context_config *creation)
{
    const uint64_t epoch = service.epoch;
    struct gpu_queue_context secondary, recreated;
    struct gpu_queue_context_config shorter = *creation;
    shorter.job_us = 2000;
    configASSERT(gpu_queue_context_create(&shorter, 3000, &secondary, NULL) == GPU_QUEUE_OK);
    const struct gpu_queue_job guilty = fast_job(7, 1), other = fast_job(2, 0);
    struct gpu_queue_fence guilty_fence, other_fence, done_fence;
    /* A job that completed before the reset and is collected after it keeps its result. */
    const struct gpu_queue_job done = fast_job(1, 2);
    configASSERT(gpu_queue_submit_fence(context, &done, &done_fence) == GPU_QUEUE_OK);
    for (unsigned i = 0; !atomic_load(&compute->fast.completed); ++i) { configASSERT(i < 3000); vTaskDelay(1); }
    configASSERT(gpu_queue_submit_fence(secondary, &guilty, &guilty_fence) == GPU_QUEUE_OK);
    configASSERT(gpu_queue_submit_fence(context, &other, &other_fence) == GPU_QUEUE_OK);
    struct gpu_queue_record r;
    configASSERT(gpu_queue_wait_fence(guilty_fence, &r, 3000) == GPU_QUEUE_FAULT &&
        r.sequence == 7 && r.detail == GPU_QUEUE_HANG && reset_readbacks);
    configASSERT(gpu_queue_wait_fence(other_fence, &r, 3000) == GPU_QUEUE_FAULT &&
        r.sequence == 2 && r.detail == GPU_QUEUE_RESET);
    configASSERT(gpu_queue_wait_fence(done_fence, &r, 3000) == GPU_QUEUE_OK && r.sequence == 1);
    configASSERT(compute->completed_jobs == 1 && gpu_queue_recover(context, 3000) == GPU_QUEUE_OK);
    configASSERT(service.epoch == epoch + 1 && isolated == 1);
    configASSERT(gpu_queue_context_destroy(secondary, 3000) == GPU_QUEUE_OK);
    configASSERT(gpu_queue_context_create(creation, 3000, &recreated, NULL) == GPU_QUEUE_OK);
    configASSERT(recreated.generation > secondary.generation && gpu_queue_submit(secondary, &guilty) == GPU_QUEUE_REFUSED);
    configASSERT(gpu_queue_submit(recreated, &guilty) == GPU_QUEUE_OK);
    configASSERT(gpu_queue_wait(recreated, &r, 3000) == GPU_QUEUE_OK && r.sequence == 7);
    configASSERT(compute->completed_jobs == 2 && atomic_load(&fast_produced) == 4);
    configASSERT(gpu_queue_context_destroy(recreated, 3000) == GPU_QUEUE_OK);
    configASSERT(live_cleanups == 1 && !umem_check(&live_ledger));
    platform_puts("PASS GPU queue case ");platform_hex(80);
    platform_puts("; one secondary hang isolates both rings, keeps the primary and refuses the lost generation\n");
    platform_exit(0);
}

static void direct_recovery_client(struct gpu_queue_context handle)
{
    if (!handle.client) atomic_store(&hold_completion,1);
    struct gpu_queue_job job=fast_job(1,handle.client);
    configASSERT(gpu_queue_submit(handle,&job)==GPU_QUEUE_OK);
    if (!handle.client) xTaskNotifyGiveIndexed(compute->clients[1].task,0);
    struct gpu_queue_record record={.sequence=0xfeed}, before=record;
    configASSERT(gpu_queue_wait(handle,&record,3000)==GPU_QUEUE_FAULT);
    if (gpu_queue_case==84) {
        configASSERT(!memcmp(&record,&before,sizeof(record)) && atomic_load(&compute->lost));
        job.sequence=2;
        configASSERT(gpu_queue_submit(handle,&job)==GPU_QUEUE_FAULT);
    } else {
        configASSERT(record.sequence==1 && record.result==GPU_QUEUE_FAULT &&
            record.detail==(handle.client ? GPU_QUEUE_RESET : GPU_QUEUE_HANG));
        if (!handle.client) {
            uint32_t delay=record.reserved & ~GPU_QUEUE_PEER_UPDATE_AFTER_SEAL;
            configASSERT(delay && delay<=200000 &&
                !!(record.reserved & GPU_QUEUE_PEER_UPDATE_AFTER_SEAL)==(gpu_queue_case==83));
        }
    }
    if (handle.client) {
        atomic_store(&peer_finished,1);
        vTaskSuspend(NULL);
    }
    for (unsigned i=0; !atomic_load(&peer_finished); ++i) {configASSERT(i<3000);vTaskDelay(1);}
    configASSERT(external_read_polls>=2 && fast_doorbells==2 &&
        word((void *)(uintptr_t)FIXTURE_OUTPUT,4)==1 && word((void *)(uintptr_t)(FIXTURE_OUTPUT+128),4)==1);
    if (gpu_queue_case==84) {
        configASSERT(service.phase==PVR_GPU_SERVICE_FAILED && service.error==PVR_GPU_SERVICE_STOP &&
            now_us()>=service.recovery_stop_deadline && service.epoch==1 && service.irq_masked &&
            service.stop.steps[service.stop.index].offset==0x1338 && service.stop.last_read==1 &&
            !word(registers+0x100,8) && !reset_readbacks && !isolated && !service.stop.isolation_started);
        configASSERT(compute->fast.guilty==1 && !atomic_load(&compute->fast.enabled) &&
            compute->fast.used==2 && atomic_load(&compute->clients[0].client_owed)==1 &&
            atomic_load(&compute->clients[1].client_owed)==1 && !service.queue.direct.doorbell &&
            memory.phase==A733_GPU_MEMORY_PUBLISHED && session.vm.phase==A733_GPU_VM_MEMORY_PUBLISHED &&
            compute->lease_count==4);
        struct umem_extent extent;
        int state;
        configASSERT(umem_describe(&live_ledger,&session.payload_memory,&extent,&state)==UMEM_OK &&
            extent.base==session.payload_extent.cpu);
        configASSERT(umem_describe(&live_ledger,&session.table_memory,&extent,&state)==UMEM_OK &&
            extent.base==session.table_extent.cpu);
        struct device_memory_extent nc;
        enum device_memory_state nc_state;
        configASSERT(device_memory_describe(firmware.nc_pool,session.firmware_lease,&nc,&nc_state) &&
            nc_state==DEVICE_MEMORY_DEVICE && nc.cpu==session.firmware_extent.cpu);
    } else {
        configASSERT(!compute->fast.used && reset_readbacks==1 && isolated==1 &&
            gpu_queue_recover(handle,3000)==GPU_QUEUE_OK && service.epoch==2 &&
            get(compute->firmware[5].storage.cpu)==2);
    }
    metric("external-read-polls",external_read_polls);
    metric("reset-readbacks",reset_readbacks);
    metric("outstanding-jobs",compute->fast.used);
    platform_puts("PASS GPU queue case ");platform_hex(gpu_queue_case);
    platform_puts(gpu_queue_case==85 ? "; CPU timeline initialization cannot supply the peer UPDATE observation\n" :
        gpu_queue_case==84 ? "; busy external reads retain both jobs after late writes\n" :
        "; peer UPDATE during drain leaves HANG and RESET gated on isolation\n");
    platform_exit(0);
}

static void fast_cases(unsigned c)
{
    if (direct_recovery()) direct_recovery_client(context);
    configASSERT(((c>=54 && c<=68) || c==77 || c==81 || c==82) && level()==CLIENT_LEVEL);
    while (service.irq_masked) vTaskDelay(1);
    const UBaseType_t client_priority = uxTaskPriorityGet(NULL);
    if (c==56 || c==58) vTaskPrioritySet(NULL,5);
    else if (c!=66 && c!=68) vTaskSuspend(service.worker);
    unsigned requests=uxQueueMessagesWaiting(service.requests);
    if (c>=63) configASSERT(service.queue.direct.doorbell==job_kick);
#ifdef PVR_GPU_PERFORMANCE
    if (c==68) {
        atomic_store(&perf_go,1);
        TickType_t began=xTaskGetTickCount();
        while (!atomic_load(&perf_held)) {configASSERT(xTaskGetTickCount()-began<200);vTaskDelay(1);}
        configASSERT(!service.performance.ticket && !compute->fast.used && compute->held &&
            service.performance.clock.phase==PVR_GPU_CLOCK_HELD);
        while (service.phase!=PVR_GPU_SERVICE_FAILED) {
            configASSERT(now_us()<perf_limit+20000);vTaskDelay(1);
        }
        configASSERT(service.error==PVR_GPU_SERVICE_CONTROL &&
            service.performance.clock.error==PVR_GPU_CLOCK_TIME &&
            atomic_load(&compute->lost) && !service.queue.direct.doorbell && !atomic_load(&fast_produced));
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; idle direct queue faults at the forced-idle limit after the HOLD reply\n");platform_exit(0);
    }
#endif
    if (c == 77) {
        struct gpu_queue_job jobs[CASE77_JOBS];
        struct gpu_queue_fence fences[CASE77_JOBS];
        configASSERT(compute->fast.capacity == CASE77_JOBS &&
            session.job_bytes > 4096 && session.job_bytes >= CASE77_JOBS * compute->job_stride);
        for (unsigned i = 0; i < CASE77_JOBS; ++i) jobs[i] = fast_job(i + 1, i);
        uint32_t rejected = 1;
        configASSERT(gpu_queue_submit_batch(context, jobs, CASE77_JOBS, (void *)jobs,
            &rejected) == GPU_QUEUE_REFUSED && !rejected && !atomic_load(&fast_produced));
        unsigned retained = 0;
        const uint64_t deadline = now_us() + 1000000;
        while (retained < CASE77_JOBS) {
            uint32_t accepted = 0;
            int result = gpu_queue_submit_batch(context, jobs + retained, CASE77_JOBS - retained,
                fences + retained, &accepted);
            configASSERT((result == GPU_QUEUE_OK || result == GPU_QUEUE_BUSY) && now_us() < deadline);
            retained += accepted;
        }
        configASSERT(fast_doorbells == 1);
        struct gpu_queue_job more = fast_job(CASE77_JOBS + 1, CASE77_JOBS);
        configASSERT(gpu_queue_submit(context, &more) == GPU_QUEUE_BUSY && compute->fast.used == CASE77_JOBS);
        for (unsigned i = CASE77_JOBS; i-- > 0;) {
            struct gpu_queue_record record;
            configASSERT(gpu_queue_wait_fence(fences[i], &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                record.sequence == i + 1);
        }
        configASSERT(gpu_queue_submit(context, &more) == GPU_QUEUE_OK);
        struct gpu_queue_record record;
        configASSERT(gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
            record.sequence == CASE77_JOBS + 1 && !compute->fast.used);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; nine retained jobs span two payload pages and collect in reverse order\n");
        platform_exit(0);
    }
    if (c == 81) {
        static struct gpu_queue_job jobs[FAST_MODEL_JOBS];
        static struct gpu_queue_fence fences[FAST_MODEL_JOBS];
        static const unsigned widths[] = {1, 8, 64};
        configASSERT(compute->fast.capacity == FAST_MODEL_JOBS &&
            session.job_bytes >= FAST_MODEL_JOBS * compute->job_stride);
        uint32_t seq = 0;
        unsigned expected_kicks = 0;
        for (unsigned w = 0; w < 3; ++w) {
            const unsigned n = widths[w];
            for (unsigned i = 0; i < n; ++i) jobs[i] = fast_job(++seq, i);
            uint64_t payload_before = payload_cache_calls;
            uint32_t accepted = 0;
            uint64_t start = now_us();
            configASSERT(gpu_queue_submit_batch(context, jobs, n, fences, &accepted) == GPU_QUEUE_OK &&
                accepted == n);
            metric(n == 1 ? "submit-1-model-us" : n == 8 ? "submit-8-model-us" : "submit-64-model-us",
                now_us() - start);
            ++expected_kicks;
            configASSERT(fast_doorbells == expected_kicks);
            /* Coalesced WB payload clean: <= 2 calls even for 64 chained dispatches. */
            configASSERT(payload_cache_calls - payload_before <= 2);
            for (unsigned i = n; i-- > 0;) {
                struct gpu_queue_record record;
                configASSERT(gpu_queue_wait_fence(fences[i], &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                    record.sequence == jobs[i].sequence &&
                    word((void *)(uintptr_t)(FIXTURE_OUTPUT + i * 128), 4) == jobs[i].sequence);
            }
            configASSERT(!compute->fast.used && uxQueueMessagesWaiting(service.requests) == requests);
        }
        configASSERT(compute->completed_jobs == 1 + 8 + 64 && fast_doorbells == 3);
        /* Advance head from slot 9 to slot 48 (39 dispatches), then wrap a full 64-dispatch
         * CDM-chained batch across 48..63 -> 0..47, then reuse slot 48. */
        configASSERT(compute->fast.head == 9);
        for (unsigned i = 0; i < 39; ++i) jobs[i] = fast_job(++seq, i);
        {
            uint32_t accepted = 0;
            configASSERT(gpu_queue_submit_batch(context, jobs, 39, fences, &accepted) == GPU_QUEUE_OK && accepted == 39);
            configASSERT(compute->fast.head == 48 && fast_doorbells == 4);
            for (unsigned i = 0; i < 39; ++i) {
                struct gpu_queue_record record;
                configASSERT(gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                    record.sequence == jobs[i].sequence);
            }
            configASSERT(!compute->fast.used);
        }
        for (unsigned i = 0; i < 64; ++i) jobs[i] = fast_job(++seq, i);
        {
            uint64_t payload_before = payload_cache_calls;
            uint32_t accepted = 0;
            configASSERT(gpu_queue_submit_batch(context, jobs, 64, fences, &accepted) == GPU_QUEUE_OK && accepted == 64);
            configASSERT(compute->fast.head == 48 && fast_doorbells == 5 &&
                payload_cache_calls - payload_before == 2);
            /* Retain slot 63 across the wrap. Collecting later fences leaves
             * holes between the oldest output and the insertion cursor. */
            const unsigned retained = 63 - 48;
            for (unsigned i = 0; i < 64; ++i) {
                if (i == retained) continue;
                struct gpu_queue_record record;
                configASSERT(gpu_queue_wait_fence(fences[i], &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                    record.sequence == jobs[i].sequence &&
                    word((void *)(uintptr_t)(FIXTURE_OUTPUT + i * 128), 4) == jobs[i].sequence);
            }
            configASSERT(compute->fast.used == 1);
            struct gpu_queue_job pair[] = {fast_job(seq + 1, 0), fast_job(seq + 2, retained)};
            configASSERT(gpu_queue_submit_batch(context, pair, 2, fences, &accepted) == GPU_QUEUE_BUSY &&
                accepted == 1 && fast_doorbells == 6 && compute->fast.used == 2);
            struct gpu_queue_record record;
            configASSERT(gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                record.sequence == jobs[retained].sequence &&
                word((void *)(uintptr_t)(FIXTURE_OUTPUT + retained * 128), 4) == record.sequence);
            configASSERT(gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                record.sequence == pair[0].sequence &&
                word((void *)(uintptr_t)FIXTURE_OUTPUT, 4) == record.sequence && !compute->fast.used);
            configASSERT(gpu_queue_submit(context, &pair[1]) == GPU_QUEUE_OK &&
                gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                record.sequence == pair[1].sequence &&
                word((void *)(uintptr_t)(FIXTURE_OUTPUT + retained * 128), 4) == record.sequence && !compute->fast.used);
        }
        configASSERT(compute->completed_jobs == 1 + 8 + 64 + 39 + 64 + 2 && fast_doorbells == 7);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; 1, 8 and 64 CDM-chained dispatches + slot-48 ring wrap execute behind one KICK each\n");
        platform_exit(0);
    }
    if (c == 82) {
        /* Force transport-lock contention from fast_model (which waits for
         * clients[0].lock_waiter == 1 before unlocking) and prove single and
         * batched submits sleep on lock_waiter and succeed on the first call
         * without any application retry, while real full-ring still returns BUSY. */
        static struct gpu_queue_job jobs[8];
        static struct gpu_queue_fence fences[8];
        struct gpu_queue_job first = fast_job(1, 0);
        atomic_store(&compute->fast.locked, 1);
        atomic_store(&fast_unlock_request, 1);
        configASSERT(gpu_queue_submit(context, &first) == GPU_QUEUE_OK &&
            !atomic_load(&compute->clients[0].lock_waiter) && fast_doorbells == 1);
        struct gpu_queue_record record;
        configASSERT(gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
            record.sequence == 1 && word((void *)(uintptr_t)FIXTURE_OUTPUT, 4) == 1);
        for (unsigned i = 0; i < 8; ++i) jobs[i] = fast_job(2 + i, i);
        uint32_t accepted = 0;
        atomic_store(&compute->fast.locked, 1);
        atomic_store(&fast_unlock_request, 1);
        configASSERT(gpu_queue_submit_batch(context, jobs, 8, fences, &accepted) == GPU_QUEUE_OK &&
            accepted == 8 && !atomic_load(&compute->clients[0].lock_waiter) && fast_doorbells == 2);
        /* Real queue-full backpressure (capacity == 8) must still return BUSY without sleeping. */
        struct gpu_queue_job overflow = fast_job(10, 0);
        configASSERT(gpu_queue_submit(context, &overflow) == GPU_QUEUE_BUSY && compute->fast.used == 8);
        for (unsigned i = 0; i < 8; ++i) {
            configASSERT(gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK &&
                record.sequence == jobs[i].sequence &&
                word((void *)(uintptr_t)(FIXTURE_OUTPUT + i * 128), 4) == jobs[i].sequence);
        }
        configASSERT(!compute->fast.used && compute->completed_jobs == 9);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; contended submit and batch sleep on lock_waiter and succeed without retry while full ring returns BUSY\n");
        platform_exit(0);
    }
    if (c==64) {
        uint32_t previous=service.queue.host_write,read=(previous+1)&127;
        set((uint32_t *)(resource(0)+128),read);
        struct gpu_queue_job job=fast_job(1,0);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_FAULT && service.queue.failed_line &&
            service.queue.failed_read==read && service.queue.failed_write==previous &&
            !service.queue.direct.doorbell && !atomic_load(&fast_produced) && compute->fast.used==1);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; invalid firmware cursor records its predicate and inputs before retaining the job\n");platform_exit(0);
    }
    if (c==65) {
        uint32_t write=service.queue.host_write,read=service.queue.host_read;
        unsigned reservation=service.queue.slots[write].state;
        service.queue.slots[write].state=1; /* An uncollected guarded KCCB reservation. */
        struct gpu_queue_job job=fast_job(1,0);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_BUSY && !compute->fast.used && !atomic_load(&fast_produced));
        service.queue.slots[write].state=reservation;
        service.queue.host_write=(read-1)&127;
        set((uint32_t *)resource(0),service.queue.host_write);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_BUSY && !compute->fast.used && !atomic_load(&fast_produced));
        service.queue.host_write=write;set((uint32_t *)resource(0),write);
        struct gpu_queue_record record;
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK &&
            gpu_queue_wait(context,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK && record.sequence==1);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; full ring and retained reservation return BUSY without consuming a sequence or slot\n");platform_exit(0);
    }
    if (c==66) {
        struct gpu_queue_job job=fast_job(1,0);
        struct gpu_queue_record record;
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK && gpu_queue_wait(context,&record,1000)==GPU_QUEUE_OK);
        configASSERT(gpu_queue_close(context,1000)==GPU_QUEUE_OK && !service.queue.direct.doorbell &&
            !atomic_load(&compute->fast.enabled));
        job=fast_job(2,0);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_PARKED);
        configASSERT(gpu_queue_open(context,1000)==GPU_QUEUE_OK && service.queue.direct.doorbell==job_kick && service.epoch==2);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK &&
            gpu_queue_wait(context,&record,1000)==GPU_QUEUE_OK && record.sequence==2);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; close revokes the admitted view and fresh READY restores it for the next job\n");platform_exit(0);
    }
    if (c==60) {
        atomic_store(&compute->fast.locked,1);
        atomic_store(&fast_unlock_request,1);
        struct gpu_queue_fence invalid={context,123,123};
        struct gpu_queue_record record;
        memset(&record,0xa5,sizeof(record));
        configASSERT(gpu_queue_wait_fence(invalid,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_REFUSED &&
            record.sequence==UINT32_C(0xa5a5a5a5) && !compute->fast.used && !irq_count);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; unvalidated future fence waits only for the lock and refuses without a GPU interrupt\n");platform_exit(0);
    }
    if (c==61 || c==67) {
        struct gpu_queue_job jobs[2]={fast_job(1,0),fast_job(2,1)};
        struct gpu_queue_fence fences[2]={0};
        uint32_t accepted=0;
        configASSERT(gpu_queue_submit_batch(context,jobs,2,fences,&accepted)==GPU_QUEUE_FAULT && accepted==2 &&
            fences[0].serial==1 && fences[0].sequence==1 && fences[1].serial==2 && fences[1].sequence==2 &&
            compute->fast.used==2 && atomic_load(&compute->clients[0].client_owed)==2 && fast_doorbells==1);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; an uncertain doorbell retains and reports the attempted batch prefix\n");platform_exit(0);
    }
    if (c==56 || c==58) {
        struct gpu_queue_job job=fast_job(1,0);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK);
        struct gpu_queue_record record;
        memset(&record,0xa5,sizeof(record));
        configASSERT(gpu_queue_wait(context,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_FAULT);
        if (c==58) {
            configASSERT(record.sequence==UINT32_C(0xa5a5a5a5) && compute->fast.used==1 &&
                atomic_load(&compute->clients[0].client_owed)==1 && atomic_load(&compute->lost) &&
                compute->fast.fault_observed==2 && compute->fast.fault_submitted==1);
        } else {
            if (!(record.sequence==1 && record.detail==GPU_QUEUE_HANG && !compute->fast.used &&
                    !atomic_load(&compute->clients[0].client_owed) && fast_recovery_contention && reset_readbacks)) {
                metric("fault-sequence",record.sequence);metric("fault-detail",record.detail);
                metric("retained-slots",compute->fast.used);metric("owed",atomic_load(&compute->clients[0].client_owed));
                metric("recovery-contention",fast_recovery_contention);metric("reset-readbacks",reset_readbacks);
                metric("service-phase",service.phase);metric("service-error",service.error);metric("queue-error",compute->error);
                metric("irq-error",atomic_load(&compute->fast.irq_error));metric("fault-line",compute->fast.fault_line);
            }
            configASSERT(record.sequence==1 && record.detail==GPU_QUEUE_HANG && !compute->fast.used &&
                !atomic_load(&compute->clients[0].client_owed) && fast_recovery_contention && reset_readbacks);
            /* The priority boost forces contention during notification. Restore
             * the untagged client before requesting OPEN from the service. */
            vTaskPrioritySet(NULL, client_priority);
            configASSERT(gpu_queue_recover(context,1000)==GPU_QUEUE_OK);
            job=fast_job(2,0);
            configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK &&
                gpu_queue_wait(context,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK && record.sequence==2);
        }
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts(c==56?"; missing IRQ faults after deadline; isolated fault survives lock contention and restart\n":
            "; permanent fault wakes an infinite waiter while retaining the owed slot and output\n");
        platform_exit(0);
    }
    if (c==57) {
        atomic_store(&hold_completion,1);
        struct gpu_queue_job job=fast_job(1,0);
        struct gpu_queue_fence fence;
        configASSERT(gpu_queue_submit_fence(context,&job,&fence)==GPU_QUEUE_OK);
        struct gpu_queue_record record;
        memset(&record,0xa5,sizeof(record));
        configASSERT(gpu_queue_wait_fence(fence,&record,0)==GPU_QUEUE_TIMEOUT &&
            record.sequence==UINT32_C(0xa5a5a5a5) && compute->fast.used==1);
        job.sequence=2;
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_BUSY);
        atomic_store(&hold_completion,0);
        configASSERT(gpu_queue_wait_fence(fence,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK && record.sequence==1);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK &&
            gpu_queue_wait(context,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK && record.sequence==2);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; timeout retains payload and output ownership until the fence is collected\n");platform_exit(0);
    }
    if (c==59) {
        atomic_store(&hold_completion,1);
        for (unsigned i=1;i<=2;++i) {
            struct gpu_queue_job job=fast_job(i,i-1);
            configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK);
        }
        xTaskNotifyGiveIndexed(compute->clients[1].task,0);
        configASSERT(ulTaskNotifyTakeIndexed(0,pdTRUE,portMAX_DELAY));
        configASSERT(compute->fast.used==4 && atomic_load(&compute->clients[1].client_owed)==2);
        atomic_store(&hold_completion,0);
        for (unsigned i=1;i<=2;++i) {
            struct gpu_queue_record record;
            configASSERT(gpu_queue_wait(context,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK && record.sequence==i);
        }
        if (!atomic_load(&peer_finished)) configASSERT(ulTaskNotifyTakeIndexed(0,pdTRUE,portMAX_DELAY));
        configASSERT(atomic_load(&peer_finished) && !compute->fast.used && compute->completed_jobs==4 &&
            uxQueueMessagesWaiting(service.requests)==requests);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts("; two clients pipeline independent sequences and direct completion waiters\n");platform_exit(0);
    }
    if (c==55 || c==62) {
        uint64_t payload_before=payload_cache_calls,inputs_before=dirty_input_cache_calls,outputs_before=output_cache_calls;
        configASSERT(word((unsigned char *)compute->firmware[0].storage.cpu+32,4)==(c==55?2:1));
        if (c==62) {
            configASSERT(compute->job_gpu==A733_GPU_QUEUE_JOB_GPU+64 &&
                compute->job_cpu==(unsigned char *)compute->firmware[5].storage.cpu+64 &&
                64 + compute->fast.capacity * compute->job_stride <= session.job_bytes);
            const unsigned char *root=(const unsigned char *)session.table_extent.cpu;
            uint64_t directory=(word(root+(A733_GPU_QUEUE_JOB_GPU>>30)*4,4)&~UINT64_C(15))<<8;
            const unsigned char *dir=root+(directory-session.table_extent.physical);
            uint64_t leaf=word(dir+((A733_GPU_QUEUE_JOB_GPU>>21)&511)*8,8)&~UINT64_C(4095);
            uint64_t pte=word(root+(leaf-session.table_extent.physical)+((A733_GPU_QUEUE_JOB_GPU&0x1fffff)>>12)*8,8);
            configASSERT((pte&~UINT64_C(4095))==compute->firmware[5].pages[0] && (pte&15)==11);
            memset((unsigned char *)compute->firmware[5].storage.cpu+4,0xa5,60);
        }
        for (unsigned batch=0;batch<8;++batch) {
            struct gpu_queue_job jobs[4];
            struct gpu_queue_fence fences[4];
            for (unsigned i=0;i<4;++i) jobs[i]=fast_job(batch*4+i+1,i);
            uint32_t accepted=0;
            configASSERT(gpu_queue_submit_batch(context,jobs,4,fences,&accepted)==GPU_QUEUE_OK && accepted==4);
            struct gpu_queue_job full=fast_job(batch*4+5,0);
            configASSERT(gpu_queue_submit(context,&full)==GPU_QUEUE_BUSY);
            configASSERT(compute->fast.used==4 && atomic_load(&compute->clients[0].client_owed)==4);
            /* Waiting for the last fence leaves earlier outputs owned. */
            struct gpu_queue_record record;
            configASSERT(gpu_queue_wait_fence(fences[3],&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK &&
                record.sequence==batch*4+4 && compute->fast.used==3);
            struct gpu_queue_fence forged=fences[0];++forged.sequence;
            memset(&record,0xa5,sizeof(record));
            configASSERT(gpu_queue_wait_fence(forged,&record,0)==GPU_QUEUE_REFUSED &&
                record.sequence==UINT32_C(0xa5a5a5a5) && compute->fast.used==3);
            for (unsigned i=0;i<3;++i) {
                configASSERT(gpu_queue_wait(context,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK &&
                    record.sequence==batch*4+i+1 && word((void *)(uintptr_t)(FIXTURE_OUTPUT+i*128),4)==record.sequence);
            }
            configASSERT(!compute->fast.used && uxQueueMessagesWaiting(service.requests)==requests);
            if (c==62) for (unsigned i=4;i<64;++i)
                configASSERT(((unsigned char *)compute->firmware[5].storage.cpu)[i]==0xa5);
        }
        configASSERT(fast_doorbells==8 && atomic_load(&fast_produced)==32 &&
            dirty_input_cache_calls-inputs_before==32 && output_cache_calls-outputs_before==32);
        configASSERT(c==62?payload_cache_calls==payload_before:payload_cache_calls>payload_before);
        struct gpu_queue_job overlap[2]={fast_job(33,0),fast_job(34,0)};
        struct gpu_queue_fence fences[2]={0};
        uint32_t accepted=0;
        configASSERT(gpu_queue_submit_batch(context,overlap,2,fences,&accepted)==GPU_QUEUE_BUSY &&
            accepted==1 && fences[0].sequence==33 && !fences[1].serial && fast_doorbells==9);
        struct gpu_queue_record record;
        configASSERT(gpu_queue_wait_fence(fences[0],&record,1000)==GPU_QUEUE_OK && record.sequence==33);
        configASSERT(gpu_queue_submit(context,&overlap[1])==GPU_QUEUE_OK &&
            gpu_queue_wait(context,&record,1000)==GPU_QUEUE_OK && record.sequence==34);
        platform_puts("PASS GPU queue case ");platform_hex(c);
        platform_puts(c==62?"; NC payload PTE, timeline guard and four slots pass with zero payload DC calls\n":
            "; eight four-job batches retain outputs and collect context-bound fences out of order\n");
        platform_exit(0);
    }
    unsigned count=c==63?256:32;
    unsigned callbacks_before=calls;
    for (unsigned i=1;i<=count;++i) {
        struct gpu_queue_job job=fast_job(i,i%4);
        if (i%3==0) xTaskNotifyGiveIndexed(xTaskGetCurrentTaskHandle(),PVR_COMPUTE_FAST_NOTIFY);
        configASSERT(gpu_queue_submit(context,&job)==GPU_QUEUE_OK && level()==CLIENT_LEVEL);
        struct gpu_queue_record record;
        configASSERT(gpu_queue_wait(context,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK && record.sequence==i &&
            !record.detail && level()==CLIENT_LEVEL && word((void *)(uintptr_t)(FIXTURE_OUTPUT+(i%4)*128),4)==i);
#ifdef SUNSTONE_GPU_FAST_TIMING
        uint64_t counter;
        __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(counter) :: "memory");
        configASSERT(gpu_queue_last_irq_counter(context)>0 && gpu_queue_last_irq_counter(context)<=counter);
#else
        configASSERT(!gpu_queue_last_irq_counter(context));
#endif
        configASSERT(uxQueueMessagesWaiting(service.requests)==requests && !compute->fast.used);
    }
    configASSERT(atomic_load(&fast_consumed)==count && compute->completed_jobs==count && irq_count);
    if (c==63) configASSERT(calls==callbacks_before && service.queue.serial>=256);
    platform_puts("PASS GPU queue case ");platform_hex(c);
    platform_puts(c==63?"; 256 admitted KCCB jobs wrap with no provider callbacks or service work\n":
        "; caller kicks and collects 32 delayed jobs with worker suspended and ring wrap\n");
    platform_exit(0);
}
static void fast_peer(void)
{
    configASSERT(ulTaskNotifyTakeIndexed(0,pdTRUE,portMAX_DELAY));
    struct gpu_queue_context peer;
    struct gpu_queue_lease_info leases[GPU_QUEUE_INLINE_LEASES];
    configASSERT(gpu_queue_context_join(&peer,leases)==GPU_QUEUE_OK);
    if (direct_recovery()) direct_recovery_client(peer);
    for (unsigned i=1;i<=2;++i) {
        struct gpu_queue_job job=fast_job(i,i+1);
        configASSERT(gpu_queue_submit(peer,&job)==GPU_QUEUE_OK);
    }
    xTaskNotifyGiveIndexed(service.clients[0].task,0);
    for (unsigned i=1;i<=2;++i) {
        struct gpu_queue_record record;
        configASSERT(gpu_queue_wait(peer,&record,GPU_QUEUE_WAIT_FOREVER)==GPU_QUEUE_OK && record.sequence==i &&
            word((void *)(uintptr_t)(FIXTURE_OUTPUT+(i+1)*128),4)==i);
    }
    atomic_store(&peer_finished,1);
    xTaskNotifyGiveIndexed(service.clients[0].task,0);
    for (;;) ulTaskNotifyTakeIndexed(0,pdTRUE,portMAX_DELAY);
}
