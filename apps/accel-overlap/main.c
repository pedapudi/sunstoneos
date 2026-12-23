/* Concurrent GPU, NPU and CPU streaming work in the one OS image, with the completion latency of each accelerator.
 *
 * The main task on core 6 owns the GPU queue and waits for its completions (IRQ95 on core 0). The NPU producer on core 1
 * owns its queue and waits for completions (IRQ97 on core 1). Streaming workers on cores 2-5 and 7 read and rewrite
 * 4 MiB each of the stream region. Five phases run in order: the GPU alone, the NPU alone, both, both with streaming, and
 * GPU close and reopen cycles while NPU jobs stay in flight under streaming. Each accelerator phase has a serial segment
 * (one job at a time, a blocking wait, the completion latency of every job) and a pipelined segment of one second (the job
 * rate at the declared depth). Every GPU output of the serial segment and the last of the pipelined one is compared with
 * its arithmetic result; every NPU output of the serial segment and the last of the pipelined one is compared with the
 * simulator reference. The first difference ends the run with a failure record.
 *
 * The small-job streaming sweep runs both accelerators and varies the CPU streams. The phase with all five
 * workers lasts one minute. Core 7 can do register arithmetic during that phase.
 * The other phases (none, core 2, cores 2-4 and core 7 alone) last one second each.
 * Each pipeline checks its final outputs. A chase task on core 0 times dependent loads through the chase region during every phase, so each phase gives the
 * loaded DRAM latency beside the accelerators' job rates and the streaming bandwidth (docs/designs/concurrent-accel.md,
 * "Stage 1b").
 *
 * Built with ACCEL_OVERLAP_COUNTERS (the GPU-width build on the inline-argument program, add4inline/, plus the NSI port 6
 * and 18 traffic counters), eight phases run: idle; the GPU with its arguments loaded by every lane (mode 1); the GPU with
 * its arguments in registers, once per task (mode 0); the NPU relu at widths 176, 128, 144 (its output rows at a 320-byte stride) and 256; and the core-2 stream.
 * In each, the devices run for 20 ms, then the OS counter owner (include/a733_nsi_counters.h) begins both ports with a
 * 100 ms period. The counts latch at each period end, so both banks are sampled 3 ms before and 2 ms after each of five
 * period ends, with the jobs collected so far, and the devices stop after the last sample. */
#include "sunstone_app.h"
#include "sunstone_adc.h"
#include "sunstone_task_capacity.h"
#include "sunstone_npu_queue.h"
#include "sunstone_npu_queue_service.h"
#include "gpu_queue.h"
#if defined(ACCEL_OVERLAP_COUNTERS)
#include "add4inline/program.h"     /* four elements per lane, arguments per lane or once per task (add4inline/) */
#define GPU_LANE_ELEMENTS 4u
#elif defined(ACCEL_OVERLAP_WIDTH)
#include "add4/program.h"           /* four consecutive elements per lane (add4/vector_add4.cl) */
#define GPU_LANE_ELEMENTS 4u
#else
#include "../queue-add/program.h"
#define GPU_LANE_ELEMENTS 1u
#endif
#include "result.h"
#ifdef ACCEL_OVERLAP_COUNTERS
#include "a733_nsi_counters.h"
static void counters_poll(void);
#define NPU_END_WAIT 1u      /* ticks: the counter samples fall within a tick of their time while the NPU runs */
#else
#define counters_poll() ((void)0)
#define NPU_END_WAIT 10u
#endif
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>

void accel_overlap_main(void);
void accel_overlap_init(void);
/* The ring's depth: the jobs kept in flight, the in_flight of the NPU open (npu_producer). */
#define ACCEL_OVERLAP_NPU_IN_FLIGHT 8u
/* The build's result, larger than the OS's fixed 48-byte record (result.h). */
#if defined(ACCEL_OVERLAP_COUNTERS)
const uint32_t ss_result_bytes = sizeof(struct accel_overlap_counter_result);
#elif defined(ACCEL_OVERLAP_LARGE)
const uint32_t ss_result_bytes = sizeof(struct accel_overlap_large_result);
#elif defined(ACCEL_OVERLAP_THERMAL)
static struct accel_overlap_thermal_result trial;
const uint32_t ss_result_bytes = sizeof(trial);
#elif defined(ACCEL_OVERLAP_SWEEP)
#define SUSTAINED_SWEEP
#include <errno.h>
const uint32_t ss_result_bytes = sizeof(struct accel_overlap_sustained_result);
#else
const uint32_t ss_result_bytes = sizeof(struct accel_overlap_result);
#endif
#include <string.h>

#ifdef ACCEL_OVERLAP_LARGE
#define GPU_ELEMENTS 262144u            /* 2 MiB of inputs and 1 MiB of output per job */
#define GPU_SLOT_BYTES (1u << 20)
#else
#define GPU_ELEMENTS 65u
#define GPU_SLOT_BYTES 320u
#endif
#define GPU_GROUPS ((GPU_ELEMENTS / GPU_LANE_ELEMENTS + 31u) / 32u)
#ifdef ACCEL_OVERLAP_COUNTERS
/* Mode 1's argument record follows the two input vectors in the input lease: the inputs' 64-bit address and the count.
 * The first job of a segment cleans the inputs and the record, in either mode. */
#define GPU_RECORD_OFFSET (GPU_ELEMENTS * 8u)
#define GPU_INPUT_SYNC (GPU_RECORD_OFFSET + 64u)
#define GPU_ARGUMENT_BYTES 8u           /* count, then mode */
#else
#define GPU_INPUT_SYNC (GPU_ELEMENTS * 8u)
#define GPU_ARGUMENT_BYTES 4u           /* count */
#endif
_Static_assert(GPU_ELEMENTS % GPU_LANE_ELEMENTS == 0, "each lane adds whole groups of elements");
#define GPU_SERIAL_JOBS 2000u
#define NPU_SERIAL_JOBS 4000u
#define PIPELINE_TICKS 24000000u        /* one second */
#define GPU_WAIT_TICKS 200u             /* scheduler ticks of a GPU wait or submission retry */
#define NPU_TIMEOUT_US 1000000u
#define PLL_CYCLES 3u
#define STREAM_WORKERS 5u
#define STREAM_BYTES (4u << 20)
#define HISTOGRAM 16384u                /* buckets of HISTOGRAM_SHIFT ticks: 2 ticks each, up to 1.365 ms */
#define HISTOGRAM_SHIFT 1u
#define NPU_CORE 1u
#define MAIN_CORE 6u
#define ALL_STREAMS ((1u << STREAM_WORKERS) - 1u)

static const unsigned stream_core[STREAM_WORKERS] = {2, 3, 4, 5, 7};
#ifndef ACCEL_OVERLAP_SWEEP
static const uint32_t phase_devices[ACCEL_OVERLAP_PHASES] = {
    ACCEL_OVERLAP_GPU, ACCEL_OVERLAP_NPU, ACCEL_OVERLAP_GPU | ACCEL_OVERLAP_NPU,
    ACCEL_OVERLAP_GPU | ACCEL_OVERLAP_NPU | ACCEL_OVERLAP_STREAM,
    ACCEL_OVERLAP_GPU | ACCEL_OVERLAP_NPU | ACCEL_OVERLAP_STREAM | ACCEL_OVERLAP_PLL_CYCLES};
#else
/* Streaming sets (bit w: the worker on stream_core[w]): none, core 2, cores 2-4, cores 2-5 and 7, core 7 alone. */
#ifdef SUSTAINED_SWEEP
static const uint32_t phase_streams[ACCEL_OVERLAP_PHASES] = {0x00, 0x01, 0x07, ALL_STREAMS, 0x10};
#endif
#define CHASE_CORE 0u
#define CHASE_LINE 64u
#define CHASE_LOADS 64u
#ifdef ACCEL_OVERLAP_LARGE
/* Phases of the larger-job build: each device alone, then both under no streaming, core 2, core 7, cores 2-4, cores 2-5 and
 * 7, and core 2 and core 7 each streaming over three interleaved areas. */
#define SWEEP_PHASES ACCEL_OVERLAP_LARGE_PHASES
#define BOTH (ACCEL_OVERLAP_GPU | ACCEL_OVERLAP_NPU)
#ifndef ACCEL_OVERLAP_COUNTERS
static const uint32_t large_devices[SWEEP_PHASES] = {ACCEL_OVERLAP_GPU, ACCEL_OVERLAP_NPU, BOTH, BOTH, BOTH, BOTH, BOTH, BOTH, BOTH};
static const uint32_t large_streams[SWEEP_PHASES] = {0, 0, 0, 0x01, 0x10, 0x07, ALL_STREAMS,
                                                     0x01 | ACCEL_OVERLAP_INTERLEAVED, 0x10 | ACCEL_OVERLAP_INTERLEAVED};
#endif
static struct accel_overlap_large_result large_result;
#ifdef ACCEL_OVERLAP_COUNTERS
/* The counter periods: idle, the GPU in mode 1 and mode 0, the NPU relu at widths 176, 128, 144 at a 320-byte output stride, and 256 (graphs 0 to 3 of
 * the models region), the core-2 stream. A phase's devices stop after its last sample; PHASE_LIMIT only bounds it. */
#define COUNTER_RUN_PHASES ACCEL_OVERLAP_COUNTER_PHASES
#define COUNTER_PERIOD 60000000u         /* 100 ms at the 600 MHz NSI clock */
#define PERIOD_TICKS 2400000u            /* the same 100 ms at 24 MHz */
#define WARM_TICKS 480000u               /* 20 ms of device work before the banks begin */
#define PRE_TICKS 72000u                 /* 3 ms before a period end */
#define POST_TICKS 48000u                /* 2 ms after a period end */
#define PHASE_LIMIT (WARM_TICKS + (ACCEL_OVERLAP_PERIODS + 1u) * PERIOD_TICKS)
static const uint32_t counter_devices[COUNTER_RUN_PHASES] = {0, ACCEL_OVERLAP_GPU, ACCEL_OVERLAP_GPU, ACCEL_OVERLAP_NPU,
                                                             ACCEL_OVERLAP_NPU, ACCEL_OVERLAP_NPU, ACCEL_OVERLAP_NPU, 0};
static const uint32_t counter_streams[COUNTER_RUN_PHASES] = {0, 0, 0, 0, 0, 0, 0, 0x01};
static const uint32_t counter_modes[COUNTER_RUN_PHASES] = {0, 1, 0, 0, 1, 2, 3, 0};
static struct accel_overlap_counter_result counter_result;
#endif
#define CHASE_LINES_FIELD large_result.chase_lines
#elif defined(ACCEL_OVERLAP_THERMAL)
#define SWEEP_PHASES 2u
#else
static struct accel_overlap_sustained_result sustained;
static uint64_t epoch;
static unsigned sampled;
#include "wake.h"
struct wake_stamps control_stamps;
static unsigned sweep_version; /* Published once with stream_area. */
static atomic_uint register_batches;
static int register_worker(unsigned active, unsigned w)
{
    return sweep_version != ACCEL_OVERLAP_SUSTAINED_VERSION && active == ALL_STREAMS && stream_core[w] == CONTROL_CORE;
}
enum { CONTROL_PRIORITY = 5, TICKS_US = 24 };
static StaticTask_t control_tcb;
SS_LINKED_TASKS(control, control_tcb);
static StackType_t control_stack[1024];
static TaskHandle_t control_task;
static atomic_uint_fast64_t first_release_us;
#define SWEEP_PHASES ACCEL_OVERLAP_PHASES
#define CHASE_LINES_FIELD sustained.sweep.chase_lines
#endif
static uint32_t chase_histogram[HISTOGRAM];
static atomic_uint chase_run, chase_done, chase_ready;
static StaticTask_t chase_tcb;
SS_LINKED_TASKS(chase, chase_tcb);
static StackType_t chase_stack[1024];
static TaskHandle_t chase_task;
static struct accel_overlap_sweep *chase_phase;
#endif
static struct accel_overlap_result result;
#ifndef SWEEP_PHASES
#define SWEEP_PHASES ACCEL_OVERLAP_PHASES
#endif
#ifdef ACCEL_OVERLAP_LARGE
#define STREAM_AREAS (STREAM_WORKERS + 4u)  /* two more areas each for the workers on cores 2 and 7 */
#else
#define STREAM_AREAS STREAM_WORKERS
#endif
#define CHASE_BYTES (16u << 20)
/* The streaming areas and the chase's memory, which the main task takes with ss_memory_acquire. The workers' tasks start with
 * the scheduler, before it runs, and wait for the address. */
static _Atomic(uint8_t *) stream_area;
#ifdef ACCEL_OVERLAP_SWEEP
static _Atomic(uint8_t *) chase_area;
#endif
static uint8_t *await_area(_Atomic(uint8_t *) *area)
{
    uint8_t *base;
    while (!(base = atomic_load_explicit(area, memory_order_acquire))) vTaskDelay(1);
    return base;
}
#ifndef ACCEL_OVERLAP_SWEEP
static uint32_t gpu_histogram[2][HISTOGRAM];
#endif
/* The sweep uses pipelined NPU jobs only. Its control task can use the
 * two histograms that the serial NPU benchmark would otherwise occupy. */
static uint32_t interval_histogram[2][HISTOGRAM];

/* Commands from the main task to the NPU producer and the streaming workers. */
enum { NPU_IDLE, NPU_SERIAL, NPU_PIPELINED, NPU_CONTINUOUS, NPU_EXIT };
static atomic_uint npu_command, npu_done, npu_stop, stream_run, stream_stopped, stream_mask, stream_interleaved;
static atomic_uint_fast64_t pipeline_end;
/* One writer per counter. A single total would hide a stalled worker. */
static atomic_uint stream_sweeps[STREAM_WORKERS];
static atomic_uint gpu_outstanding;     /* GPU jobs submitted and not yet collected */
static atomic_uint npu_ready;
static StaticTask_t npu_tcb, stream_tcb[STREAM_WORKERS];
SS_LINKED_TASKS(producer, npu_tcb);
SS_LINKED_TASKS(streams, stream_tcb);
static StackType_t npu_stack[4096], stream_stack[STREAM_WORKERS][1024];
static TaskHandle_t npu_task, main_task, stream_task[STREAM_WORKERS];
static struct accel_overlap_phase *current;
static atomic_uint npu_completions;    /* NPU jobs completed in the current pipelined segment, for the counter samples */
static atomic_uint npu_sequence;        /* commands given; the producer runs each once, whatever notifications it finds */

/* Accelerator intervals use CNTVCT, the counter of both interrupt stamps (gpu_queue_last_irq_counter, struct ss_npu_queue_wake). */
static uint64_t now(void)
{ uint64_t v; __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(v)::"memory"); return v; }

/* Failure: the first check that differs names itself in the detail (bits 11:0) and its phase (bits 19:16). */
static unsigned phase_index;
static _Noreturn void fail(unsigned site, uint32_t value)
{ ss_fail_value((phase_index << 16) | (site & 0xfffu), value); }
static void live(void)
{
    ss_progress();
}

/* Distributions. */
static void sample(uint32_t *histogram, uint32_t *overflow, uint32_t *min, uint32_t *max, uint64_t ticks)
{
    const uint32_t t = ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks;
    if (t < *min) *min = t;
    if (t > *max) *max = t;
    if ((t >> HISTOGRAM_SHIFT) >= HISTOGRAM) ++*overflow;
    else ++histogram[t >> HISTOGRAM_SHIFT];
}
static uint32_t percentile(const struct accel_overlap_distribution *d, const uint32_t *histogram, uint64_t per_million)
{
    /* The smallest bucket at or above which per_million of the samples lie; its upper edge in ticks. */
    const uint32_t count = d->count + d->overflow;
    const uint64_t rank = (count * per_million + 999999u) / 1000000u;
    uint64_t seen = 0;
    for (unsigned b = 0; b < HISTOGRAM; ++b) {
        seen += histogram[b];
        if (seen >= rank && rank) {
            const uint32_t edge = ((b + 1u) << HISTOGRAM_SHIFT) - 1u;
            return edge < d->max ? edge : d->max;
        }
    }
    return UINT32_MAX;
}
static void summarise(struct accel_overlap_distribution *d, const uint32_t *histogram)
{
    const uint32_t total = d->count + d->overflow;
    if (!total) { d->min = 0; return; }
    d->p50 = percentile(d, histogram, 500000);
    d->p99 = percentile(d, histogram, 990000);
    d->p999 = percentile(d, histogram, 999000);
}
static void record(struct accel_overlap_distribution *d, uint32_t *histogram, uint64_t ticks)
{
    uint32_t overflow = d->overflow;
    sample(histogram, &overflow, &d->min, &d->max, ticks);
    if (overflow != d->overflow) d->overflow = overflow; else ++d->count;
}
static void reset(struct accel_overlap_distribution *d, uint32_t *histogram)
{
    memset(histogram, 0, HISTOGRAM * sizeof(*histogram));
    *d = (struct accel_overlap_distribution){.min = UINT32_MAX};
}

#ifdef SUSTAINED_SWEEP
/* Read the onboard divider at absolute 1 ms releases. Never replay stale
 * samples after preemption. Use the physical counter epoch of ss_sleep_until. */
static void control_worker(void *arg)
{
    (void)arg;
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    uint64_t due = atomic_load_explicit(&first_release_us, memory_order_acquire);
    struct accel_overlap_control *c = &sustained.control;
    c->core = portGET_CORE_ID();
    if (c->core != CONTROL_CORE || !due) fail(0x0a1, c->core);
    control_stamps.task = xTaskGetCurrentTaskHandle();
    for (unsigned w = 0; w < STREAM_WORKERS; ++w)
        if (stream_core[w] == CONTROL_CORE) control_stamps.competitor = stream_task[w];
    c->min_code = UINT32_MAX;
    const uint64_t stop = due + (uint64_t)ACCEL_OVERLAP_SECONDS * 1000000u;
    const uint32_t period = ACCEL_OVERLAP_PERIOD_US * TICKS_US;
    const int compute = sweep_version == ACCEL_OVERLAP_PI_VERSION;
    struct pi_state pi = {0};
    unsigned release = 0;
    for (; due < stop; due += ACCEL_OVERLAP_PERIOD_US) {
        ++release;
        control_stamps.dispatch = 0;
        control_stamps.serviced = 0;
        control_stamps.saved = 0;
        control_stamps.selected = 0;
        control_stamps.resumed = 0;
        control_stamps.due = due * TICKS_US;
        if (!ss_sleep_until(due)) fail(0x0a6, release);
        const uint64_t woke = ss_counter_ticks();
        control_stamps.due = 0;
        const uint64_t wake = woke - due * TICKS_US;
        if (wake >= period) {
            ++c->skipped;
            continue;
        }
        uint16_t code[SS_ADC_CHANNELS];
        /* In the PI loop a conversion must complete after release. The release-to-store time
         * then bounds its age at the command store without timestamping the ADC interrupt. */
        const int read = compute ? ss_adc_read_fresh(1, code) : ss_adc_read(1, code);
        uint64_t done = compute ? 0 : ss_counter_ticks();
        if (read != 1 || code[0] > 4095u) fail(0x0a2, read == 1 ? code[0] : (uint32_t)read);
        if (compute) {
            sustained.pi[release - 1] = pi_step(&pi, release - 1, code[0]);
            /* Complete the command store before the counter's ISB. */
            __asm__ volatile("dsb ishst" ::: "memory");
            done = ss_counter_ticks();
        }
        const uint64_t response = done - due * TICKS_US;
        if (code[0] < c->min_code) c->min_code = code[0];
        if (code[0] > c->max_code) c->max_code = code[0];
        c->wake_over_10us += wake > 10u * TICKS_US;
        c->late += response >= period;
        record_wake(&sustained.trace, release, due * TICKS_US, &control_stamps, woke);
        record(&c->wake, interval_histogram[0], wake);
        record(&c->response, interval_histogram[1], response);
    }
    summarise(&c->wake, interval_histogram[0]);
    summarise(&c->response, interval_histogram[1]);
    c->wake_p9999 = percentile(&c->wake, interval_histogram[0], 999900);
    c->response_p9999 = percentile(&c->response, interval_histogram[1], 999900);
    atomic_store_explicit(&first_release_us, 0, memory_order_release);
    xTaskNotifyGive(main_task);
    vTaskSuspend(NULL);
}
#endif

/* CPU streaming: every sweep reads and rewrites each word of the worker's 4 MiB, and checks the word it reads. */
static void stream_worker(void *argument)
{
    const unsigned w = (unsigned)(uintptr_t)argument;
    uint8_t *const area = await_area(&stream_area);
    volatile uint64_t *words = (volatile uint64_t *)(area + (size_t)w * STREAM_BYTES);
    const size_t count = STREAM_BYTES / sizeof(uint64_t);
    uint64_t sweep = 0;
    for (size_t i = 0; i < count; ++i) words[i] = 0;
#ifdef ACCEL_OVERLAP_LARGE
    /* The workers on cores 2 (w 0) and 7 (w 4) each own two more 4 MiB areas after the five areas of the workers, which they
     * stream together with their own in an interleaved phase. */
    volatile uint64_t *extra[2] = {0, 0};
    uint64_t extra_sweep = 0;
    if (w == 0 || w == 4) {
        uint8_t *after = area + (size_t)(STREAM_WORKERS + (w == 4 ? 2u : 0u)) * STREAM_BYTES;
        for (unsigned k = 0; k < 2; ++k) {
            extra[k] = (volatile uint64_t *)(after + (size_t)k * STREAM_BYTES);
            for (size_t i = 0; i < count; ++i) extra[k][i] = 0;
        }
    }
#endif
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (atomic_load_explicit(&npu_command, memory_order_acquire) == NPU_EXIT) break;
        /* Only the workers of the phase's set run and report their stop. */
        const unsigned active = atomic_load_explicit(&stream_mask, memory_order_acquire);
        if (!(active >> w & 1u)) continue;
        unsigned completed = 0;
        while (atomic_load_explicit(&stream_run, memory_order_acquire)) {
            if (portGET_CORE_ID() != stream_core[w]) fail(0x010, portGET_CORE_ID());
#ifdef SUSTAINED_SWEEP
            if (register_worker(active, w)) {
                if (register_batch(count) != count) fail(0x0a8, completed);
                atomic_store_explicit(&register_batches, ++completed, memory_order_relaxed);
                continue;
            }
#endif
#ifdef ACCEL_OVERLAP_LARGE
            if (atomic_load_explicit(&stream_interleaved, memory_order_acquire)) {
                if (!extra[0]) fail(0x013, w);
                /* Three sequential streams in one loop: each step reads and rewrites one word of each area. */
                for (size_t i = 0; i < count; ++i) {
                    const uint64_t a = words[i], b = extra[0][i], c = extra[1][i];
                    if (a != sweep || b != extra_sweep || c != extra_sweep) fail(0x014, (uint32_t)i);
                    words[i] = sweep + 1; extra[0][i] = extra_sweep + 1; extra[1][i] = extra_sweep + 1;
                }
                ++sweep; ++extra_sweep;
                completed += 3;
                atomic_store_explicit(&stream_sweeps[w], completed, memory_order_relaxed);
                continue;
            }
#endif
            for (size_t i = 0; i < count; ++i) {
                const uint64_t old = words[i];
                if (old != sweep) fail(0x011, (uint32_t)i);
                words[i] = sweep + 1;
            }
            ++sweep;
            ++completed;
            atomic_store_explicit(&stream_sweeps[w], completed, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&stream_stopped, 1, memory_order_release);
        xTaskNotifyGive(main_task);
    }
    vTaskSuspend(NULL);
}
static void stream_start(uint32_t mask)
{
    atomic_store_explicit(&stream_interleaved, mask >> 8 & 1u, memory_order_relaxed);
    mask &= 0xffu;
    for (unsigned w = 0; w < STREAM_WORKERS; ++w)
        atomic_store_explicit(&stream_sweeps[w], 0, memory_order_relaxed);
    atomic_store_explicit(&stream_stopped, 0, memory_order_relaxed);
    atomic_store_explicit(&stream_mask, mask, memory_order_relaxed);
    atomic_store_explicit(&stream_run, 1, memory_order_release);
    for (unsigned w = 0; w < STREAM_WORKERS; ++w)
        if (mask >> w & 1u) xTaskNotifyGive(stream_task[w]);
}
static void stream_stop(void)
{
    atomic_store_explicit(&stream_run, 0, memory_order_release);
    const unsigned workers = (unsigned)__builtin_popcount(atomic_load_explicit(&stream_mask, memory_order_relaxed));
    const uint64_t began = now();
    while (atomic_load_explicit(&stream_stopped, memory_order_acquire) != workers) {
        live();
        if (now() - began > 24000000u) fail(0x012, atomic_load(&stream_stopped));
        (void)ulTaskNotifyTake(pdTRUE, 10);
    }
    for (unsigned w = 0; w < STREAM_WORKERS; ++w)
        current->sweeps += atomic_load_explicit(&stream_sweeps[w], memory_order_relaxed);
}

#ifdef ACCEL_OVERLAP_SWEEP
/* The chase (core 0): the first word of every 64-byte line of the chase region holds the address of the next line, in one
 * cycle through all lines (Sattolo's shuffle gives a single cycle), so each load waits for the one before and no prefetcher
 * can predict the next address. */
static void chase_task_entry(void *unused)
{
    (void)unused;
    uint8_t *base = await_area(&chase_area);
    const size_t lines = CHASE_BYTES / CHASE_LINE;
    if (portGET_CORE_ID() != CHASE_CORE || lines < 2) fail(0x080, (uint32_t)lines);
    for (size_t i = 0; i < lines; ++i) *(uintptr_t *)(base + i * CHASE_LINE) = (uintptr_t)(base + i * CHASE_LINE);
    uint64_t x = now() | 1u;
    for (size_t i = lines - 1; i > 0; --i) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        const size_t j = (size_t)(x % i);
        uintptr_t *a = (uintptr_t *)(base + i * CHASE_LINE), *b = (uintptr_t *)(base + j * CHASE_LINE);
        const uintptr_t t = *a; *a = *b; *b = t;
    }
    /* One walk of the cycle: it returns to the first line after exactly every line. */
    uintptr_t p = (uintptr_t)base;
    uint64_t steps = 0;
    do { p = *(volatile uintptr_t *)p; ++steps; } while (p != (uintptr_t)base && steps <= lines);
    if (steps != lines) fail(0x081, (uint32_t)steps);
#ifdef CHASE_LINES_FIELD
    CHASE_LINES_FIELD = steps;
#endif
    atomic_store_explicit(&chase_ready, 1, memory_order_release);
    xTaskNotifyGive(main_task);
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (atomic_load_explicit(&npu_command, memory_order_acquire) == NPU_EXIT) break;
        if (!atomic_load_explicit(&chase_run, memory_order_acquire)) continue;
        struct accel_overlap_sweep *c = chase_phase;
        reset(&c->chase, chase_histogram);
        c->loads_per_sample = CHASE_LOADS;
        const uint64_t began = now();
        while (atomic_load_explicit(&chase_run, memory_order_acquire)) {
            const uint64_t t = now();
            for (unsigned k = 0; k < CHASE_LOADS; ++k) p = *(volatile uintptr_t *)p;
            record(&c->chase, chase_histogram, now() - t);
            c->loads += CHASE_LOADS;
        }
        c->chase_ticks = now() - began;
        summarise(&c->chase, chase_histogram);
        atomic_store_explicit(&chase_done, 1, memory_order_release);
        xTaskNotifyGive(main_task);
    }
    vTaskSuspend(NULL);
}
static void chase_begin(struct accel_overlap_sweep *c)
{
    chase_phase = c;
    atomic_store_explicit(&chase_done, 0, memory_order_relaxed);
    atomic_store_explicit(&chase_run, 1, memory_order_release);
    xTaskNotifyGive(chase_task);
}
static void chase_end(void)
{
    atomic_store_explicit(&chase_run, 0, memory_order_release);
    const uint64_t began = now();
    while (!atomic_load_explicit(&chase_done, memory_order_acquire)) {
        live();
        if (now() - began > 24000000u) fail(0x082, 0);
        (void)ulTaskNotifyTake(pdTRUE, 10);
    }
}
#endif

/* The NPU producer (core 1). */
static struct ss_npu_queue *queue;
static ss_npu_handle relu;                 /* the graph of the current command, one of graphs */
static const uint8_t *npu_reference;
static size_t npu_reference_bytes;
static ss_npu_handle graphs[ACCEL_OVERLAP_NPU_GRAPHS];
static struct accel_overlap_vectors_graph graph_vectors[ACCEL_OVERLAP_NPU_GRAPHS];
static unsigned graph_count;
static atomic_uint npu_graph;              /* the graph index the main task chose for the next command */
static struct ss_npu_fence fences[ACCEL_OVERLAP_NPU_IN_FLIGHT];

static uint32_t npu_output_differs(void)
{
    int r;
    const uint64_t began = now();
    while ((r = ss_npu_queue_acquire_handle(queue, relu)) != 1) {
        if (r < 0 || now() - began > 48000000u) fail(0x020, (uint32_t)r);
        taskYIELD();
    }
    struct ss_npu_tensor t = {0};
    /* The tensor may be longer than the simulator's output (alignment); its first bytes are the output. */
    if (!ss_npu_queue_tensor(queue, relu, SS_NPU_OUTPUT, 0, &t) || t.bytes < npu_reference_bytes) fail(0x021, (uint32_t)t.bytes);
    return memcmp(t.data, npu_reference, npu_reference_bytes) != 0;
}
static void npu_submit(struct ss_npu_fence *fence)
{
    /* Zero can mean either backpressure or a refused request. Start the retry
     * budget only on a stall so a normal submit needs no counter read. */
    uint64_t stalled = 0;
    for (;;) {
        const int r = ss_npu_queue_submit(queue, relu, (struct ss_npu_fence){0}, NPU_TIMEOUT_US, fence);
        if (r == 1) return;
        if (r < 0) fail(0x022, (uint32_t)r);
        if (!stalled) stalled = now();
        else if (now() - stalled >= 24u * NPU_TIMEOUT_US) fail(0x022, 0);
        taskYIELD();
    }
}
static void npu_finish(struct ss_npu_fence fence)
{
    const int r = ss_npu_queue_wait(queue, fence);
    if (r != 1) fail(0x023, (uint32_t)r);
    if (atomic_load_explicit(&gpu_outstanding, memory_order_acquire)) ++current->overlap;
    if (ss_npu_queue_release(queue, fence) != 1) fail(0x024, 0);
}
static void npu_serial(struct accel_overlap_device *d)
{
    reset(&d->wake, interval_histogram[0]);
    reset(&d->trip, interval_histogram[1]);
    while (d->serial_jobs < NPU_SERIAL_JOBS || !atomic_load_explicit(&npu_stop, memory_order_acquire)) {
        struct ss_npu_fence f;
        const uint64_t began = now();
        npu_submit(&f);
        npu_finish(f);
        const uint64_t end = now();
        const struct ss_npu_queue_wake w = queue->wake;
        if (w.resumed && w.irq && w.resumed >= w.irq && w.resumed <= end) record(&d->wake, interval_histogram[0], w.resumed - w.irq);
        else ++d->wake.missing;
        record(&d->trip, interval_histogram[1], end - began);
        if (npu_output_differs()) { ++d->mismatches; fail(0x025, d->serial_jobs); }
        ++d->serial_jobs;
    }
    summarise(&d->wake, interval_histogram[0]);
    summarise(&d->trip, interval_histogram[1]);
}
/* Pipelined jobs at the declared depth until the end time (or, continuous, until the main task stops them). */
static void npu_pipelined(struct accel_overlap_device *d, int continuous)
{
    /* Registration or the preceding segment's final acquire gives us the output.
     * Invalidate the previous answer at the first ReLU value, outside row padding.
     * The first submit cleans its cache line. A wholly stale phase must fail. */
    struct ss_npu_tensor output;
    if (!ss_npu_queue_tensor(queue, relu, SS_NPU_OUTPUT, 0, &output)) fail(0x021, 0);
    ((uint8_t *)output.data)[0] = (uint8_t)~npu_reference[0];
    if (!ss_npu_queue_dirty(queue, relu, SS_NPU_OUTPUT, 0, 0, 1)) fail(0x03b, 0);
    unsigned submitted = 0, completed = 0;
    const uint64_t began = now();
    d->depth = ACCEL_OVERLAP_NPU_IN_FLIGHT;
    for (;;) {
        const int more = continuous ? !atomic_load_explicit(&npu_stop, memory_order_acquire)
                                    : now() < atomic_load_explicit(&pipeline_end, memory_order_acquire);
        while (more && submitted - completed < ACCEL_OVERLAP_NPU_IN_FLIGHT) {
            npu_submit(&fences[submitted % ACCEL_OVERLAP_NPU_IN_FLIGHT]);
            ++submitted;
        }
        if (completed == submitted) break;
        npu_finish(fences[completed % ACCEL_OVERLAP_NPU_IN_FLIGHT]);
        ++completed;
        atomic_store_explicit(&npu_completions, completed, memory_order_relaxed);
    }
    d->pipelined_ticks = now() - began;
    d->pipelined_jobs = completed;
    if (!completed || npu_output_differs()) { ++d->mismatches; fail(0x026, completed); }
}
/* Read the whole file at path into CPU memory from the ledger: 0, or a nonzero step. */
static unsigned load(const char *path, struct ss_span *span)
{
    uint64_t size = 0;
    int directory = 0;
    void *base = NULL;
    if (ss_file_stat(path, &size, &directory) || directory || !size) return 1;
    if (ss_memory_acquire(size, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &base) != SS_MEMORY_OK) return 2;
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return 3;
    const long got = ss_file_read(fd, 0, base, (size_t)size);
    (void)ss_file_close(fd);
    if (got != (long)size) return 4;
    *span = (struct ss_span){base, (size_t)size};
    return 0;
}
static void npu_producer(void *unused)
{
    (void)unused;
    (void)await_area(&stream_area); /* main_task is published with the stream allocation. */
    /* The graph pack (tools/npu-external-pack.py: "NMDL", version, a 64-bit count, then the index) and the vectors
     * (pack.py), the files /input/models and /input/vectors. */
    struct ss_span models, vectors_span;
    unsigned step;
    if ((step = load("/input/models", &models)) != 0) fail(0x03c, 0x10 | step);
    if ((step = load("/input/vectors", &vectors_span)) != 0) fail(0x03c, 0x20 | step);
    const uint8_t *vectors = vectors_span.base;
    const struct accel_overlap_vectors *v = (const void *)vectors;
    const struct accel_overlap_vectors2 *v2 = (const void *)vectors;
    const size_t vectors_bytes = vectors_span.bytes;
    uint32_t pack_head[2];
    uint64_t pack_count;
    if (models.bytes < 16) fail(0x03d, 0);
    memcpy(pack_head, models.base, sizeof(pack_head));
    memcpy(&pack_count, (const uint8_t *)models.base + 8, sizeof(pack_count));
    if (pack_head[0] != 0x4c444d4eu || !pack_count || pack_count > ACCEL_OVERLAP_NPU_GRAPHS) fail(0x03d, pack_head[0]);
    /* Both versions start with magic and version. Check the complete header
     * before reading any offsets or copying the graph table. */
    if (vectors_bytes < sizeof(*v2) || v->magic != ACCEL_OVERLAP_VECTORS_MAGIC) fail(0x030, (uint32_t)vectors_bytes);
    size_t end;
    if (v->version == 1 && pack_count == 1 && vectors_bytes >= sizeof(*v)) {
        end = sizeof(*v);
        graph_vectors[0] = (struct accel_overlap_vectors_graph){v->input_offset, v->input_bytes, v->reference_offset,
                                                                v->reference_bytes};
    } else if (v->version == 2 && v2->count == pack_count) {
        end = sizeof(*v2) + pack_count * sizeof(v2->graph[0]);
        if (end > vectors_bytes) fail(0x030, (uint32_t)vectors_bytes);
        memcpy(graph_vectors, v2->graph, pack_count * sizeof(v2->graph[0]));
    } else fail(0x030, v->version);
    graph_count = (unsigned)pack_count;
    /* pack.py writes each input and its reference in graph order, with optional gaps. */
    for (unsigned g = 0; g < graph_count; ++g) {
        const struct accel_overlap_vectors_graph *e = &graph_vectors[g];
        if (!e->input_bytes || e->input_offset < end || e->input_offset > vectors_bytes ||
            e->input_bytes > vectors_bytes - e->input_offset) fail(0x038, g);
        end = (size_t)e->input_offset + e->input_bytes;
        if (!e->reference_bytes || e->reference_offset < end || e->reference_offset > vectors_bytes ||
            e->reference_bytes > vectors_bytes - e->reference_offset) fail(0x038, g);
        end = (size_t)e->reference_offset + e->reference_bytes;
    }
    /* One slot per graph of the pack, each sized from its graph, and the ring's depth in flight. */
    const struct ss_npu_config config = {.slots = (uint32_t)pack_count, .in_flight = ACCEL_OVERLAP_NPU_IN_FLIGHT,
        .graphs = (uint32_t)pack_count, .pack = models.base, .pack_bytes = models.bytes};
    int npu_opened;
    while ((npu_opened = ss_npu_open(&config)) == 0) { live(); vTaskDelay(1); }
    if (npu_opened != 1) fail(0x03e, (uint32_t)npu_opened);
    const uint64_t began = now();
    int opened;
    while ((opened = ss_npu_queue_open(ACCEL_OVERLAP_NPU_IN_FLIGHT, 0, &queue)) != 1) {
        if (opened < 0 || now() - began > 192000000u) fail(0x031, (uint32_t)opened);
        vTaskDelay(1);
    }
    for (unsigned g = 0; g < graph_count; ++g) {
        const struct accel_overlap_vectors_graph *e = &graph_vectors[g];
        if (!ss_npu_queue_register(queue, g, &graphs[g])) fail(0x032, g);
        struct ss_npu_tensor t;
        if (!ss_npu_queue_tensor(queue, graphs[g], SS_NPU_INPUT, 0, &t) || t.bytes < e->input_bytes) fail(0x033, g);
        memcpy(t.data, vectors + e->input_offset, e->input_bytes);
        if (!ss_npu_queue_dirty(queue, graphs[g], SS_NPU_INPUT, 0, 0, e->input_bytes)) fail(0x034, g);
        if (ss_npu_queue_tensor(queue, graphs[g], SS_NPU_INPUT, 1, &t)) fail(0x035, g);
        /* A graph whose reference is longer than its input writes its output rows at a wider stride
         * (tools/npu-row-stride.py): the reference holds ACCEL_OVERLAP_ROW_PADDING in every byte the engine must not
         * write, so the output starts with that pattern. The queue cleans the dirty range to the point of coherency
         * before the graph's first job and cleans and invalidates the output before the CPU reads it
         * (runtime/npu_app_queue.c, clean_dirty and ss_npu_queue_acquire_handle). */
        if (ss_npu_queue_tensor(queue, graphs[g], SS_NPU_OUTPUT, 1, &t) ||
            !ss_npu_queue_tensor(queue, graphs[g], SS_NPU_OUTPUT, 0, &t) || t.bytes < e->reference_bytes) fail(0x03a, g);
        if (e->reference_bytes > e->input_bytes) {
            memset(t.data, ACCEL_OVERLAP_ROW_PADDING, t.bytes);
            if (!ss_npu_queue_dirty(queue, graphs[g], SS_NPU_OUTPUT, 0, 0, t.bytes)) fail(0x03b, g);
        }
    }
    atomic_store_explicit(&npu_ready, 1, memory_order_release);
    xTaskNotifyGive(main_task);
    unsigned handled = 0;
    for (;;) {
        /* A completion may leave a notification behind (the wait's index is this task's own): a command runs once, when
         * its sequence moves. */
        while (atomic_load_explicit(&npu_sequence, memory_order_acquire) == handled)
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        ++handled;
        const unsigned command = atomic_load_explicit(&npu_command, memory_order_acquire);
        if (command == NPU_EXIT) break;
        const unsigned g = atomic_load_explicit(&npu_graph, memory_order_acquire);
        if (g >= graph_count) fail(0x039, g);
        relu = graphs[g];
        npu_reference = vectors + graph_vectors[g].reference_offset;
        npu_reference_bytes = graph_vectors[g].reference_bytes;
        if (command == NPU_SERIAL) npu_serial(&current->npu);
        else if (command == NPU_PIPELINED) npu_pipelined(&current->npu, 0);
        else if (command == NPU_CONTINUOUS) npu_pipelined(&current->npu, 1);
        atomic_store_explicit(&npu_done, command, memory_order_release);
        xTaskNotifyGive(main_task);
    }
    const struct ss_npu_queue_pll_watch p = queue->pll;
    result.pll.reference = p.reference; result.pll.diff = p.diff; result.pll.last = p.last; result.pll.unlocked = p.unlocked;
    result.pll.writes = p.writes; result.pll.in_flight = p.in_flight; result.pll.completions = p.completions;
    result.pll.first_site = p.first_site; result.pll.first_word = p.first_word;
    const uint64_t closing = now();
    int closed;
    while ((closed = ss_npu_queue_close(queue)) != 1) {
        if (closed < 0 || now() - closing > 48000000u) fail(0x036, (uint32_t)closed);
        vTaskDelay(1);
    }
    atomic_store_explicit(&npu_done, NPU_EXIT, memory_order_release);
    xTaskNotifyGive(main_task);
    vTaskSuspend(NULL);
}
static void npu_begin(unsigned command)
{
    atomic_store_explicit(&npu_done, NPU_IDLE, memory_order_relaxed);
    atomic_store_explicit(&npu_command, command, memory_order_relaxed);
    atomic_fetch_add_explicit(&npu_sequence, 1, memory_order_release);
    xTaskNotifyGive(npu_task);
}
static void npu_end(unsigned command)
{
    const uint64_t began = now();
    while (atomic_load_explicit(&npu_done, memory_order_acquire) != command) {
        live();
        counters_poll();
        if (now() - began > 120000000u) fail(0x037, atomic_load(&npu_done));
        (void)ulTaskNotifyTake(pdTRUE, NPU_END_WAIT);
    }
}

/* The GPU owner (main task, core 6). */
static struct gpu_queue_context context;
static uint32_t *gpu_in;
static const volatile uint32_t *gpu_out;
static struct gpu_queue_job gpu_job;
static uint32_t gpu_sequence;

#ifdef ACCEL_OVERLAP_COUNTERS
/* The counter calls, from the main task through the GPU call gateway. A status other than OK stops the run after the phase
 * it happened in; the record keeps the phase's status and the owner's first failing address. */
static struct accel_overlap_period_phase *counter_phase;    /* the phase being counted, or none */
static uint64_t counter_begin_due, counter_t0, counter_t1;  /* the BEGIN calls' first start and last end */
static unsigned counter_next;                               /* the next sample: 2(k-1) pre[k-1], 2(k-1)+1 post[k-1] */
static int counters_ok;
static uint32_t gpu_completions;                            /* GPU jobs collected in the current pipelined segment */
static uint32_t counters_call(uint32_t op, uint32_t bank, uint32_t cycle, struct a733_nsi_counter_call *c)
{
    *c = (struct a733_nsi_counter_call){.op = op, .bank = bank, .cycle = cycle};
    const int r = gpu_queue_nsi_counters(context, c);
    const uint32_t status = r != GPU_QUEUE_OK ? 0x100u | ((uint32_t)r & 0xffu) : c->status;
    if (status && counters_ok) {
        counters_ok = 0;
        counter_result.fail_address = c->fail_address; counter_result.fail_value = c->fail_value;
    }
    return status;
}
static void counters_note(struct accel_overlap_period_phase *p, uint32_t status)
{ if (status && !p->status) p->status = status; }
static void counters_open(void)
{
    struct a733_nsi_counter_call c;
    counters_ok = 1;
    counter_result.open_status = counters_call(A733_NSI_OPEN, 0, 0, &c);
    memcpy(counter_result.reset, c.reset, sizeof(counter_result.reset));
}
/* The phase's devices have started; the banks begin after the warm-up, from counters_poll. */
static void counters_phase(struct accel_overlap_period_phase *p, uint64_t start, uint32_t mode)
{
    p->start = start; p->mode = mode;
    counter_begin_due = start + WARM_TICKS;
    counter_next = 0;
    counter_phase = p;
}
static void counters_sample(struct accel_overlap_period_phase *p, struct accel_overlap_period_sample *e, uint64_t t)
{
    struct a733_nsi_counter_call c;
    e->ticks = (uint32_t)(t - p->first_begin);
    e->gpu_jobs = gpu_completions;
    e->npu_jobs = atomic_load_explicit(&npu_completions, memory_order_relaxed);
    for (unsigned b = 0; b < A733_NSI_COUNTER_BANKS; ++b) {
        const uint32_t status = counters_call(A733_NSI_SAMPLE, b, 0, &c);
        if (status && !e->status) e->status = status;
        memcpy(e->value[b], c.value, sizeof(e->value[b]));
    }
    counters_note(p, e->status);
}
/* From the device loops of the main task: begin both banks after the warm-up, then take each sample when it is due. Period
 * k ends k periods after the enable, which lies inside a BEGIN call, so a pre sample goes 3 ms before the first call's start
 * plus k periods and a post sample 2 ms after the last call's end plus k periods. After the last sample the devices stop. */
static void counters_poll(void)
{
    struct accel_overlap_period_phase *p = counter_phase;
    if (!p || counter_next >= 2u * ACCEL_OVERLAP_PERIODS) return;
    const uint64_t t = now();
    if (!p->first_begin) {
        if (t < counter_begin_due) return;
        p->gpu_jobs_at_begin = gpu_completions;
        p->npu_jobs_at_begin = atomic_load_explicit(&npu_completions, memory_order_relaxed);
        for (unsigned b = 0; b < A733_NSI_COUNTER_BANKS; ++b) {
            struct a733_nsi_counter_call c;
            const uint64_t before = now();
            if (!b) p->first_begin = counter_t0 = before;
            counters_note(p, counters_call(A733_NSI_BEGIN, b, COUNTER_PERIOD, &c));
            counter_t1 = now();
            p->clear[b] = c.clear;
            p->begin[b][0] = (uint32_t)(before - counter_t0);
            p->begin[b][1] = (uint32_t)(counter_t1 - counter_t0);
        }
        return;
    }
    const unsigned k = counter_next / 2u + 1u, post = counter_next & 1u;
    const uint64_t due = post ? counter_t1 + (uint64_t)k * PERIOD_TICKS + POST_TICKS
                              : counter_t0 + (uint64_t)k * PERIOD_TICKS - PRE_TICKS;
    if (t < due) return;
    counters_sample(p, post ? &p->post[k - 1u] : &p->pre[k - 1u], t);
    ++p->samples;
    if (++counter_next == 2u * ACCEL_OVERLAP_PERIODS) atomic_store_explicit(&pipeline_end, now(), memory_order_release);
}
static void counters_end(struct accel_overlap_period_phase *p)
{
    struct a733_nsi_counter_call c;
    counter_phase = NULL;
    p->end = now();
    if (!p->first_begin) return;                 /* the phase ended before the banks began */
    for (unsigned b = 0; b < A733_NSI_COUNTER_BANKS; ++b) {
        counters_note(p, counters_call(A733_NSI_END, b, 0, &c));
        memcpy(p->value[b], c.value, sizeof(p->value[b]));
        memcpy(p->held[b], c.held, sizeof(p->held[b]));
    }
}
#endif

static void gpu_inputs(uint32_t rotation)
{
    for (unsigned i = 0; i < GPU_ELEMENTS; ++i) {
        const unsigned at = (i + rotation) % GPU_ELEMENTS;
        gpu_in[i] = UINT32_MAX - 3u * at;
        gpu_in[GPU_ELEMENTS + i] = 7u * at + 9u;
    }
}
static uint32_t gpu_output_differs(uint32_t rotation)
{
    for (unsigned i = 0; i < GPU_ELEMENTS; ++i)
        if (gpu_out[i] != 4u * ((i + rotation) % GPU_ELEMENTS) + 8u) return i + 1u;
    return 0;
}
/* A passive trip refuses a new job but leaves accepted jobs collectible. */
static int gpu_submit(void)
{
    gpu_job.sequence = gpu_sequence + 1u;
#ifdef ACCEL_OVERLAP_THERMAL
    const int r = gpu_queue_submit(context, &gpu_job);
    if (r == GPU_QUEUE_PARKED && !phase_index) return 0;
#else
    const TickType_t began = xTaskGetTickCount();
    int r;
    while ((r = gpu_queue_submit(context, &gpu_job)) == GPU_QUEUE_PARKED) {
        if (xTaskGetTickCount() - began >= GPU_WAIT_TICKS) break;
        ss_progress(); vTaskDelay(1);
    }
#endif
    if (r != GPU_QUEUE_OK) fail(0x040, (uint32_t)r);
    ++gpu_sequence;
    /* Count only accepted work, excluding thermal parking and submission retries. */
    atomic_fetch_add_explicit(&gpu_outstanding, 1, memory_order_release);
    return 1;
}
static void gpu_collect(uint32_t sequence)
{
    struct gpu_queue_record record;
    const int r = gpu_queue_wait(context, &record, GPU_QUEUE_WAIT_FOREVER);
    if (r != GPU_QUEUE_OK || record.result != GPU_QUEUE_OK || record.sequence != sequence) fail(0x041, (uint32_t)r);
    atomic_fetch_sub_explicit(&gpu_outstanding, 1, memory_order_release);
}
#ifndef ACCEL_OVERLAP_SWEEP
static void gpu_serial(struct accel_overlap_device *d)
{
    reset(&d->wake, gpu_histogram[0]);
    reset(&d->trip, gpu_histogram[1]);
    for (unsigned i = 0; i < GPU_SERIAL_JOBS; ++i) {
        const uint32_t rotation = gpu_sequence + 1u;
        gpu_inputs(rotation);
        const uint64_t began = now();
        gpu_submit();
        gpu_collect(gpu_sequence);
        const uint64_t end = now();
        const uint64_t irq = gpu_queue_last_irq_counter(context), resumed = gpu_queue_last_wake_counter(context);
        if (irq && resumed >= irq && resumed <= end) record(&d->wake, gpu_histogram[0], resumed - irq);
        else ++d->wake.missing;
        record(&d->trip, gpu_histogram[1], end - began);
        const uint32_t differs = gpu_output_differs(rotation);
        if (differs) { ++d->mismatches; fail(0x042, differs); }
        ++d->serial_jobs;
        if (!(i & 127)) live();
    }
    summarise(&d->wake, gpu_histogram[0]);
    summarise(&d->trip, gpu_histogram[1]);
}
#endif
enum { GPU_PIPELINE_JOBS = 4 }; /* Output regions rotated by this workload. */

/* Jobs in flight may not share an output range (drivers/gpu/pvr_compute_fast.c, conflicts): each of the GPU_PIPELINE_JOBS jobs
 * in flight writes its own slot of the output lease, a whole number of cache lines apart. */
static void gpu_slot(unsigned slot)
{
    gpu_job.binding[0].address = slot * GPU_SLOT_BYTES;
    gpu_job.binding[0].sync_offset = slot * GPU_SLOT_BYTES;
#ifdef ACCEL_OVERLAP_LARGE
    /* One cache line per pipelined job: the conflict check sees four distinct slots, and the queue maintains 64 bytes. The
     * GPU MMU confines the program to the lease, not to the range, so the job still writes the whole slot. */
    gpu_job.binding[0].sync_bytes = 64u;
#endif
}
/* Progress at most every 100 ms of the pipelined segment, whatever the job length. */
static uint64_t last_live;
static void live_paced(uint64_t t)
{
    if (t - last_live >= 2400000u) { live(); last_live = t; }
}
#ifdef ACCEL_OVERLAP_COUNTERS
/* A phase with no accelerator job: the main task waits out the phase, taking its samples. */
static void counters_idle(void)
{
    last_live = now();
    while (now() < atomic_load_explicit(&pipeline_end, memory_order_acquire)) {
        live_paced(now());
        counters_poll();
        vTaskDelay(1);
    }
}
#endif
#ifdef ACCEL_OVERLAP_LARGE
static struct accel_overlap_large_phase *large_phase;
/* After the pipelined second, each slot runs a serial job with a one-line sync range (plain), then one with the whole slot
 * (synced), whose output is compared. The synced job's round trip less the plain one's is the slot's output maintenance. */
static void gpu_slot_jobs(uint32_t rotation)
{
    struct accel_overlap_large_phase *l = large_phase;
    const volatile uint32_t *base = gpu_out;
    for (unsigned slot = 0; slot < GPU_PIPELINE_JOBS; ++slot) {
        uint64_t trip[2];
        for (unsigned synced = 0; synced < 2; ++synced) {
            gpu_slot(slot);
            if (synced) gpu_job.binding[0].sync_bytes = GPU_SLOT_BYTES;
            const uint64_t t = now();
            gpu_submit();
            gpu_collect(gpu_sequence);
            trip[synced] = now() - t;
        }
        l->plain_ticks_sum += trip[0]; if (trip[0] > l->plain_ticks_max) l->plain_ticks_max = trip[0];
        l->synced_ticks_sum += trip[1]; if (trip[1] > l->synced_ticks_max) l->synced_ticks_max = trip[1];
        ++l->slot_jobs;
        gpu_out = base + slot * (GPU_SLOT_BYTES / 4u);
        const uint32_t differs = gpu_output_differs(rotation);
        gpu_out = base;
        if (differs) { ++l->run.gpu.mismatches; fail(0x044, slot << 24 | (differs & 0xffffffu)); }
        live();
    }
    gpu_slot(0);
}
#endif
#ifdef ACCEL_OVERLAP_COUNTERS
/* Mode 1: binding 1 is the argument record, which every lane loads. Mode 0: binding 1 is the input, in registers. */
static void gpu_mode(uint32_t mode)
{
    gpu_job.binding[1].address = mode ? GPU_RECORD_OFFSET : 0u;
    for (unsigned i = 0; i < sizeof(uint32_t); ++i) gpu_job.arguments[4u + i] = (unsigned char)(mode >> (8u * i));
}
#endif
#ifdef SUSTAINED_SWEEP
/* The last row follows drain, when all seven counts are stable. Use absolute
 * boundaries so a delayed observation cannot shift later samples. */
static void progress_row(uint64_t ticks, unsigned collected)
{
    if (ticks > UINT32_MAX) fail(0x083, sampled);
    struct accel_overlap_progress *row = &sustained.progress[sampled++];
    row->ticks = (uint32_t)ticks;
    row->gpu = collected;
    row->npu = atomic_load_explicit(&npu_completions, memory_order_relaxed);
    for (unsigned w = 0; w < STREAM_WORKERS; ++w)
        row->completed[w] = atomic_load_explicit(register_worker(ALL_STREAMS, w)
                                                 ? &register_batches : &stream_sweeps[w], memory_order_relaxed);
}
#endif
static void gpu_pipelined(struct accel_overlap_device *d)
{
#if defined(SUSTAINED_SWEEP) || defined(ACCEL_OVERLAP_THERMAL)
    /* A phase must never accept the last phase's output, even after a multiple of GPU_ELEMENTS jobs. */
    const uint32_t rotation = phase_index + 1u;
#else
    const uint32_t rotation = gpu_sequence + 1u;
#endif
    gpu_inputs(rotation);
#ifdef ACCEL_OVERLAP_LARGE
    gpu_job.binding[1].sync_bytes = GPU_INPUT_SYNC;
#endif
    last_live = now();
    d->depth = GPU_PIPELINE_JOBS;
    const uint32_t first = gpu_sequence + 1u;
    uint32_t submitted = 0, collected = 0;
    const uint64_t began = now();
    for (;;) {
        const int more = now() < atomic_load_explicit(&pipeline_end, memory_order_acquire);
        while (more && submitted - collected < GPU_PIPELINE_JOBS) {
            gpu_slot(submitted % GPU_PIPELINE_JOBS);
            if (!gpu_submit()) {
#ifdef ACCEL_OVERLAP_THERMAL
                trial.refused_us = ss_counter_ticks() / 24;
                trial.gpu_accepted = submitted;
                trial.gpu_pending = submitted - collected;
#endif
                goto drain;
            }
            ++submitted;
#ifdef ACCEL_OVERLAP_LARGE
            gpu_job.binding[1].sync_bytes = 0;  /* the first job cleaned the rewritten inputs; the others leave them alone */
#endif
        }
        if (collected == submitted) break;
        gpu_collect(first + collected);
        ++collected;
        const uint64_t t = now();
#ifdef SUSTAINED_SWEEP
        if (epoch && sampled < ACCEL_OVERLAP_SECONDS - 1u) {
            const uint64_t ticks = t - epoch;
            if (ticks >= (sampled + 1u) * PIPELINE_TICKS) progress_row(ticks, collected);
        }
#endif
#ifdef ACCEL_OVERLAP_COUNTERS
        gpu_completions = collected;
#endif
        live_paced(t);
        counters_poll();
    }
drain:
    while (collected < submitted) {
        gpu_collect(first + collected);
        ++collected;
    }
    d->pipelined_ticks = now() - began;
    d->pipelined_jobs = collected;
#ifdef ACCEL_OVERLAP_LARGE
    gpu_slot_jobs(rotation);
    return;
#endif
    gpu_slot(0);
    /* The last job of every slot wrote the same sums. */
    const volatile uint32_t *base = gpu_out;
    for (unsigned slot = 0; slot < GPU_PIPELINE_JOBS && slot < collected; ++slot) {
        gpu_out = base + slot * (GPU_SLOT_BYTES / 4u);
        const uint32_t differs = gpu_output_differs(rotation);
        gpu_out = base;
        if (differs) { ++d->mismatches; fail(0x043, slot << 8 | differs); }
    }
}
#ifndef ACCEL_OVERLAP_SWEEP
/* One close and reopen of the GPU: firmware stop and power off (PLL_GPU0 off), then power on and firmware start, while the
 * NPU producer keeps jobs in flight. A checked serial job follows each reopen. */
static void gpu_cycle(void)
{
    uint64_t t = now();
    int r = gpu_queue_close(context, 4000);
    if (r != GPU_QUEUE_OK) fail(0x050, (uint32_t)r);
    uint64_t close_ticks = now() - t;
    if (close_ticks > result.pll.close_ticks_max) result.pll.close_ticks_max = close_ticks;
    live();
    t = now();
    r = gpu_queue_open(context, 4000);
    if (r != GPU_QUEUE_OK) fail(0x051, (uint32_t)r);
    const uint64_t open_ticks = now() - t;
    if (open_ticks > result.pll.open_ticks_max) result.pll.open_ticks_max = open_ticks;
    live();
    const uint32_t rotation = gpu_sequence + 1u;
    gpu_inputs(rotation);
    gpu_submit();
    gpu_collect(gpu_sequence);
    if (gpu_output_differs(rotation)) { ++result.pll.cycle_mismatches; fail(0x052, result.pll.cycles); }
    ++result.pll.cycles;
    /* The producer still updates the PLL record. Inspect it only after npu_end. */
}
#endif

static int at_top(void)
{
    char text[256];
    const char prefix[] = "CLOCK cpu_l_mhz=1794 cpu_b_mhz=2002 cpu_l_mv=1000 cpu_b_mv=1050 ";
    return ss_clock_info(text, sizeof(text)) >= (int)sizeof(prefix) - 1 && !memcmp(text, prefix, sizeof(prefix) - 1) &&
           strstr(text, " dsu_mhz=1274 ") != NULL;
}
static void clock_words(uint64_t words[2])
{
    char line[192]; unsigned long v[7] = {0};
    static const char *const keys[] = {"cpu_l_mhz=", "cpu_b_mhz=", "cpu_l_mv=", "cpu_b_mv=", "transitions=", "dsu_mhz=", "core="};
    if (ss_clock_info(line, sizeof(line)) > 0)
        for (unsigned i = 0; i < 7; ++i) {
            const char *at = strstr(line, keys[i]);
            if (!at) continue;
            unsigned long x = 0;
            for (at += strlen(keys[i]); *at >= '0' && *at <= '9'; ++at) x = x * 10 + (unsigned long)(*at - '0');
            v[i] = x;
        }
    words[0] = v[0] | v[1] << 16 | v[6] << 32 | v[4] << 40;
    words[1] = v[2] | v[3] << 16 | v[5] << 32;
}

#ifdef ACCEL_OVERLAP_THERMAL
/* Read the thermal publication and the CPU owner's programmed rates and selectors
 * together at the four boundaries. The periodic history alone can miss the step. */
static void thermal_mark(enum thermal_mark mark, uint64_t until_us)
{
    struct accel_overlap_thermal_sample *m = &trial.mark[mark];
    for (;;) {
        struct ss_thermal_status t;
        ss_thermal_status(&t);
        if (t.now_us >= until_us) fail(0x090 + mark, t.passive);
        if (t.seen != 31 || t.stale || (t.cause & 6u) || t.level > 1 || (t.passive & ~9u))
            fail(0x094, t.cause | t.passive << 8);
        *m = (struct accel_overlap_thermal_sample){
            .us = t.now_us, .sequence = t.sequence, .level = t.level, .seen = t.seen,
            .passive = t.passive, .stale = t.stale, .cause = t.cause,
            .cpu_b_mc = t.millicelsius[0], .cpu_l_mc = t.millicelsius[3],
            .npu_jobs = atomic_load_explicit(&npu_completions, memory_order_relaxed)};
        clock_words(m->clock);
        const int passive = t.level == 1 && t.passive;
        if (mark == GPU_REFUSED) {
            /* The admission bit is visible just before the corresponding status. */
            if (passive) return;
        } else if (mark == CPU_STEP) {
            if (!passive) fail(0x095, t.level);
            if ((uint32_t)m->clock[0] == (1196u | 1404u << 16) &&
                m->clock[1] == (800ull | 800ull << 16 | 910ull << 32) &&
                m->npu_jobs > trial.mark[GPU_REFUSED].npu_jobs + ACCEL_OVERLAP_NPU_IN_FLIGHT) return;
        } else if (!t.level && !t.passive && (uint32_t)m->clock[0] == (uint32_t)result.clock[0] &&
                   m->clock[1] == result.clock[1] &&
                   (mark != BEFORE_HEAT || (m->cpu_b_mc < 42000 && m->cpu_l_mc < 42000))) return;
        live();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

static void thermal_phases(void)
{
    trial.trip_mc = ACCEL_OVERLAP_THERMAL;
    thermal_mark(BEFORE_HEAT, ss_counter_ticks() / 24 + 5000000);
    ss_activity_begin();
    for (phase_index = 0; phase_index < SWEEP_PHASES; ++phase_index) {
        const int heat = phase_index == 0;
        struct accel_overlap_sweep chase = {0};
        current = &result.phase[phase_index];
        current->devices = ACCEL_OVERLAP_GPU | ACCEL_OVERLAP_NPU | (heat ? ACCEL_OVERLAP_STREAM : 0u);
        atomic_store_explicit(&npu_completions, 0, memory_order_relaxed);
        const uint64_t start = now();
        if (heat) {
            chase_begin(&chase);
            stream_start(ALL_STREAMS);
        }
        const uint64_t duration = heat ? 20u * PIPELINE_TICKS : PIPELINE_TICKS / 10u;
        atomic_store_explicit(&pipeline_end, now() + duration, memory_order_release);
        npu_begin(NPU_PIPELINED);
        gpu_pipelined(&current->gpu);
        if (heat) {
            if (!trial.refused_us) fail(0x096, current->gpu.pipelined_jobs);
            /* Allow one sensor period for the status publication after the drain.
             * The overall step deadline still starts at refusal. */
            thermal_mark(GPU_REFUSED, ss_counter_ticks() / 24 + 25000);
            current->throttled = 1;
            /* Keep the other producers active until we have seen a full queue's
             * worth of new NPU work and the intermediate CPU operating point. */
            thermal_mark(CPU_STEP, trial.refused_us + 2000000);
            atomic_store_explicit(&pipeline_end, now(), memory_order_release);
            stream_stop();
            current->stream_ticks = now() - start;
            chase_end();
            for (unsigned w = 0; w < STREAM_WORKERS; ++w)
                trial.sweeps[w] = atomic_load_explicit(&stream_sweeps[w], memory_order_relaxed);
        }
        npu_end(NPU_PIPELINED);
        current->ticks = now() - start;
        if (current->gpu.pipelined_jobs < GPU_PIPELINE_JOBS || !current->overlap)
            fail(0x097, current->gpu.pipelined_jobs);
        if (heat) thermal_mark(CPU_RECOVERED, ss_counter_ticks() / 24 + 20000000);
        else if (ss_throttled() || !at_top()) fail(0x098, 0);
    }
    ss_activity_end(1);
}
#endif

void accel_overlap_init(void)
{
    ss_main_task(3, 65536, SS_CORE(6));
    const uint32_t workers = ss_worker_cores();
    if (ss_main_core() != MAIN_CORE || ss_npu_core() != NPU_CORE || !(workers >> NPU_CORE & 1u)) ss_fail(0x060);
    for (unsigned w = 0; w < STREAM_WORKERS; ++w)
        if (!(workers >> stream_core[w] & 1u)) ss_fail(0x061);
    npu_task = ss_task_create_static_affinity_set(npu_producer, "npu-producer", sizeof(npu_stack) / sizeof(npu_stack[0]),
        NULL, 3, npu_stack, &npu_tcb, 1ul << NPU_CORE);
    if (!npu_task) ss_fail(0x063);
    for (unsigned w = 0; w < STREAM_WORKERS; ++w) {
        stream_task[w] = ss_task_create_static_affinity_set(stream_worker, "stream", 1024, (void *)(uintptr_t)w, 2,
            stream_stack[w], &stream_tcb[w], 1ul << stream_core[w]);
        if (!stream_task[w]) ss_fail(0x064);
    }
#ifdef ACCEL_OVERLAP_SWEEP
    if (!(workers >> CHASE_CORE & 1u)) ss_fail(0x065);
    chase_task = ss_task_create_static_affinity_set(chase_task_entry, "chase", sizeof(chase_stack) / sizeof(chase_stack[0]),
        NULL, 2, chase_stack, &chase_tcb, 1ul << CHASE_CORE);
    if (!chase_task) ss_fail(0x066);
#ifdef SUSTAINED_SWEEP
    control_task = ss_task_create_static_affinity_set(control_worker, "control", 1024, NULL, CONTROL_PRIORITY,
        control_stack, &control_tcb, SS_CORE(CONTROL_CORE));
    if (!control_task) ss_fail(0x0a0);
#endif
#endif
}

#ifdef SUSTAINED_SWEEP
static int marker_present(const char *path)
{
    uint64_t bytes;
    int directory;
    const int status = ss_file_stat(path, &bytes, &directory);
    if (status == -ENOENT) return 0;
    if (status || directory || bytes != 1) fail(0x0a7, (uint32_t)status);
    return 1;
}
#endif

void accel_overlap_main(void)
{
    main_task = xTaskGetCurrentTaskHandle();
#ifdef SUSTAINED_SWEEP
    const int registers = marker_present("/input/reg7");
    const int pi = marker_present("/input/pi7");
    if (registers && pi) fail(0x0a9, 0);
    sweep_version = pi ? ACCEL_OVERLAP_PI_VERSION :
                    registers ? ACCEL_OVERLAP_REGISTER_VERSION : ACCEL_OVERLAP_SUSTAINED_VERSION;
#endif
    /* The CPU fills the GPU's input, which the GPU reads; the GPU writes its output, which the CPU only reads. The streams and
     * the chase are the CPU's own. */
    void *in, *out, *stream, *chase = 0;
    if (ss_memory_acquire(GPU_INPUT_SYNC, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_GPU_READ, &in) != SS_MEMORY_OK ||
        ss_memory_acquire(GPU_PIPELINE_JOBS * GPU_SLOT_BYTES, SS_MEMORY_READ | SS_MEMORY_GPU_WRITE, &out) != SS_MEMORY_OK)
        fail(0x070, 0);
    if (ss_memory_acquire((size_t)STREAM_AREAS * STREAM_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &stream) != SS_MEMORY_OK) fail(0x062, 0);
    atomic_store_explicit(&stream_area, stream, memory_order_release);
#ifdef ACCEL_OVERLAP_SWEEP
    if (ss_memory_acquire(CHASE_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &chase) != SS_MEMORY_OK) fail(0x065, 0);
    atomic_store_explicit(&chase_area, chase, memory_order_release);
#endif
    (void)chase;
    gpu_in = in;
    gpu_out = out;
    uint64_t began = now();
    while (!ss_clock_ready() || ss_throttled()) {
        live();
        if (now() - began > 240000000u) fail(0x071, (uint32_t)ss_clock_ready());
        vTaskDelay(1);
    }
    result.initial_top = (uint32_t)at_top();
    if (!result.initial_top) fail(0x072, 0);
    clock_words(result.clock);
    const struct gpu_queue_context_config config = {.job_us = 200000, .program = &gpu_queue_program, .lease_count = 2,
        .outstanding_jobs = GPU_PIPELINE_JOBS,
        .lease = {{.address = (uintptr_t)out}, {.address = (uintptr_t)in}}};
    struct gpu_queue_lease_info info[2];
    if (gpu_queue_context_create(&config, 4000, &context, info) != GPU_QUEUE_OK) fail(0x073, 0);
    if (info[0].address != (uintptr_t)gpu_out || info[1].address != (uintptr_t)gpu_in) fail(0x074, 0);
    gpu_job = (struct gpu_queue_job){.bindings = 2, .argument_bytes = GPU_ARGUMENT_BYTES, .groups = {GPU_GROUPS, 1, 1},
        .binding = {{.lease = 0, .sync_bytes = GPU_ELEMENTS * 4u}, {.lease = 1, .sync_bytes = GPU_INPUT_SYNC}}};
    for (unsigned i = 0; i < sizeof(uint32_t); ++i) gpu_job.arguments[i] = (unsigned char)(GPU_ELEMENTS >> (8u * i));
#ifdef ACCEL_OVERLAP_COUNTERS
    {
        const uint64_t address = (uintptr_t)gpu_in;    /* the lease's CPU and GPU address agree (info[1]) */
        volatile uint32_t *record = gpu_in + GPU_RECORD_OFFSET / 4u;
        record[0] = (uint32_t)address; record[1] = (uint32_t)(address >> 32); record[2] = GPU_ELEMENTS;
    }
#endif
    began = now();
    while (!atomic_load_explicit(&npu_ready, memory_order_acquire)) {
        live();
        if (now() - began > 240000000u) fail(0x075, 0);
        (void)ulTaskNotifyTake(pdTRUE, 10);
    }
    result.stream_workers = STREAM_WORKERS;
    result.stream_bytes_per_worker = STREAM_BYTES;
#ifdef ACCEL_OVERLAP_SWEEP
    began = now();
    while (!atomic_load_explicit(&chase_ready, memory_order_acquire)) {
        live();
        if (now() - began > 240000000u) fail(0x078, 0);
        (void)ulTaskNotifyTake(pdTRUE, 10);
    }
#ifdef ACCEL_OVERLAP_THERMAL
    thermal_phases();
#else
#if defined(ACCEL_OVERLAP_COUNTERS)
    counters_open();
    for (phase_index = 0; phase_index < COUNTER_RUN_PHASES && counters_ok; ++phase_index) {
#elif defined(ACCEL_OVERLAP_WIDTH)
    for (phase_index = 0; phase_index < 1u; ++phase_index) {   /* the GPU-alone phase only */
#else
    for (phase_index = 0; phase_index < SWEEP_PHASES; ++phase_index) {
#endif
#ifdef ACCEL_OVERLAP_LARGE
        struct accel_overlap_large_phase *l = &large_result.phase[phase_index];
        struct accel_overlap_phase *p = &l->run;
        struct accel_overlap_sweep *c = &l->sweep;
        large_phase = l;
#ifdef ACCEL_OVERLAP_COUNTERS
        l->stream_mode = counter_streams[phase_index];
        const uint32_t devices = counter_devices[phase_index], mode = l->stream_mode;
        const uint32_t phase_ticks = PHASE_LIMIT;
        struct accel_overlap_period_phase *k = &counter_result.phase[phase_index];
        gpu_completions = 0;
        if (devices & ACCEL_OVERLAP_GPU) gpu_mode(counter_modes[phase_index]);
        if (devices & ACCEL_OVERLAP_NPU) atomic_store_explicit(&npu_graph, counter_modes[phase_index], memory_order_release);
#else
        l->stream_mode = large_streams[phase_index];
        const uint32_t devices = large_devices[phase_index], mode = l->stream_mode;
        const uint32_t phase_ticks = PIPELINE_TICKS;
#endif
#else
        struct accel_overlap_phase *p = &result.phase[phase_index];
        struct accel_overlap_sweep *c = &sustained.sweep.sweep[phase_index];
        const uint32_t devices = ACCEL_OVERLAP_GPU | ACCEL_OVERLAP_NPU, mode = phase_streams[phase_index];
        const int mixed = mode == ALL_STREAMS;
        /* Allow one period before the first release and keep its last deadline inside the load window. */
        const uint64_t phase_ticks = mixed ? (uint64_t)PIPELINE_TICKS * ACCEL_OVERLAP_SECONDS
                                             + ACCEL_OVERLAP_PERIOD_US * TICKS_US : PIPELINE_TICKS;
        if (mixed) {
            reset(&sustained.control.wake, interval_histogram[0]);
            reset(&sustained.control.response, interval_histogram[1]);
            if (ss_adc_open(1, 10100) != 1) fail(0x0a3, 0); /* GPADC0 board divider, ohms */
            ss_activity_begin();
        }
#endif
        /* The previous phase has drained. Reset before sampling, even in an idle phase. */
        atomic_store_explicit(&npu_completions, 0, memory_order_relaxed);
        current = p;
        c->stream_mask = mode & 0xffu;
#ifdef SUSTAINED_SWEEP
        /* All five tasks run, but only memory workers contribute bandwidth. */
        for (unsigned w = 0; w < STREAM_WORKERS; ++w)
            if (register_worker(mode, w)) c->stream_mask &= ~(1u << w);
#endif
        p->devices = devices | (c->stream_mask ? ACCEL_OVERLAP_STREAM : 0u);
        const int gpu = devices & ACCEL_OVERLAP_GPU, npu = devices & ACCEL_OVERLAP_NPU;
        const uint64_t start = now();
#ifdef ACCEL_OVERLAP_COUNTERS
        counters_phase(k, start, counter_modes[phase_index]);
#endif
        chase_begin(c);
        if (c->stream_mask) stream_start(mode);
        atomic_store_explicit(&npu_stop, 1, memory_order_release);
#ifdef SUSTAINED_SWEEP
        if (mixed) atomic_store_explicit(&first_release_us, ss_counter_ticks() / TICKS_US + ACCEL_OVERLAP_PERIOD_US,
                                         memory_order_release);
#endif
        const uint64_t pipeline_start = now();
#ifdef SUSTAINED_SWEEP
        epoch = mixed ? pipeline_start : 0;
        if (mixed) xTaskNotifyGive(control_task);
#endif
        atomic_store_explicit(&pipeline_end, pipeline_start + phase_ticks, memory_order_release);
        if (npu) npu_begin(NPU_PIPELINED);
        if (gpu) gpu_pipelined(&p->gpu);
        if (npu) npu_end(NPU_PIPELINED);
#ifdef ACCEL_OVERLAP_COUNTERS
        if (!gpu && !npu) counters_idle();
#endif
        if (c->stream_mask) {
            stream_stop();
            const uint64_t stopped = now();
            p->stream_ticks = stopped - start;
#ifdef SUSTAINED_SWEEP
            if (mixed) {
                if (sampled != ACCEL_OVERLAP_SECONDS - 1u) fail(0x083, sampled);
                progress_row(stopped - epoch, p->gpu.pipelined_jobs);
                const uint64_t limit = now() + PIPELINE_TICKS;
                while (atomic_load_explicit(&first_release_us, memory_order_acquire)) {
                    if (now() >= limit) fail(0x0a4, 0);
                    live();
                    (void)ulTaskNotifyTake(pdTRUE, 10);
                }
                if (ss_adc_close() != 1) fail(0x0a5, 0);
                ss_activity_end(1);
            }
#endif
        }
        chase_end();
#ifdef ACCEL_OVERLAP_COUNTERS
        counters_end(k);
#endif
        p->ticks = now() - start;
        p->throttled = (uint32_t)ss_throttled();
        if (p->throttled) fail(0x076, p->throttled);
        live();
    }
#endif
#else
    for (phase_index = 0; phase_index < ACCEL_OVERLAP_PHASES; ++phase_index) {
        struct accel_overlap_phase *p = &result.phase[phase_index];
        current = p;
        p->devices = phase_devices[phase_index];
        const int gpu = p->devices & ACCEL_OVERLAP_GPU, npu = p->devices & ACCEL_OVERLAP_NPU;
        const uint64_t start = now();
        if (p->devices & ACCEL_OVERLAP_STREAM) stream_start(ALL_STREAMS);
        if (p->devices & ACCEL_OVERLAP_PLL_CYCLES) {
            atomic_store_explicit(&npu_stop, 0, memory_order_release);
            npu_begin(NPU_CONTINUOUS);
            for (unsigned c = 0; c < PLL_CYCLES; ++c) gpu_cycle();
            atomic_store_explicit(&npu_stop, 1, memory_order_release);
            npu_end(NPU_CONTINUOUS);
            /* PLL_NPU at the completions after the last cycle. The counts of writes and reads go to the result, which host.py
             * compares with the hypothesis. */
            const struct ss_npu_queue_pll_watch w = queue->pll;
            if (w.unlocked || w.first_site) fail(0x054, w.first_site << 28 | (w.first_word & 0x0fffffffu));
        } else {
            /* Serial segment: the NPU repeats jobs until it has its count and the GPU has finished. */
            atomic_store_explicit(&npu_stop, gpu ? 0u : 1u, memory_order_release);
            if (npu) npu_begin(NPU_SERIAL);
            if (gpu) gpu_serial(&p->gpu);
            atomic_store_explicit(&npu_stop, 1, memory_order_release);
            if (npu) npu_end(NPU_SERIAL);
            /* Pipelined segment of one second. */
            atomic_store_explicit(&pipeline_end, now() + PIPELINE_TICKS, memory_order_release);
            if (npu) npu_begin(NPU_PIPELINED);
            if (gpu) gpu_pipelined(&p->gpu);
            if (npu) npu_end(NPU_PIPELINED);
        }
        if (p->devices & ACCEL_OVERLAP_STREAM) { stream_stop(); p->stream_ticks = now() - start; }
        p->ticks = now() - start;
        p->throttled = (uint32_t)ss_throttled();
        if (p->throttled) fail(0x076, p->throttled);
        live();
    }
#endif
    phase_index = SWEEP_PHASES;
#ifdef ACCEL_OVERLAP_COUNTERS
    {
        struct a733_nsi_counter_call c;
        if (counter_result.open_status == A733_NSI_C_OK) counter_result.close_status = counters_call(A733_NSI_CLOSE, 0, 0, &c);
    }
#endif
    npu_begin(NPU_EXIT);
    for (unsigned w = 0; w < STREAM_WORKERS; ++w) xTaskNotifyGive(stream_task[w]);
#ifdef ACCEL_OVERLAP_SWEEP
    xTaskNotifyGive(chase_task);
#endif
    npu_end(NPU_EXIT);
    if (gpu_queue_close(context, 4000) != GPU_QUEUE_OK) fail(0x077, 0);
    result.final_top = (uint32_t)at_top();
    result.magic = ACCEL_OVERLAP_MAGIC; result.version = ACCEL_OVERLAP_VERSION; result.bytes = sizeof(result);
    result.phases = ACCEL_OVERLAP_PHASES;
#ifdef ACCEL_OVERLAP_LARGE
    struct accel_overlap_large_result *r = &large_result;
#if defined(ACCEL_OVERLAP_COUNTERS)
    r->magic = ACCEL_OVERLAP_MAGIC; r->version = ACCEL_OVERLAP_COUNTERS_VERSION; r->bytes = sizeof(counter_result);
#elif defined(ACCEL_OVERLAP_WIDTH)
    r->magic = ACCEL_OVERLAP_MAGIC; r->version = ACCEL_OVERLAP_WIDTH_VERSION; r->bytes = sizeof(*r);
#else
    r->magic = ACCEL_OVERLAP_MAGIC; r->version = ACCEL_OVERLAP_LARGE_VERSION; r->bytes = sizeof(*r);
#endif
    r->phases = ACCEL_OVERLAP_LARGE_PHASES;
    memcpy(r->clock, result.clock, sizeof(r->clock));
    r->initial_top = result.initial_top; r->final_top = result.final_top;
    r->stream_workers = result.stream_workers; r->stream_bytes_per_worker = result.stream_bytes_per_worker;
    r->pll = result.pll;
    r->gpu_elements = GPU_ELEMENTS; r->npu_tensor_bytes = (uint32_t)npu_reference_bytes;
#ifdef ACCEL_OVERLAP_COUNTERS
    r->phases = COUNTER_RUN_PHASES;
    counter_result.large = *r;
    ss_finish(&counter_result, sizeof(counter_result));
#else
    ss_finish(r, sizeof(*r));
#endif
#elif defined(ACCEL_OVERLAP_THERMAL)
    result.phases = SWEEP_PHASES;
    result.version = ACCEL_OVERLAP_THERMAL_VERSION;
    result.bytes = sizeof(trial);
    trial.base = result;
    ss_finish(&trial, sizeof(trial));
#elif defined(ACCEL_OVERLAP_SWEEP)
    result.version = sweep_version;
    result.bytes = sweep_version == ACCEL_OVERLAP_PI_VERSION ? sizeof(sustained) : ACCEL_OVERLAP_READ_BYTES;
    sustained.sweep.base = result;
    ss_finish(&sustained, result.bytes);
#else
    ss_finish(&result, sizeof(result));
#endif
}
void platform_puts(const char *text) { (void)text; ss_fail(0x8f0); }
