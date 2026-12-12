/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "sunstone_app.h"
#include "sunstone_gpu_vulkan.h"
#include "workload.h"
#include <stdlib.h>
#include <string.h>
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
void vulkan_compute_transfer_main(const struct ss_grant *);

void vulkan_compute_transfer_init(void)
{
    ss_main_task(2, 2u << 20, SS_CORE(6));
}

void vulkan_compute_transfer_main(const struct ss_grant *grant)
{
    const struct ss_span *shader = grant->regions;
    if (grant->main_core != 6 || !(grant->devices & SS_DEVICE_GPU) ||
        (grant->region_count != 1 && grant->region_count != 2) ||
        shader->bytes < 20 || (shader->bytes & 3) || ((uintptr_t)shader->base & 3))
        ss_fail(1);
    if (setenv("PVR_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 1)) ss_fail(2);
    if (grant->region_count == 2) {
        const char *mode_label = shader[1].base;
        const int is_fp16 = shader[1].bytes == 4 && !memcmp(mode_label, "fp16", 4);
        const int is_fir = shader[1].bytes == 4 && !memcmp(mode_label, "fir", 3) &&
            mode_label[3] >= '1' && mode_label[3] <= '5';
        if (!is_fp16 && !is_fir) ss_fail(3);
        while (!ss_clock_ready() || ss_throttled()) {
            if (ss_live() < 0 || now_us() >= grant->finish_by_us) ss_fail(4);
            ss_progress();
            ss_wait_until(now_us() + 1000);
        }
        if (is_fp16) {
            compute_fp16_run(vk_icdGetInstanceProcAddr, shader->base, shader->bytes, now_us, read_kicks, filter);
            ss_finish(filter, sizeof(*filter));
        }
        const enum compute_filter_mode mode = mode_label[3] - '1';
        compute_filter_run(vk_icdGetInstanceProcAddr, shader->base, shader->bytes, mode, now_us, read_kicks, filter);
        ss_finish(filter, sizeof(*filter) * compute_filter_cohorts(mode));
    }
    compute_transfer_run(vk_icdGetInstanceProcAddr, shader->base, shader->bytes, &result);
    ss_finish(&result, sizeof(result));
}
