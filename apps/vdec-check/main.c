/* Decode a JPEG stream and return the first frame's register record
 * with the request and engine timings for each verified frame. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_video_decode.h"
#include "fixture.h"
#include "record.h"
#include <errno.h>
#include <string.h>

void vdec_check_main(void);
void vdec_check_init(void);

/* The bound on the clock owner's requests: its three transitions take well under a second (the recognizer's one-second bound). */
#define VD_CHECK_CLOCK_TICKS UINT64_C(48000000) /* 2 s at 24 MHz */

#define VD_CHECK_MAGIC UINT32_C(0x4b434456) /* "VDCK" */
/* The fixture's active YU12 bytes: the Y plane, then Cb and Cr at half the width and height. */
#define VD_CHECK_PIXELS (VDEC_CHECK_FIXTURE_WIDTH * VDEC_CHECK_FIXTURE_HEIGHT + \
    2u * ((VDEC_CHECK_FIXTURE_WIDTH + 1u) / 2u) * ((VDEC_CHECK_FIXTURE_HEIGHT + 1u) / 2u))
/* The output memory's bytes before the decode, so that a byte the service did not write shows. */
#define VD_CHECK_UNWRITTEN 0x5au
#define VD_CHECK_FRAMES 64u
enum {VD_CHECK_DECODED = 1, VD_CHECK_REFUSED = 2, VD_CHECK_CLOSE_FAILED = 3, VD_CHECK_DECODE_FAILED = 4,
      VD_CHECK_NO_MEMORY = 5};
struct video_decode_check_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, decode_result;
    /* clock_ready: 1 when the clock owner had finished and the thermal policy was not throttling before the open, 0
     * when the bound passed first. clock: the parsed ss_clock_info line, packed as cpu_l_mhz | cpu_b_mhz << 16 |
     * core << 32 | transitions << 40, then cpu_l_mv | cpu_b_mv << 16 | dsu_mhz << 32. clock_ticks: the wait. */
    uint32_t clock_ready, frames;
    uint64_t clock[2], clock_ticks;
    struct ss_video_decode_done done;
    struct vdec_check_record info;
    uint8_t pixels[VD_CHECK_PIXELS];
    struct {uint32_t request_ticks, engine_ticks;} timing[VD_CHECK_FRAMES];
};
/* The result, with the first frame's pixels, is larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct video_decode_check_result);

static void clock_words(uint64_t out[2])
{
    char line[192];
    unsigned long v[7] = {0};
    static const char *const keys[] = {"cpu_l_mhz=", "cpu_b_mhz=", "cpu_l_mv=", "cpu_b_mv=", "transitions=",
                                       "dsu_mhz=", "core="};
    if (ss_clock_info(line, sizeof(line)) > 0)
        for (unsigned i = 0; i < 7; ++i) {
            const char *at = strstr(line, keys[i]);
            if (!at) continue;
            unsigned long x = 0;
            for (at += strlen(keys[i]); *at >= '0' && *at <= '9'; ++at) x = x * 10 + (unsigned long)(*at - '0');
            v[i] = x;
        }
    out[0] = v[0] | v[1] << 16 | (uint64_t)v[6] << 32 | (uint64_t)v[4] << 40;
    out[1] = v[2] | v[3] << 16 | (uint64_t)v[5] << 32;
}
/* Memory the CPU writes and reads and the decoder service reads or writes; null when none is free. */
static uint8_t *memory(size_t bytes)
{
    void *base = NULL;
    return ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &base) == SS_MEMORY_OK ? base : NULL;
}

/* Frame 32 from the 1080p webcam capture. The digest covers the packed
 * YU12 planes from board replay 1797920665544171161-e695ac3f. */
#define CAMERA_BYTES 133587u
#define CAMERA_PIXELS (1920u * 1080u * 3u / 2u)
static const uint8_t camera_sha256[32] = {
    0x7f,0x77,0x2b,0xf1,0x29,0x94,0x52,0x33,0x79,0x2a,0x5a,0x62,0xc3,0x71,0x94,0xe5,
    0xa0,0x60,0x19,0x1f,0x29,0x07,0x5b,0xc4,0x28,0x57,0x7b,0x86,0x4c,0x85,0x87,0xaf
};

void vdec_check_init(void)
{
    ss_main_task(2, 65536, SS_CORE(2));
}
void vdec_check_main(void)
{
    static struct video_decode_check_result result;
    result.magic = VD_CHECK_MAGIC;
    uint64_t size;
    int status = ss_file_stat("/input/jpeg", &size, NULL);
    if (status != -ENOENT && (status || size != CAMERA_BYTES)) ss_fail(1);
    const int replay = status == 0;
    const unsigned frames = replay ? 3 : VD_CHECK_FRAMES;
    result.stage = replay ? 4 : 3;
    uint8_t *input = memory(VDEC_CHECK_FIXTURE_BYTES + (replay ? CAMERA_BYTES : 0));
    uint8_t *output = memory(replay ? CAMERA_PIXELS : VD_CHECK_PIXELS);
    if (input) memcpy(input, vdec_check_fixture, VDEC_CHECK_FIXTURE_BYTES);
    if (input && replay) {
        int fd = ss_file_open("/input/jpeg", SS_FILE_READ);
        if (fd < 0) ss_fail(2);
        long n = ss_file_read(fd, 0, input + VDEC_CHECK_FIXTURE_BYTES, CAMERA_BYTES);
        if (ss_file_close(fd) || n != CAMERA_BYTES) ss_fail(3);
    }
    static struct vdec_check_record first;
    unsigned recorded_first = 0;
    const uint64_t began = ss_counter_ticks();
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_counter_ticks() - began > VD_CHECK_CLOCK_TICKS) break;
        ss_progress();
        vTaskDelay(1);
    }
    result.clock_ticks = ss_counter_ticks() - began;
    result.clock_ready = ss_clock_ready() == 1 && !ss_throttled();
    clock_words(result.clock);
    result.open_result = (uint32_t)ss_video_decode_open();
    if ((int)result.open_result == 1) {
        if (input && output) {
            for (unsigned i = 0; i < frames; ++i) {
                const int camera = replay && i == 1;
                const struct ss_video_decode_jpeg job = {(uintptr_t)input, (uintptr_t)output,
                    camera ? VDEC_CHECK_FIXTURE_BYTES : 0, 0, camera ? CAMERA_BYTES : VDEC_CHECK_FIXTURE_BYTES,
                    camera ? CAMERA_PIXELS : VD_CHECK_PIXELS};
                struct ss_video_decode_done done = {0};
                memset(output, VD_CHECK_UNWRITTEN, job.output_bytes);
                ss_progress();
                const uint64_t submitted = ss_counter_ticks();
                const int r = ss_video_decode_jpeg_result_until(&job, &done, submitted / 24 + 250000);
                result.decode_result = (uint32_t)r;
                if (r != 1) break;
                if (done.width != (camera ? 1920u : VDEC_CHECK_FIXTURE_WIDTH) ||
                    done.height != (camera ? 1080u : VDEC_CHECK_FIXTURE_HEIGHT) ||
                    done.output_bytes != job.output_bytes) break;
                if (!i) {
                    result.done = done;
                    memcpy(result.pixels, output, VD_CHECK_PIXELS);
                    recorded_first = vdec_check_record(&first) == 1;
                } else if (camera ? memcmp(done.sha256, camera_sha256, sizeof(camera_sha256)) :
                                    memcmp(output, result.pixels, VD_CHECK_PIXELS)) {
                    result.decode_result = (uint32_t)-1;
                    break;
                }
                if (done.done_ticks < submitted || done.irq_ticks < done.trigger_ticks ||
                    done.done_ticks-submitted > UINT32_MAX || done.irq_ticks-done.trigger_ticks > UINT32_MAX) {
                    result.decode_result = (uint32_t)-1;
                    break;
                }
                result.timing[i].request_ticks = (uint32_t)(done.done_ticks-submitted);
                result.timing[i].engine_ticks = (uint32_t)(done.irq_ticks-done.trigger_ticks);
                ++result.frames;
            }
        }
        result.close_result = (uint32_t)ss_video_decode_close();
        result.status = !input || !output ? VD_CHECK_NO_MEMORY :
            result.frames != frames ? VD_CHECK_DECODE_FAILED :
            (int)result.close_result == 1 ? VD_CHECK_DECODED : VD_CHECK_CLOSE_FAILED;
    } else {
        /* After a fault the close runs the service's one fault close, which keeps the fault and lets the application
         * end normally; after a refusal with no write it returns 1 at once. */
        result.close_result = (uint32_t)ss_video_decode_close();
        result.status = VD_CHECK_REFUSED;
    }
    (void)ss_video_decode_fault(&result.fault_step, &result.fault_value);
    (void)vdec_check_record(&result.info);
    if (recorded_first) result.info.decode = first.decode;
    ss_finish(&result, sizeof(result));
}
