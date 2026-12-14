/* EL3, before CPU mappings take effect: the chip's four SID words, which the radio owner derives the module's
 * addresses from. EL1 cannot read the SID block, so EL3 reads the words once and publishes the copy. Cached start.S
 * clears BSS before this hook, so the record below keeps its value. */
#include "os.h"
#include "../board/identity.h"
#include "a733_cpu_coherence.h"
#include "a733_mmio.h"
#include "boot.h"
static struct board_radio_chip_id identity;
static unsigned attempted;
int board_identity_prepare(uint64_t deadline)
{
    if(attempted)return 0;
    attempted=1;
    uint64_t el,sctlr;
    __asm__ volatile("mrs %0, CurrentEL\n mrs %1, sctlr_el3":"=r"(el),"=r"(sctlr));
    if(el!=12||(sctlr&5))return 0;
    for(unsigned i=0;i<4;++i){
        a733_mmio_dsb_sy();
        identity.words[i]=a733_mmio_read32(0x03006200+4*i);
    }
    a733_mmio_dsb_sy();
    /* Nonzero marks the words as read. */
    identity.secure_read_record=1;
    if(a733_cpu_coherence_publish((uintptr_t)&identity,sizeof(identity),deadline)==1)return 1;
    identity.secure_read_record=0;return 0;
}
const struct board_radio_chip_id *board_radio_chip_id(void)
{return identity.secure_read_record?&identity:0;}
