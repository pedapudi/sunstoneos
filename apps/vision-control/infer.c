#include "infer.h"
#include "input.h"
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

enum { INPUT_BYTES = 3 * 224 * 224, OUTPUT_BYTES = 2, DEPTH = 2 };

static struct ss_npu_queue *queue;
static ss_npu_handle graph;
static uint8_t *output;

/* The pack has one index page followed by the published ShuffleNetV2
 * graph. tools/npu-external-pack.py rounds its size to whole pages. */
enum { PACK_BYTES = 4096 + ((964224 + 4095) / 4096) * 4096 };

int infer_open(uint8_t **input)
{
    void *pack;
    if (ss_memory_acquire(PACK_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY,
                          &pack) != SS_MEMORY_OK) return -1;
    const struct ss_npu_config config = {
        .slots = 1, .graphs = 1, .in_flight = DEPTH, .pack = pack, .pack_bytes = PACK_BYTES
    };
    const uint64_t deadline = ss_now_us() + 2000000;
    int rc = -1;
    if (load_input("/input/models", pack, PACK_BYTES) == 1) {
        while (!(rc = ss_npu_open(&config))) {
            /* A pending open may still read the pack. */
            if (ss_now_us() >= deadline) return -2;
            vTaskDelay(1);
        }
    }
    if (ss_memory_release(pack) != SS_MEMORY_OK || rc != 1) return -2;

    while (!(rc = ss_npu_queue_open(DEPTH, 0, &queue))) {
        if (ss_now_us() >= deadline) return -3;
        vTaskDelay(1);
    }
    if (rc != 1) return -3;
    struct ss_npu_tensor in, out, extra;
    if (!ss_npu_queue_register(queue, 0, &graph) ||
        !ss_npu_queue_tensor(queue, graph, SS_NPU_INPUT, 0, &in) || in.bytes != INPUT_BYTES ||
        !ss_npu_queue_tensor(queue, graph, SS_NPU_OUTPUT, 0, &out) || out.bytes != OUTPUT_BYTES ||
        ss_npu_queue_tensor(queue, graph, SS_NPU_INPUT, 1, &extra) ||
        ss_npu_queue_tensor(queue, graph, SS_NPU_OUTPUT, 1, &extra)) return -4;
    *input = in.data;
    output = out.data;
    return 1;
}

int infer_run(const uint8_t expected[2], uint8_t actual[2], uint64_t cutoff_us)
{
    /* The two images can give the same answer. Detect an unwritten byte
     * even when the preceding job produced the expected value. */
    if (expected) {
        for (unsigned i = 0; i < OUTPUT_BYTES; ++i) output[i] = (uint8_t)~expected[i];
        if (!ss_npu_queue_dirty(queue, graph, SS_NPU_OUTPUT, 0, 0, OUTPUT_BYTES)) return -5;
    }
    if (!ss_npu_queue_dirty(queue, graph, SS_NPU_INPUT, 0, 0, INPUT_BYTES)) return -5;

    /* Allow a late frame to finish. The 100 ms device timeout is
     * independent of the caller's 30 fps deadline. */
    struct ss_npu_fence fence;
    const struct ss_npu_fence after = {0};
    int rc = ss_npu_queue_submit_until(queue, graph, after, SS_ACCEL_NORMAL, cutoff_us, 100000, &fence);
    if (rc == SS_NPU_QUEUE_EXPIRED) return INFER_DROPPED;
    if (rc != 1) return -6;
    rc = ss_npu_queue_wait_until(queue, fence, UINT64_MAX);
    if (rc != 1 && rc != SS_NPU_QUEUE_EXPIRED && rc != SS_NPU_QUEUE_CANCELLED) return -7;
    if (ss_npu_queue_acquire_handle(queue, graph) != 1 ||
        ss_npu_queue_release(queue, fence) != 1) return -7;
    if (rc != 1) return INFER_DROPPED;
    memcpy(actual, output, OUTPUT_BYTES);
    return !expected || !memcmp(actual, expected, OUTPUT_BYTES);
}

int infer_close(void)
{
    if (!queue) return -8;
    const uint64_t deadline = ss_now_us() + 1000000;
    int rc;
    while (!(rc = ss_npu_queue_close(queue))) {
        if (ss_now_us() >= deadline) return -9;
        vTaskDelay(1);
    }
    return rc;
}
