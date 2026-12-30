/* Compare each graph on its authenticated examples through the NPU service. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "receipt.h"
#include "vectors.h"
#include "npu-declaration.h"
#ifdef NPU_GRAPHS_CHAIN
#include "chain.h"
#include "input.h"
#endif
#ifdef NPU_GRAPHS_QUEUE
#include "sunstone_npu_queue.h"
/* The ring's depth: the jobs kept in flight, within the declaration's in_flight (npu-queue.json, npu-joined.json). */
#define QUEUE_DEPTH 64u
#endif
#include <string.h>
#include <stdlib.h>

void npu_graphs_main(void);
void npu_graphs_init(void);

static struct npu_graph_receipt receipt;
/* The result: the graph receipt, or the chain study's result or the queue dump. */
#if defined(NPU_GRAPHS_QUEUE) && defined(NPU_GRAPHS_CHAIN)
const uint32_t ss_result_bytes = sizeof(struct npu_chain_result);
#elif defined(NPU_GRAPHS_QUEUE) && defined(NPU_GRAPHS_QUEUE_DUMP)
const uint32_t ss_result_bytes = NPU_GRAPHS_QUEUE_DUMP;
#else
const uint32_t ss_result_bytes = sizeof(struct npu_graph_receipt);
#endif
static uint8_t output[1024 * 1024 / 16];
#define STAGE_CLOCK 0xa0u
#define STAGE_CATALOGUE 0xa1u
#define STAGE_CLOSE 0xa2u
#define GRAPH_TIMEOUT_US 2000000u

static _Noreturn void fault(unsigned stage, unsigned graph, uint32_t value)
{ ss_fail_value((stage << 8) | graph, value); }

/* The main task submits directly. A missing queue core gives an empty
 * affinity so the OS refuses startup before loading any graphs. */
void npu_graphs_init(void)
{
#ifdef NPU_GRAPHS_QUEUE
    const uint32_t core = ss_npu_core();
    ss_main_task(2, 16384, core == SS_NPU_CORE_NONE ? 0 : SS_CORE(core));
#else
    ss_main_task(2, 16384, SS_CORE(6));
#endif
}

#ifdef NPU_GRAPHS_QUEUE
/* Backpressure depth: one resident graph is submitted again and again through the EL0 ring while the application keeps at
 * most k jobs in flight, for k = 1, 2, 4 ... up to twice the ring. The submit call answers 0 when the ring is full; each such
 * answer is counted. Record i holds k (input_bytes), the jobs (output_bytes), the counter ticks for all of them
 * (first_difference), the submit refusals (observed) and a check of the output at the end (status). */
#ifndef QUEUE_JOBS
#define QUEUE_JOBS 1000u
#endif
/* The largest in-flight limit of the sweep (default: twice the ring, so that the ring refuses). */
#ifndef QUEUE_KMAX
#define QUEUE_KMAX (2 * QUEUE_DEPTH)
#endif
#define QUEUE_TIMEOUT_US 1000000u
#ifdef NPU_GRAPHS_JOINED
#ifdef NPU_GRAPHS_QUEUE_NO_LINK
#error "the joined sequence is the linked pair: it needs the link"
#endif
/* The joined jobs, and the control pairs, of the timing comparison. */
#ifndef JOINED_ROUNDS
#define JOINED_ROUNDS 64u
#endif
/* The idle gap before the first joined job. The EL0 queue's power owner gates the NPU clocks once the queue has been idle for
 * 10 ms, checked at most 10 ms after the last completion (docs/designs/npu-idle-power-owner.md), so after 20 ms the first
 * joined job starts from the gated state and its doorbell ungates the NPU before the joined fetch. */
#define JOINED_GATED_GAP_US 20000u
#endif
static void queue_fault(unsigned stage, uint32_t value) { ss_fail_value((0xb0u << 8) | stage, value); }
#ifdef NPU_GRAPHS_DRAIN
#include "sunstone_npu_queue_service.h"
/* The two-fetch ReLU pair takes about 61 ms. Dispatch the first job in
 * the first millisecond and expire its queued repeat at the caller cutoff.
 * Successful dispatch runs through the fetch write with IRQs masked on
 * this core. A deferral past the first deadline would expire that job. */
static uint64_t drain_joined(struct ss_npu_queue *q, ss_npu_handle joined, uint64_t previous)
{
    const uint64_t start = ss_now_us(), cutoff = start + 2000, limit = start + GRAPH_TIMEOUT_US;
    const struct ss_npu_fence none = {0};
    struct ss_npu_fence first, repeat, dependent;
    if (ss_npu_queue_submit_until(q, joined, none, SS_ACCEL_NORMAL, start + 1000, QUEUE_TIMEOUT_US, &first) != 1 ||
        ss_npu_queue_submit_until(q, joined, none, SS_ACCEL_NORMAL, cutoff, QUEUE_TIMEOUT_US, &repeat) != 1 ||
        ss_npu_queue_submit(q, joined, repeat, QUEUE_TIMEOUT_US, &dependent) != 1 ||
        first.value != previous + 1 || dependent.value != previous + 3) queue_fault(35, 1);
    if (ss_now_us() >= cutoff || ss_npu_queue_wait_until(q, first, cutoff) != 0 ||
        ss_now_us() < cutoff || ss_npu_queue_acquire_handle(q, joined) != 0) queue_fault(35, 2);
    const uint64_t pending = ss_counter_ticks();
    if (ss_npu_queue_wait_until(q, first, limit) != 1 || q->wake.irq <= pending) queue_fault(35, 3);
    receipt.reserved[6] = q->wake.irq - pending;
    if (ss_npu_queue_wait_until(q, dependent, limit) != SS_NPU_QUEUE_CANCELLED ||
        ss_npu_queue_status(q, repeat) != SS_NPU_QUEUE_EXPIRED ||
        !ss_npu_queue_release(q, first) || !ss_npu_queue_release(q, repeat) ||
        !ss_npu_queue_release(q, dependent)) queue_fault(35, 4);
    return dependent.value;
}
#endif
/* Sleep until the counter reaches until_us. ss_wait_until may return early on a wake hint (include/sunstone_app.h); the OS
 * keeps a wake of the main task that arrives while it is not waiting and ends its next wait with it at once
 * (apps/os/application.c, main_wake_pending). A gap that must be idle for its full length therefore waits again. */
#if defined(NPU_GRAPHS_IDLE) || defined(NPU_GRAPHS_JOINED)
static void sleep_until(uint64_t until_us)
{
    while (ss_counter_ticks() / 24 < until_us) ss_wait_until(until_us);
}
#endif
/* Graph i of the model list: the OS image links none, so every graph is one the application carries and registers. */
static unsigned graphs_listed(void) { return npu_graph_count + npu_graph_runtime_count; }
static const struct npu_graph_vector *vector_of(unsigned i)
{ return i < npu_graph_count ? &npu_graph_vectors[i] : &npu_graph_runtime[i - npu_graph_count].vector; }
/* Hand every graph the application carries to the OS before the ring opens: the ring makes slot i of catalogue graph i, and
 * the OS opens it only once every declared slot holds a graph. Registration answers 0 while the OS's NPU task works on it. */
static void register_graphs(void)
{
    for (unsigned i = 0; i < npu_graph_runtime_count; ++i) {
        const struct npu_graph_runtime *g = &npu_graph_runtime[i];
        unsigned index = UINT32_MAX;
        int registered;
        const uint64_t t = ss_counter_ticks();
        while ((registered = ss_npu_register_graph(g->model, g->model_bytes, &index)) == 0) {
            if ((ss_counter_ticks() - t) / 24 > 2000000) queue_fault(19, i);
            ss_progress(); vTaskDelay(1);
        }
        if (registered != 1 || index != npu_graph_count + i) queue_fault(20, (uint32_t)registered);
    }
}
/* The linked consumer takes input zero from the device. Only copy its other inputs. */
static void write_inputs(struct ss_npu_queue *q, ss_npu_handle h, const struct npu_graph_vector *v, unsigned first)
{
    size_t offset = 0;
    for (unsigned i = 0;; ++i) {
        struct ss_npu_tensor t;
        if (!ss_npu_queue_tensor(q, h, SS_NPU_INPUT, i, &t)) break;
        if (offset + t.bytes > v->input_bytes) queue_fault(3, i);
        if (i >= first) {
            memcpy(t.data, v->input + offset, t.bytes);
            if (!ss_npu_queue_dirty(q, h, SS_NPU_INPUT, i, 0, t.bytes)) queue_fault(4, i);
        }
        offset += t.bytes;
    }
    if (offset != v->input_bytes) queue_fault(5, (uint32_t)offset);
}
/* The CPU clock record of the OS (ss_clock_info) as it is when read: the applied points of the little (Cortex-A55) and big
 * clusters in MHz, their rails in mV, the DSU point, the transitions made and the core of the caller, in three words. */
static void clock_words(uint64_t *a, uint64_t *b, uint64_t *c)
{
    static const char *const keys[] = {"cpu_l_mhz=", "cpu_b_mhz=", "cpu_l_mv=", "cpu_b_mv=", "transitions=", "dsu_mhz=", "core="};
    char line[192];
    unsigned long v[7] = {0};
    if (ss_clock_info(line, sizeof(line)) > 0)
        for (unsigned i = 0; i < 7; ++i) { const char *at = strstr(line, keys[i]); if (at) v[i] = strtoul(at + strlen(keys[i]), NULL, 10); }
    *a = v[0] | v[1] << 16 | v[6] << 32 | v[4] << 40; *b = v[2] | v[3] << 16 | v[5] << 32; *c = 1;
}
#if defined(NPU_GRAPHS_IDLE) || defined(NPU_GRAPHS_JOINED) || defined(NPU_GRAPHS_QUEUE_LAT) || defined(NPU_GRAPHS_QUEUE_REPEAT)
/* One job, submitted when the one before has been released; the counter ticks from submit to the observed completion. */
static uint32_t timed_job(struct ss_npu_queue *q, ss_npu_handle h, unsigned n)
{
    struct ss_npu_fence fence;
    const uint64_t t0 = ss_counter_ticks();
    if (ss_npu_queue_submit(q, h, (struct ss_npu_fence){0}, QUEUE_TIMEOUT_US, &fence) != 1) queue_fault(31, n);
    if (ss_npu_queue_wait(q, fence) != 1) queue_fault(33, n);
    const uint32_t ticks = (uint32_t)(ss_counter_ticks() - t0);
    if (ss_npu_queue_release(q, fence) != 1) queue_fault(34, n);
    return ticks;
}
#endif
#if defined(NPU_GRAPHS_JOINED) && (defined(NPU_GRAPHS_IDLE) || defined(NPU_GRAPHS_QUEUE_LAT))
#error "the joined image's gap words, the idle study and the latency study share the receipt's padding"
#endif
#ifdef NPU_GRAPHS_JOINED
/* The joined image's padding: word 0 is 0 (no latency study), then the marker and the ticks of one job after a
 * JOINED_GATED_GAP_US gap before the sweep, and of one after the sweep. */
#define GAPS_MARKER UINT32_C(0x53504147) /* "GAPS" */
#endif
#ifdef NPU_GRAPHS_IDLE
#ifdef NPU_GRAPHS_QUEUE_LAT
#error "the idle study and the latency study share the receipt's padding"
#endif
/* The idle clock gate study (docs/designs/npu-idle-power-owner.md); see npu_graphs_queue_main. */
#define IDLE_MARKER UINT32_C(0x454c4449) /* "IDLE" */
#define IDLE_GROUPS 3u
#define IDLE_JOBS 32u
#define IDLE_PERIOD_US 8000u     /* under the owner's 10 ms: a job at every wake keeps the clocks on */
#ifndef IDLE_PHASE_US
#define IDLE_PHASE_US 3200000u
#endif
_Static_assert(2 + IDLE_GROUPS * IDLE_JOBS + 5 + 4 <= (NPU_GRAPHS_BYTES - 1280) / 4, "the idle words fit the padding");
#endif
static __attribute__((unused)) _Noreturn void npu_graphs_queue_main(void)
{
    const struct npu_graph_vector *v = vector_of(0);
    struct ss_npu_queue *q = NULL;
    int opened;
    register_graphs();
    uint64_t begin = ss_counter_ticks();
    /* Output zero of the first resident graph feeds input zero of the second. */
    static const struct ss_npu_queue_edge link = {0, 0, 1, 0};
#ifdef NPU_GRAPHS_QUEUE_NO_LINK
    const size_t links = 0;   /* an image with one resident graph has nothing to link */
#else
    const size_t links = 1;
#endif
#ifdef NPU_GRAPHS_JOINED
    const unsigned sequences = 1;   /* the linked pair, registered below as one joined sequence */
#else
    const unsigned sequences = 0;
#endif
    while ((opened = ss_npu_queue_open_linked(QUEUE_DEPTH, sequences, &link, links, &q)) != 1) {
        if (opened < 0 || (ss_counter_ticks() - begin) / 24 > 3000000) queue_fault(1, (uint32_t)opened);
        ss_progress(); vTaskDelay(1);
    }
    ss_npu_handle h;
    if (!ss_npu_queue_register(q, 0, &h)) queue_fault(2, 0);
#ifndef NPU_GRAPHS_QUEUE_NO_LINK
    ss_npu_handle h2;
    if (!ss_npu_queue_register(q, 1, &h2)) queue_fault(12, 0);
    const struct npu_graph_vector *consumer = vector_of(1);
    write_inputs(q, h2, consumer, 1);
#endif
#ifdef NPU_GRAPHS_JOINED
    /* The linked pair as one joined sequence: handle 1's stream, its flush and stall, then handle 2's, with one completion.
     * The direct queue registers commands only before its first job, so the sequence is registered before the sweep. */
    ss_npu_handle joined, joined_parts[2] = {h, h2};
    {
        int r;
        const uint64_t t = ss_counter_ticks();
        while ((r = ss_npu_queue_register_sequence(q, joined_parts, 2, &joined)) == 0) {
            if ((ss_counter_ticks() - t) / 24 > 2000000) queue_fault(22, 0);
            ss_progress(); vTaskDelay(1);
        }
        if (r != 1) queue_fault(23, (uint32_t)r);
    }
#endif
    write_inputs(q, h, v, 0);
    size_t offset = 0;
    static struct ss_npu_fence fences[QUEUE_DEPTH];
    unsigned records = 0;
#ifdef NPU_GRAPHS_QUEUE_REPEAT
    int acquired_now;
#endif
#ifdef NPU_GRAPHS_JOINED
    /* One job after an idle gap before the sweep, and one after the sweep (below): each starts from the gated state if the
     * power owner gated during its gap. With the gap before the first joined job they show where gating holds. */
    uint32_t gap_words[4] = {0, GAPS_MARKER, 0, 0};
    (void)timed_job(q, h, 0);
    sleep_until(ss_counter_ticks() / 24 + JOINED_GATED_GAP_US);
    gap_words[2] = timed_job(q, h, 1);
#endif
    clock_words(&receipt.reserved[0], &receipt.reserved[1], &receipt.reserved[2]);   /* before the sweep */
    receipt.start = ss_counter_ticks();
#ifdef NPU_GRAPHS_QUEUE_LAT
    /* Latency of single jobs: NPU_GRAPHS_QUEUE_LAT jobs (at most 100), each submitted after the one before completed and was
     * released, the counter ticks from submit to the observed completion kept in the receipt's padding as 32-bit words (word 0:
     * the count). The host takes the percentiles. */
    {
        _Static_assert(NPU_GRAPHS_QUEUE_LAT <= 100, "the receipt's padding holds 100 ticks");
        uint32_t ticks[NPU_GRAPHS_QUEUE_LAT];
        for (unsigned job = 0; job < NPU_GRAPHS_QUEUE_LAT; ++job) {
            ticks[job] = timed_job(q, h, job);
        }
        const uint32_t count = NPU_GRAPHS_QUEUE_LAT;
        memcpy(receipt.padding, &count, 4);
        memcpy(receipt.padding + 4, ticks, sizeof(ticks));
    }
#endif
#ifdef NPU_GRAPHS_IDLE
    /* Latency: IDLE_JOBS single jobs back to back, then as many each after a 5 ms idle gap (the clocks stay on: the owner gates
     * after 10 ms) and after a 20 ms gap (gated). Thermal: the NPU idle with its clocks gated, then idle with its clocks on,
     * on again, then gated (ABBA, so that a linear drift of the die temperature cancels), IDLE_PHASE_US each, at one CPU load:
     * the task wakes every IDLE_PERIOD_US in every phase, and in the clocks-on phases runs one job at each wake. The OS records
     * the thermal readings between ss_activity_begin and ss_activity_end. The padding holds 0 (no latency study), the marker,
     * IDLE_GROUPS * IDLE_JOBS ticks, the five phase boundaries in microseconds after receipt.start and the jobs of each phase. */
    {
        static const uint32_t gaps_us[IDLE_GROUPS] = {0, 5000, 20000};
        static const unsigned clocks_on[4] = {0, 1, 1, 0};
        static uint32_t words[2 + IDLE_GROUPS * IDLE_JOBS + 5 + 4];
        uint32_t *ticks = words + 2, *bounds = ticks + IDLE_GROUPS * IDLE_JOBS, *jobs = bounds + 5;
        const uint64_t origin_us = receipt.start / 24;
        words[1] = IDLE_MARKER;
        (void)timed_job(q, h, 0);   /* the clocks are on and the caches warm before the first group */
        for (unsigned g = 0; g < IDLE_GROUPS; ++g)
            for (unsigned n = 0; n < IDLE_JOBS; ++n) {
                if (gaps_us[g]) sleep_until(ss_counter_ticks() / 24 + gaps_us[g]);
                ss_progress();
                ticks[g * IDLE_JOBS + n] = timed_job(q, h, g * IDLE_JOBS + n);
            }
        while (!ss_clock_ready() || ss_throttled()) {
            ss_progress(); ss_wait_until(ss_counter_ticks() / 24 + 1000);
        }
        ss_activity_begin();
        uint64_t at = ss_counter_ticks() / 24;
        bounds[0] = (uint32_t)(at - origin_us);
        for (unsigned p = 0; p < 4; ++p) {
            for (const uint64_t end = at + IDLE_PHASE_US; at < end;) {
                at += IDLE_PERIOD_US;
                sleep_until(at);
                ss_progress();
                if (clocks_on[p]) { (void)timed_job(q, h, jobs[p]); ++jobs[p]; }
            }
            bounds[p + 1] = (uint32_t)(at - origin_us);
        }
        ss_activity_end(1);
        memcpy(receipt.padding, words, sizeof(words));
    }
#endif
#ifdef NPU_GRAPHS_QUEUE_REPEAT
    /* Determinism study: NPU_GRAPHS_QUEUE_REPEAT single jobs, one at a time, with the first output tensor copied after each.
     * Record i holds the job number (input_bytes), the output bytes (output_bytes), the bytes that differ from the first job's
     * output (first_difference), from the reference (observed) and from the job before (expected). */
    {
        static uint8_t snap[NPU_GRAPHS_QUEUE_REPEAT][NPU_GRAPHS_QUEUE_SNAP];
        for (unsigned job = 0; job < NPU_GRAPHS_QUEUE_REPEAT; ++job, ++records) {
            struct npu_graph_record *r = &receipt.graph[records];
            r->ticks = timed_job(q, h, job);
            begin = ss_counter_ticks();
            while ((acquired_now = ss_npu_queue_acquire_handle(q, h)) != 1) {
                if (acquired_now < 0 || (ss_counter_ticks() - begin) / 24 > 2000000) queue_fault(10, (uint32_t)acquired_now);
                ss_progress(); vTaskDelay(1);
            }
            struct ss_npu_tensor t;
            if (!ss_npu_queue_tensor(q, h, SS_NPU_OUTPUT, 0, &t) || t.bytes > NPU_GRAPHS_QUEUE_SNAP) queue_fault(12, job);
            memcpy(snap[job], t.data, t.bytes);
            uint64_t first = 0, ref = 0, prev = 0;
            for (size_t b = 0; b < t.bytes; ++b) {
                first += snap[job][b] != snap[0][b];
                ref += b < v->reference_bytes && snap[job][b] != v->reference[b];
                prev += job && snap[job][b] != snap[job - 1][b];
            }
            r->index = job; r->input_bytes = job; r->output_bytes = t.bytes; r->status = NPU_GRAPH_MATCH;
            r->first_difference = first; r->observed = ref; r->expected = prev;
            ++receipt.completed;
        }
    }
    if (0)
#endif
    /* The last k is twice the ring: the ring, not k, then limits the jobs in flight and refuses the rest. */
    for (unsigned k = 1; k <= QUEUE_KMAX; k *= 2, ++records) {
        struct npu_graph_record *r = &receipt.graph[records];
        r->index = records; r->input_bytes = k; r->output_bytes = QUEUE_JOBS; r->status = NPU_GRAPH_NOT_RUN;
        unsigned submitted = 0, completed = 0, refused = 0;
        const uint64_t t0 = ss_counter_ticks();
        while (completed < QUEUE_JOBS) {
            while (submitted < QUEUE_JOBS && submitted - completed < k) {
                const int r1 = ss_npu_queue_submit(q, h, (struct ss_npu_fence){0}, QUEUE_TIMEOUT_US, &fences[submitted % QUEUE_DEPTH]);
                if (r1 == 1) ++submitted; else if (r1 == 0) { ++refused; break; } else queue_fault(6, submitted);
            }
            if (submitted == completed) queue_fault(6, submitted);
            const struct ss_npu_fence oldest = fences[completed % QUEUE_DEPTH];
            if (ss_npu_queue_wait(q, oldest) != 1) queue_fault(8, completed);
            if (ss_npu_queue_release(q, oldest) != 1) queue_fault(7, completed);
            ++completed;
        }
        r->first_difference = ss_counter_ticks() - t0; r->observed = refused;
        ss_progress();
        r->ticks = r->first_difference / QUEUE_JOBS;
        r->status = NPU_GRAPH_MATCH;
        ++receipt.completed;
    }
    const unsigned sweeps = records;
    clock_words(&receipt.reserved[3], &receipt.reserved[4], &receipt.reserved[5]);   /* after the sweep */
#ifdef NPU_GRAPHS_JOINED
    sleep_until(ss_counter_ticks() / 24 + JOINED_GATED_GAP_US);
    gap_words[3] = timed_job(q, h, 2);
    memcpy(receipt.padding, gap_words, sizeof(gap_words));
#endif
#ifndef NPU_GRAPHS_QUEUE_NO_LINK
    /* The control pair runs as two jobs with a fence dependency. Record i holds
     * 1 link (input_bytes), 1 pair (output_bytes), the ticks of the pair (first_difference) and the wrong bytes of handle
     * 2's output (differing_bytes). */
    {
        struct npu_graph_record *r = &receipt.graph[records];
        r->index = records; r->input_bytes = 1; r->output_bytes = 1; r->status = NPU_GRAPH_NOT_RUN;
        struct ss_npu_fence f1, f2;
        const uint64_t t0 = ss_counter_ticks();
        /* The ring is empty, so neither of these two jobs can encounter backpressure. */
        if (ss_npu_queue_submit(q, h, (struct ss_npu_fence){0}, QUEUE_TIMEOUT_US, &f1) != 1) queue_fault(13, 0);
        if (ss_npu_queue_submit(q, h2, f1, QUEUE_TIMEOUT_US, &f2) != 1) queue_fault(14, 0);
        if (ss_npu_queue_wait(q, f2) != 1) queue_fault(15, 0);
        r->first_difference = ss_counter_ticks() - t0;
        if (ss_npu_queue_release(q, f1) != 1 || ss_npu_queue_release(q, f2) != 1) queue_fault(17, 0);
        uint64_t waited = ss_counter_ticks();
        int got;
        while ((got = ss_npu_queue_acquire_handle(q, h2)) != 1) {
            if (got < 0 || (ss_counter_ticks() - waited) / 24 > 2000000) queue_fault(18, (uint32_t)got);
            ss_progress(); vTaskDelay(1);
        }
        size_t at = 0;
        unsigned bad = 0;
        for (unsigned i = 0;; ++i) {
            struct ss_npu_tensor t;
            if (!ss_npu_queue_tensor(q, h2, SS_NPU_OUTPUT, i, &t)) break;
            for (size_t b = 0; b < t.bytes && at + b < consumer->reference_bytes; ++b)
                bad += ((const uint8_t *)t.data)[b] != consumer->reference[at + b];
            at += t.bytes;
        }
        r->ticks = r->first_difference;
        r->status = (bad == 0 && at == consumer->reference_bytes) ? NPU_GRAPH_MATCH : NPU_GRAPH_MISMATCH;
        receipt.differing_bytes[records] = bad;
        if (r->status == NPU_GRAPH_MATCH) ++receipt.completed;
        ++records;
#ifdef NPU_GRAPHS_JOINED
        /* The joined sequence. Handle 2's input (handle 1's output) and handle 2's output are zeroed first, so handle 2's
         * output equals the reference only if the one job ran handle 1, then, after its flush and stall, handle 2. Record i
         * holds 2 parts (input_bytes), JOINED_ROUNDS jobs (output_bytes), the ticks of the first joined job (ticks) and of
         * JOINED_ROUNDS joined jobs (first_difference) and of as many control pairs (observed), each waited for before the
         * next, and the wrong bytes of handle 1's output (expected) and of handle 2's (differing_bytes). The first joined job
         * follows an idle gap of JOINED_GATED_GAP_US, so it also runs the ungate. */
        struct npu_graph_record *j = &receipt.graph[records];
        j->index = records; j->input_bytes = 2; j->output_bytes = JOINED_ROUNDS; j->status = NPU_GRAPH_NOT_RUN;
        uint64_t pair_ticks = 0, joined_ticks = 0, previous = f2.value;
        /* Check after idle and again after reuse. Keep both checks outside
         * the timing comparison so that only those jobs incur cache handoff. */
        const unsigned replay = 2 * JOINED_ROUNDS + 1;
        for (unsigned round = 0; round <= replay; ++round) {
            const int check = round == 0 || round == replay;
            const int pair = round >= 1 && round <= JOINED_ROUNDS;
            if (check) {
                if (ss_npu_queue_acquire_handle(q, h2) != 1) queue_fault(29, round);
                struct ss_npu_tensor middle, last;
                if (!ss_npu_queue_tensor(q, h2, SS_NPU_INPUT, 0, &middle) ||
                    !ss_npu_queue_tensor(q, h2, SS_NPU_OUTPUT, 0, &last)) queue_fault(24, round);
                memset(middle.data, 0, middle.bytes);
                memset(last.data, 0, last.bytes);
                if (!ss_npu_queue_dirty(q, h2, SS_NPU_INPUT, 0, 0, middle.bytes) ||
                    !ss_npu_queue_dirty(q, h2, SS_NPU_OUTPUT, 0, 0, last.bytes)) queue_fault(25, round);
                if (!round) sleep_until(ss_counter_ticks() / 24 + JOINED_GATED_GAP_US);
            }
            const uint64_t t1 = ss_counter_ticks();
#ifdef NPU_GRAPHS_DRAIN
            if (!round) {
                previous = drain_joined(q, joined, previous);
                j->ticks = ss_counter_ticks() - t1;
            } else
#endif
            {
                struct ss_npu_fence fa, fb = {0};
                if (ss_npu_queue_submit(q, pair ? h : joined, (struct ss_npu_fence){0}, QUEUE_TIMEOUT_US, &fa) != 1 ||
                    (pair && ss_npu_queue_submit(q, h2, fa, QUEUE_TIMEOUT_US, &fb) != 1)) queue_fault(26, round);
                const struct ss_npu_fence end = pair ? fb : fa;
                if (ss_npu_queue_wait(q, end) != 1) queue_fault(27, round);
                const uint64_t took = ss_counter_ticks() - t1;
                if (!round) j->ticks = took;
                else if (pair) pair_ticks += took;
                else if (!check) joined_ticks += took;
                if (end.value != previous + (pair ? 2 : 1) ||
                    ss_npu_queue_release(q, fa) != 1 || (pair && ss_npu_queue_release(q, fb) != 1)) queue_fault(28, round);
                previous = end.value;
            }
            if (check) {
                if (ss_npu_queue_acquire_handle(q, h2) != 1) queue_fault(29, round);
                struct ss_npu_tensor first, last;
                if (!ss_npu_queue_tensor(q, h, SS_NPU_OUTPUT, 0, &first) || !ss_npu_queue_tensor(q, h2, SS_NPU_OUTPUT, 0, &last) ||
                    first.bytes != v->reference_bytes || last.bytes != consumer->reference_bytes) queue_fault(30, round);
                for (size_t b = 0; b < first.bytes; ++b)
                    j->expected += ((const uint8_t *)first.data)[b] != v->reference[b];
                for (size_t b = 0; b < last.bytes; ++b)
                    receipt.differing_bytes[records] += ((const uint8_t *)last.data)[b] != consumer->reference[b];
            }
        }
        j->status = !j->expected && !receipt.differing_bytes[records] ? NPU_GRAPH_MATCH : NPU_GRAPH_MISMATCH;
        j->first_difference = joined_ticks; j->observed = pair_ticks;
        if (j->status == NPU_GRAPH_MATCH) ++receipt.completed;
        ++records;
#endif
    }
#endif
    /* The output after the last job equals the reference. */
    begin = ss_counter_ticks();
    int acquired;
    while ((acquired = ss_npu_queue_acquire_handle(q, h)) != 1) {
        if (acquired < 0 || (ss_counter_ticks() - begin) / 24 > 2000000) queue_fault(10, (uint32_t)acquired);
        ss_progress(); vTaskDelay(1);
    }
    offset = 0;
    unsigned wrong = 0;
    /* The 16-bit elements: the largest difference from the reference, the sum of absolute differences (modulo 2^32) and the
     * number of elements that differ by more than 8 steps (receipt.max_error[0..2]). */
    uint32_t largest = 0, sum_abs = 0, far = 0;
    for (unsigned i = 0;; ++i) {
        struct ss_npu_tensor t;
        if (!ss_npu_queue_tensor(q, h, SS_NPU_OUTPUT, i, &t)) break;
        for (size_t b = 0; b < t.bytes && offset + b < v->reference_bytes; ++b) wrong += ((const uint8_t *)t.data)[b] != v->reference[offset + b];
        for (size_t b = 0; b + 1 < t.bytes && offset + b + 1 < v->reference_bytes; b += 2) {
            const uint8_t *o = (const uint8_t *)t.data + b, *e = v->reference + offset + b;
            const int a = (int16_t)(o[0] | o[1] << 8), r = (int16_t)(e[0] | e[1] << 8);   /* no shift of a negative value */
            const uint32_t d = a > r ? (uint32_t)(a - r) : (uint32_t)(r - a);
            if (d > largest) largest = d;
            sum_abs += d; far += d > 8;
        }
        offset += t.bytes;
    }
    receipt.max_error[0] = largest; receipt.max_error[1] = sum_abs; receipt.max_error[2] = far;
#ifdef NPU_GRAPHS_QUEUE_DUMP
    /* Diagnostic image: the result is the output tensors as the NPU wrote them (not the receipt), so that a difference
     * from the simulator can be located; ss_result_bytes declares their size. */
    static uint8_t dump[NPU_GRAPHS_QUEUE_DUMP];
    size_t dump_at = 0;
    for (unsigned i = 0;; ++i) {
        struct ss_npu_tensor t;
        if (!ss_npu_queue_tensor(q, h, SS_NPU_OUTPUT, i, &t)) break;
        if (dump_at + t.bytes > sizeof(dump)) queue_fault(12, (uint32_t)dump_at);
        memcpy(dump + dump_at, t.data, t.bytes);
        dump_at += t.bytes;
    }
#endif
    receipt.matched = (wrong == 0 && offset == v->reference_bytes) ? receipt.completed : 0;
    for (unsigned i = 0; i < sweeps; ++i) receipt.differing_bytes[i] = wrong;
    begin = ss_counter_ticks();
    int closed;
    while ((closed = ss_npu_queue_close(q)) != 1) {
        if (closed < 0 || (ss_counter_ticks() - begin) / 24 > 2000000) queue_fault(11, (uint32_t)closed);
        ss_progress(); vTaskDelay(1);
    }
    receipt.count = records; receipt.sdk_closed = 1;
    receipt.stop = ss_counter_ticks();
    receipt.magic = NPU_GRAPHS_MAGIC; receipt.version = 1; receipt.bytes = sizeof(receipt);
#ifdef NPU_GRAPHS_QUEUE_DUMP
    ss_finish(dump, dump_at);
#else
    ss_finish(&receipt, sizeof(receipt));
#endif
}
#endif

#ifdef NPU_GRAPHS_SEQUENCE
/* One chunk through a sequence of resident graphs: every graph of the model list is resident in its own slot, and each round
 * submits one job for each of them in list order (they are independent jobs with their own inputs), as the layers of a
 * network follow one another. Rounds repeat; the time of every round is taken, and at the end every graph's output is
 * compared with the simulator's. Receipt: record 0 holds the graphs per round (input_bytes), the rounds (output_bytes), the
 * ticks of all rounds (first_difference), the submit refusals (observed), the longest round (expected) and the shortest
 * (ticks); record 1 holds the bit mask of the graphs whose output matched (input_bytes), the graph count (output_bytes)
 * and the sum of wrong bytes (first_difference); differing_bytes[i] and then max_error[i] hold the wrong bytes of graph i. */
#ifndef SEQUENCE_ROUNDS
#define SEQUENCE_ROUNDS 20u
#endif
static _Noreturn void npu_graphs_sequence_main(void)
{
    const unsigned n = graphs_listed();
    if (n == 0 || n >= QUEUE_DEPTH || n > 32) queue_fault(0, n);
    register_graphs();
    struct ss_npu_queue *q = NULL;
    uint64_t begin = ss_counter_ticks();
    int opened;
    while ((opened = ss_npu_queue_open(QUEUE_DEPTH, 0, &q)) != 1) {
        if (opened < 0 || (ss_counter_ticks() - begin) / 24 > 6000000) queue_fault(1, (uint32_t)opened);
        ss_progress(); vTaskDelay(1);
    }
    /* Each background graph has its own dispatch boundary. Reserve a full
     * round so the producer can submit it in order before waiting. */
    if (!ss_npu_queue_partition(q, 0, n)) queue_fault(21, n);
    ss_npu_handle h[32];
    for (unsigned g = 0; g < n; ++g) {
        if (!ss_npu_queue_register(q, g, &h[g])) queue_fault(2, g);
        write_inputs(q, h[g], vector_of(g), 0);
    }
    static struct ss_npu_fence fences[32];
    clock_words(&receipt.reserved[0], &receipt.reserved[1], &receipt.reserved[2]);
    receipt.start = ss_counter_ticks();
    uint64_t total = 0, longest = 0, shortest = UINT64_MAX;
    for (unsigned round = 0; round < SEQUENCE_ROUNDS; ++round) {
        const uint64_t t0 = ss_counter_ticks();
        for (unsigned g = 0; g < n; ++g) {
            if (ss_npu_queue_submit_until(q, h[g], (struct ss_npu_fence){0}, SS_ACCEL_LOW,
                                          0, QUEUE_TIMEOUT_US, &fences[g]) != 1) queue_fault(6, g);
        }
        if (ss_npu_queue_wait(q, fences[n - 1]) != 1) queue_fault(8, round);
        const uint64_t dt = ss_counter_ticks() - t0;
        total += dt; if (dt > longest) longest = dt; if (dt < shortest) shortest = dt;
        for (unsigned g = 0; g < n; ++g) if (ss_npu_queue_release(q, fences[g]) != 1) queue_fault(7, g);
        ss_progress();
    }
    clock_words(&receipt.reserved[3], &receipt.reserved[4], &receipt.reserved[5]);
    uint32_t wrong[32] = {0};
    uint64_t mask = 0, wrong_total = 0;
    for (unsigned g = 0; g < n; ++g) {
        const struct npu_graph_vector *v = vector_of(g);
        begin = ss_counter_ticks();
        int acquired;
        while ((acquired = ss_npu_queue_acquire_handle(q, h[g])) != 1) {
            if (acquired < 0 || (ss_counter_ticks() - begin) / 24 > 2000000) queue_fault(10, g);
            ss_progress(); vTaskDelay(1);
        }
        size_t offset = 0;
        for (unsigned i = 0;; ++i) {
            struct ss_npu_tensor t;
            if (!ss_npu_queue_tensor(q, h[g], SS_NPU_OUTPUT, i, &t)) break;
            for (size_t b = 0; b < t.bytes && offset + b < v->reference_bytes; ++b) wrong[g] += ((const uint8_t *)t.data)[b] != v->reference[offset + b];
            offset += t.bytes;
        }
        if (offset != v->reference_bytes) wrong[g] += 1u << 20;
        if (!wrong[g]) mask |= UINT64_C(1) << g;
        wrong_total += wrong[g];
    }
    begin = ss_counter_ticks();
    int closed;
    while ((closed = ss_npu_queue_close(q)) != 1) {
        if (closed < 0 || (ss_counter_ticks() - begin) / 24 > 2000000) queue_fault(11, (uint32_t)closed);
        ss_progress(); vTaskDelay(1);
    }
    struct npu_graph_record *r0 = &receipt.graph[0], *r1 = &receipt.graph[1];
    const int ok = mask == ((UINT64_C(1) << n) - 1);
    *r0 = (struct npu_graph_record){0, n, SEQUENCE_ROUNDS, ok ? NPU_GRAPH_MATCH : NPU_GRAPH_MISMATCH, total, 0, longest, shortest};
    *r1 = (struct npu_graph_record){1, mask, n, ok ? NPU_GRAPH_MATCH : NPU_GRAPH_MISMATCH, wrong_total, 0, 0, total / SEQUENCE_ROUNDS};
    for (unsigned g = 0; g < n && g < 16; ++g) receipt.differing_bytes[g] = wrong[g];
    for (unsigned g = 16; g < n; ++g) receipt.max_error[g - 16] = wrong[g];
    receipt.count = 2; receipt.completed = 2; receipt.matched = ok ? 2 : 0; receipt.sdk_closed = 1;
    receipt.stop = ss_counter_ticks();
    receipt.magic = NPU_GRAPHS_MAGIC; receipt.version = 1; receipt.bytes = sizeof(receipt);
    ss_finish(&receipt, sizeof(receipt));
}
#endif

#ifdef NPU_GRAPHS_CHAIN
/* The graphs of the model list as one chain, record after record. For a record the first graph's input is written from the
 * file /input/chain, each graph runs, its first output is read, rescaled from the fixed-point position of that output to that of the
 * next graph's first input, and written there; the last graph's output gives one greedy token for each frame. For the
 * first reference_records records the output of every graph is compared with a float reference (cosine terms and the
 * largest absolute error), outside the timed part. Format of the file: chain.h. */
static struct npu_chain_result chain_result;
static int16_t clamp16(int32_t v) { return v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : (int16_t)v; }
/* Convert between fractional positions, rounding right shifts to nearest with ties away from zero. */
static void rescale(const int16_t *from, int16_t *to, size_t elements, int32_t fl_from, int32_t fl_to)
{
    const int64_t shift = (int64_t)fl_to - fl_from;
    if (shift >= 0) {
        /* At shift 16 every nonzero code saturates, and even INT16_MIN * 2^16 fits in int32_t. */
        const int32_t scale = INT32_C(1) << (shift > 16 ? 16 : shift);
        for (size_t i = 0; i < elements; ++i) to[i] = clamp16(from[i] * scale);
    } else {
        /* At shift 17 even the largest magnitude rounds to zero. */
        const unsigned right = shift < -17 ? 17 : (unsigned)-shift;
        const int32_t half = INT32_C(1) << (right - 1);
        for (size_t i = 0; i < elements; ++i) {
            const int32_t v = from[i], magnitude = v < 0 ? -v : v;
            const int32_t rounded = (magnitude + half) >> right;
            to[i] = v < 0 ? -rounded : rounded;
        }
    }
}
static void chain_stat(struct npu_chain_stat *s, const int16_t *out, const int32_t *ref, size_t elements, int fl_out, int fl_ref)
{
    int64_t dot = 0, aa = 0, bb = 0, worst = 0;
    const int shift = fl_ref - fl_out;
    for (size_t i = 0; i < elements; ++i) {
        const int64_t a = shift >= 0 ? (int64_t)out[i] << shift : (int64_t)out[i] >> -shift, b = ref[i], d = a > b ? a - b : b - a;
        dot += (a * b) >> 16; aa += (a * a) >> 16; bb += (b * b) >> 16; if (d > worst) worst = d;
    }
    s->dot = dot; s->aa = aa; s->bb = bb; s->max_abs = worst; s->fl = fl_ref;
}
static _Noreturn void npu_graphs_chain_main(void)
{
    struct ss_span file;
    int rc;
    if ((rc = input_load("/input/chain", &file)) != 0) queue_fault(0, (uint32_t)-rc);
    const uint8_t *base = file.base;
    const struct npu_chain_header *h = (const void *)base;
    if (file.bytes < sizeof(*h) || h->magic != NPU_CHAIN_MAGIC || h->version != NPU_CHAIN_VERSION ||
        h->graphs != graphs_listed() || h->graphs > NPU_CHAIN_MAX_GRAPHS || h->records > NPU_CHAIN_MAX_RECORDS ||
        h->reference_records > h->records || h->reference_records > NPU_CHAIN_MAX_STAT_RECORDS || h->rows > NPU_CHAIN_MAX_ROWS)
        queue_fault(0, h->graphs);
    const unsigned n = h->graphs;
    register_graphs();
    struct ss_npu_queue *q = NULL;
    uint64_t begin = ss_counter_ticks();
    int opened;
    while ((opened = ss_npu_queue_open(QUEUE_DEPTH, 0, &q)) != 1) {
        if (opened < 0 || (ss_counter_ticks() - begin) / 24 > 8000000) queue_fault(1, (uint32_t)opened);
        ss_progress(); vTaskDelay(1);
    }
    ss_npu_handle hd[NPU_CHAIN_MAX_GRAPHS];
    struct ss_npu_tensor in[NPU_CHAIN_MAX_GRAPHS], out[NPU_CHAIN_MAX_GRAPHS];
    for (unsigned g = 0; g < n; ++g) {
        const struct npu_chain_graph *c = &h->graph[g];
        if (!ss_npu_queue_register(q, g, &hd[g]) || !ss_npu_queue_tensor(q, hd[g], SS_NPU_INPUT, 0, &in[g]) ||
            !ss_npu_queue_tensor(q, hd[g], SS_NPU_OUTPUT, 0, &out[g]) || in[g].bytes != c->in_bytes || out[g].bytes != c->out_bytes)
            queue_fault(2, g);
        if (c->extra_bytes) {   /* the second input is a constant, written once */
            struct ss_npu_tensor t;
            if (!ss_npu_queue_tensor(q, hd[g], SS_NPU_INPUT, 1, &t) || t.bytes != c->extra_bytes) queue_fault(3, g);
            memcpy(t.data, base + c->extra_offset, t.bytes);
            if (!ss_npu_queue_dirty(q, hd[g], SS_NPU_INPUT, 1, 0, t.bytes)) queue_fault(4, g);
        }
    }
    clock_words(&chain_result.clock_before[0], &chain_result.clock_before[1], &chain_result.clock_before[2]);
    chain_result.start = ss_counter_ticks();
    struct ss_npu_fence fence;
    for (unsigned r = 0; r < h->records; ++r) {
        const int stats = r < h->reference_records;
        uint64_t stat_ticks = 0, wait = 0, resc = 0;
        const uint64_t t0 = ss_counter_ticks();
        memcpy(in[0].data, base + h->input_offset + (uint64_t)r * h->input_stride, in[0].bytes);
        if (!ss_npu_queue_dirty(q, hd[0], SS_NPU_INPUT, 0, 0, in[0].bytes)) queue_fault(5, r);
        for (unsigned g = 0; g < n; ++g) {
            const uint64_t t1 = ss_counter_ticks();
            if (ss_npu_queue_submit(q, hd[g], (struct ss_npu_fence){0}, QUEUE_TIMEOUT_US, &fence) != 1)
                queue_fault(6, g);
            if (ss_npu_queue_wait(q, fence) != 1) queue_fault(7, g);
            if (ss_npu_queue_release(q, fence) != 1) queue_fault(9, g);
            uint64_t waited = ss_counter_ticks();
            int got;
            while ((got = ss_npu_queue_acquire_handle(q, hd[g])) != 1) {
                if (got < 0 || (ss_counter_ticks() - waited) / 24 > 2000000) queue_fault(10, g);
            }
            if (!ss_npu_queue_tensor(q, hd[g], SS_NPU_OUTPUT, 0, &out[g])) queue_fault(11, g);
            wait += ss_counter_ticks() - t1;
            if (stats) {
                const uint64_t t2 = ss_counter_ticks();
                chain_stat(&chain_result.stat[r][g], out[g].data,
                           (const int32_t *)(base + h->reference_offset + (uint64_t)r * h->reference_stride + h->graph[g].reference_offset),
                           out[g].bytes / 2, h->graph[g].fl_out, h->graph[g].reference_fl);
                stat_ticks += ss_counter_ticks() - t2;
            }
            if (g + 1 < n) {
                const uint64_t t3 = ss_counter_ticks();
                if (!ss_npu_queue_tensor(q, hd[g + 1], SS_NPU_INPUT, 0, &in[g + 1])) queue_fault(12, g);
                if (in[g + 1].bytes != out[g].bytes) queue_fault(13, g);
                rescale(out[g].data, in[g + 1].data, out[g].bytes / 2, h->graph[g].fl_out, h->graph[g + 1].fl_in);
                if (!ss_npu_queue_dirty(q, hd[g + 1], SS_NPU_INPUT, 0, 0, in[g + 1].bytes)) queue_fault(14, g);
                resc += ss_counter_ticks() - t3;
            }
        }
        const uint64_t t4 = ss_counter_ticks();
        const int16_t *logits = out[n - 1].data;
        for (unsigned row = 0; row < h->rows; ++row) {
            unsigned best = 0;
            for (unsigned c = 1; c < h->columns; ++c) if (logits[row * h->columns + c] > logits[row * h->columns + best]) best = c;
            chain_result.token[r][row] = (uint16_t)best;
        }
        const uint64_t t5 = ss_counter_ticks();
        chain_result.record_ticks[r] = t5 - t0 - stat_ticks;
        chain_result.wait_ticks[r] = wait;
        chain_result.rescale_ticks[r] = resc;
        chain_result.decode_ticks[r] = t5 - t4;
    }
    clock_words(&chain_result.clock_after[0], &chain_result.clock_after[1], &chain_result.clock_after[2]);
    begin = ss_counter_ticks();
    int closed;
    while ((closed = ss_npu_queue_close(q)) != 1) {
        if (closed < 0 || (ss_counter_ticks() - begin) / 24 > 2000000) queue_fault(15, (uint32_t)closed);
        ss_progress(); vTaskDelay(1);
    }
    chain_result.magic = NPU_CHAIN_RESULT_MAGIC; chain_result.version = 1; chain_result.graphs = n; chain_result.records = h->records;
    chain_result.reference_records = h->reference_records; chain_result.rows = h->rows;
    chain_result.stop = ss_counter_ticks();
    ss_finish(&chain_result, sizeof(chain_result));
}
#endif

void npu_graphs_main(void)
{
    uint64_t begin = ss_counter_ticks();
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_counter_ticks() - begin > 240000000) fault(STAGE_CLOCK, 0, 1);
        vTaskDelay(1);
    }
    /* Open the NPU with the declaration (npu.json, npu-queue.json or npu-joined.json): every graph is registered after. */
    const struct ss_npu_config declaration = NPU_DECLARATION;
    int opened;
    while ((opened = ss_npu_open(&declaration)) == 0) {
        if (ss_counter_ticks() - begin > 240000000) fault(STAGE_CATALOGUE, 0, 2);
        ss_progress(); vTaskDelay(1);
    }
    if (opened != 1) fault(STAGE_CATALOGUE, 0, 3);
#ifdef NPU_GRAPHS_QUEUE
    /* One graph is aliased under many names, one resident slot each, so the list is longer than the receipt. */
    if (graphs_listed() == 0) fault(STAGE_CATALOGUE, 0, 0);
#ifdef NPU_GRAPHS_CHAIN
    npu_graphs_chain_main();
#elif defined(NPU_GRAPHS_SEQUENCE)
    npu_graphs_sequence_main();
#else
    npu_graphs_queue_main();
#endif
#endif
    /* The OS image links no graph: the list may be all graphs the application registers (npu_graph_count is then 0). */
    const unsigned total = npu_graph_count + npu_graph_runtime_count;
    if (total == 0 || total > NPU_GRAPHS_MAX) fault(STAGE_CATALOGUE, 0, total);
    receipt.count = total;
    receipt.start = ss_counter_ticks();
    unsigned failed = 0;
    for (unsigned i = 0; i < total; ++i) {
        const int at_run_time = i >= npu_graph_count;
        const struct npu_graph_vector *v = at_run_time ? &npu_graph_runtime[i - npu_graph_count].vector : &npu_graph_vectors[i];
        struct npu_graph_record *r = &receipt.graph[i];
        /* The service can still hold the result pointer on a registration timeout. */
        static unsigned model;
        struct ss_npu_model info;
        const size_t samples = at_run_time ? npu_graph_runtime[i - npu_graph_count].samples : 1;
        const size_t in_size = v->input_bytes / samples, out_size = v->reference_bytes / samples;
        r->index = i; r->input_bytes = v->input_bytes; r->output_bytes = v->reference_bytes; r->status = NPU_GRAPH_NOT_RUN;
        if (failed) continue;
        if (at_run_time) {
            /* A graph that no list of the OS image names: hand its bytes to the OS, which admits them and gives the index. */
            const struct npu_graph_runtime *g = &npu_graph_runtime[i - npu_graph_count];
#ifdef NPU_GRAPHS_COMPILE
            const void *graph = compile_checked(g, &receipt, i);
            if (!graph) { r->status = NPU_GRAPH_FAILED; failed = 1; continue; }
#else
            const void *graph = g->model;
#endif
            int registered;
            const uint64_t t = ss_counter_ticks();
            while ((registered = ss_npu_register_graph(graph, g->model_bytes, &model)) == 0) {
                if ((ss_counter_ticks() - t) / 24 > GRAPH_TIMEOUT_US) { registered = -1; break; }
                ss_progress(); vTaskDelay(1);
            }
            if (registered != 1) { r->status = registered == -2 ? NPU_GRAPH_REFUSED : NPU_GRAPH_FAILED; failed = registered != -2; continue; }
            if (out_size > sizeof(output)) fault(STAGE_CATALOGUE, i, model);
        } else if (ss_npu_model_find(v->name, &model) != 1 || ss_npu_model_info(model, &info) != 1 ||
            info.input_bytes != v->input_bytes || info.output_bytes != v->reference_bytes ||
            v->reference_bytes > sizeof(output)) fault(STAGE_CATALOGUE, i, model);
        /* Reuse one output only after completion. The input, output and
         * deadline stay unchanged while the service owns a pending call. */
        size_t sample = 0;
        memset(output, 0xa5, out_size);
        uint64_t started = ss_counter_ticks();
        for (;;) {
            const int ran = ss_npu_run(model, in_size ? v->input + sample * in_size : NULL, in_size,
                                       output, out_size, 1000000);
            if (ran == 1) {
                r->ticks += ss_counter_ticks() - started;
                const uint8_t *expected = v->reference + sample * out_size;
                if (!sample) r->status = NPU_GRAPH_MATCH;
                for (size_t b = 0; b < out_size; ++b)
                    if (output[b] != expected[b]) {
                        if (r->status == NPU_GRAPH_MATCH) {
                            r->status = NPU_GRAPH_MISMATCH; r->first_difference = sample * out_size + b;
                            r->observed = output[b]; r->expected = expected[b];
                        }
                        ++receipt.differing_bytes[i];
                    }
                for (size_t b = 0; b + 1 < out_size; b += 2) {
                    const int a = (int16_t)(output[b] | output[b + 1] << 8), e = (int16_t)(expected[b] | expected[b + 1] << 8);
                    const uint32_t d = (uint32_t)(a > e ? a - e : e - a);
                    if (d > receipt.max_error[i]) receipt.max_error[i] = d;
                }
                if (++sample < samples) {
                    ss_progress();
                    memset(output, 0xa5, out_size);
                    started = ss_counter_ticks();
                    continue;
                }
                ++receipt.completed;
                if (r->status == NPU_GRAPH_MATCH) ++receipt.matched;
                break;
            }
            if (ran == -3) {
                /* An NPU MMU exception failed this job; the NPU was reset and the application goes on. */
                struct ss_npu_fault_info f;
                r->status = NPU_GRAPH_FAULT; r->ticks += ss_counter_ticks() - started;
                if (ss_npu_last_fault(&f) == 1) {
                    r->first_difference = f.mmu_address; r->observed = f.mmu_status; r->expected = f.canary_crc;
                    receipt.differing_bytes[i] = f.marks; receipt.max_error[i] = f.window_ms;
                }
                break;
            }
            if (ran == -2) { r->status = NPU_GRAPH_REFUSED; break; }
            if (ran < 0) { r->status = NPU_GRAPH_FAILED; failed = 1; break; }
            if ((ss_counter_ticks() - started) / 24 > GRAPH_TIMEOUT_US) { r->status = NPU_GRAPH_TIMEOUT; failed = 1; break; }
            ss_progress();
            vTaskDelay(1);
        }
    }
    begin = ss_counter_ticks();
    for (;;) {
        if ((ss_counter_ticks() - begin) / 24 > 2000000) break;
        const int closed = ss_npu_close();
        if (closed == 1) { receipt.sdk_closed = 1; break; }
        if (closed < 0) break;
        vTaskDelay(1);
    }
    receipt.stop = ss_counter_ticks();
    receipt.magic = NPU_GRAPHS_MAGIC; receipt.version = 1; receipt.bytes = sizeof(receipt);
    ss_finish(&receipt, sizeof(receipt));
}
void platform_puts(const char *text) { (void)text; ss_fail(0x8d0); }
