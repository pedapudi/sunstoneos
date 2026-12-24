/* Placement of each declared GPU peer. */
#include "gpu-share.h"
#include "a733_rt_partition.h"
#include <string.h>
int os_gpu_share_admit(const struct ss_gpu_share *share,const char *owner_name,unsigned owner_priority,
    uint32_t main_affinity,uint32_t assigned,uint32_t *peer_core)
{
    if (!share || !owner_name || !peer_core || !share->name || !share->main || !share->program ||
        !main_affinity || (main_affinity & ~(SS_CORES_A55 | SS_CORES_A76)) ||
        share->stack_bytes<1024u || share->stack_bytes%16u ||
        !share->priority || share->priority>owner_priority || !share->name[0] || !strcmp(share->name,owner_name)) return 0;
    /* The peer's name is [a-z0-9-], as a registered application's is. */
    for (const char *c=share->name;*c;++c)
        if (!((*c>='a'&&*c<='z')||(*c>='0'&&*c<='9')||*c=='-')) return 0;
    /* Prefer an application A55 for an A55 owner. An A76 is preferable to
     * sharing the service core even when the worker hint omits A76s. */
    uint32_t available = (SS_CORES_A55 | SS_CORES_A76) &
                         ~(main_affinity | assigned | a733_rt_effective_rt_mask());
    if (!(main_affinity & SS_CORES_A76) && (available & A733_RT_APP_MASK))
        available &= A733_RT_APP_MASK;
    static const uint8_t preference[]={6,7,2,3,4,5,1,0};
    for (unsigned i=0;i<sizeof(preference);++i) {
        if (available & SS_CORE(preference[i])) {
            *peer_core=preference[i];
            return 1;
        }
    }
    return 0;
}
