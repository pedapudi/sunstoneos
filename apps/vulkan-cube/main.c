/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "cube.h"
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "sunstone_npu_queue_service.h"
#include "FreeRTOS.h"
#include "task.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <vulkan/vk_icd.h>
#include <string.h>

static const unsigned char *reference, *edge_masks;
enum { PAIRS = CUBE_FRAMES / 2, ROTATIONS = 360 };
static unsigned pairs = PAIRS;
struct pair_time { uint64_t accepted, begin, end, irq; };
struct summary {
    uint32_t core, mismatches, irqs, overlapping, full, first_mismatch;
    uint64_t elapsed, max_npu, max_draw, overlap;
};
#ifdef CUBE_COOLING
#include "cooling.h"
#include "sunstone_gpu_vulkan.h"
struct trial {
    uint32_t pair, rotations;
    struct pair_time timing;
    struct observation before, step, restored;
    struct ss_thermal_status completed, entering, admitted;
};
_Static_assert(sizeof(struct trial) == 1048, "cooling result layout");
static struct cube_scene *trial_scene;
static struct trial *armed;

/* ss_gpu_vk_call checks the owner task before admission. During a draw
 * pair only RENDER uses this path. Capture its first admission even if
 * Mesa defers the timeline waiter until the second submit. */
int __real_os_gpu_vulkan_admit(void);
int __wrap_os_gpu_vulkan_admit(void);
int __wrap_os_gpu_vulkan_admit(void)
{
    struct trial *t = armed;
    if (!t) return __real_os_gpu_vulkan_admit();
    armed = NULL;
    ss_thermal_status(&t->entering);
    int status = __real_os_gpu_vulkan_admit();
    if (status == SS_GPU_VK_OK) ss_thermal_status(&t->admitted);
    return status;
}
#endif
static struct pair_time current;
static struct report {
    struct cube_result graphics;
    uint32_t jobs;
    union {
        struct {
            struct pair_time pair[PAIRS];
            uint32_t mismatches, core;
        };
        struct {
            struct summary totals;
#ifdef CUBE_COOLING
            struct trial cooling;
#endif
        };
    };
} result;

uint64_t cube_now_us(void) { return ss_counter_ticks() / 24; }

void cube_pixels(unsigned frame, struct cube_frame *r, const unsigned char *bgra, size_t pitch)
{
    size_t base = (size_t)frame * CUBE_PIXELS;
    for (unsigned y = 0; y < CUBE_SIZE; ++y) {
        for (unsigned x = 0; x < CUBE_SIZE; ++x) {
            unsigned pixel = y * CUBE_SIZE + x;
            const unsigned char *expected = reference + (base + pixel) * 4;
            const unsigned char *actual = bgra + y * pitch + x * 4;
            if (!memcmp(expected, actual, 4)) continue;
            if (!r->interior_differences && !r->edge_differences) {
                r->first_pixel = pixel;
                memcpy(&r->expected, expected, 4);
                memcpy(&r->actual, actual, 4);
            }
            if (edge_masks[(base + pixel) / 8] & (1u << (pixel % 8))) ++r->edge_differences;
            else ++r->interior_differences;
        }
    }
    ss_progress();
}

void vulkan_cube_init(void);
void vulkan_cube_main(void);
void vulkan_cube_init(void)
{
    /* Give Mesa the stack block already reserved beside the guard by
     * the OS for the application, including its shader compiler calls. */
    ss_main_task(2, 2u << 20, SS_CORE(6));
}

/* The result's frame records make it larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(result);

/* Read the whole file /input/<name> (host.py writes them) into heap memory: 0, or a negated errno value. */
static int load(const char *path, struct ss_span *span)
{
    uint64_t size = 0;
    int directory = 0;
    int rc = ss_file_stat(path, &size, &directory);
    if (rc) return rc;
    if (directory || !size) return -1;
    void *base = malloc((size_t)size);
    if (!base) return -ENOMEM;
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return fd;
    const long got = ss_file_read(fd, 0, base, (size_t)size);
    (void)ss_file_close(fd);
    if (got != (long)size) return got < 0 ? (int)got : -1;
    *span = (struct ss_span){base, (size_t)size};
    return 0;
}

/* tools/npu-external-pack.py concatenates inputs, then starts the
 * reference and the next record on 4 KiB boundaries. */
static size_t page_bytes(size_t bytes) { return (bytes + 4095) & ~(size_t)4095; }

static struct ss_span models, vectors;
static StaticTask_t producer_tcb;
SS_LINKED_TASKS(inference, producer_tcb);
static StackType_t producer_stack[4096];
static TaskHandle_t producer;
/* The main task has a one-second supervision window. Leave a quarter
 * for reporting a stalled handshake, including the producer's last site. */
enum { ACK_MS = 750 };
static atomic_uint opening_site;

/* The NPU IRQ stamp uses the virtual counter. */
static uint64_t ticks(void)
{
#ifdef __aarch64__
    uint64_t t;
    __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(t) :: "memory");
    return t;
#else
    return ss_counter_ticks();
#endif
}

/* OPEN and CLOSE use the asynchronous service API. Only these lifecycle
 * requests need a retry. Every submitted job blocks on its own fence. */
static int pending(int rc, unsigned site, uint64_t deadline)
{
    if (rc == 1) return 0;
    if (rc || cube_now_us() >= deadline) ss_fail_value(site, (uint32_t)rc);
    vTaskDelay(1);
    return 1;
}

/* On receipt of the next command both tasks have finished updating the
 * previous interval. An early Vulkan failure can leave its end unset. */
static void record_pair(void)
{
    if (pairs == PAIRS) {
        result.pair[result.jobs - 1] = current;
        return;
    }
#ifdef CUBE_COOLING
    if (result.cooling.pair && result.cooling.pair == result.jobs - 1) result.cooling.timing = current;
#endif
    static uint64_t previous;
    if (current.accepted <= previous || current.begin < current.accepted ||
        (current.end && current.end <= current.begin)) ss_fail_value(21, result.jobs - 1);
    previous = current.end > current.irq ? current.end : current.irq;
    struct summary *s = &result.totals;
    if (current.irq) {
        ++s->irqs;
        uint64_t npu = current.irq - current.accepted;
        if (npu > s->max_npu) s->max_npu = npu;
    }
    if (!current.end) return;
    uint64_t draw = current.end - current.begin;
    if (draw > s->max_draw) s->max_draw = draw;
    if (current.irq >= current.end) ++s->full;
    uint64_t end = current.irq < current.end ? current.irq : current.end;
    if (end > current.begin) {
        ++s->overlapping;
        s->overlap += end - current.begin;
    }
}

static void infer(void *arg)
{
    TaskHandle_t main = arg;
    struct ss_npu_queue *q;
    ss_npu_handle graph;
    struct ss_npu_tensor in[2] = {0}, out, extra;
    const struct ss_npu_config config = {.slots = 1, .graphs = 1, .in_flight = 2,
                                         .pack = models.base, .pack_bytes = models.bytes};
    uint64_t deadline = cube_now_us() + 2000000;
    opening_site = 10;
    while (pending(ss_npu_open(&config), 10, deadline)) {}
    opening_site = 11;
    while (pending(ss_npu_queue_open(2, 0, &q), 11, deadline)) {}
    opening_site = 12;
    if (!ss_npu_queue_register(q, 0, &graph) ||
        !ss_npu_queue_tensor(q, graph, SS_NPU_INPUT, 0, &in[0]) ||
        !ss_npu_queue_tensor(q, graph, SS_NPU_OUTPUT, 0, &out) ||
        ss_npu_queue_tensor(q, graph, SS_NPU_INPUT, 2, &extra) ||
        ss_npu_queue_tensor(q, graph, SS_NPU_OUTPUT, 1, &extra)) ss_fail(12);
    const unsigned inputs = ss_npu_queue_tensor(q, graph, SS_NPU_INPUT, 1, &in[1]) ? 2 : 1;
    const size_t offset = page_bytes(in[0].bytes + in[1].bytes);
    const size_t stride = offset + page_bytes(out.bytes);
    const uint8_t *base = vectors.base;
    /* Two inputs require two distinct answers. A truncated file must
     * never turn the alternating check into a repeat of the first job. */
    if ((pairs > PAIRS && inputs != 2) || vectors.bytes != inputs * stride ||
        (inputs == 2 && !memcmp(base + offset, base + stride + offset, out.bytes))) ss_fail(5);
    xTaskNotifyGive(main);
    for (;;) {
        uint32_t pair;
#ifdef CUBE_COOLING
        /* A command can follow 20 seconds of cooling plus the clock step. */
        const TickType_t wait = pdMS_TO_TICKS(25000);
#else
        const TickType_t wait = portMAX_DELAY;
#endif
        if (!xTaskNotifyWait(0, UINT32_MAX, &pair, wait)) ss_fail(14);
        if (result.jobs) record_pair();
        if (pair == pairs) break;
        if (pair != result.jobs || pair >= pairs) ss_fail_value(15, pair);
#ifdef CUBE_COOLING
        const int cooling_pair = pair && pair == result.cooling.pair;
#endif
        const uint8_t *record = base + (pair % inputs) * stride;
        const uint8_t *expected = record + offset;
        if (!pair || inputs == 2) {
            const uint8_t *src = record;
            for (unsigned i = 0; i < inputs; ++i) {
                memcpy(in[i].data, src, in[i].bytes);
                if (!ss_npu_queue_dirty(q, graph, SS_NPU_INPUT, i, 0, in[i].bytes)) ss_fail(13);
                src += in[i].bytes;
            }
        }
        /* Every unwritten output byte must differ from its reference. */
        uint8_t *output = out.data;
        for (size_t i = 0; i < out.bytes; ++i) output[i] = (uint8_t)~expected[i];
        if (!ss_npu_queue_dirty(q, graph, SS_NPU_OUTPUT, 0, 0, out.bytes)) ss_fail(16);
        struct ss_npu_fence fence;
        int rc = ss_npu_queue_submit(q, graph, (struct ss_npu_fence){0}, 100000, &fence);
        if (rc != 1) ss_fail_value(17, (uint32_t)rc);
        current = (struct pair_time){.accepted = ticks()};
        xTaskNotifyGive(main);
        if (ss_npu_queue_wait(q, fence) != 1 || ss_npu_queue_acquire(q, fence) != 1 ||
            ss_npu_queue_release(q, fence) != 1) ss_fail_value(18, pair);
#ifdef CUBE_COOLING
        if (cooling_pair) ss_thermal_status(&result.cooling.completed);
#endif
        if (q->wake.resumed && q->wake.irq > current.accepted && q->wake.irq <= q->wake.resumed)
            current.irq = q->wake.irq;
        if (memcmp(out.data, expected, out.bytes)) {
            if (pairs == PAIRS) result.mismatches |= 1u << pair;
            else {
                if (!result.totals.mismatches) result.totals.first_mismatch = pair;
                ++result.totals.mismatches;
            }
        }
        ++result.jobs;
    }
    deadline = cube_now_us() + 1000000;
    while (pending(ss_npu_queue_close(q), 19, deadline)) {}
    xTaskNotifyGive(main);
    vTaskSuspend(NULL);
}

/* Index zero belongs to the application. The NPU fence and Vulkan waits
 * use index two. The next command can arrive while the producer waits
 * for its fence. Only the producer acknowledges a submit or completed close. */
static void request(unsigned pair)
{
    ss_progress();
    if (xTaskNotify(producer, pair, eSetValueWithoutOverwrite) != pdPASS ||
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ACK_MS)) != 1) ss_fail_value(20, pair);
}

static void draw_window(unsigned pair, int begin)
{
#ifdef CUBE_COOLING
    struct trial *t = &result.cooling;
#endif
    if (begin) {
#ifdef CUBE_COOLING
        if (!t->rotations && pair && pair + PAIRS < pairs && ss_throttled() &&
            observe(&t->step, 1, 2000000)) t->pair = pair;
#endif
        request(pair);
#ifdef CUBE_COOLING
        if (pair && pair == t->pair) {
            armed = t;
            /* Finish this rotation and replay all 60 matrices at least once. */
            trial_scene->rotations = t->rotations = pair / PAIRS + 2;
        }
#endif
        current.begin = ticks();
    } else {
        current.end = ticks();
#ifdef CUBE_COOLING
        if (pair && pair == t->pair) {
            armed = NULL;
            /* The time in Vulkan counts against the restoration budget. */
            uint64_t elapsed = (current.end - current.begin) / 24;
            if (elapsed >= 20000000 || !observe(&t->restored, 0, 20000000 - elapsed))
                ss_fail_value(23, pair);
        }
#endif
    }
}

void vulkan_cube_main(void)
{
    static const char *const paths[5] = {"/input/cube.vert.spv", "/input/cube.frag.spv", "/input/matrices.bin",
                                         "/input/reference.bgra", "/input/edge-mask.bin"};
    struct ss_span s[5];
    for (unsigned i = 0; i < 5; ++i)
        if (load(paths[i], &s[i])) ss_fail_value(1, i);
    if (ss_main_core() != 6 ||
        s[2].bytes != CUBE_FRAMES * 16 * sizeof(float) || s[3].bytes != CUBE_FRAMES * CUBE_PIXELS * 4 ||
        s[4].bytes != CUBE_FRAMES * CUBE_PIXELS / 8) ss_fail(1);
    for (unsigned i = 0; i < 2; ++i)
        if (s[i].bytes < 20 || (s[i].bytes & 3)) ss_fail(2);
    if (setenv("PVR_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 1)) ss_fail(4);
#ifdef CUBE_COOLING
    const uint64_t startup = cube_now_us() + 5000000;
#endif
    while (!ss_clock_ready() || ss_throttled()) {
#ifdef CUBE_COOLING
        if (cube_now_us() >= startup) ss_fail(22);
#endif
        ss_progress();
        ss_wait_until(cube_now_us() + 1000);
    }
    struct cube_scene scene = {{s[0].base, s[1].base}, {s[0].bytes, s[1].bytes}, s[2].base, 2, 1, NULL};
    struct ss_span rotations;
    int mode = load("/input/rotations", &rotations);
    if (mode != -ENOENT) {
        if (mode || rotations.bytes != 4 || memcmp(rotations.base, "360\n", 4)) ss_fail(5);
        scene.rotations = ROTATIONS;
        pairs = PAIRS * ROTATIONS;
    }
#ifdef CUBE_COOLING
    trial_scene = &scene;
    if (pairs == PAIRS) ss_fail(5);
#endif
    int model = load("/input/models", &models), vector = load("/input/vectors", &vectors);
    if (pairs > PAIRS || model != -ENOENT || vector != -ENOENT) {
        if (model || vector) ss_fail(5);
        unsigned core = ss_npu_core();
        if (pairs == PAIRS) result.core = core;
        else result.totals.core = core;
        if (core >= 8 || !(ss_worker_cores() & SS_CORE(core))) ss_fail(6);
        ss_progress();
        producer = ss_task_create_static_affinity_set(infer, "cube-npu", 4096, xTaskGetCurrentTaskHandle(),
                                                       2, producer_stack, &producer_tcb, SS_CORE(core));
        if (!producer || ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ACK_MS)) != 1) ss_fail_value(7, opening_site);
        ss_progress();
        scene.draw_window = draw_window;
    }
    reference = s[3].base;
    edge_masks = s[4].base;
    /* The runner detects the thermal producer at link time. Every input
     * mode of this image must publish a window, including graphics alone. */
#ifdef CUBE_COOLING
    if (!observe(&result.cooling.before, 0, 5000000) ||
        result.cooling.before.sensor.millicelsius[0] >= 42000 ||
        result.cooling.before.sensor.millicelsius[3] >= 42000) ss_fail(22);
#endif
    ss_activity_begin();
    uint64_t start = ticks();
    cube_run(vk_icdGetInstanceProcAddr, &scene, &result.graphics);
    if (producer) request(pairs);
    if (pairs > PAIRS) result.totals.elapsed = ticks() - start;
    unsigned expected = scene.rotations * PAIRS;
    ss_activity_end(!result.graphics.failure_line && result.graphics.frames == 2 * expected &&
                    (!producer || result.jobs == expected));
#ifdef CUBE_COOLING
    result.graphics.version = 7;
    ss_finish(&result, offsetof(struct report, cooling) + sizeof(result.cooling));
#endif
    if (!producer) ss_finish(&result.graphics, sizeof(result.graphics));
    if (pairs > PAIRS) {
        result.graphics.version = 5;
        ss_finish(&result, offsetof(struct report, totals) + sizeof(result.totals));
    }
    result.graphics.version = 4;
    ss_finish(&result, sizeof(result));
}
