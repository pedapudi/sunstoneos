/* WDT0 renewal. WDT0 is armed in the bench runner's four-second
 * mode 0x41 or, in a card boot, the gate's 16 s mode 0xb1, with no ROM
 * redirect and no RTC FEL flag; EL3 admission bound the mode to the
 * contract. The shared reload in
 * platform/a733/maintenance_watchdog.c requires the FEL-launched redirect,
 * so it refuses this state; this unit checks the resident state instead and
 * keeps the same ordering: register mutex, armed-state readback, one CTRL
 * restart write, readback, and mutex retention on an uncertain result.
 *
 * The BOOT input (0x03000024 bit 8) is not checked. The FEL-launched reload
 * requires it low because there a watchdog reset must reach FEL through the
 * ROM's pad sample. A resident reset goes to the card's first-stage gate,
 * which chooses FEL itself (docs/designs/card-boot.md), and the boards read
 * the input high (docs/board-wiring.md), as the EL3 resident admission
 * already allows (apps/os/boot.patch). */
#include "os.h"
#include "../board/application.h"
#include "a733_maintenance_watchdog_internal.h"
#include "a733_counter_clock.h"
#include "a733_mapping_check.h"
#include "a733_mmio.h"
#include "a733_card_fel_gate.h"
#define GP2 UINT32_C(0x07090108)
static int mappings(void)
{
    static const uintptr_t addresses[]={0x0205000c,0x02050010,0x02050014,0x02050018,
        0x070501c0,0x070501c4,0x070501d4,GP2};
    /* CTRL and GP2 (os_watchdog_policy) are written; the other registers are only read. */
    static const struct a733_mapping_rule readable={A733_MAPPING_READ,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_ANY}},0,1},
        writable={A733_MAPPING_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_ANY}},0,1};
    for(unsigned i=0;i<sizeof(addresses)/sizeof(addresses[0]);++i)
        if(!a733_mapping_check(aarch64_device_translate,addresses[i],addresses[i],
                               i==0||addresses[i]==GP2?&writable:&readable))return 0;
    return 1;
}
/* GP2 holds the policy word for the next WDT0 reset (os_watchdog_policy): zero (the card gate's warm path, FEL) or the
 * running value (the card again); never the vendor FEL request or a boot-once value while renewal runs. */
static uint32_t policy;
/* Armed in either mode, reset output, no ROM redirect, and GP2 holding the policy word this unit last wrote. */
static int armed(void)
{
    const uint32_t mode=a733_mmio_read32_dsb_sy_both(0x02050014)&0xffff;
    return (mode==0x41||mode==0xb1)&&
        (a733_mmio_read32_dsb_sy_both(0x02050010)&0xffff)==1&&
        (a733_mmio_read32_dsb_sy_both(0x02050018)&0xffff)==2&&
        !a733_mmio_read32_dsb_sy_both(0x070501c0)&&!a733_mmio_read32_dsb_sy_both(0x070501c4)&&
        !a733_mmio_read32_dsb_sy_both(0x070501d4)&&a733_mmio_read32_dsb_sy_both(GP2)==policy;
}
int os_watchdog_reload(void *supervisor)
{
    uint64_t now;
    /* The supervisor task holds no critical section; every wait is bounded. */
    if(!a733_maintenance_hw_task(supervisor)||!mappings()||
       a733_counter_clock_now(&providers.shared.counter,&now)!=1||
       a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,now+100000)!=1)return 0;
    if(!armed()){a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 0;}
    a733_mmio_write32_dsb_sy_both(0x0205000c,0x14af);
    /* CTRL has no restart acknowledgment; readback only rejects a changed mode. */
    if(!armed()){(void)a733_platform_lock_retain(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 0;}
    a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);
    return 1;
}
/* Supervising task only. Where the next WDT0 reset goes (docs/designs/card-boot.md, rule 3), from the boot source
 * (os_boot): in a card boot, running nonzero writes A733_CARD_FEL_RUNNING to GP2, so a hang of this serving OS boots the
 * card again through the gate's cold path; zero writes 0, so the reset takes the gate's warm path to FEL. A bench boot
 * always writes 0: its runner is at the other end of FEL. Written under the register lock with WDT0's
 * armed state read first and GP2 read back, only when the word changes. 1 done, 0 refused (the caller's renewal then
 * fails, as for a failed reload). */
int os_watchdog_policy(void *supervisor,int running)
{
    const uint32_t word=running&&os_boot()->boot_source==A733_BOOT_SOURCE_CARD?A733_CARD_FEL_RUNNING:0;
    if(word==policy)return 1;
    uint64_t now;
    if(!a733_maintenance_hw_task(supervisor)||!mappings()||
       a733_counter_clock_now(&providers.shared.counter,&now)!=1||
       a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,now+100000)!=1)return 0;
    if(!armed()){a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 0;}
    a733_mmio_write32_dsb_sy_both(GP2,word);
    if(a733_mmio_read32_dsb_sy_both(GP2)!=word){
        (void)a733_platform_lock_retain(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 0;}
    policy=word;
    a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);
    return 1;
}
