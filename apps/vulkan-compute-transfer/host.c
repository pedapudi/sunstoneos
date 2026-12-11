/* SPDX-License-Identifier: MIT */
#include "workload.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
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

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s ICD.so transform.comp.spv\n", argv[0]);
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
    struct compute_transfer_result result;
    compute_transfer_run(gipa, shader, shader_bytes, &result);
    free(shader);
    printf("%s: vk_result=%d line=%u submitted=%u fences=%u compute_differences=%u transfer_differences=%u\n",
           result.device, result.vk_result, result.failure_line, result.submissions, result.fences,
           result.compute_differences, result.transfer_differences);
    return result.vk_result || result.fences != 2 || result.compute_differences || result.transfer_differences;
}
