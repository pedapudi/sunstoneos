#ifndef SUNSTONE_OS_GPU_SHARE_H
#define SUNSTONE_OS_GPU_SHARE_H
#include "sunstone_app.h"
/* Pure admission: no task creation or device access. owner_name and owner_priority are the main task's. */
int os_gpu_share_admit(const struct ss_gpu_share *,const char *owner_name,unsigned owner_priority,
                       uint32_t main_affinity,uint32_t worker_cores,uint32_t *peer_core);
#endif
