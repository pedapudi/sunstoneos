/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "gpu_queue.h"
#include "gpu_queue_dispatch_probe.h"
#include "../queue-add/program.h"
#include "FreeRTOS.h"
#include "task.h"

#define ELEMENTS 65u
#define WAIT_TICKS 4000u
#define CYCLES 10u
#define SUBMIT_WAIT_TICKS 500u
#define IDLE_SAMPLE_US UINT64_C(1000000)
#ifndef GPU_LIFECYCLE_RECOVERY
#define GPU_LIFECYCLE_RECOVERY 0
#endif
#ifndef GPU_LIFECYCLE_PEER
#define GPU_LIFECYCLE_PEER 0
#endif
#ifndef GPU_LIFECYCLE_FAIL_AFTER_SUBMIT
#define GPU_LIFECYCLE_FAIL_AFTER_SUBMIT 0
#endif

/* The fixed peer application is linked only into the sharing image. */
#if GPU_LIFECYCLE_PEER
#include "peer.h"
static const struct ss_gpu_share peer = {
    "gpu-queue-peer", 2u, 65536u, gpu_queue_peer_main, &gpu_queue_program
};
const struct ss_gpu_share_set ss_gpu_shares = { &peer, 1 };
#endif

void gpu_lifecycle_main(void);
void gpu_lifecycle_init(void);

struct lifecycle_result {
    uint32_t magic, mode, opens, closes, jobs, sequence, checksum;
    uint32_t fault_result, fault_detail, recoveries, peer_jobs, elements;
    uint32_t kick_to_done_us[CYCLES];
};
_Static_assert(sizeof(struct lifecycle_result) == 88, "lifecycle result size is the one the host decodes");
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
#include "../thermal-perf/accel-rates.h"
struct rate_result {
    struct lifecycle_result jobs;
    struct accel_perf_sample rates[5];
};
const uint32_t ss_result_bytes = sizeof(struct rate_result);
static void rate_wait(void) { ss_progress(); vTaskDelay(1); }
static void observe(struct rate_result *out, unsigned slot, unsigned mode, unsigned expected)
{
    struct accel_perf_sample *sample = &out->rates[slot];
    int result = accel_perf_sample(mode, sample, rate_wait);
    if (result != 1 || sample->number != slot + 1 || sample->mhz != (expected == 2 ? 600 : 1008))
        ss_fail_value(15, (slot + 1) << 24 | (unsigned)result << 16 | sample->mhz);
}
#else
const uint32_t ss_result_bytes = sizeof(struct lifecycle_result);
#endif

static int submit_ready(struct gpu_queue_context context, const struct gpu_queue_job *job, unsigned measuring)
{
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
    /* PARKED can precede a thermal reopen. A clock comparison needs one uninterrupted session. */
    if (measuring) return !ss_clock_ready() || ss_throttled() ? GPU_QUEUE_PARKED : gpu_queue_submit(context, job);
#else
    (void)measuring;
#endif
    const TickType_t began = xTaskGetTickCount();
    int result;
    /* Thermal parking queues no job. Allow bounded startup or reopen settling
     * while the thermal owner runs; other results still stop the diagnostic. */
    while ((result = gpu_queue_submit(context, job)) == GPU_QUEUE_PARKED) {
        if (xTaskGetTickCount() - began >= SUBMIT_WAIT_TICKS) break;
        ss_progress();
        vTaskDelay(1);
    }
    return result;
}

static void inputs(uint32_t *input, uint32_t sequence)
{
    for (unsigned i = 0; i < ELEMENTS; ++i) {
        const unsigned at = (i + sequence - 1) % ELEMENTS;
        input[i] = UINT32_MAX - 3u * at;
        input[ELEMENTS + i] = 7u * at + 9u;
    }
}
static uint32_t checked_output(const volatile uint32_t *output, uint32_t sequence)
{
    uint32_t checksum = 0;
    for (unsigned i = 0; i < ELEMENTS; ++i) {
        const uint32_t value = output[i];
        if (value != 4u * ((i + sequence - 1) % ELEMENTS) + 8u) ss_fail(6);
        checksum += value;
    }
    return checksum;
}

void gpu_lifecycle_init(void)
{
    ss_main_task(2, 65536, SS_CORE(2));
    ss_progress_window(5000000);
}
void gpu_lifecycle_main(void)
{
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
    const unsigned middle = accel_middle_mode(15);
    struct rate_result report = {0};
#else
    const unsigned middle = 0;
#endif
    /* The CPU fills the input, which the GPU reads; the GPU writes the output, which the CPU only reads. */
    void *in, *out;
    if (ss_memory_acquire(ELEMENTS * 8u, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &in) != SS_MEMORY_OK ||
        ss_memory_acquire(ELEMENTS * 4u, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &out) != SS_MEMORY_OK)
        ss_fail(1);
    uint32_t *input = in;
    const volatile uint32_t *output = out;
    const struct gpu_queue_context_config config = {
        .job_us = 200000, .program = &gpu_queue_program, .lease_count = 2,
        .lease = {{.address = (uintptr_t)out}, {.address = (uintptr_t)in}}
    };
    struct gpu_queue_context context;
    struct gpu_queue_lease_info info[2];
    if (gpu_queue_context_create(&config, WAIT_TICKS, &context, info) != GPU_QUEUE_OK) ss_fail(2);
    if (info[0].address != (uintptr_t)output || info[1].address != (uintptr_t)input) ss_fail(3);
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
    /* The thermal owner records its first complete row before publishing fresh NORMAL.
     * Use the same startup budget as submit_ready, outside the measured idle interval. */
    const TickType_t startup = xTaskGetTickCount();
    while (!ss_clock_ready() || ss_throttled()) {
        vTaskDelay(1);
        if (xTaskGetTickCount() - startup >= SUBMIT_WAIT_TICKS) ss_fail(16);
    }
    ss_activity_begin();
#endif
    /* The receipt samples a quiet open owner before the first submission.
     * Early task notifications cannot shorten the declared one-second hold. */
    const uint64_t began = ss_counter_ticks();
    if (began > UINT64_MAX - 24 * IDLE_SAMPLE_US) ss_fail(13);
    const uint64_t idle_until = began + 24 * IDLE_SAMPLE_US;
    ss_progress();
    for (;;) {
        const uint64_t now = ss_counter_ticks();
        if (now < began) ss_fail(13);
        if (now >= idle_until) break;
        ss_usb_wait((uint32_t)((idle_until - now + 23) / 24));
    }
    ss_progress();
    struct gpu_queue_job job = {
        .bindings = 2, .argument_bytes = sizeof(uint32_t), .groups = {3, 1, 1},
        .binding = {{.lease = 0, .sync_bytes = ELEMENTS * 4u},
                    {.lease = 1, .sync_bytes = ELEMENTS * 8u}}
    };
    job.arguments[0] = ELEMENTS;
    struct lifecycle_result result = {
        .magic = 0x314c5047, .mode = GPU_LIFECYCLE_RECOVERY ? 2 : 1,
        .opens = 1, .elements = ELEMENTS
    };
#if GPU_LIFECYCLE_RECOVERY
    inputs(input, 1);
    job.sequence = 1;
    ss_progress();
    if (submit_ready(context, &job, middle) != GPU_QUEUE_OK) ss_fail(4);
#if GPU_LIFECYCLE_PEER
    gpu_queue_peer_release();
    if (!gpu_queue_peer_accepted(50)) ss_fail(12);
#endif
    struct gpu_queue_record fault = {0};
    if (gpu_queue_wait(context, &fault, WAIT_TICKS) != GPU_QUEUE_FAULT ||
        fault.sequence != 1 || fault.result != GPU_QUEUE_FAULT || fault.detail != GPU_QUEUE_HANG)
        ss_fail(9);
    if (fault.reserved) {
        result.mode = (fault.reserved & GPU_QUEUE_PEER_UPDATE_AFTER_SEAL) ? 4 : 3;
        result.kick_to_done_us[1] = (fault.reserved & ~GPU_QUEUE_PEER_UPDATE_AFTER_SEAL) - 1;
    }
    result.fault_result = fault.result;
    result.fault_detail = fault.detail;
    ss_progress();
    if (gpu_queue_recover(context, WAIT_TICKS) != GPU_QUEUE_OK) ss_fail(10);
    result.recoveries = 1;
    ++result.opens;
#if GPU_LIFECYCLE_PEER
    if (!gpu_queue_peer_wait(WAIT_TICKS)) ss_fail(11);
    /* The peer's job was in flight at the reset: it must have seen GPU_QUEUE_RESET and resubmitted. */
    if (gpu_queue_peer_resets() != 1) ss_fail(14);
    result.peer_jobs = 1;
#endif
    const uint32_t first = 2, last = 2;
#else
    const uint32_t first = 1, last = CYCLES;
#endif
    for (uint32_t sequence = first; sequence <= last; ++sequence) {
        inputs(input, sequence);
        job.sequence = sequence;
        ss_progress();
        if (submit_ready(context, &job, middle) != GPU_QUEUE_OK) ss_fail(4);
#if GPU_LIFECYCLE_PEER && !GPU_LIFECYCLE_RECOVERY
        if (sequence == 1) gpu_queue_peer_release();
#endif
#if GPU_LIFECYCLE_FAIL_AFTER_SUBMIT
        /* Keep the owner's accepted output unconsumed for failure quiescence. */
        if (!gpu_queue_peer_accepted(50)) ss_fail(12);
        ss_fail_value(0x770, 0x47505501);
#endif
        struct gpu_queue_record record;
        if (gpu_queue_wait(context, &record, WAIT_TICKS) != GPU_QUEUE_OK ||
            record.result != GPU_QUEUE_OK || record.sequence != sequence) ss_fail(5);
        result.checksum = checked_output(output, sequence);
        result.kick_to_done_us[result.jobs++] = record.kick_to_done_us;
        result.sequence = sequence;
#if GPU_LIFECYCLE_PEER && !GPU_LIFECYCLE_RECOVERY
        if (sequence == 1) {
            if (!gpu_queue_peer_wait(WAIT_TICKS)) ss_fail(11);
            result.peer_jobs = 1;
        }
#endif
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
        if (middle) {
            if (!record.kick_to_done_us || record.kick_to_done_us >= config.job_us) ss_fail(5);
            /* The peer shares the warmup. Each measured batch has three solo jobs. */
            if (sequence == 1) {
                if (gpu_queue_peer_resets()) ss_fail(14);
                observe(&report, 0, 0, 1);
            }
            if (sequence == 4) observe(&report, 1, middle, middle);
            if (sequence == 7) {
                observe(&report, 2, 0, middle);
                observe(&report, 3, 1, 1);
            }
            if (sequence != last) continue;
            observe(&report, 4, 0, 1);
        }
#endif
        ss_progress();
        if (gpu_queue_close(context, WAIT_TICKS) != GPU_QUEUE_OK) ss_fail(7);
        ++result.closes;
        if (sequence != last) {
            ss_progress();
            if (gpu_queue_open(context, WAIT_TICKS) != GPU_QUEUE_OK) ss_fail(8);
            ++result.opens;
        }
    }
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
    ss_activity_end(1);
    if (middle) {
        result.mode = middle == 1 ? 5 : 6;
        report.jobs = result;
        ss_finish(&report, sizeof(report));
    }
#endif
    ss_finish(&result, sizeof(result));
}
