/* One start time for camera capture or replay, fresh ADC control and independent GPU jobs. */
#include "control.h"
#include "gpu.h"
#include "infer.h"
#include "input.h"
#include "vision.h"
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { FPS = 30, FRAMES = 60 * FPS, PERIOD = 24000000 / FPS };
static struct vision_report {
    int32_t gpu, infer, vision, adc, gpu_closed, infer_closed, vision_closed;
    uint32_t warmed, on_time, late, dropped, failed, worst_slot;
    uint32_t worst, wake, decode, scale, pack_check, inference;
    uint32_t offset, expected, actual, throttled;
    struct gpu_result progress;
    uint64_t ledger, heap, c_heap;
    uint32_t live, last_output;
    uint64_t sequence, completed_us, gaps, camera_drops;
    struct control_report control;
} report;
_Static_assert(offsetof(struct vision_report, control) == 176, "host.py header");
const uint32_t ss_result_bytes = sizeof(report);
struct control_report *const control_result = &report.control;
static struct references {
    uint8_t tensor[2][VISION_BYTES], output[2][2];
} *refs;

static TaskHandle_t main_task, camera, controller;
static StaticTask_t camera_tcb, control_tcb;
SS_LINKED_TASKS(camera, camera_tcb);
SS_LINKED_TASKS(controller, control_tcb);
static _Atomic uint64_t epoch_us;
enum { READY = 1, CAMERA_DONE = 2, CONTROL_DONE = 4 };
static _Atomic unsigned events;

int load_input(const char *path, void *dst, size_t bytes)
{
    int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return 0;
    uint64_t size;
    int directory;
    int ok = !ss_file_fstat(fd, &size, &directory) && !directory && size == bytes &&
             ss_file_read(fd, 0, dst, bytes) == (long)bytes;
    return !ss_file_close(fd) && ok;
}

static void signal_main(unsigned event)
{
    atomic_fetch_or_explicit(&events, event, memory_order_release);
    xTaskNotifyGive(main_task);
}

static void await(unsigned mask, unsigned seconds)
{
    const uint64_t deadline = ss_now_us() + seconds * 1000000ull;
    while ((atomic_load_explicit(&events, memory_order_acquire) & mask) != mask) {
        if (ss_now_us() >= deadline) ss_fail_value(0x901, mask);
        ss_progress();
        (void)ulTaskNotifyTake(pdTRUE, 20);
    }
}

static uint64_t start_time(void)
{
    uint64_t start;
    while (!(start = atomic_load_explicit(&epoch_us, memory_order_acquire)))
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return start;
}

static void control_worker(void *arg)
{
    (void)arg;
    report.adc = control_run(start_time());
    signal_main(CONTROL_DONE);
    vTaskSuspend(NULL);
}

static int frame(uint8_t *input, unsigned slot, uint64_t due, uint64_t received, const struct references *check)
{
    unsigned index = check ? slot & 1 : 0;
    uint64_t wake = received ? received : ss_counter_ticks(), decoded = wake, scaled = wake;
    if (!vision_is_csi(report.live)) { /* CSI packs the tensor before releasing the frame. */
        report.vision = vision_frame(index, input, &decoded, &scaled);
        if (report.vision != 1) return 0;
    }
    const uint8_t *reference = check ? check->tensor[index] : NULL;
    if (reference && memcmp(input, reference, VISION_BYTES)) {
        for (unsigned i = 0; i < VISION_BYTES; ++i) {
            if (input[i] == reference[i]) continue;
            report.offset = i;
            report.expected = reference[i];
            report.actual = input[i];
            break;
        }
        report.vision = 0;
        return 0;
    }
    uint64_t checked = ss_counter_ticks();
    uint8_t actual[2];
    /* Round the next replay release down so the cutoff cannot extend
     * the slot. Live capture measures even late frames through completion. */
    const uint64_t cutoff_us = due && !report.live ? (due + PERIOD) / 24 : 0;
    int rc = infer_run(check ? check->output[index] : NULL, actual, cutoff_us);
    if (rc == INFER_DROPPED) {
        ++report.dropped;
        return 1;
    }
    report.infer = rc;
    uint64_t end = ss_counter_ticks();
    if (!report.infer && check) {
        report.expected = check->output[index][0] << 8 | check->output[index][1];
        report.actual = actual[0] << 8 | actual[1];
    }
    if (report.infer != 1) return 0;
    if (!due) return 1;
    if (!check) report.last_output = actual[0] << 8 | actual[1];
    if (end - due > report.worst) {
        report.worst_slot = slot;
        report.worst = end - due;
        report.wake = wake - due;
        report.decode = decoded - wake;
        report.scale = scaled - decoded;
        report.pack_check = checked - scaled;
        report.inference = end - checked;
    }
    if (end - due <= PERIOD) ++report.on_time;
    else ++report.late;
    return 1;
}

static void stream(uint8_t *input, struct capture last, uint64_t start)
{
    const uint64_t end = start + FRAMES * PERIOD / 24;
    for (unsigned i = 0; ss_now_us() < end; ++i) {
        /* Stop on a stalled camera. Allow the last partial period to expire. */
        uint64_t until = ss_now_us() + 1000000;
        if (until > end) until = end;
        int got = vision_capture(&last, input, start, until);
        if (!got && until == end) break;
        if (got != 1) {
            report.vision = got ? got : -19;
        } else if (frame(input, i, last.completed_us * 24, last.received_ticks, NULL)) {
            if (report.sequence) report.gaps += last.sequence - report.sequence - 1;
            report.sequence = last.sequence;
            report.completed_us = last.completed_us;
            report.camera_drops = last.dropped;
            continue;
        }
        ++report.failed;
        break;
    }
}

static int prime(struct capture *first, uint8_t *input)
{
    uint64_t timeout = first->sequence ? 1000000 : 5000000;
    int got = vision_capture(first, input, 0, ss_now_us() + timeout);
    report.vision = got ? got : -19;
    return report.vision == 1;
}

static void camera_worker(void *arg)
{
    (void)arg;
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    uint8_t *input;
    report.infer = infer_open(&input);
    if (report.infer != 1) goto close_infer;
    report.vision = vision_open(report.live);
    if (report.vision != 1) goto close_camera;
    struct capture first = {0};
    for (; report.warmed < 2; ++report.warmed) {
        if (vision_is_csi(report.live) && !prime(&first, input)) goto close_camera;
        if (!frame(input, report.warmed, 0, first.received_ticks, refs)) goto close_camera;
    }
    if (report.live == UVC && !prime(&first, input)) goto close_camera;
    signal_main(READY);
    uint64_t start = start_time();
    if (report.live) {
        stream(input, first, start);
        goto close_camera;
    }
    uint64_t due = start * 24;
    for (unsigned i = 0; i < FRAMES; ++i, due += PERIOD) {
        if (!ss_sleep_until((due + 23) / 24)) {
            report.vision = -14;
        } else if (ss_counter_ticks() >= due + PERIOD) {
            ++report.dropped; /* Never queue a stale frame behind the current release. */
            continue;
        } else if (frame(input, i, due, 0, refs)) continue;
        ++report.failed;
        break;
    }
close_camera:
    report.vision_closed = vision_close(&report.camera_drops);
close_infer:
    report.infer_closed = infer_close();
    signal_main(READY | CAMERA_DONE);
    vTaskSuspend(NULL);
}

void vision_control_init(void)
{
    static StackType_t camera_stack[4096], control_stack[1024];
    if (ss_main_task(3, 65536, SS_CORE(6))) ss_fail(0x902);
    unsigned npu = ss_npu_core();
    if (npu >= 6 || !(ss_worker_cores() & SS_CORE(npu))) ss_fail(0x902);
    camera = ss_task_create_static_affinity_set(camera_worker, "vision", 4096, NULL, 3,
                                                camera_stack, &camera_tcb, SS_CORE(npu));
    controller = ss_task_create_static_affinity_set(control_worker, "control", 1024, NULL, 5,
                                                     control_stack, &control_tcb, SS_CORE(7));
    if (!camera || !controller) ss_fail(0x903);
}

void vision_control_main(void)
{
    main_task = xTaskGetCurrentTaskHandle();
    int marker = ss_file_stat("/input/loopback", NULL, NULL);
    if (marker != -ENOENT) {
        char pins[6];
        if (marker || !load_input("/input/loopback", pins, sizeof(pins)) ||
            memcmp(pins, "36-32\n", sizeof(pins))) ss_fail(0x908);
        report.control.loopback = 1;
    }
    marker = ss_file_stat("/input/camera", NULL, NULL);
    if (marker != -ENOENT) {
        char mode[4];
        if (marker || !load_input("/input/camera", mode, sizeof(mode))) ss_fail(0x907);
        if (!memcmp(mode, "uvc\n", 4)) report.live = UVC;
        else if (!memcmp(mode, "csi\n", 4)) report.live = CSI_AUTO;
        else if (!memcmp(mode, "fhd\n", 4)) report.live = CSI_1080P;
        else if (!memcmp(mode, "f24\n", 4)) report.live = CSI_1080P_24MHZ;
        else if (!memcmp(mode, "fix\n", 4)) report.live = CSI_FIXED;
        else ss_fail(0x907);
    }
    if (!vision_is_csi(report.live)) {
        refs = malloc(sizeof(*refs));
        if (!refs || !load_input("/input/refs", refs, sizeof(*refs)) ||
            !memcmp(refs->tensor[0], refs->tensor[1], VISION_BYTES)) ss_fail(0x904);
    }
    const uint64_t deadline = ss_now_us() + 10000000;
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_now_us() > deadline) ss_fail(0x905);
        ss_progress();
        vTaskDelay(1);
    }
    report.gpu = gpu_open();
    if (report.gpu == 1) {
        xTaskNotifyGive(camera);
        await(READY, 10);
        if (report.warmed == 2 && report.vision == 1) {
            struct ss_pool_usage usage;
            ss_pool_usage(&usage);
            report.ledger = usage.ledger_bytes;
            report.heap = usage.heap_bytes;
            report.c_heap = usage.c_heap_bytes;
            ss_activity_begin();
            const uint64_t start = ss_now_us() + 10000;
            atomic_store_explicit(&epoch_us, start, memory_order_release);
            xTaskNotifyGive(controller);
            xTaskNotifyGive(camera);
            report.gpu = gpu_run(start * 24, start * 24 + FRAMES * PERIOD, &report.progress);
            await(CAMERA_DONE | CONTROL_DONE, report.gpu == 1 ? 5 : 65);
            report.throttled = ss_throttled();
            ss_activity_end(report.gpu == 1 && report.adc == 1 && !report.failed);
        }
    }
    report.gpu_closed = gpu_close();
    free(refs);
    ss_finish(&report, sizeof(report));
}

void platform_puts(const char *text) { (void)text; ss_fail(0x906); }
