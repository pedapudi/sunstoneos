#include "control.h"
#include "sunstone_adc.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "sunstone_rt.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    CONTROL_CORE = 4, CONTROL_PRIORITY = 5, GPIO_PIN = 36,
    ADC_CHANNELS = 1u, ADC_SOURCE_OHMS = 10100u, /* conservative for the board selection dividers */
    COUNTER_PER_US = 24u, CAMERA_WAIT_US = 20000u,
    CAMERA_NOT_READY = -4, CAMERA_RELEASE_FAILED = -5
};
const struct ss_rt_cores ss_rt_cores = {.mask = SS_CORE(CONTROL_CORE)};

#define PHASE_TICKS ((uint64_t)CONTROL_PERIODS * CONTROL_PERIOD_US * COUNTER_PER_US)
#define CAMERA_TIMEOUT_US UINT64_C(100000000)
#define CLOCK_READY_US 2000000u
static struct control_result *result;
static StaticTask_t control_tcb;
SS_LINKED_TASKS(controller, control_tcb);
static StackType_t control_stack[1024];
static TaskHandle_t controller, receiver;
static atomic_uint requested, completed;

static uint64_t now_us(void)
{
    return ss_counter_ticks() / COUNTER_PER_US;
}

static void sample_phase(struct control_phase *phase)
{
    const uint64_t start = phase->began;
    for (unsigned i = 0; i < CONTROL_PERIODS; ++i) {
        const uint64_t due = start + (uint64_t)i * CONTROL_PERIOD_US * COUNTER_PER_US;
        const uint64_t deadline = due + CONTROL_PERIOD_US * COUNTER_PER_US;
        uint64_t woke;
        while ((woke = ss_counter_ticks()) < due)
            ss_wait_until(due / COUNTER_PER_US);
        if (woke >= deadline) {
            /* Skip all releases whose deadline has passed. Do not catch up by
             * sending obsolete outputs back to back. */
            const uint64_t next = (woke - start) / (CONTROL_PERIOD_US * COUNTER_PER_US);
            if (next >= CONTROL_PERIODS) break;
            i = (unsigned)next - 1;
            continue;
        }

        struct control_sample *sample = &phase->sample[i];
        sample->wake = (uint32_t)(woke - start);
        uint16_t code[SS_ADC_CHANNELS];
        const int read = ss_adc_read(ADC_CHANNELS, code);
        const uint64_t sampled = ss_counter_ticks();
        sample->sampled = (uint32_t)(sampled - start);
        if (read != 1 || code[0] > 4095) {
            sample->status = CONTROL_ADC_FAILED;
            continue;
        }

        sample->code = code[0];
        /* Alternate polarity so a fixed divider still produces a visible
         * waveform. The code selects the polarity of that period's output. */
        const unsigned level = (code[0] >= 2048) ^ (i & 1u);
        sample->level = (uint8_t)level;
        if (sampled >= deadline) {
            sample->status = CONTROL_LATE_SAMPLE;
            continue;
        }
        const int written = ss_gpio_write(GPIO_PIN, level);
        sample->written = (uint32_t)(ss_counter_ticks() - start);
        if (written != 1) {
            sample->status = CONTROL_WRITE_FAILED;
            continue;
        }
        unsigned readback;
        sample->status = ss_gpio_read(GPIO_PIN, &readback) == 1 && readback == level ?
            CONTROL_OK : CONTROL_READBACK_FAILED;
    }
}

static void control_task(void *argument)
{
    const unsigned phases = (unsigned)(uintptr_t)argument;
    for (unsigned i = 0; i < phases; ++i) {
        while (atomic_load_explicit(&requested, memory_order_acquire) <= i)
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        /* A missing camera leaves its phase unstarted. */
        if (result->phase[i].began) sample_phase(&result->phase[i]);
        atomic_store_explicit(&completed, i + 1, memory_order_release);
        xTaskNotifyGive(receiver);
    }
    for (;;) vTaskSuspend(NULL);
}

static void start_phase(unsigned i, uint64_t began)
{
    result->phase[i].began = began;
    atomic_store_explicit(&requested, i + 1, memory_order_release);
    xTaskNotifyGive(controller);
}

static void join_phase(unsigned i)
{
    const uint64_t end = now_us() + CONTROL_PERIODS * CONTROL_PERIOD_US + 1000000u;
    while (atomic_load_explicit(&completed, memory_order_acquire) <= i) {
        if (now_us() >= end) ss_fail(8);
        ss_progress();
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
    }
}

static int prime_camera(void)
{
    const struct ss_usb_camera_mode mode = {SS_USB_FRAME_MJPEG, 1920, 1080, 30};
    struct ss_usb_camera_mode chosen;
    if (ss_usb_camera_select(&mode, &chosen) != 1) return -1;
    const uint64_t until = now_us() + CAMERA_TIMEOUT_US;
    while (now_us() < until) {
        struct ss_usb_camera_frame frame;
        const int got = ss_usb_camera_acquire(&frame);
        if (got == 1) return ss_usb_camera_release(frame.token) == 1 ? 1 : CAMERA_RELEASE_FAILED;
        if (got == -1 || got == SS_USB_HOST_FAILED) return got;
        ss_progress();
        ss_usb_wait(CAMERA_WAIT_US);
    }
    return CAMERA_NOT_READY;
}

static void record_frame(const struct ss_usb_camera_frame *frame, uint64_t acquired)
{
    if (result->frames == CONTROL_MAX_FRAMES) {
        ++result->extra_frames;
        return;
    }
    struct control_frame *record = &result->frame[result->frames++];
    *record = (struct control_frame){acquired, frame->sequence, (uint32_t)frame->bytes, 0};
    if (frame->format != SS_USB_FRAME_MJPEG || frame->width != 1920 || frame->height != 1080 ||
        frame->bytes < 4 || frame->bytes > CONTROL_JPEG_BYTES) return;

    size_t total = 0;
    uint8_t first[2] = {0};
    for (size_t i = 0; i < frame->slice_count; ++i) {
        const struct ss_usb_frame_slice *slice = &frame->slices[i];
        if (slice->bytes > frame->bytes - total) return;
        for (size_t j = 0; j < slice->bytes && total + j < sizeof(first); ++j)
            first[total + j] = slice->data[j];
        if (!result->jpeg_bytes && slice->bytes)
            memcpy(result->jpeg + total, slice->data, slice->bytes);
        total += slice->bytes;
    }
    if (total != frame->bytes || first[0] != 0xff || first[1] != 0xd8) return;
    record->valid = 1;
    if (!result->jpeg_bytes) result->jpeg_bytes = (uint32_t)total;
}

static void camera_phase(uint64_t end)
{
    while (ss_counter_ticks() < end) {
        struct ss_usb_camera_frame frame;
        const int got = ss_usb_camera_acquire(&frame);
        if (got == 1) {
            const uint64_t acquired = ss_counter_ticks();
            if (acquired >= result->phase[1].began && acquired < end) record_frame(&frame, acquired);
            if (ss_usb_camera_release(frame.token) != 1) {
                result->camera_status = CAMERA_RELEASE_FAILED;
                break;
            }
        } else if (got < 0) {
            result->camera_status = got;
            break;
        } else {
            ss_usb_wait(CAMERA_WAIT_US);
        }
        ss_progress();
    }
}

void usb_webcam_control_if_requested(void)
{
    const int fd = ss_file_open("/input/control", SS_FILE_READ);
    if (fd < 0) return;
    char mode[8];
    const long bytes = ss_file_read(fd, 0, mode, sizeof(mode));
    (void)ss_file_close(fd);
    const int camera = bytes == 7 && !memcmp(mode, "camera\n", 7);
    if (!camera && (bytes != 5 || memcmp(mode, "idle\n", 5))) ss_fail(9);

    result = calloc(1, sizeof(*result));
    if (!result) ss_fail(7);
    result->magic = CONTROL_MAGIC;
    result->camera_requested = (uint32_t)camera;

    /* Match the video-decoder fixture's two-second bound for settling at the
     * admitted CPU operating points before comparing timing windows. */
    const uint64_t clock_deadline = now_us() + CLOCK_READY_US;
    while (ss_clock_ready() != 1 || ss_throttled()) {
        if (now_us() >= clock_deadline) ss_fail(11);
        ss_progress();
        vTaskDelay(1);
    }
    result->adc_open = ss_adc_open(ADC_CHANNELS, ADC_SOURCE_OHMS);
    if (result->adc_open == 1) {
        const struct ss_gpio_config out = {SS_GPIO_OUTPUT, SS_GPIO_PULL_NONE, 1, 0, 0, 0};
        result->gpio_open = ss_gpio_open(GPIO_PIN, &out);
    }
    if (result->gpio_open == 1) {
        receiver = xTaskGetCurrentTaskHandle();
        controller = ss_task_create_static_affinity_set(control_task, "camera-control",
            sizeof(control_stack) / sizeof(control_stack[0]), (void *)(uintptr_t)(1 + camera),
            CONTROL_PRIORITY, control_stack, &control_tcb, ss_rt_cores.mask);
        if (!controller) ss_fail(10);

        start_phase(0, (now_us() + CONTROL_PERIOD_US) * COUNTER_PER_US);
        join_phase(0);
        if (camera) {
            result->camera_status = prime_camera();
            const uint64_t began = result->camera_status == 1 ? (now_us() + CONTROL_PERIOD_US) * COUNTER_PER_US : 0;
            start_phase(1, began);
            if (began) camera_phase(began + PHASE_TICKS);
            join_phase(1);
        }
        result->gpio_close = ss_gpio_close(GPIO_PIN);
    }
    if (result->adc_open == 1) result->adc_close = ss_adc_close();
    ss_finish(result, offsetof(struct control_result, jpeg) + result->jpeg_bytes);
}
