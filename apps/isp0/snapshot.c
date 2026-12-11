#include "snapshot.h"
#include "../board/session.h"
#include "a733_cpu_coherence.h"
#include "a733_storage_digest.h"
#include "boot.h"
#include <string.h>
/* Written only by the primary EL3 hook, before provider construction/SMP. */
static struct {
    struct a733_isp0_session session;
    uint8_t digest[32];
    unsigned attempted,ready;
} admitted;
int isp0_session_prepare(const struct a733_smp_contract *contract)
{
    if(admitted.attempted)return 0;
    admitted.attempted=1;
    if(!contract||contract->magic!=A733_ISP0_CONTRACT_MAGIC||
       contract->reserved[0]!=A733_BOARD_SESSION_ADDRESS||
       contract->reserved[1]!=sizeof(admitted.session))return 0;
    const volatile uint8_t *source=(const void *)A733_BOARD_SESSION_ADDRESS;
    for(unsigned i=0;i<sizeof(admitted.session);++i)
        ((uint8_t *)&admitted.session)[i]=source[i];
    uint8_t digest[32];
    storage_digest_bytes(&admitted.session,sizeof(admitted.session),digest);
    if(memcmp(digest,&contract->reserved[2],32)||
       !a733_isp0_session_valid(&admitted.session))return 0;
    memcpy(admitted.digest,digest,32);
    admitted.ready=1;
    if(a733_cpu_coherence_publish((uintptr_t)&admitted,sizeof(admitted),contract->startup_deadline)!=1){
        admitted.ready=0;return 0;
    }
    return 1;
}
const struct a733_isp0_session *isp0_admitted_session(void)
{return admitted.ready?&admitted.session:NULL;}

const uint8_t *isp0_admitted_session_digest(void)
{return admitted.ready?admitted.digest:NULL;}
BOARD_SESSION_PCK_CLIENT(struct a733_isp0_session, isp0_admitted_session)
