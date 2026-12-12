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

enum { COMPUTE_FILTER_JOBS = 8, COMPUTE_FILTER_ROUNDS = 5 };
enum compute_filter_mode {
    COMPUTE_FILTER_BATCHED, COMPUTE_FILTER_DISPATCH_COMPARE,
    COMPUTE_FILTER_LOCALITY_FULL, COMPUTE_FILTER_LOCALITY_SHORT, COMPUTE_FILTER_FRAMING_COMPARE
};

static inline unsigned compute_filter_cohorts(enum compute_filter_mode mode)
{
    return mode == COMPUTE_FILTER_DISPATCH_COMPARE || mode == COMPUTE_FILTER_FRAMING_COMPARE ? 2 : 1;
}
#define COMPUTE_FILTER_MACS_PER_JOB UINT32_C(1048576)
#define COMPUTE_FILTER_WORDS_PER_JOB UINT32_C(32768)

enum { COMPUTE_FP16_LANES = 4096, COMPUTE_FP16_ROUNDS = 5 };
#define COMPUTE_FP16_HALFS_PER_JOB (COMPUTE_FP16_LANES * UINT32_C(8))
#define COMPUTE_FP16_MACS_PER_JOB (COMPUTE_FP16_LANES * UINT32_C(96))

struct compute_filter_result {
    struct compute_transfer_result common;
    uint32_t jobs; /* Processed images. Version 3 submits eight images in one firmware task; version 4 runs FP16 rounds. */
    uint32_t checked_words;
    uint64_t submit_us;
    uint64_t elapsed_us;
    uint64_t kicks;
};

void compute_transfer_run(PFN_vkGetInstanceProcAddr gipa, const uint32_t *code,
                          size_t bytes, struct compute_transfer_result *out);
/* A comparison writes the ordinary batch followed by the alternate recording or submission. */
void compute_filter_run(PFN_vkGetInstanceProcAddr gipa, const uint32_t *code,
                        size_t bytes, enum compute_filter_mode mode,
                        uint64_t (*now_us)(void), uint64_t (*read_kicks)(void),
                        struct compute_filter_result *out);
void compute_fp16_run(PFN_vkGetInstanceProcAddr gipa, const uint32_t *code,
                      size_t bytes, uint64_t (*now_us)(void), uint64_t (*read_kicks)(void),
                      struct compute_filter_result *out);

#endif
