/* Fixed composition of two trusted GPU applications. */
#include "gpu-share.h"
#include "os.h"
#include <string.h>
int os_gpu_share_admit(const struct ss_gpu_share *share,const char *owner_name,unsigned owner_priority,
    const struct ss_grant *grant,struct ss_grant *peer)
{
    if (!share || !owner_name || !grant || !peer || !share->name || !share->main || !share->program ||
        !grant->worker_cores || (grant->worker_cores&~255u) || grant->main_core>=8 ||
        (grant->worker_cores&(1u<<grant->main_core)) || !(grant->devices&SS_DEVICE_GPU) ||
        share->stack_bytes<1024u || share->stack_bytes>OS_GPU_PEER_STACK_BYTES || share->stack_bytes%16u ||
        !share->priority || share->priority>owner_priority || !share->name[0] || !strcmp(share->name,owner_name)) return 0;
    /* The peer's name is [a-z0-9-], as a registered application's is. */
    for (const char *c=share->name;*c;++c)
        if (!((*c>='a'&&*c<='z')||(*c>='0'&&*c<='9')||*c=='-')) return 0;
    const unsigned core=os_first_worker(grant->main_core);
    if (core>=8 || !(grant->worker_cores&(1u<<core))) return 0;
    *peer=*grant; peer->devices=SS_DEVICE_GPU; peer->worker_cores=0; peer->npu_core=SS_NPU_CORE_NONE;
    peer->capture_frames=0; peer->main_core=core;
    return 1;
}
