/* counter-skew: whether one core can read the system counter below a reading another core made before it.
 *
 * Every pair of the eight cores, the six Cortex-A55 and the two Cortex-A76, passes one cache line back and forth through
 * a turn word: a core waits until an acquire load of the turn names it, reads the counter, compares its reading with the
 * one the other core stored before its release, stores its own reading and passes the turn with a release store. The
 * counter read is the one the OS clock is to use: ISB, then CNTPCT_EL0, then a load whose address depends on the value read,
 * so that the release store cannot become visible before the read (Linux arch_counter_enforce_ordering). A receiver's
 * reading below the sender's is a backward reading; the result counts them and keeps the smallest and largest margin,
 * receiver minus sender in counter ticks, for each direction of each pair. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <stdint.h>

#define SKEW_CORES 8u
#define SKEW_HANDOFFS 100000u /* per pair; each direction sees half */
#define SKEW_MAGIC 0x31574b5353ull /* "SSKW1" */

void counter_skew_main(const struct ss_grant *grant);
void counter_skew_init(void);
_Static_assert(configNUMBER_OF_CORES == SKEW_CORES, "eight physical cores required");

struct skew_direction { uint32_t sender, receiver, handoffs, backward; int64_t min_margin, max_margin; };
struct skew_result {
    uint64_t magic, counter_hz;
    uint32_t pairs, handoffs_per_pair;
    struct skew_direction direction[SKEW_CORES * (SKEW_CORES - 1u)];
};
_Static_assert(sizeof(struct skew_result) <= 4096, "the result fits the session's result bytes");

static struct skew_result result;
static StaticTask_t state[SKEW_CORES];
SS_LINKED_TASKS(workers, state);
static StackType_t stack[SKEW_CORES][1024];
static TaskHandle_t workers[SKEW_CORES], controller;
static struct {
    uint32_t a, b;
    atomic_uint generation, finished;
} job;
/* The line the pair passes: the turn names the core that holds it, stamp is the holder's last reading. */
static struct { _Alignas(64) atomic_uint turn; uint32_t count; uint64_t stamp; } line;

static inline uint64_t read_counter(void)
{
    uint64_t value, scratch;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(value) :: "memory");
    __asm__ volatile("eor %0, %1, %1\n add %0, sp, %0\n ldr xzr, [%0]" : "=&r"(scratch) : "r"(value) : "memory");
    return value;
}
static void take_part(unsigned self, unsigned other, struct skew_direction *in)
{
    for (;;) {
        unsigned turn;
        while ((turn = atomic_load_explicit(&line.turn, memory_order_acquire)) != self)
            if (turn == SKEW_CORES) return;
        const uint64_t now = read_counter();
        if (line.count) {
            const int64_t margin = (int64_t)(now - line.stamp);
            if (margin < 0) ++in->backward;
            if (!in->handoffs || margin < in->min_margin) in->min_margin = margin;
            if (!in->handoffs || margin > in->max_margin) in->max_margin = margin;
            ++in->handoffs;
        }
        line.stamp = now;
        const int last = ++line.count >= SKEW_HANDOFFS;
        atomic_store_explicit(&line.turn, last ? SKEW_CORES : other, memory_order_release);
        if (last) return;
    }
}
static struct skew_direction *slot(unsigned sender, unsigned receiver)
{
    for (unsigned i = 0; i < result.pairs * 2u; ++i)
        if (result.direction[i].sender == sender && result.direction[i].receiver == receiver) return &result.direction[i];
    return 0;
}
static void worker(void *arg)
{
    const unsigned core = (unsigned)(uintptr_t)arg;
    unsigned seen = 0;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const unsigned generation = atomic_load_explicit(&job.generation, memory_order_acquire);
        if (generation == seen) continue;
        seen = generation;
        if (core != job.a && core != job.b) continue;
        if (portGET_CORE_ID() != core) ss_fail(0x5c10 | core);
        const unsigned other = core == job.a ? job.b : job.a;
        take_part(core, other, slot(other, core));
        atomic_fetch_add_explicit(&job.finished, 1, memory_order_acq_rel);
        xTaskNotifyGive(controller);
    }
}
void counter_skew_init(void)
{
    ss_main_task(2, 8192, SS_CORE(6));
    for (unsigned core = 0; core < SKEW_CORES; ++core) {
        workers[core] = ss_task_create_static_affinity_set(worker, "skew", 1024, (void *)(uintptr_t)core, 2,
            stack[core], &state[core], 1ul << core);
        if (!workers[core]) ss_fail(0x5c01);
    }
}
void counter_skew_main(const struct ss_grant *grant)
{
    (void)grant;
    controller = xTaskGetCurrentTaskHandle();
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    result.magic = SKEW_MAGIC;
    result.counter_hz = hz;
    result.handoffs_per_pair = SKEW_HANDOFFS;
    for (unsigned a = 0; a < SKEW_CORES; ++a)
        for (unsigned b = a + 1u; b < SKEW_CORES; ++b) {
            struct skew_direction *d = &result.direction[result.pairs * 2u];
            d[0] = (struct skew_direction){.sender = a, .receiver = b};
            d[1] = (struct skew_direction){.sender = b, .receiver = a};
            ++result.pairs;
            job.a = a;
            job.b = b;
            line.count = 0;
            line.stamp = 0;
            atomic_store_explicit(&line.turn, a, memory_order_relaxed);
            atomic_store_explicit(&job.finished, 0, memory_order_relaxed);
            atomic_fetch_add_explicit(&job.generation, 1, memory_order_release);
            xTaskNotifyGive(workers[a]);
            xTaskNotifyGive(workers[b]);
            const uint64_t deadline = ss_counter_ticks() + 2u * hz;
            while (atomic_load_explicit(&job.finished, memory_order_acquire) != 2u) {
                if (ss_counter_ticks() > deadline) ss_fail(0x5c20 | a << 4 | b);
                (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
                if (ss_live() < 0) ss_fail(0x5c30);
                ss_progress();
            }
            ss_progress();
        }
    ss_finish(&result, sizeof result);
}
