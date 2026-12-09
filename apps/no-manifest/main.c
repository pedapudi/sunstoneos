/* no-manifest: the application that tests the default placement. It has no init hook, so its main task has priority 2, a
 * 4096-byte stack and any Cortex-A55 core, and its grant (docs/application-guide.md) is the one a session gives an
 * application that asks for nothing: no device, no input, no NPU, no worker cores. Its main task checks that grant. Once the
 * clock owner is ready and the thermal service has a complete, fresh sensor set (ss_throttled() is 0), it waits for ten
 * absolute deadlines 100 ms apart inside a recorded activity (ss_activity_begin and ss_activity_end), whose thermal window the
 * runner copies after the return, and returns how late each wake came, in a result of 48 bytes, the default result size of a
 * session. It uses no device. */
#include "sunstone_app.h"

void no_manifest_main(const struct ss_grant *grant);

struct no_manifest_result {
    uint64_t magic;          /* "NOMANIF1", little-endian */
    uint32_t version;        /* 1 */
    uint32_t main_core;      /* ss_grant()->main_core: SS_MAIN_CORE_ANY */
    uint32_t worker_cores;   /* ss_grant()->worker_cores: 0 */
    uint32_t deadlines;      /* deadlines reached, NO_MANIFEST_DEADLINES */
    uint64_t late_max_us;    /* the latest return after a deadline */
    uint64_t elapsed_us;     /* from the first wait to the last return */
    uint64_t margin_us;      /* finish_by_us minus the time of ss_finish */
};
_Static_assert(sizeof(struct no_manifest_result) == 48, "the result fits the default result size");

#define NO_MANIFEST_DEADLINES 10u
#define NO_MANIFEST_PERIOD_US 100000u

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }

void no_manifest_main(const struct ss_grant *grant)
{
    if (!grant || grant->devices || grant->region_count || grant->main_core != SS_MAIN_CORE_ANY || grant->worker_cores ||
        grant->npu_core != SS_NPU_CORE_NONE || !grant->finish_by_us)
        ss_fail(0x4e01);
    struct no_manifest_result result = {.magic = UINT64_C(0x3146494e414d4f4e), .version = 1,
                                        .main_core = grant->main_core, .worker_cores = grant->worker_cores};
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_live() < 0 || now_us() >= grant->finish_by_us) ss_fail(0x4e03);
        ss_progress();
        ss_wait_until(now_us() + 1000);
    }
    ss_activity_begin();
    const uint64_t start = now_us();
    for (unsigned i = 0; i < NO_MANIFEST_DEADLINES; ++i) {
        const uint64_t deadline = start + (uint64_t)(i + 1) * NO_MANIFEST_PERIOD_US;
        uint64_t time = now_us();
        /* A wake hint may return early: wait again until the deadline has passed. */
        while (time < deadline) {
            if (ss_live() < 0 || time >= grant->finish_by_us) ss_fail(0x4e02);
            ss_progress();
            ss_wait_until(deadline);
            time = now_us();
        }
        if (time - deadline > result.late_max_us) result.late_max_us = time - deadline;
        ++result.deadlines;
    }
    const uint64_t end = now_us();
    ss_activity_end(1);
    result.elapsed_us = end - start;
    result.margin_us = grant->finish_by_us > end ? grant->finish_by_us - end : 0;
    ss_finish(&result, sizeof(result));
}
