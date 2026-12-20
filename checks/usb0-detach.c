/* Host model of USB0's soft disconnect (include/a733_usb0_detach.h) over a register model with a counter that moves on
 * every read, so the order of the stores and the hold are measured, not assumed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a733_usb0_detach.h"
#define HZ 24000000u
static uint32_t bus,phy;
static uint8_t pctl;
static unsigned stores,usb_accesses,stuck_sets;   /* stuck_sets: how many stores another writer undoes */
static uint64_t now,clear_at;
static int log_order[16],log_n;
static uint32_t rd32(uintptr_t a){if(a==A733_USB0_CCU_BUS)return bus;if(a==A733_USB0_CCU_PHY)return phy;puts("FAIL read32 of an unmodelled address");exit(1);}
static uint8_t rd8(uintptr_t a){if(a!=A733_USB0_PCTL){puts("FAIL read8 of an address other than PCTL");exit(1);}++usb_accesses;return pctl;}
static void wr8(uintptr_t a,uint8_t v)
{
    if(a!=A733_USB0_PCTL){puts("FAIL byte store other than PCTL");exit(1);}
    ++usb_accesses;++stores;
    if(stuck_sets){--stuck_sets;pctl=(uint8_t)(v|A733_USB0_SOFTCONN);return;}
    pctl=v;if(!(pctl&A733_USB0_SOFTCONN))clear_at=now;
}
static uint64_t ctr(void){return now+=7;}   /* 7 ticks a read: the hold is counted in reads of the counter */
static const struct a733_usb0_detach_io io={rd32,rd8,wr8,ctr,HZ};
static void setup(uint32_t b,uint32_t p,uint8_t c,unsigned stuck)
{bus=b;phy=p;pctl=c;stores=usb_accesses=0;stuck_sets=stuck;clear_at=0;now=1000;}
#define RUNNING_BUS ((1u<<8)|(1u<<24)|(1u<<9))
#define EXPECT(c,m) do{if(!(c)){printf("FAIL %s\n",m);exit(1);}}while(0)
int main(void)
{
    (void)log_order;(void)log_n;
    /* Running controller, SoftConn and the other PCTL bits set (HSEnab bit 5, EnSuspendM bit 0): only bit 6 is cleared. */
    setup(RUNNING_BUS,1u<<30,0x61,0);
    EXPECT(a733_usb0_detach(&io)==A733_USB0_DETACH_DONE,"detach result");
    EXPECT(pctl==0x21,"only SoftConn cleared, other PCTL bits kept");
    EXPECT(stores==1,"one byte store");
    EXPECT(now-clear_at>=HZ/4000u,"held at least 250 us after SoftConn read clear");
    EXPECT(now-clear_at<HZ/4000u+64,"hold ends with the 250 us, no longer");
    printf("{\"case\":\"detach\",\"hold_ticks\":%llu,\"hold_us\":%llu}\n",(unsigned long long)(now-clear_at),
        (unsigned long long)((now-clear_at)*1000000u/HZ));
    /* No MMIO of USB0 unless gate, device reset and PHY reset all say running. */
    uint32_t cases[][2]={{0,1u<<30},{RUNNING_BUS&~(1u<<8),1u<<30},{RUNNING_BUS&~(1u<<24),1u<<30},{RUNNING_BUS,0}};
    for(unsigned i=0;i<4;++i){
        setup(cases[i][0],cases[i][1],0x40,0);
        EXPECT(a733_usb0_detach(&io)==A733_USB0_DETACH_NOT_RUNNING,"not running result");
        EXPECT(!usb_accesses&&pctl==0x40,"a stopped controller is not touched");
    }
    puts("{\"case\":\"not-running\",\"ok\":true}");
    /* Already detached: no store, no hold. */
    setup(RUNNING_BUS,1u<<30,0x20,0);
    EXPECT(a733_usb0_detach(&io)==A733_USB0_DETACH_ALREADY&&!stores&&now<1100,"already clear");
    /* Another writer sets SoftConn again once: the second try clears it. */
    setup(RUNNING_BUS,1u<<30,0x40,1);
    EXPECT(a733_usb0_detach(&io)==A733_USB0_DETACH_DONE&&stores==2&&!(pctl&A733_USB0_SOFTCONN),"retry");
    /* One that always does: gives up after the bounded tries, with no hold. */
    setup(RUNNING_BUS,1u<<30,0x40,100);
    EXPECT(a733_usb0_detach(&io)==A733_USB0_DETACH_STUCK&&stores==A733_USB0_DETACH_TRIES&&now<2000,"stuck is bounded");
    puts("{\"case\":\"retry-and-stuck\",\"ok\":true}");
    puts("PASS usb0-detach");
    return 0;
}
