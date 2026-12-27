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
 * already allows (apps/os/boot.c). */
#include "os.h"
#include "board.h"
#include "a733_maintenance_watchdog_internal.h"
#include "a733_counter_clock.h"
#include "a733_mapping_check.h"
#include "a733_mmio.h"
#include "a733_card_fel_gate.h"
#define GP2 UINT32_C(0x07090108)
/* The CPUS-domain watchdog (WDT_CPUS, S_WDG): the WDT0 register layout at its own base (A733 manual 8.3.5). */
#define S_WDG UINT32_C(0x07021000)
static int mappings(void)
{
    static const uintptr_t addresses[]={0x0205000c,S_WDG+0xc,S_WDG+0x10,S_WDG+0x14,S_WDG+0x18,GP2,
        0x02050010,0x02050014,0x02050018,0x070501c0,0x070501c4,0x070501d4};
    /* WDT0's CTRL, S_WDG's words and GP2 (os_watchdog_policy) are written; the other registers are only read. */
    static const struct a733_mapping_rule readable={A733_MAPPING_READ,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_ANY}},0,1},
        writable={A733_MAPPING_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_ANY}},0,1};
    for(unsigned i=0;i<sizeof(addresses)/sizeof(addresses[0]);++i)
        if(!a733_mapping_check(aarch64_device_translate,addresses[i],addresses[i],
                               i<6?&writable:&readable))return 0;
    return 1;
}
/* Before the first policy change a trial still has its one reset to
 * the previous default. A thermal stop can precede the first reload. */
static uint32_t policy=UINT32_MAX;
static uint32_t current_policy(void)
{
    if(policy==UINT32_MAX)policy=os_boot()->trial.attempt?A733_CARD_FEL_BOOT_ONCE:0;
    return policy;
}
/* S_WDG is armed at the first renewal of each epoch (backstop_arm()); later renewals restart it. */
static int backstop;
/* Armed in either mode, reset output, no ROM redirect, and GP2 holding the policy word this unit last wrote. */
static int armed(void)
{
    const uint32_t mode=a733_mmio_read32_dsb_sy_both(0x02050014)&0xffff,
        configuration=a733_mmio_read32_dsb_sy_both(0x02050010)&0xffff;
    return (mode==0x41||mode==0xb1)&&configuration==1&&
        (a733_mmio_read32_dsb_sy_both(0x02050018)&0xffff)==2&&
        !a733_mmio_read32_dsb_sy_both(0x070501c0)&&!a733_mmio_read32_dsb_sy_both(0x070501c4)&&
        !a733_mmio_read32_dsb_sy_both(0x070501d4)&&a733_mmio_read32_dsb_sy_both(GP2)==current_policy();
}
/* S_WDG armed for a whole-system reset in its 16 s mode, counted on the RTC 32 kHz clock. */
static int backstop_armed(void)
{
    return (a733_mmio_read32_dsb_sy_both(S_WDG+0x14)&0xffff)==0xb1&&(a733_mmio_read32_dsb_sy_both(S_WDG+0x10)&0xffff)==1&&
        (a733_mmio_read32_dsb_sy_both(S_WDG+0x18)&0xffff)==2;
}
/* Two watchdogs, so that a hang resets the board in every epoch.
 *
 * WDT0 fails in an epoch that its own expiry started after boot0 ran: neither its expiry nor its SRST resets the board
 * (docs/designs/card-boot-chain.md; port 3-1 runs 1797220648872508626-be829686 and 1797223355638102757-b0b554ca, where
 * S_WDG's SRST did reset it). Re-arming WDT0 from mode 0 with its words rewritten did not help, and moving it to DCXO/750
 * left it with no expiry at all (1797224171580466432-3f9a39a9), so it keeps the arming the gate and the runner made.
 *
 * S_WDG, the CPUS-domain watchdog, shares no register with WDT0. The first renewal arms it in WDT0's 16 s mode on the
 * same RTC 32 kHz clock, and every renewal restarts it after WDT0, so wherever WDT0 works its expiry resets the board
 * first, and S_WDG's resets it a few microseconds later where WDT0's does not. It reset the board three times in a row
 * in that run, twice in epochs its own expiry had started. The ROM disarms S_WDG at every reset (fixs-brom 0x1e4: mode
 * 0x16aa0000 to 0x07021014), so it never outlives the epoch that armed it. */
static void backstop_arm(void)
{
    a733_mmio_write32_dsb_sy_both(S_WDG+0x14,0x16aa0000);
    a733_mmio_write32_dsb_sy_both(S_WDG+0x18,0x16aa0002);
    a733_mmio_write32_dsb_sy_both(S_WDG+0x10,0x16aa0001);
    a733_mmio_write32_dsb_sy_both(S_WDG+0x14,0x16aa00b1);
    backstop=1;
}
int os_watchdog_reload(void *supervisor)
{
    uint64_t now;
    /* The supervisor task holds no critical section; every wait is bounded. */
    if(!a733_maintenance_hw_task(supervisor)||!mappings()||
       a733_counter_clock_now(&providers.shared.counter,&now)!=1||
       a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,now+100000)!=1)return 0;
    if(!armed()||(backstop&&!backstop_armed())){
        a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 0;}
    if(!backstop)backstop_arm();
    a733_mmio_write32_dsb_sy_both(0x0205000c,0x14af);
    a733_mmio_write32_dsb_sy_both(S_WDG+0xc,0x14af);
    /* CTRL has no restart acknowledgment; readback only rejects a changed mode. */
    if(!armed()||!backstop_armed()){(void)a733_platform_lock_retain(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 0;}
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
#ifdef SUNSTONE_TEST_HANG_AFTER_RUNNING_S
    /* Test builds only (the compile definition; no normal build has it): the supervisor hangs this many seconds after it
     * wrote the running value, so WDT0 resets a serving OS. Proves the card gate's boot-loop bound
     * (include/a733_card_fel_gate.h, A733_CARD_LOOP_*) on a board. */
    static uint64_t running_since;
    if(word==policy&&word){
        uint64_t at;
        if(a733_counter_clock_now(&providers.shared.counter,&at)==1){
            if(!running_since)running_since=at;
            else if(at-running_since>=UINT64_C(1000000)*(SUNSTONE_TEST_HANG_AFTER_RUNNING_S))
                for(;;)__asm__ volatile("wfe");
        }
    }
#endif
    if(word==current_policy())return 1;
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
