/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_VULKAN_COMPUTE_TRANSFER_WORKLOAD_H
#define SUNSTONE_VULKAN_COMPUTE_TRANSFER_WORKLOAD_H

#include <vulkan/vulkan.h>

#define COMPUTE_TRANSFER_MAGIC UINT32_C(0x52544356)

struct compute_transfer_result {
    uint32_t magic;
    uint32_t version;
    int32_t vk_result;
    uint32_t failure_line;
    uint32_t submissions;
    uint32_t fences;
    uint32_t compute_differences;
    uint32_t transfer_differences;
    char device[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
};

void compute_transfer_run(PFN_vkGetInstanceProcAddr gipa, const uint32_t *code,
                          size_t bytes, struct compute_transfer_result *out);

#endif
