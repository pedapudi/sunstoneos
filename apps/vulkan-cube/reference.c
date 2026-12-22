/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "cube.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static FILE *frames;

uint64_t cube_now_us(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) exit(1);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

void cube_pixels(unsigned frame, struct cube_frame *r, const unsigned char *bgra, size_t pitch)
{
    (void)frame; (void)r;
    for (unsigned y = 0; y < CUBE_SIZE; ++y)
        if (fwrite(bgra + pitch * y, 4, CUBE_SIZE, frames) != CUBE_SIZE) exit(1);
}

static void *load(const char *path, size_t *bytes)
{
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END)) exit(1);
    long n = ftell(f);
    if (n <= 0 || fseek(f, 0, SEEK_SET)) exit(1);
    void *p = malloc((size_t)n);
    if (!p || fread(p, 1, (size_t)n, f) != (size_t)n || fclose(f)) exit(1);
    *bytes = (size_t)n;
    return p;
}

int main(int argc, char **argv)
{
    if (argc != 6) {
        fprintf(stderr, "usage: reference LLVMPipe-ICD.so VERT.spv FRAG.spv MATRICES.bin OUTPUT.bgra\n");
        return 2;
    }
    void *icd = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!icd) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
    if (!gipa) return 1;
    struct cube_scene scene = {.queues = 1, .rotations = 1};
    for (unsigned i = 0; i < 2; ++i) scene.shaders[i] = load(argv[i + 2], &scene.shader_bytes[i]);
    size_t bytes;
    scene.matrix = load(argv[4], &bytes);
    if (bytes != CUBE_FRAMES * sizeof(*scene.matrix)) return 1;
    frames = fopen(argv[5], "wb");
    if (!frames) return 1;
    struct cube_result result;
    cube_run(gipa, &scene, &result);
    int ok = !fclose(frames) && !result.failure_line && result.frames == CUBE_FRAMES &&
        strstr(result.device, "llvmpipe") != NULL;
    printf("device %s, driver %u, frames %u, pipeline %u us, VkResult %d at line %u\n",
           result.device, result.driver_version, result.frames, result.compile_us, result.vk_result, result.failure_line);
    free((void *)scene.shaders[0]); free((void *)scene.shaders[1]); free((void *)scene.matrix);
    dlclose(icd);
    return ok ? 0 : 1;
}
