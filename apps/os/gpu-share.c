/* Admission of each declared GPU peer. */
#include "gpu-share.h"
#include "os.h"
#include "a733_rt_partition.h"
#include <string.h>
int os_gpu_share_admit(const struct ss_gpu_share *share,const char *owner_name,unsigned owner_priority,
    const struct ss_grant *grant,struct ss_grant *peer)
{
    if (!share || !owner_name || !grant || !peer || !share->name || !share->main || !share->program ||
        !grant->worker_cores || (grant->worker_cores&~255u) || grant->main_core>=8 ||
        (grant->worker_cores&~os_worker_cores(grant->main_core)) || !(grant->devices&SS_DEVICE_GPU) ||
        share->stack_bytes<1024u || share->stack_bytes%16u ||
        !share->priority || share->priority>owner_priority || !share->name[0] || !strcmp(share->name,owner_name)) return 0;
    /* The peer's name is [a-z0-9-], as a registered application's is. */
    for (const char *c=share->name;*c;++c)
        if (!((*c>='a'&&*c<='z')||(*c>='0'&&*c<='9')||*c=='-')) return 0;
    const uint32_t non_rt = grant->worker_cores & ~a733_rt_effective_rt_mask();
    const unsigned core=os_preferred_worker(non_rt ? non_rt : grant->worker_cores);
    if (core>=8) return 0;
    *peer=*grant; peer->devices=SS_DEVICE_GPU; peer->worker_cores=0; peer->npu_core=SS_NPU_CORE_NONE;
    peer->capture_frames=0; peer->main_core=core;
    return 1;
}
