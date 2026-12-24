#ifndef VENC_CHECK_CLIENT_H
#define VENC_CHECK_CLIENT_H
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_video_encode.h"
#include "frame.h"
#include "record.h"
#include <string.h>

static int wait_for_clock(uint64_t out[2], uint64_t *ticks)
{
    const uint64_t began = ss_counter_ticks();
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_counter_ticks() - began > UINT64_C(48000000)) break; /* 2 s at 24 MHz */
        ss_progress();
        vTaskDelay(1);
    }
    *ticks = ss_counter_ticks() - began;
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
    return ss_clock_ready() == 1 && !ss_throttled();
}
/* Memory the CPU writes and reads and the encoder service reads or writes; null when none is free. */
static uint8_t *memory(size_t bytes)
{
    void *base = NULL;
    return ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &base) == SS_MEMORY_OK ? base : NULL;
}

static int reap_picture(struct ss_video_encode_done *done)
{
    int r;
    while ((r = ss_video_encode_reap(done)) == 0) {
        ss_progress();
        ss_video_encode_wait(100000);
    }
    return r;
}

/* Close clears an immediate submission refusal. Save it first and report
 * any shutdown fault in preference to it. */
static int close_encoder(uint32_t *step, uint32_t *value)
{
    (void)ss_video_encode_fault(step, value);
    const int r = ss_video_encode_close();
    uint32_t fault_step, fault_value;
    if ((r != 1 || !*step) && ss_video_encode_fault(&fault_step, &fault_value) == 1) {
        *step = fault_step;
        *value = fault_value;
    }
    return r;
}
#endif
