/* EL3 admission of the OS contract (platform/a733-smp-cached/boot.h), and the boot record the OS reads afterwards
 * (os-boot.h). The contract is the whole handoff: who started the image (the card's stage 2 or the bench runner), how
 * WDT0 was armed, and where a bench boot's volume lies. Board facts are compiled in (include/a733_board.h), every
 * service is linked and available, and configuration and data are files, so there is nothing else to admit. Each term
 * below is checked because the boot depends on it: a wrong image, a watchdog that is not the one the supervisor renews,
 * or a volume range that the image itself occupies. */
#include "os-boot.h"
#include "a733_board_application.h"
#include "a733_card_ddr_decision.h"
#include "a733_card_fel_gate.h"
#include "a733_card_layout.h"
#include "a733_admission_refusal.h"
#include "a733_cpu_coherence.h"
#include "boot.h"
#include "app_region.h"
#include <stddef.h>
#include <string.h>
#ifndef __aarch64__
/* Host fixtures supply the cache-maintenance boundary. */
int a733_cpu_coherence_flush(uint64_t,uint64_t,uint64_t);
#endif
#define OS_CONTRACT_VERSION 3u
_Static_assert(offsetof(struct a733_smp_contract, bench_sd_write) == 200 &&
               sizeof(struct a733_smp_contract) == 224, "bench contract layout");
/* The OS contract's magic and version, for the tools that write it (the card's stage 2 and the runner's launcher). */
__attribute__((used,retain)) const uint64_t os_contract_profile[2]={A733_OS_CONTRACT_MAGIC,OS_CONTRACT_VERSION};
uint64_t a733_smp_result_magic(void){return A733_OS_RESULT_MAGIC;}
/* Where a bench volume may lie: in the memory the ledger manages (apps/os/large.c), because the ledger is what keeps
 * every other owner out of the range, so at or above the ledger's floor (APP_REGION_FLOOR, include/app_region.h: below
 * it are the image, its EL3 monitor block and the stage-2 loader's window); outside the application image area; below
 * 4 GiB because the runner's FEL writes have 32-bit addresses; on a 2 MiB boundary because the ledger holds the range
 * in level-2 blocks; whole 512-byte sectors. */
#define OS_VOLUME_FLOOR APP_REGION_FLOOR
extern uint8_t __app_image_start[],__app_image_end[];
static int volume_placed(uint64_t base,uint64_t bytes)
{
    if(!bytes||(bytes&511u)||(base&0x1fffffu)||base<OS_VOLUME_FLOOR||base>(UINT64_C(1)<<32)||
       bytes>(UINT64_C(1)<<32)-base)return 0;
#ifdef __aarch64__
    const uint64_t app=(uintptr_t)__app_image_start,app_end=(uintptr_t)__app_image_end;
    /* An empty application image area overlaps nothing. */
    if(app<app_end&&base<app_end&&app<base+bytes)return 0;
#endif
    return 1;
}
/* Zero when the contract is admitted; otherwise the named refusal of include/a733_admission_refusal.h. */
unsigned a733_smp_contract_refusal(const struct a733_smp_contract *c,uint64_t now)
{
    if(!c)return A733_REFUSAL(A733_REFUSAL_CONTRACT_FIELD,0);
    if(c->magic!=A733_OS_CONTRACT_MAGIC)return A733_REFUSAL(A733_REFUSAL_MAGIC_VERSION,A733_MAGIC_MAGIC);
    if(c->version!=OS_CONTRACT_VERSION)return A733_REFUSAL(A733_REFUSAL_MAGIC_VERSION,A733_MAGIC_VERSION);
    if(c->bytes!=sizeof(*c))return A733_REFUSAL(A733_REFUSAL_MAGIC_VERSION,A733_MAGIC_SIZE);
    /* This image, and no other, is what the contract's writer loaded. */
    if(memcmp(c->build_id,a733_smp_build_id,32))return A733_REFUSAL(A733_REFUSAL_BUILD_ID,0);
    /* The boot's identity, which the writer chose so that records can be matched to this boot: on the card stage 2
     * uses the arming time as the epoch, on the bench the runner a random one it knows before the run. */
    if(!c->epoch||!c->generation||c->inverse_generation!=~c->generation)
        return A733_REFUSAL(A733_REFUSAL_CONTRACT_FIELD,A733_FIELD_IDENTITY);
    const int card=c->boot_source==A733_BOOT_SOURCE_CARD,bench=c->boot_source==A733_BOOT_SOURCE_BENCH;
    if(!card&&!bench)return A733_REFUSAL(A733_REFUSAL_CONTRACT_FIELD,0);
    /* WDT0 as armed before the OS, which never re-arms it (docs/designs/card-boot.md, rule 2): the card's gate arms 16 s
     * (mode 0xb1), the runner 4 s (0x41). The supervisor's first renewal must come before expires_at, so the times have
     * to be the ones that arming gives; EL3 reads the registers back against these words (apps/os/boot.c). */
    const uint64_t window=os_boot_watchdog_ticks(c->watchdog_mode);
    if(c->armed_at>now||c->armed_at>UINT64_MAX-window)return A733_REFUSAL(A733_REFUSAL_TIMING,A733_TIMING_ARMED);
    /* The bring-up bound, one second after the arming: every wait of EL3 and early EL1 bring-up (core power-up,
     * coherence, GIC routing, the boot record's flushes, the cores' meeting before the scheduler starts) stops at
     * startup_deadline with its own named detail, where a hang would otherwise wait for WDT0's reset, which records
     * nothing. Nothing reads it once the scheduler runs: it bounds the boot, not the OS's run. */
    if(c->startup_deadline!=c->armed_at+A733_SMP_COUNTER_HZ||now>=c->startup_deadline)
        return A733_REFUSAL(A733_REFUSAL_TIMING,A733_TIMING_STARTUP);
    if(c->expires_at!=c->armed_at+window)return A733_REFUSAL(A733_REFUSAL_TIMING,A733_TIMING_EXPIRY);
    /* A pending slot gets one reset to the previous default even if it
     * never reaches its first renewal. No bench boot gets that policy. */
    const int trial=card&&c->fel_flag==A733_CARD_FEL_BOOT_ONCE;
    if(c->watchdog_mode!=(card?0xb1u:0x41u)||c->watchdog_configuration!=1||c->watchdog_output!=2||
       (c->fel_flag&&!trial)||c->redirect_flag||c->redirect_entry||c->alternate_flag)
        return A733_REFUSAL(A733_REFUSAL_TIMING,A733_TIMING_WATCHDOG_FIELDS);
    /* The volume: the card's FAT32 partition from the card, and from the bench the image the runner placed in DRAM. */
    if(card?(c->volume_base||c->volume_bytes):!volume_placed(c->volume_base,c->volume_bytes))
        return A733_REFUSAL(A733_REFUSAL_CONTRACT_FIELD,0);
    if(trial){
        if(c->epoch!=c->armed_at||!c->reserved[3]||c->reserved[4]>1||c->reserved[5]!=~c->reserved[3])
            return A733_REFUSAL(A733_REFUSAL_CONTRACT_FIELD,A733_FIELD_IDENTITY);
    }else if(card&&(c->reserved[3]||c->reserved[4]||c->reserved[5]))return A733_REFUSAL(A733_REFUSAL_CONTRACT_FIELD,0);
    return 0;
}
/* What the last admission check decided, for the stop that follows it (a733_smp_refusal_detail). The monitor
 * section is EL3 memory: only the EL3 admission and its stop touch it. */
static struct {uint64_t magic,generation;unsigned state,why;} refusal __attribute__((section(".bss.a733_smp_monitor")));
int a733_smp_contract_valid(const struct a733_smp_contract *c,uint64_t now)
{
    const unsigned why=a733_smp_contract_refusal(c,now);
    refusal.state=why?2:1;refusal.why=why;
    if(c){refusal.magic=c->magic;refusal.generation=c->generation;}
    return !why;
}
/* The stop of a refused admission is a733_smp_stop(1,1). Name it: the refused term of the contract check, a
 * boot state that kept the check from running, or a staged contract that changed or a result that already
 * exists after the check passed. Any other stop keeps its own detail. */
uint64_t a733_smp_refusal_detail(unsigned status,uint64_t detail)
{
    if(status!=1||detail!=1)return detail;
    if(refusal.state==2)return refusal.why;
    if(refusal.state==0)return A733_REFUSAL(A733_REFUSAL_BOOT_STATE,0);
    const volatile struct a733_smp_contract *source=(const void *)A733_SMP_CONTRACT_ADDRESS;
    if(source->magic!=refusal.magic||source->generation!=refusal.generation)
        return A733_REFUSAL(A733_REFUSAL_STALE_RESULT,A733_STALE_SOURCE);
    return A733_REFUSAL(A733_REFUSAL_STALE_RESULT,A733_STALE_RESULT);
}
/* The boot record, in the image's read-only data block (apps/os/link.patch): EL3 writes it with translation off and
 * flushes the Secure alias before and after, and each core flushes the Nonsecure alias before it enables EL1
 * translation (apps/os/continue.S), so that the first cached read misses to DRAM. */
static struct os_boot record __attribute__((section(".bss.os_boot"),aligned(64)));
__asm__(".globl os_boot_record\n.set os_boot_record, record");
const struct os_boot *os_boot(void){return &record;}
static int card_identity(const volatile uint32_t cid[4],uint64_t sectors)
{
    return sectors&&sectors!=UINT64_MAX&&(cid[0]|cid[1]|cid[2]|cid[3])&&
           (cid[0]&cid[1]&cid[2]&cid[3])!=UINT32_MAX;
}
/* The monitor clears this word before admission. */
static unsigned attempted __attribute__((section(".bss.a733_smp_monitor")));
/* Primary EL3, after a733_smp_contract_valid accepted the contract. 1 published; 0 a second call or a refused flush. */
int os_boot_prepare(const struct a733_smp_contract *c)
{
    if(attempted||!c||refusal.state!=1)return 0;
    attempted=1;
    if(a733_cpu_coherence_flush((uintptr_t)&record,sizeof(record),c->startup_deadline)!=1)return 0;
    volatile struct os_boot *r=&record;
    /* DRAM retains the last boot's record: clear the mark before writing the new words. */
    r->ready=0;
    r->boot_source=c->boot_source;r->epoch=c->epoch;r->generation=c->generation;r->armed_at=c->armed_at;
    r->watchdog_mode=c->watchdog_mode;r->volume_base=c->volume_base;r->volume_bytes=c->volume_bytes;
    const struct a733_bench_sd_write *proof=&c->bench_sd_write;
    const int valid_proof=c->boot_source==A733_BOOT_SOURCE_BENCH&&card_identity(proof->cid,proof->sectors);
    r->bench_sd_write=valid_proof?*proof:(struct a733_bench_sd_write){0};
    r->slot=r->card_sectors=0;
    r->trial=(struct a733_card_trial){0};
    if(c->boot_source==A733_BOOT_SOURCE_CARD){
        const volatile uint64_t *report=(const void *)(uintptr_t)A733_STAGE2_REPORT_ADDR;
        const volatile struct a733_card_trial *trial=(const void *)(uintptr_t)(A733_STAGE2_REPORT_ADDR+A733_STAGE2_TRIAL_OFFSET);
        if(a733_stage2_entered(report,c->generation,c->epoch)&&c->epoch==c->armed_at&&
           trial->attempt==c->reserved[3]&&trial->unit<=A733_CARD_WIDE_UNIT&&a733_card_header(trial->unit,report[5])&&
           card_identity(trial->cid,report[7])){
            r->slot=report[5];
            r->card_sectors=report[7];
            r->trial=*trial;
        }
        if(c->fel_flag){
            const uint64_t gate=A733_CARD_FEL_STAGE<<16|A733_CARD_FEL_RECORD_COLD|
                (c->reserved[4]?A733_CARD_FEL_RECORD_TRIAL_B:A733_CARD_FEL_RECORD_TRIAL_A);
            if(!r->trial.attempt||r->slot!=c->reserved[4]||(report[46]&~UINT64_C(0xff))!=gate)return 0;
        }
    }
#ifdef __aarch64__
    __asm__ volatile("dsb sy":::"memory");
#endif
    r->ready=1;
    if(a733_cpu_coherence_flush((uintptr_t)&record,sizeof(record),c->startup_deadline)==1)return 1;
    r->ready=0;return 0;
}
/* The fixed secondary-core power allowlist: each core's configuration words, and the power policy word that holds a
 * secondary core in static OFF until startup releases it (docs/designs/cold-cpu-static-off.md). */
int a733_smp_power_address(unsigned core,uintptr_t address,int write)
{
    if(core<1||core>=8)return 0;
    uintptr_t cfg=UINT32_C(0x08001000)+(uintptr_t)core*0x1000;
    if(address==cfg||address==cfg+4||address==cfg+8||address==UINT32_C(0x07050200)+core*4||
       address==UINT32_C(0x07050220)+core*4||address==UINT32_C(0x07052000)+(uintptr_t)core*0x1000)return 1;
    return !write&&address==UINT32_C(0x07052008)+(uintptr_t)core*0x1000;
}
