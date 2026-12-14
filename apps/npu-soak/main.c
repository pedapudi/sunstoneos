/* npu-soak: the NPU works for as long as an application asks (power-plan D7, apps/os/npu.c).
 *
 * The OS used to end its NPU service 60 s after its start (OS_NPU_WORK_US); the service now runs until the OS stops. This
 * application keeps the NPU working through that point: it opens the NPU (npu.json), registers the graph of /input/models
 * and takes its input from /input/vectors (the files of apps/cpu-npu-concurrency), runs it as one synchronous job after
 * another for SOAK_SECONDS, checks every output against the reference, closes the NPU and finishes. The result is {tag, jobs, mismatches, first and last job
 * times, run start and end in counter ticks}. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "vectors.h"
#include "input.h"
#include "npu-declaration.h"
#include <string.h>

void npu_soak_main(void);
void npu_soak_init(void);

#ifndef SOAK_SECONDS
#define SOAK_SECONDS 150u
#endif
#define TAG UINT64_C(0x4e50555341534f31)     /* "NPUSASO1" */
struct soak_result { uint64_t tag, jobs, mismatches, bytes, begin, end, longest_job_ticks, reserved; };
static struct soak_result result;
static uint8_t output[64];

static uint64_t word(const uint8_t *at, unsigned bytes)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; ++i) v |= (uint64_t)at[i] << (8 * i);
    return v;
}
static void require(int ok, uint32_t detail, uint32_t value) { if (!ok) ss_fail_value(0xf00 | detail, value); }

void npu_soak_init(void)
{
    ss_main_task(2, 16384, SS_CORE(6));
    ss_progress_window(2000000);
}
void npu_soak_main(void)
{
    while (!ss_clock_ready()) { ss_progress(); vTaskDelay(1); }
    struct ss_span models_file, vectors_file;
    int rc;
    require((rc = ss_storage_files(1, 512)) == 0, 1, (uint32_t)-rc);
    require((rc = input_load("/input/models", &models_file)) == 0, 1, (uint32_t)-rc);
    require((rc = input_load("/input/vectors", &vectors_file)) == 0, 1, (uint32_t)-rc);
    const uint8_t *const models = models_file.base;
    const uint64_t models_bytes = models_file.bytes;
    require(models_bytes >= 32 && word(models, 4) == 0x4c444d4eu && word(models + 4, 4) == 1 && word(models + 8, 8) == 1, 2, 0);
    const uint64_t offset = word(models + 16, 8), graph_bytes = word(models + 24, 8);
    require(graph_bytes && offset >= 32 && offset <= models_bytes && graph_bytes <= models_bytes - offset, 3, 0);
    const uint8_t *const input = vectors_file.base;
    const struct ss_npu_config declaration = NPU_DECLARATION;
    uint64_t begin = ss_counter_ticks();
    int opened;
    while ((opened = ss_npu_open(&declaration)) == 0) {
        require(ss_counter_ticks() - begin < 240000000, 4, 1);
        ss_progress(); vTaskDelay(1);
    }
    require(opened == 1, 4, (uint32_t)opened);
    unsigned selected = 0;
    int registered;
    while ((registered = ss_npu_register_graph(models + offset, (size_t)graph_bytes, &selected)) == 0) {
        require(ss_counter_ticks() - begin < 240000000, 4, 0);
        ss_progress(); vTaskDelay(1);
    }
    require(registered == 1, 5, (uint32_t)registered);
    struct ss_npu_model model;
    int described;
    while ((described = ss_npu_model_info(selected, &model)) == 0) {
        require(ss_counter_ticks() - begin < 240000000, 6, 0);
        ss_progress(); vTaskDelay(1);
    }
    require(described == 1 && model.output_bytes == cpu_npu_reference_bytes && cpu_npu_reference_bytes <= sizeof output &&
            model.input_bytes <= vectors_file.bytes, 7, 0);
    result.bytes = model.output_bytes;
    result.begin = ss_counter_ticks();
    const uint64_t until = result.begin + (uint64_t)SOAK_SECONDS * 24000000u;
    while (ss_counter_ticks() < until) {
        const uint64_t job = ss_counter_ticks();
        memset(output, 0xa5, sizeof output);
        int ran;
        while ((ran = ss_npu_run(selected, input, model.input_bytes, output, model.output_bytes, 100000)) == 0) ss_progress();
        require(ran == 1, 8, (uint32_t)ran);
        const uint64_t took = ss_counter_ticks() - job;
        if (took > result.longest_job_ticks) result.longest_job_ticks = took;
        ++result.jobs;
        if (memcmp(output, cpu_npu_reference, model.output_bytes)) ++result.mismatches;
        ss_progress();
    }
    result.end = ss_counter_ticks();
    int closed;
    while ((closed = ss_npu_close()) == 0) { ss_progress(); vTaskDelay(1); }
    require(closed == 1, 9, (uint32_t)closed);
    result.tag = TAG;
    ss_finish(&result, sizeof result);
}
