/* SPDX-License-Identifier: MIT */
#include "sunstone_app.h"
#include "workload.h"
#include <vulkan/vk_icd.h>

static struct compute_transfer_result result;

void vulkan_compute_transfer_init(void);
void vulkan_compute_transfer_main(const struct ss_grant *);

void vulkan_compute_transfer_init(void)
{
    ss_main_task(2, 2u << 20, SS_CORE(6));
}

void vulkan_compute_transfer_main(const struct ss_grant *grant)
{
    const struct ss_span *shader = grant->regions;
    if (grant->main_core != 6 || !(grant->devices & SS_DEVICE_GPU) || grant->region_count != 1 ||
        shader->bytes < 20 || (shader->bytes & 3) || ((uintptr_t)shader->base & 3))
        ss_fail(1);
    compute_transfer_run(vk_icdGetInstanceProcAddr, shader->base, shader->bytes, &result);
    ss_finish(&result, sizeof(result));
}
