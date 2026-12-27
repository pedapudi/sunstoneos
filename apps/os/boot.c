#include "cached.h"
#include "cpu-return.h"
#include "sunstone_crumb.h"
#include "a733_admission_refusal.h"
#include "dma-open.h"
#include "os-boot.h"
#include "boot-timeline.h"
int os_boot_prepare(const struct a733_smp_contract *);
#include "irq_table.h"
#include "a733_cpu_continue.h"
#include "a733_card_fel_gate.h"
#include "a733_usb0_detach.h"
#include <stddef.h>
static struct a733_smp_contract admission __attribute__((section(".bss.a733_smp_monitor")));
/* Set once the staged contract is admitted. */
static unsigned admitted __attribute__((section(".bss.a733_smp_monitor")));
static struct a733_cpu_start power[7] __attribute__((section(".bss.a733_smp_monitor")));
static struct a733_cpu_entry owners[7] __attribute__((section(".bss.a733_smp_monitor")));
static unsigned targets[7] __attribute__((section(".bss.a733_smp_monitor")));
#define RESULT ((volatile struct a733_smp_result *)A733_SMP_RESULT_ADDRESS)
static void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
uint64_t a733_smp_counter(void)
{
    uint64_t n; __asm__ volatile("isb\n mrs %0, cntpct_el0":"=r"(n)::"memory"); return n;
}
static uint32_t read32(uintptr_t a) {barrier();uint32_t v=*(volatile uint32_t *)a;barrier();return v;}
static void write32(uintptr_t a,uint32_t v) {barrier();*(volatile uint32_t *)a=v;barrier();}
/* The stop's reset ending (power-plan D1 and D3; os_stop_supervise in apps/os/cpu-return.c), on core 0 with
 * cores 1-7 parked at EL1 and the EL3_STOP crumb in LAST. GP2 names where the next boot goes: boot-once runs the card
 * again (a reboot); the boot ROM's FEL request returns to the USB loader (reboot usb, a CRITICAL
 * reading). The reset is the stage-2 loader's (boot/a733/stage2/loader.c system_reset): with WDT0 disarmed first, as
 * the manual asks of WDT_SRST_REG (A733 manual 8.3.6.3), and the ROM redirect words cleared, since the gate refuses a
 * nonzero one. If the board still runs 100 ms later the reset did not happen: GP2 gets back the policy word it held
 * (apps/os/watchdog.c os_watchdog_policy: the running value only in a serving boot's reboot, else 0, so the gate's
 * expiry boots the card again or takes its warm path and keeps LAST), and WDT0 is armed again in the gate's order
 * (output, configuration, mode, restart), the arming the board has shown to expire. */
/* The resets outside WDT0, for a resident stop whose SRST did not reset the board. On port 3-1 a board whose epoch a
 * WDT0 expiry had started, after boot0 ran, took neither WDT0's SRST nor its re-armed expiry (run
 * 1797220648872508626-be829686; card boots on port 3-3 in docs/designs/card-boot-chain.md did the same), and only
 * removing power recovered it. TIME records the last fallback attempted, in order, before each attempt:
 * 1. The CPUS-domain watchdog's SRST (S_WDG, 0x07021000, the WDT0 register layout, A733 manual 8.3.5) in configuration
 *    1, whole-system reset. It shares no register with WDT0, so whether it resets the board tells a fault in WDT0 from
 *    one further along the reset path.
 * 2. The PMIC's restart: AXP8191 register 0x55 bit 6, the vendor's own reboot of this board (its SCP firmware's system
 *    reset sets that bit; bit 7 of the same register is power-off, U-Boot pmu_axp8191.c). The PMIC sequences its rails
 *    off and on, as a replug does, so no SoC state can block it. S_TWI0 is idle here: the stop quiesced the PMIC owner
 *    and parked the other cores. The bytes follow the PMIC driver's byte-mode sequence (drivers/power/a733_pmic.c,
 *    phase()): device 0x36, a register read with a repeated START, then the write, each ended by a STOP.
 * Step 2's word carries, in bits 8-15, the 0x55 value read before the write: bit 3 there is the PMIC's restart when
 * PWROK is pulled low, which U-Boot sets (pmu_axp8191.c, pmu_axp8191_ap_reset_enable) and this boot chain never writes.
 * Step 3 records that both returned with the board still running; the WDT0 re-arm below is then the last resort. */
static int twi_step(uintptr_t twi,int data,uint32_t control,uint32_t status,uint64_t until)
{
    if(data>=0)write32(twi+0x8,(uint32_t)data);
    write32(twi+0xc,control);
    for(;;){
        const uint32_t c=read32(twi+0xc);
        if(c&8)return (c&0xf4)==0x40&&(read32(twi+0x10)&0xff)==status;
        if(a733_smp_counter()>=until)return 0;
    }
}
static int twi_stop(uintptr_t twi,uint64_t until)
{
    write32(twi+0xc,0x58);
    while(a733_smp_counter()<until)if(!(read32(twi+0xc)&0x10)&&(read32(twi+0x10)&0xff)==0xf8)return 1;
    return 0;
}
/* One PMIC register byte; a transaction is at most five bytes, under 5 ms at the driver's slowest 10 kHz. */
static int pmic_byte(unsigned reg,int write,uint8_t *value)
{
    const uintptr_t twi=0x07083000u;
    const uint64_t until=a733_smp_counter()+A733_SMP_COUNTER_HZ/20u;
    int ok=twi_step(twi,-1,0x68,0x08,until)&&twi_step(twi,0x6c,0x48,0x18,until)&&twi_step(twi,(int)reg,0x48,0x28,until);
    if(ok&&write)ok=twi_step(twi,*value,0x48,0x28,until);
    else if(ok&&(ok=twi_step(twi,-1,0x68,0x10,until)&&twi_step(twi,0x6d,0x48,0x40,until)&&twi_step(twi,-1,0x48,0x58,until)))
        *value=(uint8_t)read32(twi+0x8);
    return twi_stop(twi,until)&&ok;
}
static void reset_outside_wdt0(void)
{
    const uintptr_t time=SUNSTONE_CRUMB_RTC+SUNSTONE_CRUMB_TIME;
    /* Keep TIME[31:29] as in sunstone_crumb_el3. Only the timestamp gives way to the reset marker. */
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1":"=r"(mpidr));
    const uint32_t marker=(uint32_t)((mpidr>>8)&7)<<29|UINT32_C(0x12530000);
    write32(time,marker|1u);
    write32(0x07021010,0x16aa0001u);write32(0x07021008,0x16aa0001u);
    uint64_t from=a733_smp_counter();
    while(a733_smp_counter()-from<A733_SMP_COUNTER_HZ/10u){}
    write32(time,marker|2u);
    uint8_t v;
    if((read32(0x07083000u+0xc)&0xff)==0x40&&(read32(0x07083000u+0x10)&0xff)==0xf8&&pmic_byte(0x55,0,&v)){
        write32(time,marker|(uint32_t)v<<8|2u);v=(uint8_t)(v|0x40u);
        if(pmic_byte(0x55,1,&v)){from=a733_smp_counter();while(a733_smp_counter()-from<A733_SMP_COUNTER_HZ){}}
    }
    write32(time,marker|3u);
}
#define FEL_REQUEST UINT32_C(0x5aa5a55a)
/* GP2 stays clear until all four trial words read back. TIME shares GP3
 * with the attempt. A failed publication restores the stop diagnostics. */
static int publish_trial(const volatile struct os_stop_record *record)
{
    const uintptr_t rtc=SUNSTONE_CRUMB_RTC,gp2=rtc+0x108u;
    const uint64_t attempt=record->trial_attempt,key=record->trial_key;
    const uint32_t request=record->trial_slot?A733_CARD_FEL_TRIAL_B:A733_CARD_FEL_TRIAL_A;
    const uint32_t time=read32(rtc+SUNSTONE_CRUMB_TIME);
    write32(rtc+SUNSTONE_CRUMB_TIME,(uint32_t)attempt);
    write32(rtc+SUNSTONE_CRUMB_FAR,(uint32_t)(attempt>>32));
    write32(rtc+SUNSTONE_CRUMB_ESR,(uint32_t)key);
    write32(rtc+SUNSTONE_CRUMB_ELR,(uint32_t)(key>>32));
    if(read32(rtc+SUNSTONE_CRUMB_TIME)==(uint32_t)attempt&&read32(rtc+SUNSTONE_CRUMB_FAR)==(uint32_t)(attempt>>32)&&
       read32(rtc+SUNSTONE_CRUMB_ESR)==(uint32_t)key&&read32(rtc+SUNSTONE_CRUMB_ELR)==(uint32_t)(key>>32)){
        write32(gp2,request);
        if(read32(gp2)==request)return 1;
        write32(gp2,FEL_REQUEST);
    }
    write32(rtc+SUNSTONE_CRUMB_TIME,time);
    return 0;
}
static void resident_reset(uint64_t detail,int detached)
{
    /* The record's other words, where no failure (FAULT) or result (ELR 'RSLT') holds them: the owners that faulted or
     * overran, the radio's state and the 'STOP' marker (apps/os/cpu-return.h). */
    const uintptr_t rtc=SUNSTONE_CRUMB_RTC;
    const volatile struct os_stop_record *record=&os_stop_record;
    const uintptr_t gp2=rtc+0x108u;
    const uint32_t previous=read32(gp2);
    const uint32_t policy=previous==A733_CARD_FEL_RUNNING?A733_CARD_FEL_RUNNING:0;
    const int available=record->magic==OS_STOP_RECORD_MAGIC&&!read32(rtc+SUNSTONE_CRUMB_FAULT)&&
        read32(rtc+SUNSTONE_CRUMB_ELR)!=SUNSTONE_CRUMB_RESULT_MAGIC;
    /* Test all of detail. An overrun, owner fault or unparked CPU cancels the trial. */
    const int trial=detail==OS_STOP_TRIAL&&detached&&available&&!previous&&!record->faulted&&
        admission.boot_source==A733_BOOT_SOURCE_CARD&&record->trial_slot<2&&record->trial_attempt&&publish_trial(record);
    if(!trial&&available){
        write32(rtc+SUNSTONE_CRUMB_ESR,record->faulted);write32(rtc+SUNSTONE_CRUMB_FAR,record->radio);
        write32(rtc+SUNSTONE_CRUMB_ELR,OS_STOP_RECORD_MAGIC);
    }
    if(!trial)write32(gp2,(detail&7u)==OS_STOP_REBOOT?A733_CARD_FEL_BOOT_ONCE:FEL_REQUEST);
    static const uintptr_t redirect[]={0x070501c0,0x070501c4,0x070501d4};
    for(unsigned i=0;i<3;++i)if(read32(redirect[i]))write32(redirect[i],0);
    write32(0x02050014,0x16aa0000u);
    write32(0x02050008,0x16aa0001u);
    const uint64_t from=a733_smp_counter();
    while(a733_smp_counter()-from<A733_SMP_COUNTER_HZ/10u){}
    /* The fallback resets reuse GP3 to record their progress. */
    if(trial)write32(gp2,FEL_REQUEST);
    reset_outside_wdt0();
    write32(gp2,policy);
    write32(0x02050018,0x16aa0002u);write32(0x02050010,0x16aa0001u);
    write32(0x02050014,0x16aa00b1u);write32(SUNSTONE_CRUMB_WDT_RESTART,0x14afu);
}
/* USB0's soft disconnect (include/a733_usb0_detach.h), taken before any reset or halt below so the host sees the board
 * leave the bus while it can still answer, not a device that stopped answering with transfers in flight. Every end of a
 * boot passes here: a fault on core 0, a fatal exit and a refused renewal (apps/os/continue.S, apps/os/main.c supervise),
 * the stop the OS asked for, and an admission refusal. Only a hang that reaches no software at all is left to WDT0. */
static void usb0_detach_io_write8(uintptr_t a,uint8_t v) {barrier();*(volatile uint8_t *)a=v;barrier();}
static uint8_t usb0_detach_io_read8(uintptr_t a) {barrier();uint8_t v=*(volatile uint8_t *)a;barrier();return v;}
static int usb0_detach(void)
{
    static const struct a733_usb0_detach_io io={read32,usb0_detach_io_read8,usb0_detach_io_write8,a733_smp_counter,
        A733_SMP_COUNTER_HZ};
    return a733_usb0_detach(&io)!=A733_USB0_DETACH_STUCK;
}
_Noreturn void a733_smp_stop(unsigned status,uint64_t detail)
{
    __asm__ volatile("msr daifset, #15":::"memory");
    /* An OS contract was staged (admitted or refused): the stop is this boot's, and its reason goes to the RTC words
     * that survive the reset. */
    if(admission.magic==A733_OS_CONTRACT_MAGIC){
        detail=a733_smp_refusal_detail(status,detail);
        sunstone_crumb_el3(SUNSTONE_CRUMB_EL3_STOP,(uint32_t)((status>15?15:status)<<12|(detail&0xfff)));
    }
    RESULT->completed_mask=status?0:255;
    RESULT->status=status;RESULT->detail=detail;RESULT->end_counter=a733_smp_counter();
    barrier();RESULT->stage=5;barrier();
    const int detached=usb0_detach();
    /* The terminal halt retains all CPUs, registers and reservations. The watchdog armed before the OS owns the
     * reset: this stop never feeds or disarms it. A stop the OS asked for ends in its own reset (resident_reset). */
    if(admitted&&status==OS_STOP_STATUS)resident_reset(detail,detached);
    for(;;)__asm__ volatile("wfe");
}
static int boot_state(void)
{
    uint64_t el,mpidr,sctlr;unsigned core;
    __asm__ volatile("mrs %0, CurrentEL":"=r"(el));if(el!=12)return 0;
    __asm__ volatile("mrs %0, mpidr_el1\n mrs %1, sctlr_el3":"=r"(mpidr),"=r"(sctlr));
    return a733_cpu_index(mpidr,&core) && !core && !(sctlr&A733_ENTRY_SCTLR_REJECT);
}
static int power_read(void *ctx,uintptr_t a,uint32_t *out)
{
    unsigned core=*(const unsigned *)ctx;
    if(!out || !boot_state() || !a733_smp_power_address(core,a,0))return 0;
    *out=read32(a);return 1;
}
static int power_write(void *ctx,uintptr_t a,uint32_t value)
{
    if(!boot_state() || !a733_smp_power_address(*(const unsigned *)ctx,a,1))return 0;
    write32(a,value);return 1;
}
static int power_barrier(void *ctx) {(void)ctx;if(!boot_state())return 0;barrier();return 1;}
static int now_us(void *ctx,uint64_t *out)
{(void)ctx;if(!out || !boot_state())return 0;*out=a733_smp_counter()/24;return 1;}
/* Name the admission stop. A refused contract stops with a733_smp_stop(1, 1); every stop below passes its detail through
 * a733_smp_refusal_detail, which turns that one into the refused term of include/a733_admission_refusal.h
 * (0x100 | term << 4 | sub). An image whose admission records no refusal keeps its detail. The macro follows the
 * definition of a733_smp_stop so the function itself, and its callers' symbol, are unchanged. */
__attribute__((weak)) uint64_t a733_smp_refusal_detail(unsigned status,uint64_t detail){(void)status;return detail;}
#define a733_smp_stop(status,detail) a733_smp_stop((status),a733_smp_refusal_detail((status),(detail)))
void a733_cached_boot_check(void)
{
    static uint64_t last __attribute__((section(".bss.a733_smp_monitor")));
    uint64_t now=a733_smp_counter();
    if(now<last || now>=admission.startup_deadline)a733_smp_stop(3,now);
    last=now;
}
static void wait_clear(uintptr_t address,uint32_t mask)
{
    do {a733_cached_boot_check();if(!(read32(address)&mask))return;}while(1);
}
#include "a733_el3_security.h"
#include "a733_el3_mbus.h"
void a733_smp_boot(void)
{
    volatile const struct a733_smp_contract *source=(void *)A733_SMP_CONTRACT_ADDRESS;
    volatile const uint64_t *in=(const volatile uint64_t *)source;
    uint64_t *out=(uint64_t *)&admission;
    for(unsigned i=0;i<sizeof(admission)/8;++i)out[i]=in[i];
    barrier();
    uint64_t retained_stop=0;
    if(admission.magic==A733_OS_CONTRACT_MAGIC){
        /* The boot keeps the card gate's boot-loop times in TAG (include/a733_card_fel_gate.h). */
        const uint32_t tag=read32(SUNSTONE_CRUMB_RTC+SUNSTONE_CRUMB_TAG);
        if(admission.boot_source==A733_BOOT_SOURCE_CARD)
            retained_stop=board_read_retained_stop(tag,(const volatile uint32_t *)(uintptr_t)SUNSTONE_CRUMB_RTC);
        sunstone_crumb_el3_start_tag(tag>>25==A733_CARD_LOOP_MAGIC>>1?tag:
            SUNSTONE_CRUMB_TAG_MAGIC<<16|(uint32_t)(admission.epoch&0xffff));
        sunstone_crumb_el3(SUNSTONE_CRUMB_EL3_ENTRY,0);
    }
    if(!boot_state() || !a733_smp_contract_valid(&admission,a733_smp_counter()) ||
       source->magic!=admission.magic || source->generation!=admission.generation ||
       (RESULT->magic==a733_smp_result_magic() && RESULT->generation==admission.generation))
        a733_smp_stop(1,1);
    admitted=1;
    /* WDT0 as the contract says it was armed, which the admission bound to the boot source (armed, no FEL flag, no
     * reset redirect). Readback can reject changed configuration; it cannot prove timer progress. Card reset uses the
     * normal ROM boot selection, so BOOT is not required low (0x03000024 bit 8). */
    if((read32(0x02050014)&0xffff)!=admission.watchdog_mode ||
       (read32(0x02050010)&0xffff)!=admission.watchdog_configuration ||
       (read32(0x02050018)&0xffff)!=admission.watchdog_output ||
       read32(0x07090108)!=admission.fel_flag ||
       read32(0x070501c0)!=admission.redirect_flag ||
       read32(0x070501c4)!=admission.redirect_entry ||
       read32(0x070501d4)!=admission.alternate_flag)a733_smp_stop(1,2);
    volatile uint64_t *r=(volatile uint64_t *)RESULT;
    for(unsigned i=0;i<sizeof(*RESULT)/8;++i)r[i]=0;
    RESULT->magic=a733_smp_result_magic();RESULT->epoch=admission.epoch;
    RESULT->generation=admission.generation;RESULT->start_counter=a733_smp_counter();
    RESULT->status=UINT64_MAX;RESULT->stage=1;
    /* The boot record, which EL1 reads in place of the contract (apps/os/admission.c). */
    if(!os_boot_prepare(&admission))a733_smp_stop(3,0x30c);
    extern int board_identity_prepare(uint64_t);
    if(!board_identity_prepare(admission.startup_deadline))a733_smp_stop(3,0x30a);
    if(!board_dram_restore_prepare(admission.boot_source,admission.startup_deadline,retained_stop))a733_smp_stop(3,0x30d);
    /* The runner wrote the bench volume over FEL: clean it to DRAM before any core maps it. */
    if(admission.volume_bytes&&
       a733_cpu_coherence_publish(admission.volume_base,admission.volume_bytes,admission.startup_deadline)!=1)
        a733_smp_stop(3,0x308);
    /* The contract carries no lease of its own: the generation, which admission requires nonzero, names this boot to the
     * monitor and to the secondary cores' startup. */
    a733_cached_prepare(admission.epoch,admission.startup_deadline,admission.generation);
    /* GICv3 security/routing sequence follows the existing EL3 monitor. */
    uint32_t ctlr=read32(0x03400000),banks=(read32(0x03400004)&31)+1;
    if(ctlr&(1u<<6))a733_smp_stop(2,2);
    /* MBUS back to boot0's 600 MHz before any secondary core is released:
     * the window runs from SRAM, and released cores would spin in DRAM
     * (include/a733_el3_mbus.h). */
    {unsigned mbus=a733_el3_mbus_restore();if(A733_MBUS_FAILED(mbus))a733_smp_stop(2,0x200u|mbus);}
    write32(0x03400000,ctlr&~7u);wait_clear(0x03400000,1u<<31);
    for(unsigned i=1;i<banks;++i)write32(0x03400180+i*4,UINT32_MAX);
    wait_clear(0x03400000,1u<<31);
    write32(0x03400000,(ctlr&~7u)|0x30);wait_clear(0x03400000,1u<<31);
    /* The image's fixed SPI table, configured while both groups are disabled.
     * Each source stays disabled until its device owner enables it. */
    int routed=a733_irq_table_route(admission.startup_deadline,a733_smp_counter);if(routed!=A733_IRQ_TABLE_ROUTED)a733_smp_stop(3,routed==A733_IRQ_TABLE_RWP_TIMEOUT?0x311:0x310);
    write32(0x03400000,(ctlr&~7u)|0x33);wait_clear(0x03400000,1u<<31);
    if((read32(0x03400000)&0x73)!=0x33)a733_smp_stop(2,3);
    uint64_t mpidr;__asm__ volatile("mrs %0, mpidr_el1":"=r"(mpidr));
    for(unsigned c=1;c<8;++c) {
        targets[c-1]=c;
        struct a733_cpu_start_config config={.ops={power_read,power_write,power_barrier,now_us},
            .context=&targets[c-1],.boot_mpidr=mpidr,.entry=(uintptr_t)a733_cpu_secondary_entry,
            .lease=admission.generation,.deadline=admission.startup_deadline/24,.core=c,
            .held=A733_CPU_START_RESIDENT};
        if(!a733_cpu_start_init(&power[c-1],&config) ||
           !a733_cpu_entry_native_init(&owners[c-1],&power[c-1],admission.epoch))a733_smp_stop(2,c+16);
        while(a733_cpu_entry_poll(&owners[c-1])==A733_CPU_ENTRY_PENDING) {}
        if(owners[c-1].state!=A733_CPU_ENTRY_DISPATCHED)a733_smp_stop(2,c+32);
    }
    /* The vendor's cold-boot security setup, before any core enters EL1:
     * the secondaries wait for the primary's continuation below. */
    /* The OS owns DMA0 from startup: EL3 opens it, sets every channel Non-secure and routes every channel to the CPU
     * (apps/os/dma-open.c). Check its state before the generic setup writes its security. */
    unsigned dma_fault=os_dma_open_check();
    if(dma_fault)a733_smp_stop(3,0x340+dma_fault);
    a733_el3_security_setup();
    dma_fault=os_dma_open_prepare(admission.startup_deadline);
    if(dma_fault)a733_smp_stop(3,0x340+dma_fault);
    RESULT->stage=2;barrier();
    a733_cpu_primary_continue(admission.epoch);
    a733_smp_stop(2,4);
}

