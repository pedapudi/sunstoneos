/* The OS image's bench launcher: the AArch32 program in the FEL SRAM at 0x52000 that starts an OS image the runner has
 * uploaded (tools/board_images.py launcher and prepare, docs/board-runner.md "Launch an OS image on the bench").
 *
 * Before `exe 0x52000` the runner has uploaded the image's load segments, the bench volume and the OS contract at
 * 0x42004000: version 3, boot_source 2 (bench), the volume's base and size, the epoch, generation and build ID, with the
 * magic, the timing words and the watchdog words zero. It has armed WDT0 over FEL in mode 0x41, the four-second reset
 * (tools/board.py Live.arm). This program
 *   - checks the contract is that unpublished version-3 bench contract;
 *   - checks WDT0 holds mode 0x41, configuration 1 and output 2, restarts it, which starts the contract's window at
 *     armed_at, and checks it again: the image starts only with a four-second hang bound running;
 *   - checks no FEL request or reset redirect is pending, so that the watchdog reset takes the ROM's path back to FEL;
 *   - writes armed_at, startup_deadline = armed_at + A733_BOARD_STARTUP_SECONDS, diagnostic_deadline = no deadline,
 *     expires_at = armed_at + 4 s and the watchdog words, then publishes the magic;
 *   - and returns to launch.S (platform/a733-smp-observe), which points core 0's RVBAR at the image entry 0x41000000,
 *     calls the last check below and warm-resets core 0 into AArch64 at EL3.
 * EL3 admission in the image checks the published contract again. Every refusal here parks the core with its reason in
 * the first report word at 0x52d00; the armed WDT0 then resets the board to FEL within four seconds. */
#include "boot.h"
#include "a733_board_application.h"
#define REPORT ((volatile uint64_t *)0x52d00)
#define CONTRACT ((volatile struct a733_smp_contract *)A733_SMP_CONTRACT_ADDRESS)
#define BOOT_SOURCE_BENCH 2u
#define WINDOW_SECONDS 4u                 /* WDT0 mode 0x41: interval field 4, a four-second reset */
#define LAUNCH_TICKS UINT64_C(24000)      /* 1 ms of the 24 MHz counter from the restart to the reset into the image */
#define WDT0_CONFIG 0x02050010u
#define WDT0_MODE 0x02050014u
#define WDT0_OUTPUT 0x02050018u
#define WDT0_RESTART 0x0205000cu
#define WDT0_RESTART_KEY 0x14afu          /* key 0xa57 in bits 12:1 and the restart bit */
extern _Noreturn void a733_smp_launch_park(void);

static uint32_t rd(uint32_t address)
{uint32_t v=*(volatile uint32_t *)(uintptr_t)address;__asm__ volatile("dsb sy":::"memory");return v;}
static uint64_t ticks(void)
{
    uint32_t lo,hi;__asm__ volatile("isb\n mrrc p15,0,%0,%1,c14":"=r"(lo),"=r"(hi)::"memory");
    return ((uint64_t)hi<<32)|lo;
}
/* WDT0 as the runner armed it (tools/board.py Live.arm): mode 0x41, configuration 1 (system reset), output 2. */
static int armed(void)
{return (rd(WDT0_MODE)&0xffff)==0x41&&(rd(WDT0_CONFIG)&0xffff)==1&&(rd(WDT0_OUTPUT)&0xffff)==2;}
static void require(int ok,uint64_t reason)
{if(!ok){REPORT[0]=reason;__asm__ volatile("dsb sy":::"memory");a733_smp_launch_park();}}

int a733_smp_launch_prepare(void)
{
    uint32_t frequency;__asm__ volatile("mrc p15,0,%0,c14,c0,0":"=r"(frequency));
    /* The ROM may leave CNTFRQ zero; the counter still runs at the board's 24 MHz. Refuse any other declaration. */
    require(!frequency||frequency==A733_SMP_COUNTER_HZ,1);
    volatile struct a733_smp_contract *c=CONTRACT;
    require(!c->magic&&c->version==3&&c->bytes==sizeof(*c)&&c->epoch&&c->generation&&
        c->inverse_generation==~c->generation&&c->boot_source==BOOT_SOURCE_BENCH,2);
    require(!c->armed_at&&!c->startup_deadline&&!c->diagnostic_deadline&&!c->expires_at&&!c->watchdog_mode&&
        !c->watchdog_configuration&&!c->watchdog_output&&!c->fel_flag&&!c->redirect_flag&&!c->redirect_entry&&
        !c->alternate_flag,3);
    /* A pending FEL request (RTC GP2) or reset redirect (R_CPUCFG) would send the watchdog reset elsewhere. */
    require(!rd(0x070501c0)&&!rd(0x070501c4)&&!rd(0x070501d4)&&!rd(0x07090108),4);
    /* WDT0 is checked before the restart, so a watchdog in another state is left as it is, and again after it. */
    require(armed(),6);
    uint64_t start=ticks();
    require(start<=UINT64_MAX-WINDOW_SECONDS*A733_SMP_COUNTER_HZ,5);
    *(volatile uint32_t *)(uintptr_t)WDT0_RESTART=WDT0_RESTART_KEY;
    __asm__ volatile("dsb sy":::"memory");
    require(armed(),6);
    c->armed_at=start;
    c->startup_deadline=start+A733_BOARD_STARTUP_SECONDS*A733_SMP_COUNTER_HZ;
    c->diagnostic_deadline=A733_SMP_NO_DEADLINE;
    c->expires_at=start+WINDOW_SECONDS*A733_SMP_COUNTER_HZ;
    c->watchdog_mode=0x41;c->watchdog_configuration=1;c->watchdog_output=2;
    __asm__ volatile("dsb sy":::"memory");
    c->magic=A733_OS_CONTRACT_MAGIC;
    __asm__ volatile("dsb sy":::"memory");
    return 1;
}
void a733_smp_launch_last_check(void)
{
    /* RVBAR names the image entry, and the reset follows the restart within LAUNCH_TICKS, so armed_at is when the
     * window began. */
    uint64_t now=ticks(),armed=CONTRACT->armed_at;
    require(rd(0x08001004)==0x41000000&&!rd(0x08001008),7);
    require(now>=armed&&now-armed<LAUNCH_TICKS,8);
    REPORT[0]=9;
    __asm__ volatile("dsb sy":::"memory");
}
