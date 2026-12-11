/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "workload.h"
#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vk_icd.h>

static uint32_t *read_shader(const char *path, size_t *bytes)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 20 || size % sizeof(uint32_t) || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    *bytes = (size_t)size;
    uint32_t *code = malloc(*bytes);
    size_t read_bytes = code ? fread(code, 1, *bytes, f) : 0;
    fclose(f);
    if (read_bytes == *bytes) return code;
    free(code);
    return NULL;
}

static uint64_t now_us(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) abort();
    return (uint64_t)time.tv_sec * 1000000u + (uint64_t)time.tv_nsec / 1000u;
}

int main(int argc, char **argv)
{
    if (argc != 3 && (argc != 4 || strcmp(argv[3], "--filter"))) {
        fprintf(stderr, "usage: %s ICD.so shader.comp.spv [--filter]\n", argv[0]);
        return 2;
    }
    void *icd = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!icd) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate =
        (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
    uint32_t icd_version = 5;
    if (!gipa || !negotiate || negotiate(&icd_version) != VK_SUCCESS) {
        fprintf(stderr, "%s: Vulkan ICD negotiation failed\n", argv[1]);
        return 1;
    }
    size_t shader_bytes;
    uint32_t *shader = read_shader(argv[2], &shader_bytes);
    if (!shader) {
        fprintf(stderr, "%s: cannot read SPIR-V shader\n", argv[2]);
        return 1;
    }
    if (argc == 4) {
        struct compute_filter_result result;
        compute_filter_run(gipa, shader, shader_bytes, now_us, NULL, &result);
        free(shader);
        printf("%s: vk_result=%d line=%u jobs=%u checked=%u differences=%u submit_us=%" PRIu64
               " elapsed_us=%" PRIu64 "\n", result.common.device, result.common.vk_result,
               result.common.failure_line, result.jobs, result.checked_words, result.common.compute_differences,
               result.submit_us, result.elapsed_us);
        return result.common.vk_result || result.jobs != COMPUTE_FILTER_ROUNDS * COMPUTE_FILTER_JOBS ||
               result.checked_words != result.jobs * COMPUTE_FILTER_WORDS_PER_JOB || result.common.compute_differences;
    }
    struct compute_transfer_result result;
    compute_transfer_run(gipa, shader, shader_bytes, &result);
    free(shader);
    printf("%s: vk_result=%d line=%u submitted=%u fences=%u compute_differences=%u transfer_differences=%u\n",
           result.device, result.vk_result, result.failure_line, result.submissions, result.fences,
           result.compute_differences, result.transfer_differences);
    return result.vk_result || result.fences != 2 || result.compute_differences || result.transfer_differences;
}
