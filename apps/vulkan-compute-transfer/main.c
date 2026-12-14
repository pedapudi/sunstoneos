/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "sunstone_app.h"
#include "sunstone_gpu_vulkan.h"
#include "workload.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <vulkan/vk_icd.h>

static struct compute_transfer_result result;
static struct compute_filter_result filter[2];

static uint64_t now_us(void)
{
    return ss_counter_ticks() / 24;
}

static uint64_t read_kicks(void)
{
    const struct ss_gpu_vk_request req = {.op = SS_GPU_VK_QUERY};
    struct ss_gpu_vk_reply reply;
    return ss_gpu_vk_call(&req, &reply) == SS_GPU_VK_OK ? reply.dispatch_kicks : UINT64_MAX;
}

void vulkan_compute_transfer_init(void);
void vulkan_compute_transfer_main(void);

void vulkan_compute_transfer_init(void)
{
    ss_main_task(2, 2u << 20, SS_CORE(6));
}

/* The largest result is a comparison's two filter records; the OS's fixed record holds 48 bytes. */
const uint32_t ss_result_bytes = sizeof(filter);

/* Read the whole file at path into heap memory: its size, or a negated errno value (-ENOENT when it is absent). */
static long load(const char *path, void **base)
{
    uint64_t size = 0;
    int directory = 0;
    const int rc = ss_file_stat(path, &size, &directory);
    if (rc) return rc;
    if (directory || !size || !(*base = malloc((size_t)size))) return -1;
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) return fd;
    const long got = ss_file_read(fd, 0, *base, (size_t)size);
    (void)ss_file_close(fd);
    return got == (long)size || got < 0 ? got : -1;
}

void vulkan_compute_transfer_main(void)
{
    /* The SPIR-V shader, and an optional four-byte mode selector (fp16, fir1 to fir5) that selects a filter run. */
    void *shader = NULL, *selector = NULL;
    if (ss_storage_files(1, 512) < 0) ss_fail(1);
    const long bytes = load("/input/shader.spv", &shader);
    const long mode_bytes = load("/input/mode", &selector);
    if (ss_main_core() != 6 || bytes < 20 || (bytes & 3) || (mode_bytes < 0 && mode_bytes != -ENOENT))
        ss_fail(1);
    if (setenv("PVR_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 1)) ss_fail(2);
    if (mode_bytes > 0) {
        const char *mode_label = selector;
        const int is_fp16 = mode_bytes == 4 && !memcmp(mode_label, "fp16", 4);
        const int is_fir = mode_bytes == 4 && !memcmp(mode_label, "fir", 3) &&
            mode_label[3] >= '1' && mode_label[3] <= '5';
        if (!is_fp16 && !is_fir) ss_fail(3);
        while (!ss_clock_ready() || ss_throttled()) {
            if (ss_stop_requested()) ss_fail(4);
            ss_progress();
            ss_wait_until(now_us() + 1000);
        }
        if (is_fp16) {
            compute_fp16_run(vk_icdGetInstanceProcAddr, shader, (size_t)bytes, now_us, read_kicks, filter);
            ss_finish(filter, sizeof(*filter));
        }
        const enum compute_filter_mode mode = mode_label[3] - '1';
        compute_filter_run(vk_icdGetInstanceProcAddr, shader, (size_t)bytes, mode, now_us, read_kicks, filter);
        ss_finish(filter, sizeof(*filter) * compute_filter_cohorts(mode));
    }
    compute_transfer_run(vk_icdGetInstanceProcAddr, shader, (size_t)bytes, &result);
    ss_finish(&result, sizeof(result));
}
