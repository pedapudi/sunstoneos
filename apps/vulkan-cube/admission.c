/* SPDX-License-Identifier: MIT */
#include "admission.h"
#include "sunstone_gpu_vulkan.h"

static struct cube_admission *armed;

void cube_measure_admission(struct cube_admission *sample)
{
    armed = sample;
}

/* ss_gpu_vk_call checks the owner task before admission. During a draw
 * pair only RENDER uses this path. Capture its first admission even if
 * Mesa defers the timeline waiter until the second submit. */
int __real_os_gpu_vulkan_admit(void);
int __wrap_os_gpu_vulkan_admit(void);
int __wrap_os_gpu_vulkan_admit(void)
{
    struct cube_admission *t = armed;
    if (!t) return __real_os_gpu_vulkan_admit();
    armed = NULL;
    ss_thermal_status(&t->entering);
    int status = __real_os_gpu_vulkan_admit();
    if (status == SS_GPU_VK_OK) ss_thermal_status(&t->admitted);
    return status;
}
