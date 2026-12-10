/* Record the PowerVR kernel-interface calls of a Vulkan program that runs
 * on Mesa's PowerVR DRM shim, for replay on the board
 * (docs/designs/gpu-graphics.md, first milestone).
 *
 * Load it before the shim: LD_PRELOAD="record.so libpowervr_noop_drm_shim.so".
 * It forwards every ioctl to the shim and appends one line per PowerVR call
 * to $GPU_RECORD_DIR/calls.txt:
 *
 *   <nr> <result> <argument bytes in hex>
 *
 * After CREATE_CONTEXT it adds a line "state <hex>" with the static context
 * state. For SUBMIT_JOBS it adds one line "job <drm_pvr_job hex> <stream hex>"
 * per job and "sync <drm_pvr_sync_op hex>" per sync operation, then writes
 * the contents of every buffer object as snapshot-<n>/bo-<handle>.bin, where
 * n counts the submissions. Buffer contents are read through the shim's own
 * mmap, so the snapshot holds exactly what the GPU would read.
 *
 * The shim creates no VM context, context, free list or HWRT dataset and
 * returns handle 0 for each. The recorder gives every such object a distinct
 * nonzero handle, as the kernel does, before the line is written; the shim
 * ignores handles, and Mesa passes them back in later calls, so the recording
 * names the free lists of each HWRT dataset and the context and dataset of
 * each job. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "drm-uapi/drm.h"
#include "drm-uapi/pvr_drm.h"

#define MAX_BOS 4096
static struct { uint32_t handle; uint64_t size; } bos[MAX_BOS];
static unsigned bo_count, submissions;
static FILE *out;
static int (*next_ioctl)(int, unsigned long, ...);

static void fail(const char *what)
{
    fprintf(stderr, "record: %s\n", what);
    abort();
}

static void hex(const void *p, size_t n)
{
    const unsigned char *b = p;
    for (size_t i = 0; i < n; ++i) fprintf(out, "%02x", b[i]);
}

static void open_output(void)
{
    if (out) return;
    const char *dir = getenv("GPU_RECORD_DIR");
    if (!dir) fail("GPU_RECORD_DIR is unset");
    char path[4096];
    snprintf(path, sizeof path, "%s/calls.txt", dir);
    if (!(out = fopen(path, "w"))) fail("cannot open calls.txt");
}

static void snapshot(int fd)
{
    char path[4096];
    const char *dir = getenv("GPU_RECORD_DIR");
    snprintf(path, sizeof path, "%s/snapshot-%u", dir, submissions);
    if (mkdir(path, 0755) && errno != EEXIST) fail("cannot create snapshot directory");
    for (unsigned i = 0; i < bo_count; ++i) {
        struct drm_pvr_ioctl_get_bo_mmap_offset_args a = {.handle = bos[i].handle};
        if (next_ioctl(fd, DRM_IOCTL_PVR_GET_BO_MMAP_OFFSET, &a)) fail("mmap offset");
        void *p = mmap(NULL, bos[i].size, PROT_READ, MAP_SHARED, fd, (off_t)a.offset);
        if (p == MAP_FAILED) fail("mmap");
        snprintf(path, sizeof path, "%s/snapshot-%u/bo-%u.bin", dir, submissions, bos[i].handle);
        FILE *f = fopen(path, "wb");
        if (!f || fwrite(p, 1, bos[i].size, f) != bos[i].size || fclose(f)) fail("snapshot write");
        munmap(p, bos[i].size);
    }
}

int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (!next_ioctl && !(next_ioctl = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl")))
        fail("no next ioctl");
    unsigned nr = _IOC_NR(request), type = _IOC_TYPE(request), size = _IOC_SIZE(request);
    int pvr = type == DRM_IOCTL_BASE && nr >= DRM_COMMAND_BASE && nr <= DRM_COMMAND_BASE + 0x0d;
    if (pvr && nr == DRM_COMMAND_BASE + 0x0d) {
        open_output();
        snapshot(fd);
    }
    int result = next_ioctl(fd, request, arg);
    if (!pvr) {
        /* A closed buffer object leaves the snapshot list. */
        if (!result && type == DRM_IOCTL_BASE && nr == _IOC_NR(DRM_IOCTL_GEM_CLOSE)) {
            const struct drm_gem_close *c = arg;
            for (unsigned i = 0; i < bo_count; ++i)
                if (bos[i].handle == c->handle) { bos[i] = bos[--bo_count]; break; }
        }
        return result;
    }
    open_output();
    nr -= DRM_COMMAND_BASE;
    if (!result) {
        static uint32_t next_handle;
        uint32_t *handle = nr == 0x03 ? &((struct drm_pvr_ioctl_create_vm_context_args *)arg)->handle :
            nr == 0x07 ? &((struct drm_pvr_ioctl_create_context_args *)arg)->handle :
            nr == 0x09 ? &((struct drm_pvr_ioctl_create_free_list_args *)arg)->handle :
            nr == 0x0b ? &((struct drm_pvr_ioctl_create_hwrt_dataset_args *)arg)->handle : NULL;
        if (handle) *handle = ++next_handle;
    }
    fprintf(out, "%u %d ", nr, result);
    hex(arg, size);
    fputc('\n', out);
    if (result) { fflush(out); return result; }
    if (nr == 0x01) {
        const struct drm_pvr_ioctl_create_bo_args *a = arg;
        if (bo_count == MAX_BOS) fail("too many buffer objects");
        bos[bo_count].handle = a->handle;
        bos[bo_count++].size = a->size;
    } else if (nr == 0x07) {
        const struct drm_pvr_ioctl_create_context_args *a = arg;
        fputs("state ", out);
        hex((const void *)(uintptr_t)a->static_context_state, a->static_context_state_len);
        fputc('\n', out);
    } else if (nr == 0x0d) {
        const struct drm_pvr_ioctl_submit_jobs_args *a = arg;
        const unsigned char *jobs = (const unsigned char *)(uintptr_t)a->jobs.array;
        for (unsigned j = 0; j < a->jobs.count; ++j) {
            const struct drm_pvr_job *job = (const void *)(jobs + (size_t)j * a->jobs.stride);
            fputs("job ", out);
            hex(job, a->jobs.stride);
            fputc(' ', out);
            hex((const void *)(uintptr_t)job->cmd_stream, job->cmd_stream_len);
            fputc('\n', out);
            const unsigned char *ops = (const unsigned char *)(uintptr_t)job->sync_ops.array;
            for (unsigned s = 0; s < job->sync_ops.count; ++s) {
                fputs("sync ", out);
                hex(ops + (size_t)s * job->sync_ops.stride, job->sync_ops.stride);
                fputc('\n', out);
            }
        }
        ++submissions;
    }
    fflush(out);
    return result;
}
