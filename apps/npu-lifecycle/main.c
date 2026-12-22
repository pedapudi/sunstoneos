/* Twenty cycles of NPU start, inference, CLOSE and local stop in one lifetime, across two graphs, with every CPU core busy
 * with checked float32 matrix products. Every output byte of every run is compared with the simulator's reference. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"
#include "receipt.h"
#include "vectors.h"
#include "gemm.h"
#include "npu-declaration.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

void npu_lifecycle_main(void);
void npu_lifecycle_init(void);

#define MAIN_CORE 6u
/* Exercise a synchronous caller deadline above one second and a declared command span above one fetch. */
#define RUN_TIMEOUT_US 1500000u
const uint32_t ss_npu_graph_command_bytes = 520u * 1024u;
enum { STAGE_INIT = 0x610, STAGE_CLOCK, STAGE_REGISTER, STAGE_INFO, STAGE_RUN, STAGE_CLOSE, STAGE_ACK, STAGE_RATE };

static struct npu_lifecycle_receipt receipt;
const uint32_t ss_result_bytes = sizeof(struct npu_lifecycle_receipt);
static struct cpu_npu_matrix matrix[8];
static StaticTask_t tasks[8];
SS_LINKED_TASKS(workers, tasks);
static StackType_t stacks[8][2048];
static atomic_uint started, stopping, ack[8];
struct counter { _Alignas(64) atomic_uint_fast64_t value; };
static struct counter units[8];
static uint64_t digest[8];
static atomic_uint_fast64_t gemm_failures, gemm_first;
static uint8_t output[2][4096];

/* One checked product on this core. A cell that does not check is counted, and the first is kept; the load goes on. */
static void unit(unsigned core)
{
    unsigned cell = 0;
    float got = 0, want = 0;
    if (!cpu_npu_gemm(&matrix[core], core, &digest[core], &cell, &got, &want)) {
        uint_fast64_t none = 0;
        (void)atomic_compare_exchange_strong(&gemm_first, &none, (uint_fast64_t)core << 32 | cell | UINT64_C(1) << 63);
        atomic_fetch_add(&gemm_failures, 1);
    }
    atomic_store_explicit(&units[core].value, atomic_load_explicit(&units[core].value, memory_order_relaxed) + 1,
                          memory_order_release);
}
static void worker(void *argument)
{
    const unsigned core = (unsigned)(uintptr_t)argument;
    while (!atomic_load_explicit(&started, memory_order_acquire) && !atomic_load_explicit(&stopping, memory_order_acquire)) {
        ss_progress(); vTaskDelay(1);
    }
    while (!atomic_load_explicit(&stopping, memory_order_acquire)) { unit(core); ss_progress(); }
    atomic_store_explicit(&ack[core], 1, memory_order_release);
    for (;;) vTaskSuspend(NULL);
}
void npu_lifecycle_init(void)
{
    ss_main_task(2, 16384, SS_CORE(MAIN_CORE));
    for (unsigned c = 0; c < 8; ++c) cpu_npu_matrix_init(&matrix[c], c);
    for (unsigned c = 0; c < 8; ++c)
        if (c != MAIN_CORE && !ss_task_create_static_affinity_set(worker, "lifecycle-gemm", 2048, (void *)(uintptr_t)c, 2,
                                                                 stacks[c], &tasks[c], (UBaseType_t)1 << c))
            ss_fail_value(STAGE_INIT, c + 1);
}
/* The CPU clock record (ss_clock_info): the little and big clusters' and the DSU's points in MHz, and the transitions made. */
static void clock_words(uint64_t out[2])
{
    static const char *const keys[] = {"cpu_l_mhz=", "cpu_b_mhz=", "dsu_mhz=", "transitions="};
    char line[192];
    unsigned long v[4] = {0};
    if (ss_clock_info(line, sizeof(line)) > 0)
        for (unsigned i = 0; i < 4; ++i) { const char *at = strstr(line, keys[i]); if (at) v[i] = strtoul(at + strlen(keys[i]), NULL, 10); }
    out[0] = v[0] | v[1] << 16 | (uint64_t)v[2] << 32; out[1] = v[3];
}
static void live(uint64_t since, unsigned stage, uint32_t value)
{
    if ((ss_counter_ticks() - since) / 24 > REQUEST_LIMIT_US) ss_fail_value(stage, value);
    ss_progress();
}
/* Run graph g once: the main task runs products while the NPU works, then compares every output byte. */
static void run(unsigned cycle, unsigned g)
{
    const struct npu_graph_vector *v = &npu_graph_runtime[g].vector;
    struct npu_lifecycle_cycle *c = &receipt.cycle[cycle];
    memset(output[g], 0xa5, v->reference_bytes);
    const uint64_t t0 = ss_counter_ticks();
    int ran;
    while ((ran = ss_npu_run((unsigned)receipt.model[g], v->input, v->input_bytes, output[g], v->reference_bytes,
                             RUN_TIMEOUT_US)) == 0) {
        live(t0, STAGE_RUN, cycle << 8 | g);
        unit(MAIN_CORE); ++c->main_units;
    }
    c->run_ticks[g] = (uint32_t)(ss_counter_ticks() - t0);
    if (ran != 1) ss_fail_value(STAGE_RUN, (uint32_t)ran << 16 | cycle << 8 | g);
    for (size_t b = 0; b < v->reference_bytes; ++b) c->wrong_bytes[g] += output[g][b] != v->reference[b];
    ++receipt.runs;
    receipt.matched += !c->wrong_bytes[g];
}
/* The same image and five commands serve both the high control and the low interval. */
static unsigned middle_mode(void)
{
    int fd = ss_file_open("/input/rates", SS_FILE_READ);
    if (fd == -ENOENT) {
        (void)accel_perf_sample(0, NULL, NULL);
        return 0;
    }
    if (fd < 0) ss_fail_value(STAGE_RATE, (uint32_t)fd);
    char input[2];
    long bytes = ss_file_read(fd, 0, input, sizeof(input));
    if (ss_file_close(fd) || bytes != 1 || (input[0] != 'H' && input[0] != 'L')) ss_fail_value(STAGE_RATE, 0);
    return input[0] == 'H' ? 1 : 2;
}

static void rate_work(void)
{
    /* The thermal task advances an active command every millisecond. */
    uint64_t start = ss_counter_ticks();
    ss_progress();
    do unit(MAIN_CORE); while (ss_counter_ticks() - start < 24000);
}

static void observe(unsigned slot, unsigned mode, unsigned expected)
{
    struct accel_perf_sample *sample = &receipt.rates[slot];
    if (receipt.runs != receipt.matched || atomic_load(&gemm_failures)) ss_fail_value(STAGE_RATE, slot + 1);
    int result = accel_perf_sample(mode, sample, rate_work);
    if (result != 1 || sample->number != slot + 1 || sample->mhz != (expected == 2 ? 492 : 852))
        ss_fail_value(STAGE_RATE, (slot + 1) << 24 | (unsigned)result << 16 | sample->mhz);
}

void npu_lifecycle_main(void)
{
    const unsigned middle = middle_mode();
    uint64_t t = ss_counter_ticks();
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_counter_ticks() - t > 240000000) ss_fail_value(STAGE_CLOCK, 0);
        vTaskDelay(1);
    }
    clock_words(receipt.clock_before);
    if (npu_graph_runtime_count != 2) ss_fail_value(STAGE_REGISTER, npu_graph_runtime_count);
    const struct ss_npu_config declaration = NPU_DECLARATION;
    int opened;
    t = ss_counter_ticks();
    while ((opened = ss_npu_open(&declaration)) == 0) { live(t, STAGE_REGISTER, 0xff); vTaskDelay(1); }
    if (opened != 1) ss_fail_value(STAGE_REGISTER, (uint32_t)opened << 8 | 0xff);
    /* The OS image links no graph: hand it both, and check the tensor sizes it reads from each graph's own plan. */
    for (unsigned g = 0; g < 2; ++g) {
        const struct npu_graph_runtime *r = &npu_graph_runtime[g];
        unsigned index = UINT32_MAX;
        struct ss_npu_model info;
        int answer;
        t = ss_counter_ticks();
        while ((answer = ss_npu_register_graph(r->model, r->model_bytes, &index)) == 0) { live(t, STAGE_REGISTER, g); vTaskDelay(1); }
        if (answer != 1) ss_fail_value(STAGE_REGISTER, (uint32_t)answer << 8 | g);
        while ((answer = ss_npu_model_info(index, &info)) == 0) { live(t, STAGE_INFO, g); vTaskDelay(1); }
        if (answer != 1 || info.input_bytes != r->vector.input_bytes || info.output_bytes != r->vector.reference_bytes ||
            r->vector.reference_bytes > sizeof(output[g])) ss_fail_value(STAGE_INFO, g);
        receipt.model[g] = index; receipt.input_bytes[g] = info.input_bytes; receipt.output_bytes[g] = info.output_bytes;
    }
    ss_activity_begin();
    receipt.start = ss_counter_ticks();
    atomic_store_explicit(&started, 1, memory_order_release);
    for (unsigned cycle = 0; cycle < NPU_LIFECYCLE_CYCLES; ++cycle) {
        /* The slot holds one graph; it keeps the last one across the stop. Alternating the order makes every restart run the
         * kept graph first, and the second run of each cycle load the other. */
        const unsigned first = cycle & 1;
        receipt.cycle[cycle].first = first;
        run(cycle, first);
        run(cycle, first ^ 1);
        /* Even interval lengths balance the two graph orders. Read with the
         * module running and switch only after the local stop. */
        if (middle && cycle == 5) observe(0, 0, 1);
        if (middle && cycle == 13) observe(2, 0, middle);
        if (middle && cycle == 19) observe(4, 0, 1);
        const uint64_t t0 = ss_counter_ticks();
        int closed;
        while ((closed = ss_npu_close()) == 0) { live(t0, STAGE_CLOSE, cycle); unit(MAIN_CORE); ++receipt.cycle[cycle].main_units; }
        receipt.cycle[cycle].close_ticks = (uint32_t)(ss_counter_ticks() - t0);
        if (closed != 1) ss_fail_value(STAGE_CLOSE, (uint32_t)closed << 8 | cycle);
        receipt.cycles = cycle + 1;
        if (middle && cycle == 5) observe(1, middle, middle);
        if (middle && cycle == 13) observe(3, 1, 1);
    }
    atomic_store_explicit(&stopping, 1, memory_order_release);
    atomic_store_explicit(&ack[MAIN_CORE], 1, memory_order_release);
    t = ss_counter_ticks();
    for (unsigned c = 0; c < 8; ++c) {
        while (!atomic_load_explicit(&ack[c], memory_order_acquire)) { live(t, STAGE_ACK, c); vTaskDelay(1); }
        receipt.ack_mask |= UINT64_C(1) << c;
    }
    receipt.stop = ss_counter_ticks();
    for (unsigned c = 0; c < 8; ++c) { receipt.units[c] = atomic_load(&units[c].value); receipt.digest[c] = digest[c]; }
    receipt.gemm_failures = atomic_load(&gemm_failures); receipt.gemm_first = atomic_load(&gemm_first);
    clock_words(receipt.clock_after);
    receipt.throttled = (uint64_t)ss_throttled();
    receipt.magic = NPU_LIFECYCLE_MAGIC; receipt.version = middle ? 2 : 1; receipt.bytes = sizeof(receipt);
    ss_activity_end(receipt.matched == receipt.runs && !receipt.gemm_failures && !receipt.throttled);
    ss_finish(&receipt, sizeof(receipt));
}
