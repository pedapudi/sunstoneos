/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "a733_typec_native.h"
#include "sunstone_stack_callbacks.h"
#include "a733_platform_locks.h"
#include "a733_counter_clock.h"
#include "a733_clock_reference.h"
#include "a733_mapping_check.h"
#include "a733_mmio.h"
#include "a733_range.h"
#include "a733_task_context.h"
#include "sunstone_board.h"
#include "a733_usb_supply.h"
#include "task.h"
#include <stddef.h>
#define BASE UINT32_C(0x07084000)
#define BGR UINT32_C(0x0701019c)
#define APBS1 UINT32_C(0x07010010)
#define CCU UINT32_C(0x02002000)
#define SHARED (A733_CLOCK_APBS1|A733_CLOCK_REF|A733_CLOCK_OSC)
/* The power task's pin lock retry after a write that found it busy: a small multiple of one register operation. */
#define POWER_RETRY_US UINT64_C(50)
static void notify(void *task){xTaskNotifyGive((TaskHandle_t)task);}
static struct a733_typec_native *instance;
static int same(const void *a,const void *b,size_t bytes)
{const unsigned char *x=a,*y=b;for(size_t i=0;i<bytes;i++)if(x[i]!=y[i])return 0;return 1;}
static int intact(struct a733_typec_native *n)
{return n&&n->self==n&&instance==n&&same(&n->config,&n->sealed,sizeof(n->config));}
static int current(void *p)
{struct a733_typec_native *n=p;return intact(n)&&a733_task_context_owner_el1(n->config.provider_task);}
/* A revoke wakes both owners: the provider steps to its shutdown and the power task drives PL8 low. Only from a task at
 * EL1 outside interrupts and critical sections (a revoke can come from an interrupt, or from the EL3 stop); there the
 * owners' own wait bounds still apply. */
static void revoked(void *p)
{
    struct a733_typec_native *n=p;uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL":"=r"(el));
    if(!intact(n)||el!=4||!a733_task_context_any_no_el_check())return;
    if(n->config.provider_task)notify(n->config.provider_task);
    if(n->config.power_task)notify(n->config.power_task);
}
static int now(void *p,uint64_t *out)
{
    struct a733_typec_native *n=p;
    if(!intact(n)||!a733_platform_lock_live(n->config.locks)||
       SS_STACK_CALL(a733_platform_locks.now, n->config.locks->now)(n->config.locks->context,out)!=1)return 0;
    uint64_t deadline=atomic_load_explicit(&n->stop_deadline,memory_order_acquire);
    uint64_t shared=n->config.locks->deadline?SS_STACK_CALL(a733_platform_locks.deadline, n->config.locks->deadline)(n->config.locks->context):0;
    return (!deadline||*out<deadline)&&(!shared||*out<shared);
}
static int outside(void *p,const void *x,unsigned long bytes)
{
    struct a733_typec_native *n=p;
    return intact(n)&&a733_ranges_disjoint(n,sizeof(*n),x,bytes)&&
        a733_clock_storage_disjoint(n->config.clocks,x,bytes)&&
        a733_rail_storage_disjoint(n->config.rails,x,bytes)&&
        a733_ranges_disjoint(n->config.pins,sizeof(*n->config.pins),x,bytes)&&
        a733_ranges_disjoint(n->config.pmic,sizeof(*n->config.pmic),x,bytes)&&
        a733_ranges_disjoint(n->config.locks,sizeof(*n->config.locks),x,bytes)&&
        a733_ranges_disjoint(n->config.locks->context,sizeof(struct a733_counter_clock),x,bytes)&&
        a733_pmic_outside(n->config.pmic,x,bytes)==1;
}
static int ownership(struct a733_typec_native *n,unsigned require_pin)
{
    if(!intact(n)||n->clock.owner!=n->config.electrical.owner||n->clock.shared!=SHARED||
       n->clock.exclusive!=A733_CLOCK_S_TWI1||n->rail.owner!=n->clock.owner||
       (require_pin&&n->pin.owner!=n->clock.owner))return -1;
    enum a733_clock_result c=a733_clock_token_status(n->config.clocks,&n->clock);
    enum a733_rail_result r=a733_rail_status(n->config.rails,&n->rail);
    if(c==A733_CLOCK_BUSY||r==A733_RAIL_BUSY)return 0;
    if(c!=A733_CLOCK_OK||r!=A733_RAIL_READY)return -1;
    return 1;
}
static int authority(struct a733_typec_native *n,unsigned require_pin)
{
    int owned=ownership(n,require_pin);if(owned!=1)return owned;
    enum a733_pmic_status m=a733_pmic_live(n->config.pmic,&n->pmic_lifetime);
    return m==A733_PMIC_READY?1:m==A733_PMIC_BUSY?0:-1;
}
static int live(void *p)
{struct a733_typec_native *n=p;return current(n)&&!n->setup_fault&&!n->bus_fault?authority(n,1):-1;}
static int bus_current(void *p){return current(p);}
static int bus_auth(void *p)
{struct a733_typec_native *n=p;return n->stage==9?live(n):-1;}
static int bus_enter(void *p,uint64_t d)
{
    struct a733_typec_native *n=p;int held=0,r=live(n);
    if(r!=1)return r;
    uint64_t stop=atomic_load_explicit(&n->stop_deadline,memory_order_acquire);
    if(stop&&d>stop)d=stop;
    if(n->held)return -1;
    enum a733_pins_result pins=a733_pins_held_banked(n->config.pins,&n->pin,&held,d);
    if(pins==A733_PINS_BUSY)return 0;
    if(pins!=A733_PINS_OK||!held)return -1;
    r=a733_platform_lock_step(n->config.locks,A733_PLATFORM_I2C1_LOCK,d);
    if(r!=1)return r;
    n->held=(unsigned)A733_PLATFORM_I2C1_LOCK+1;return 1;
}
/* Each register access confirms the bus is still the provider's. live() is 0 while another owner is inside the rail
 * lease registry (a733_rail_leases.c enter, a try-lock): that is no revocation, and the last answer stands; the engine's
 * authenticate before each step waits on it instead (bus_auth). Refusing the access on it turned contention into a bus
 * fault mid-transfer: all-services runs on 3-3 failed SETUP's writes at random bytes, with no transfer deadline passed
 * and every ownership check passing when looked at again. */
static int bus_owned(struct a733_typec_native *n)
{return current(n)&&n->held==(unsigned)A733_PLATFORM_I2C1_LOCK+1&&!n->bus_fault&&live(n)>=0&&
    !atomic_load_explicit(&n->config.clocks->failed,memory_order_acquire)&&
    !(atomic_load_explicit(&n->config.locks->retained,memory_order_acquire)&(1u<<A733_PLATFORM_I2C1_LOCK))&&
    xSemaphoreGetMutexHolder(n->config.locks->mutex[A733_PLATFORM_I2C1_LOCK])==(TaskHandle_t)n->config.provider_task;}
static void bus_leave(void *p)
{struct a733_typec_native *n=p;if(!bus_owned(n)){n->bus_fault=1;return;}
 a733_platform_lock_leave(n->config.locks,A733_PLATFORM_I2C1_LOCK);n->held=0;}
/* A provider-task fault's containment once stage 8 has opened S_TWI1: its gate off, then its reset asserted (R_CCU+0x19c
 * bits 1 and 17, the order of stop phases 6 and 7), under the register lock. The word is shared with S_TWI0, the PMIC
 * bus (bits 0 and 16), whose bits are kept; APBS1, the parent, is never written. The PMIC rails stay as the PMIC's
 * other clients need them, and VBUS is the power task's to switch off (the revoke below). Only between stage 8 and
 * the stop's phase 7, which leaves the bits cleared itself. */
static int bus_clear(struct a733_typec_native *n,uint64_t until);
/* A bus clear takes at most 9 pulses of two 10 us levels and four more levels, about 220 us; a clear in containment may
 * run past the stop's deadline, so it is bounded on the raw counter at twice that. */
#define CONTAIN_CLEAR_US UINT64_C(500)
static void block_off(struct a733_typec_native *n,unsigned held)
{
    if(!n->opened||n->stop_phase>=8)return;
    uint64_t t;
    n->block=A733_FAULT_BLOCK_UNKNOWN;
    if(!held&&(SS_STACK_CALL(a733_platform_locks.now, n->config.locks->now)(n->config.locks->context,&t)!=1||
       a733_platform_lock_step(n->config.locks,A733_PLATFORM_REGISTER_LOCK,t+A733_FAULT_LOCK_US)!=1))return;
    uint32_t v=a733_mmio_read32_dsb_sy_both(BGR);
    /* A fault can land inside a transfer to the FUSB302. Reset in the middle of a byte, the controller leaves the device
     * driving SDA, and a later reset of the board keeps it so: entry 1797262662786320820-62e0b2ac found SDA held low
     * through the next boot's bus clear, and only a power cycle cleared it. So, while the block is open, the controller is
     * disabled and the bus cleared and ended with a STOP before the gate and reset, also past the stop's deadline (a
     * containment at the deadline is the case that needs it most): bounded on the raw counter by CONTAIN_CLEAR_US. */
    if((v&0x20002)==0x20002&&current(n)&&
       SS_STACK_CALL(a733_platform_locks.now, n->config.locks->now)(n->config.locks->context,&t)==1&&
       ((a733_mmio_read32_dsb_sy_both(BASE+0x10)&255u)!=0xf8||(a733_mmio_read32_dsb_sy_both(BASE+0x20)&0x30)!=0x30)){
        ++n->fault_clears;a733_mmio_write32_dsb_sy_both(BASE+0xc,0);(void)bus_clear(n,t+CONTAIN_CLEAR_US);
        v=a733_mmio_read32_dsb_sy_both(BGR);
    }
    a733_mmio_write32_dsb_sy_both(BGR,v&~UINT32_C(2));a733_mmio_write32_dsb_sy_both(BGR,v&~UINT32_C(0x20002));
    n->block=A733_FAULT_BLOCK_OFF;
    if(!held)a733_platform_lock_leave(n->config.locks,A733_PLATFORM_REGISTER_LOCK);
}
/* A provider-task fault holding the lock `held` (n->held's encoding; 0 none). The I2C lock is given back first, as no
 * platform lock is taken inside another; at the first fault, the fault number and the block's containment; then the
 * register lock, if held, is given back. n->held is left as it was: the fault paths and the stop read it as before. */
static void contain(struct a733_typec_native *n,unsigned held)
{
    if(held==(unsigned)A733_PLATFORM_I2C1_LOCK+1){
        configASSERT(a733_platform_lock_retain(n->config.locks,A733_PLATFORM_I2C1_LOCK)==1);held=0;}
    if(!n->fault_order){(void)a733_fault_order_take(&n->fault_order);block_off(n,held==(unsigned)A733_PLATFORM_REGISTER_LOCK+1);}
    if(held)configASSERT(a733_platform_lock_retain(n->config.locks,(enum a733_platform_lock)(held-1))==1);
}
static void bus_retain(void *p)
{struct a733_typec_native *n=p;if(!current(n))return;
 contain(n,n->held);n->bus_fault=1;a733_typec_revoke(&n->provider);}
static int bus_read(void *p,uintptr_t a,uint32_t *out)
{
    uint64_t t;
    if(!out||a<BASE||!bus_owned(p)||!now(p,&t))return 0;
    switch(a-BASE){case 8:case 0xc:case 0x10:case 0x14:case 0x18:case 0x1c:case 0x20:
    case 0x200:case 0x210:case 0x214:case 0x218:case 0x21c:*out=a733_mmio_read32_dsb_sy_both(a);return 1;default:return 0;}
}
static int bus_write(void *p,uintptr_t a,uint32_t v)
{
    uint64_t t;
    if(v>255||(a!=BASE+8&&a!=BASE+0xc)||
       (a==BASE+0xc&&v!=0x48&&v!=0x4c&&v!=0x58&&v!=0x68)||!bus_owned(p)||!now(p,&t))return 0;
    a733_mmio_write32_dsb_sy_both(a,v);return 1;
}
static int at(uintptr_t a)
{
    static const struct a733_mapping_rule device={A733_MAPPING_READ_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_ANY}},0,1};
    return a733_mapping_check(aarch64_device_translate,a,a,&device);
}
static int before(struct a733_typec_native *n)
{
    uint64_t t;
    return current(n)&&now(n,&t)&&!atomic_load_explicit(&n->config.clocks->failed,memory_order_acquire)&&
        a733_deadline_admit(t,&n->last_now,n->deadline);
}
static int observed(struct a733_typec_native *n,uintptr_t a,uint32_t mask,uint32_t v)
{
    if(!before(n))return 0;uint32_t r=a733_mmio_read32_dsb_sy_both(a);
    if((r&mask)!=v){if(!n->check_address){n->check_address=(uint32_t)a;n->check_value=r;}return 0;}
    return before(n);
}
static int update(struct a733_typec_native *n,uintptr_t a,uint32_t mask,uint32_t value)
{if(!before(n))return 0;uint32_t v=(a733_mmio_read32_dsb_sy_both(a)&~mask)|(value&mask);if(!before(n))return 0;
 a733_mmio_write32_dsb_sy_both(a,v);return observed(n,a,UINT32_MAX,v);}
/* The time for a bus clear: now() within the stop's and the shared deadline, or, with until set, the raw counter before
 * until (a containment's clear, which may run past those deadlines). */
static int clear_time(struct a733_typec_native *n,uint64_t until,uint64_t *t)
{
    if(!until)return now(n,t);
    return SS_STACK_CALL(a733_platform_locks.now, n->config.locks->now)(n->config.locks->context,t)==1&&*t<until;
}
/* SCL at 100 kHz needs 4.7 us low and 4.0 us high (UM10204 table 10): each line level is held 10 us. */
static int line(struct a733_typec_native *n,uint32_t level,uint64_t until)
{
    uint64_t start,t;a733_mmio_write32_dsb_sy_both(BASE+0x20,level);
    if(!clear_time(n,until,&start))return 0;
    do{if(!clear_time(n,until,&t))return 0;}while(t-start<10);
    return 1;
}
static int bus_clear(struct a733_typec_native *n,uint64_t until)
{
    /* LCR: bit 0 SDA output enable, 1 SDA level, 2 SCL output enable, 3 SCL level, 4 and 5 the SDA and SCL states.
     * UM10204 rev. 7 section 3.1.16: a device holding SDA low is clocked with SCL until it releases SDA, then the master
     * sends a STOP. SCL is pulsed with SDA left to the device (0x0c high, 0x04 low) and SDA is read with SCL high. Once
     * SDA is high, SCL stays high: a START (SDA falling, 0x0d) then a STOP (SDA rising, 0x0f) end the transfer with no
     * further SCL falling edge. Another falling edge would shift out the device's next read bit, and a 0 there holds SDA
     * low through the STOP (a byte stopped mid-read in STATUS1, 0x28, does exactly that). */
    ++n->bus_clears;
    unsigned pulses=0,scl_low=0,sda_high=0;
    if(!line(n,0xc,until))return 0;
    for(;pulses<9&&!(a733_mmio_read32_dsb_sy_both(BASE+0x20)&0x10);++pulses){
        if(!line(n,0x4,until))return 0;
        /* Whether the forced low reached the SCL line (it did not if SCL is held high elsewhere or the pin is not on
         * S_TWI1), and whether SDA was ever seen high while SCL was low. */
        const uint32_t low=a733_mmio_read32_dsb_sy_both(BASE+0x20);
        scl_low|=!(low&0x20);sda_high|=!!(low&0x10);
        if(!line(n,0xc,until))return 0;
    }
    /* START and STOP with SCL high, then both lines back to the controller. */
    if(!line(n,0xd,until)||!line(n,0xf,until)||!line(n,0,until)||!current(n)||!clear_time(n,until,&(uint64_t){0}))return 0;
    /* Still busy: the report gives the line control word in bits 7:0, the found one in bits 15:8, the pulses given in
     * bits 19:16, SCL seen low under a forced low in bit 20 and SDA seen high between pulses in bit 21. */
    const uint32_t after=a733_mmio_read32_dsb_sy_both(BASE+0x20);
    if((after&0x3f)==0x30)return 1;
    /* A containment's clear (until set) runs with the controller stopped mid-transfer: given the lines back, it still
     * drives SCL low until the gate and reset that follow (entry 1797273178851669843-e3b34459 read 0x10 after it). That
     * is no fault of the bus, and recording it would hide the fault that started the containment. */
    if(!until&&!n->check_address){n->check_address=(uint32_t)(BASE+0x20);
        n->check_value=(after&255u)|(n->lcr_found&255u)<<8|pulses<<16|scl_low<<20|sda_high<<21;}
    return 0;
}
static int snapshot(struct a733_typec_native *n,unsigned i)
{
    enum a733_rail rail=(enum a733_rail)n->wiring->supplies[i];
    if(!n->requests[i].id){enum a733_pmic_status r=a733_pmic_submit(n->config.pmic,n->clock.owner,&n->rail,rail,n->deadline,&n->requests[i]);return r==A733_PMIC_BUSY||r==A733_PMIC_PENDING?0:-1;}
    enum a733_pmic_status r=a733_pmic_result(n->config.pmic,&n->requests[i],&n->supplies[i]);
    if(r==A733_PMIC_BUSY||r==A733_PMIC_PENDING)return 0;
    struct a733_pmic_snapshot *s=&n->supplies[i];
    return r==A733_PMIC_COMPLETE&&s->rail==rail&&!s->page_before&&!s->page_after&&
        s->chip==3&&!s->revision&&s->decoded==1&&s->enabled==1&&a733_usb_supply_ok(rail,s->programmed_uv,0)?1:-1;
}
static int prepare(void *p,uint64_t d)
{
    struct a733_typec_native *n=p;int r=0,owned=0;
    if(!current(n)||n->setup_fault||n->held)return -1;
    n->deadline=d;if(!before(n))goto fault;
    switch(n->stage){
    case 0:{enum a733_clock_result x=a733_clock_acquire(n->config.clocks,n->config.electrical.owner,SHARED,A733_CLOCK_S_TWI1,d,&n->clock);
        if(x==A733_CLOCK_BUSY)return 0;if(x!=A733_CLOCK_OK)goto fault;++n->stage;break;}
    case 1:{enum a733_rail_result x=a733_rail_acquire(n->config.rails,n->config.electrical.owner,
        A733_RAIL_BIT(n->wiring->supplies[0])|A733_RAIL_BIT(n->wiring->supplies[1]),0,d,&n->rail);
        if(x==A733_RAIL_BUSY)return 0;if(x!=A733_RAIL_PENDING)goto fault;++n->stage;break;}
    case 2:{enum a733_rail_result x=a733_rail_poll(n->config.rails,&n->rail);
        if(x==A733_RAIL_BUSY||x==A733_RAIL_PENDING)return 0;if(x!=A733_RAIL_READY)goto fault;++n->stage;break;}
    case 3:{enum a733_pmic_status x=a733_pmic_identity(n->config.pmic,&n->pmic_lifetime);
        if(x==A733_PMIC_BUSY)return 0;if(x!=A733_PMIC_READY)goto fault;
        x=a733_pmic_live(n->config.pmic,&n->pmic_lifetime);
        if(x==A733_PMIC_BUSY||x==A733_PMIC_PENDING)return 0;if(x!=A733_PMIC_READY)goto fault;++n->stage;break;}
    case 4:case 5:r=snapshot(n,n->stage-4);if(r<0)goto fault;if(r)++n->stage;break;
    case 6:{
        static const uintptr_t pages[]={BASE,0x07010000,0x07025000,0x07090000,CCU};
        if(!at(pages[n->index]))goto fault;if(++n->index==5){n->index=0;++n->stage;}break;}
    case 7:{
        r=authority(n,0);if(r<0)goto fault;if(!r)return 0;
        enum a733_pins_result x=a733_pins_acquire_banked(n->config.pins,n->clock.owner,n->pin_requests,4,&n->pin,d);
        if(x==A733_PINS_BUSY)return 0;if(x!=A733_PINS_OK)goto fault;
        atomic_store_explicit(&n->gpio_ready,1,memory_order_release);notify(n->config.power_task);++n->stage;break;}
    case 8:
        n->fault_point=1;r=authority(n,1);if(r<0)goto fault;if(!r)return 0;
        n->fault_point=2;{enum a733_pins_result x=a733_pins_held_banked(n->config.pins,&n->pin,&owned,d);
         if(x==A733_PINS_BUSY)return 0;if(x!=A733_PINS_OK||!owned)goto fault;}
        n->fault_point=3;r=a733_platform_lock_step(n->config.locks,A733_PLATFORM_REGISTER_LOCK,d);
        if(r<0)goto fault;if(!r)return 0;
        n->held=1;n->fault_point=4;
        /* S_TWI1 shares TWI0's register set. The PMU registers of S_TWI0 are
         * absent from its manual register map and are never probed here. */
        /* A warm watchdog reset keeps the R_CCU domain, so a run that ended inside its stop leaves S_TWI1 clocked and
         * configured (entries 1797234664823273424-7acd3bf8 and 1797234928953078881-ada0f697 refused here). The OS owns
         * S_TWI1 and nothing else in the image uses it: whatever is found, preparation gates it off and asserts its
         * reset (the stop's order below), then releases the reset and opens the gate, so the controller starts from
         * reset and the reset-value checks that follow prove the reset worked. The found word is kept. */
        if(!before(n))goto fault;
        n->bgr_found=a733_mmio_read32_dsb_sy_both(BGR);
        if((n->bgr_found&2)&&!update(n,BGR,2,0))goto fault;
        if((n->bgr_found&0x20000)&&!update(n,BGR,0x20000,0))goto fault;
        if(!observed(n,BGR,0x20002,0)||!before(n))goto fault;
        n->opened=1; /* The gate and reset are off (reset above): from here a fault gates and resets S_TWI1 (block_off). */
        /* APBS1 (R_CCU+0x10, manual 4.2.5.3; ccu-sun60iw2-r.c r_apbs1_clk): source in bits 26:24, divider M+1 in bits
         * 4:0. Source 0 is the raw DCXO, source 4 SYS_CLK24M, the normalized PLL_REF output. APBS1 is shared (the PMIC's
         * S_TWI0, the S_UARTs, S_TWI2) and this adapter holds only a shared lease, so it never writes APBS1: it takes
         * the rate APBS1 runs at and derives the bus divider from it. The boot firmware hands off 0x04000000; another
         * documented source or M is used as found. Sources 1 to 3 (32 kHz, the internal oscillator, a PLL this adapter
         * holds no lease on) are refused. */
        n->fault_point=5;uint32_t apbs1=a733_mmio_read32_dsb_sy_both(APBS1),oscillator=a733_mmio_read32_dsb_sy_both(UINT32_C(0x07090160));
        n->apbs1_found=apbs1;n->oscillator_found=oscillator;
        if(!before(n)||(apbs1&~UINT32_C(0x0700001f)))goto fault;
        {const uint32_t source=apbs1>>24&7u,m=(apbs1&31u)+1u;
         if(source==0){if((oscillator&UINT32_C(0x10000002))!=UINT32_C(0x10000002))goto fault;n->input_hz=a733_clock_dcxo_hz(oscillator)/m;}
         else if(source==4){
             if(!a733_clock_ref24_valid(oscillator,a733_mmio_read32_dsb_sy_both(CCU))||!before(n))goto fault;n->input_hz=24000000u/m;}
         else goto fault;}
        n->fault_point=6;if(!a733_twi_divider(n->input_hz,&n->divider,&n->rate_hz))goto fault;
        n->fault_point=7;if(!update(n,BGR,0x20000,0x20000)||!update(n,BGR,2,2))goto fault;
        /* The FUSB302 is outside the SoC: a watchdog reset during a transfer can leave it holding SDA low, and the
         * controller then starts from reset on a busy bus (entry 1797235791868363354-1f2958aa: TWI_STAT 0xf9 after the
         * reset). As the boot loader does (u-boot sunxi_i2c.c i2c_set_clock, twi_send_clk_9pulse) and the I2C bus-clear
         * procedure describes (UM10204 3.1.16), a bus whose lines are not both high gets up to nine SCL pulses through
         * the line control register until the device releases SDA, then a STOP. */
        n->lcr_found=a733_mmio_read32_dsb_sy_both(BASE+0x20);n->stat_found=a733_mmio_read32_dsb_sy_both(BASE+0x10);
        if((n->lcr_found&0x30)!=0x30&&!bus_clear(n,0))goto fault;
        if(!observed(n,BASE+0xc,0xfc,0)||!observed(n,BASE+0x10,255,0xf8)||
           !observed(n,BASE+0x200,0x80000003,0)||!observed(n,BASE+0x210,3,0)||
           !observed(n,BASE+0x214,0xffff0000,0)||!observed(n,BASE+0x218,0x01000100,0)||
           !observed(n,BASE+0x21c,0x007f007f,0)||!observed(n,BASE+0x18,1,0)||
           !observed(n,BASE+0x20,0x35,0x30)||!update(n,BASE+0x14,255,n->divider)||
           !update(n,BASE+0x1c,3,0)||!update(n,BASE+0xc,0xfd,0x40))goto fault;
        a733_platform_lock_leave(n->config.locks,A733_PLATFORM_REGISTER_LOCK);n->held=0;n->fault_point=8;
        if(!before(n)||!a733_twi_init_controller(&n->bus,&n->bus_ops,n,n->divider,
           (enum a733_twi_controller)n->wiring->typec_i2c_controller,1))goto fault;
        ++n->stage;break;
    case 9:r=live(n);if(r<0||!before(n))goto fault;return r;
    default:goto fault;
    }
    if(!before(n))goto fault;return 0;
fault:
    /* An APBS1 or oscillator word this adapter cannot use: the report gives APBS1 as the failed check. */
    if(n->fault_point==5&&!n->check_address){n->check_address=(uint32_t)APBS1;n->check_value=n->apbs1_found;}
    contain(n,n->held);n->setup_fault=1;a733_typec_revoke(&n->provider);return -1;
}
static int vbus(void *p,unsigned on,uint64_t d)
{
    struct a733_typec_native *n=p;
    if(!current(n)||on>1||!atomic_load_explicit(&n->gpio_ready,memory_order_acquire))return -1;
    if(atomic_load_explicit(&n->stop_deadline,memory_order_acquire)){
        if(on)return -1;
        unsigned r=atomic_load_explicit(&n->power_stopped,memory_order_acquire);
        return r==1?1:r==2?-1:0;
    }
    if(on&&(live(n)!=1||atomic_load_explicit(&n->provider.revoked,memory_order_acquire)))return -1;
    unsigned command=atomic_load_explicit(&n->command,memory_order_acquire);
    if(command){
        unsigned r=atomic_load_explicit(&n->result,memory_order_acquire);
        if(!r)return 0;
        atomic_store_explicit(&n->command,0,memory_order_release);
        if(r!=1)return -1;
        return atomic_load_explicit(&n->output_state,memory_order_acquire)==(on?2u:1u)?1:0;
    }
    atomic_store_explicit(&n->result,0,memory_order_relaxed);
    atomic_store_explicit(&n->command_deadline,d,memory_order_relaxed);
    if(on)n->enable_issued=1;
    atomic_store_explicit(&n->command,on?2u:1u,memory_order_release);notify(n->config.power_task);return 0;
}
static int irq(void *p,unsigned *level,uint64_t d)
{
    struct a733_typec_native *n=p;uint32_t value;
    if(!current(n)||n->held||live(n)!=1||!level)return -1;
    enum a733_pins_result r=a733_pins_read_inputs_banked(n->config.pins,&n->pin,
        n->wiring->irq_bank,1u<<n->wiring->irq_pin,&value,d);
    if(r==A733_PINS_BUSY)return 0;if(r!=A733_PINS_OK)return -1;*level=!!(value&(1u<<n->wiring->irq_pin));return 1;
}
int a733_typec_native_init(struct a733_typec_native *n,const struct a733_typec_native_config *c)
{
    if(!n||n->self||instance||!c||xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED||
       !c->clocks||!c->pins||!c->rails||!c->pmic||!c->locks||!c->provider_task||!c->power_task||
       c->provider_task==c->power_task||!c->locks->initialized||c->locks->now!=a733_counter_clock_now||
       c->clocks->now!=c->locks->now||c->clocks->context!=c->locks->context||
       c->rails->binding.clocks!=c->clocks||c->pmic->self!=c->pmic||c->pmic->clocks!=c->clocks||
       c->pmic->rails!=c->rails||c->pmic->pins!=c->pins||
       a733_pmic_outside(c->pmic,n,sizeof(*n))!=1||
       a733_pmic_outside(c->pmic,c,sizeof(*c))!=1)return 0;
    const void *objects[]={n,c,c->clocks,c->rails,c->pins,c->pmic,c->locks,c->locks->context};
    const size_t sizes[]={sizeof(*n),sizeof(*c),sizeof(*c->clocks),sizeof(*c->rails),sizeof(*c->pins),sizeof(*c->pmic),sizeof(*c->locks),sizeof(struct a733_counter_clock)};
    for(unsigned i=0;i<8;i++)for(unsigned j=i+1;j<8;j++)if(!a733_ranges_disjoint(objects[i],sizes[i],objects[j],sizes[j]))return 0;
    for(unsigned i=2;i<sizeof(objects)/sizeof(*objects);++i)
        if(objects[i]!=c->rails && !a733_rail_storage_disjoint(c->rails,objects[i],sizes[i]))return 0;
    for(unsigned i=0;i<sizeof(objects)/sizeof(*objects);++i)
        if(objects[i]!=c->clocks && !a733_clock_storage_disjoint(c->clocks,objects[i],sizes[i]))return 0;
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    if(!board || board->usb_port_count!=1)return 0;
    const struct sunstone_usb_port *w=&board->usb_ports[0];
    /* This adapter implements the FUSB302 on S_TWI1. Another controller
     * requires its own register provider, while GPIO routing remains data. */
    if(w->controller!=2 || w->typec_i2c_controller!=A733_TWI_R1 || w->typec_address!=0x22 ||
       w->vbus_active_high!=1 || w->vbus_pin>31 || w->irq_pin>31 ||
       w->scl_pin>31 || w->sda_pin>31 || w->supplies[0]>=A733_RAIL_COUNT ||
       w->supplies[1]>=A733_RAIL_COUNT)return 0;
    n->self=n;n->config=*c;n->sealed=*c;n->wiring=w;
    const unsigned pins[]={w->vbus_pin,w->irq_pin,w->scl_pin,w->sda_pin};
    const unsigned banks[]={w->vbus_bank,w->irq_bank,w->scl_bank,w->sda_bank};
    /* The pins start from whatever they hold: PL8, the SY6280 enable, becomes an output driven low, so VBUS is off
     * whatever a boot stage left, and the port's state machine starts from there. PL9 is the FUSB302 INT_N, an EINT at level low (vendor sun60i-a733-orangepi-zero3w.dts, fusb302 node). The
     * bank keeps the reset debounce, LOSC with no divider: the vendor tree names no input-debounce for r_pio. */
    for(unsigned i=0;i<4;i++)n->pin_requests[i]=(struct a733_pin_request_banked){
        .bank=banks[i],.pin=pins[i],
        .desired={i==0?1u:i==1?14u:w->i2c_function,0,0},.output_value=0,.irq_mode=i==1?3u:0u};
    n->bus_ops=(struct a733_twi_ops){
        .now=SS_STACK_BIND(a733_twi_ops.now, now),
        .authenticate=SS_STACK_BIND(a733_twi_ops.authenticate, bus_auth),
        .enter=SS_STACK_BIND(a733_twi_ops.enter, bus_enter),
        .leave=SS_STACK_BIND(a733_twi_ops.leave, bus_leave),
        .retain=SS_STACK_BIND(a733_twi_ops.retain, bus_retain),
        .read=SS_STACK_BIND(a733_twi_ops.read, bus_read),
        .write=SS_STACK_BIND(a733_twi_ops.write, bus_write),
        .current=SS_STACK_BIND(a733_twi_ops.current, bus_current),
    };
    atomic_init(&n->gpio_ready,0);atomic_init(&n->command,0);atomic_init(&n->result,0);
    atomic_init(&n->output_state,0);atomic_init(&n->command_deadline,0);
    atomic_init(&n->stop_deadline,0);atomic_init(&n->stop_power_ready,0);
    atomic_init(&n->provider_stopped,0);atomic_init(&n->power_stopped,0);
    struct a733_typec_config cfg=c->electrical;
    cfg.ops=(struct a733_typec_ops){
        .outside=SS_STACK_BIND(a733_typec_ops.outside, outside),
        .now=SS_STACK_BIND(a733_typec_ops.now, now),
        .servicing=SS_STACK_BIND(a733_typec_ops.servicing, current),
        .prepare=SS_STACK_BIND(a733_typec_ops.prepare, prepare),
        .live=SS_STACK_BIND(a733_typec_ops.live, live),
        .vbus=SS_STACK_BIND(a733_typec_ops.vbus, vbus),
        .irq=SS_STACK_BIND(a733_typec_ops.irq, irq),
        .revoked=SS_STACK_BIND(a733_typec_ops.revoked, revoked),
    };cfg.context=n;cfg.bus=&n->bus;
    instance=n;return a733_typec_init(&n->provider,&cfg);
}
static int power_stop_for(struct a733_typec_native *n,uint64_t t,unsigned reason);
#define power_stop(n,t) power_stop_for(n,t,why)
static int power_stop_for(struct a733_typec_native *n,uint64_t t,unsigned reason)
{
    if(!n->stop_reason)n->stop_reason=reason;
    a733_typec_revoke(&n->provider);
    if(!n->power_shutdown_deadline){
        if(!a733_deadline_after(t,5000,&n->power_shutdown_deadline)){n->power_fault=1;return 0;}
    }
    if(t>=n->power_shutdown_deadline&&atomic_load_explicit(&n->output_state,memory_order_acquire)!=1){n->power_fault=1;return 0;}
    return 1;
}
/* Publish the power task's answer; the first answer to a command wakes the provider task waiting on it. */
static void answer(struct a733_typec_native *n,unsigned command,unsigned value)
{
    if(!atomic_exchange_explicit(&n->result,value,memory_order_acq_rel)&&command)notify(n->config.provider_task);
}
int a733_typec_native_power_poll(struct a733_typec_native *n)
{
    if(!intact(n)||!a733_task_context_owner_el1(n->config.power_task))return -1;
    if(atomic_load_explicit(&n->power_stopped,memory_order_acquire))return -1;
    if(n->power_fault)return -1;
    if(!atomic_load_explicit(&n->gpio_ready,memory_order_acquire))return 0;
    uint64_t t,d;
    if(!now(n,&t)||!a733_deadline_after(t,1000,&d)||!a733_monotonic_advance(t,&n->power_now)){
        a733_typec_revoke(&n->provider);n->power_fault=1;return -1;}
    uint64_t stop_deadline=atomic_load_explicit(&n->stop_deadline,memory_order_acquire);
    if(stop_deadline)d=stop_deadline;
    unsigned command=atomic_load_explicit(&n->command,memory_order_acquire);
    unsigned output=atomic_load_explicit(&n->output_state,memory_order_acquire);
    if(stop_deadline&&command==2&&output!=2)return 0;
    unsigned stop=atomic_load_explicit(&n->provider.revoked,memory_order_acquire)||n->power_fault,why=stop?4u:0u;
    if(output==2||command==2){
        uint64_t progress=atomic_load_explicit(&n->provider.progress_until,memory_order_acquire);
        uint64_t power=atomic_load_explicit(&n->provider.power_until,memory_order_acquire);
        if(!progress||!power||t>=progress||t>=power){if(!stop)why=3;stop=1;}
    }
    /* Shutdown cannot depend on a live PMIC task: its shared I2C mutex may
     * already be retained. The permanent clock/rail/pin ownership remains. */
    /* BUSY is momentary contention and admits no conclusion: with no stop input the source stays as it is and the task
     * polls again after POWER_RETRY_US. The provider's progress and power deadlines still bound VBUS: a contention that
     * outlasts them stops the source at the next poll. */
    n->power_retry=0;
    int owned=ownership(n,1);
    if(!owned&&!stop){n->power_retry=1;return 1;}
    if(owned!=1){
        why=1;(void)power_stop(n,t);
        if(owned<0)n->power_fault=1;
        return -1;
    }
    if(output==2&&!stop){
        uint32_t level=0;
        enum a733_pins_result x=a733_pins_read_inputs_banked(n->config.pins,&n->pin,
            n->wiring->irq_bank,1u<<n->wiring->irq_pin,&level,d);
        if(x==A733_PINS_BUSY)n->power_retry=1;
        else if(x!=A733_PINS_OK){why=5;(void)power_stop(n,t);n->power_fault=1;return -1;}
        else if(!(level&(1u<<n->wiring->irq_pin))){why=2;stop=1;}
    }
    if(stop&&!power_stop(n,t))return -1;
    if(stop&&d>n->power_shutdown_deadline)d=n->power_shutdown_deadline;
    unsigned desired=stop?1:command;
    if(desired==1&&output==1){
        answer(n,command,stop&&command==2?2u:1u);
    }else if(desired&&(!atomic_load_explicit(&n->result,memory_order_acquire)||(stop&&output!=1))){
        if(desired==2&&t>=atomic_load_explicit(&n->command_deadline,memory_order_acquire)){
            why=6;if(!power_stop(n,t))return -1;desired=1;stop=1;
        }
        enum a733_pins_result r=a733_pins_write_outputs(n->config.pins,&n->pin,n->wiring->vbus_bank,
            1u<<n->wiring->vbus_pin,desired==2?1u<<n->wiring->vbus_pin:0,d);
        if(r==A733_PINS_BUSY&&!stop){n->power_retry=1;return 1;}
        if(r!=A733_PINS_OK){
            why=5;(void)power_stop(n,t);
            if(r!=A733_PINS_BUSY){n->power_fault=1;answer(n,command,2);}
            return -1;
        }
        atomic_store_explicit(&n->output_state,desired,memory_order_release);
        answer(n,command,stop&&command==2?2u:1u);
    }
    return stop?-1:1;
}
uint64_t a733_typec_native_power_next(struct a733_typec_native *n,uint64_t t)
{
    if(!intact(n)||n->power_fault||atomic_load_explicit(&n->power_stopped,memory_order_acquire)||
       !atomic_load_explicit(&n->gpio_ready,memory_order_acquire))return UINT64_MAX;
    unsigned command=atomic_load_explicit(&n->command,memory_order_acquire);
    unsigned output=atomic_load_explicit(&n->output_state,memory_order_acquire);
    /* A shutdown or command the last poll could not write: its pin lock was busy. */
    if((n->power_shutdown_deadline&&output!=1)||(command&&!atomic_load_explicit(&n->result,memory_order_acquire)))
        return t+POWER_RETRY_US;
    if(n->power_retry)return t+POWER_RETRY_US;
    if(output!=2&&command!=2)return UINT64_MAX;
    uint64_t progress=atomic_load_explicit(&n->provider.progress_until,memory_order_acquire);
    uint64_t power=atomic_load_explicit(&n->provider.power_until,memory_order_acquire);
    return progress<power?progress:power;
}
int a733_typec_native_irq_arm(struct a733_typec_native *n,uint64_t d)
{
    if(!current(n)||n->held)return -1;
    int r=live(n);if(r!=1)return r;
    const unsigned b=n->wiring->irq_bank;const uint32_t mask=1u<<n->wiring->irq_pin;
    enum a733_pins_result x;
    if(!n->irq_enabled){
        x=a733_pins_irq_enable(n->config.pins,&n->pin,b,mask,1,d);
        if(x!=A733_PINS_OK)return x==A733_PINS_BUSY?0:-1;
        n->irq_enabled=1;
    }
    x=a733_pins_irq_ack(n->config.pins,&n->pin,b,mask,d);
    return x==A733_PINS_OK?1:x==A733_PINS_BUSY?0:-1;
}
int a733_typec_native_stop_request(struct a733_typec_native *n,uint64_t deadline)
{
    if(!intact(n)||!deadline)return -1;
    uint64_t empty=0;
    if(atomic_compare_exchange_strong_explicit(&n->stop_deadline,&empty,deadline,
       memory_order_release,memory_order_relaxed))return 1;
    return empty==deadline?1:-1;
}
int a733_typec_native_stop_requested(struct a733_typec_native *n)
{return intact(n)&&atomic_load_explicit(&n->stop_deadline,memory_order_acquire)!=0;}
static int stop_value(unsigned value){return value==1?1:value==2?-1:0;}
int a733_typec_native_stop_result(struct a733_typec_native *n)
{
    if(!intact(n))return -1;
    unsigned provider=atomic_load_explicit(&n->provider_stopped,memory_order_acquire);
    unsigned power=atomic_load_explicit(&n->power_stopped,memory_order_acquire);
    return provider==2||power==2?-1:provider==1&&power==1?1:0;
}
static int reap(struct a733_typec_native *n,unsigned index)
{
    if(!n->requests[index].id)return 1;
    enum a733_pmic_status r=a733_pmic_reap(n->config.pmic,&n->requests[index]);
    if(r==A733_PMIC_BUSY||r==A733_PMIC_PENDING)return 0;
    if(r!=A733_PMIC_COMPLETE)return -1;
    n->requests[index]=(struct a733_pmic_request){0};return 1;
}
/* The provider's stop failed. Its device is contained at once; the stop turns terminal once the two supply snapshots'
 * PMIC requests are reaped as well. Those are slots of the shared PMIC, not of S_TWI1, held from preparation (stages 4
 * and 5) to the stop (phases 2 and 3): left behind, they fail the PMIC's own stop (os_cpu_return_pmic, 0x73a), as an
 * all-services stop on 3-3 found after a USB host fault (slots 1 and 2 busy). A request the PMIC refuses to reap is
 * left; one still pending waits for the next poll. */
static int provider_stop_fault(struct a733_typec_native *n)
{
    if(!n->stop_faulted){
        n->stop_faulted=1;contain(n,0);a733_typec_revoke(&n->provider);
        if(n->bus.self==&n->bus&&n->bus.state>=A733_TWI_BEGIN&&n->bus.state<A733_TWI_FAULT)
            (void)a733_twi_retain(&n->bus);
        /* A valid acquired GPIO lease still permits the independent power task
         * to lower PL8 after an I2C or provider fault. No pins are released. */
        atomic_store_explicit(&n->stop_power_ready,1,memory_order_release);
    }
    for(unsigned i=0;i<2;++i)if(!reap(n,i))return 0;
    atomic_store_explicit(&n->provider_stopped,2,memory_order_release);return -1;
}
int a733_typec_native_provider_stop_poll(struct a733_typec_native *n)
{
    if(!current(n))return -1;
    unsigned terminal=atomic_load_explicit(&n->provider_stopped,memory_order_acquire);
    if(terminal)return stop_value(terminal);
    if(n->stop_faulted)return provider_stop_fault(n);
    uint64_t deadline=atomic_load_explicit(&n->stop_deadline,memory_order_acquire),t;
    if(!deadline)return -1;
    if(!now(n,&t)||!a733_deadline_admit(t,&n->last_now,deadline))return provider_stop_fault(n);
    int r;
    switch(n->stop_phase){
    case 0:
        if(n->stage>9||n->setup_fault||n->bus_fault)return provider_stop_fault(n);
        if(n->stage<9){
            /* No controller programming pass has completed and no
             * operation has enabled VBUS. Pin acquisition admitted only the
             * original input/disabled functions and primed PL8 low. */
            if(n->enable_issued||n->provider.enabled||n->held||n->bus.self||
               n->provider.transaction||n->provider.pd.transaction||
               (n->stage<8&&(n->pin.id||atomic_load_explicit(&n->gpio_ready,memory_order_acquire)))||
               (n->stage==8&&(!n->pin.id||!atomic_load_explicit(&n->gpio_ready,memory_order_acquire))))
                return provider_stop_fault(n);
            a733_typec_revoke(&n->provider);n->provider.state=A733_TYPEC_OFF_RETAINED;
            atomic_store_explicit(&n->stop_power_ready,1,memory_order_release);n->stop_phase=2;
        }else{
            if(n->bus.self!=&n->bus||!n->pin.id)return provider_stop_fault(n);
            n->provider.prepared=1;n->stop_phase=1;
        }
        return 0;
    case 1:
        r=a733_typec_stop_poll(&n->provider,deadline);
        if(atomic_load_explicit(&n->provider.revoked,memory_order_acquire))
            atomic_store_explicit(&n->stop_power_ready,1,memory_order_release);
        if(r<0)return provider_stop_fault(n);
        if(r==1)n->stop_phase=2;
        return 0;
    case 2:case 3:
        r=reap(n,n->stop_phase-2);if(r<0)return provider_stop_fault(n);
        if(r==1)++n->stop_phase;return 0;
    case 4:
        terminal=atomic_load_explicit(&n->power_stopped,memory_order_acquire);
        if(terminal==2)return provider_stop_fault(n);
        if(terminal==1)n->stop_phase=n->stage==9?5:8;
        return 0;
    case 5:case 6:case 7:{
        if(n->held||n->bus.held||n->bus.state!=A733_TWI_READY||
           n->provider.state!=A733_TYPEC_OFF_RETAINED)return provider_stop_fault(n);
        r=ownership(n,1);if(r<0)return provider_stop_fault(n);if(!r)return 0;
        n->deadline=deadline;
        int owned=0;
        enum a733_pins_result p=a733_pins_held_banked(n->config.pins,&n->pin,&owned,n->deadline);
        if(p==A733_PINS_BUSY)return 0;
        if(p!=A733_PINS_OK||!owned)return provider_stop_fault(n);
        r=a733_platform_lock_step(n->config.locks,A733_PLATFORM_REGISTER_LOCK,n->deadline);
        if(r<0)return provider_stop_fault(n);if(!r)return 0;
        n->held=1;
        /* A733 manual 18.11.7: idle legacy controller, gate bit1 and reset
         * bit17. Preserve the PMIC controller's neighboring fields. */
        if(n->stop_phase==5)r=observed(n,BGR,0x20002,0x20002)&&
            observed(n,BASE+0xc,0xfc,0x40)&&observed(n,BASE+0x10,255,0xf8)&&
            observed(n,BASE+0x20,0x35,0x30)&&update(n,BASE+0xc,0xfd,0);
        else if(n->stop_phase==6)r=update(n,BGR,2,0);
        else r=update(n,BGR,0x20000,0)&&observed(n,BGR,0x20002,0);
        if(!r){contain(n,n->held);return provider_stop_fault(n);} /* contain() gives the register lock back */
        a733_platform_lock_leave(n->config.locks,A733_PLATFORM_REGISTER_LOCK);n->held=0;
        ++n->stop_phase;return 0;}
    case 8:
        if(n->pin.id){
            enum a733_pins_result p=a733_pins_release_banked(n->config.pins,&n->pin,1,deadline);
            if(p==A733_PINS_BUSY)return 0;
            if(p!=A733_PINS_OK)return provider_stop_fault(n);
            atomic_store_explicit(&n->gpio_ready,0,memory_order_release);
        }
        n->stop_phase=9;return 0;
    case 9:
        atomic_store_explicit(&n->provider_stopped,1,memory_order_release);return 1;
    default:return provider_stop_fault(n);
    }
}
int a733_typec_native_power_stop_poll(struct a733_typec_native *n)
{
    if(!intact(n)||!a733_task_context_owner_el1(n->config.power_task))return -1;
    unsigned terminal=atomic_load_explicit(&n->power_stopped,memory_order_acquire);
    if(terminal)return stop_value(terminal);
    uint64_t deadline=atomic_load_explicit(&n->stop_deadline,memory_order_acquire),t;
    if(!deadline)return -1;
    if(!now(n,&t)||!a733_deadline_admit(t,&n->power_now,deadline)||n->power_fault)goto fault;
    if(!atomic_load_explicit(&n->stop_power_ready,memory_order_acquire)){
        (void)a733_typec_native_power_poll(n);
        if(n->power_fault)goto fault;
        return 0;
    }
    if(atomic_load_explicit(&n->gpio_ready,memory_order_acquire)){
        if(!n->power_stop_deadline&&!a733_deadline_after(t,5000,&n->power_stop_deadline))goto fault;
        if(deadline>n->power_stop_deadline)deadline=n->power_stop_deadline;
        /* A completed earlier shutdown has already met its GPIO deadline.
         * An unfinished one must still meet that earlier deadline. */
        if(n->power_shutdown_deadline&&atomic_load_explicit(&n->output_state,memory_order_acquire)!=1&&
           deadline>n->power_shutdown_deadline)deadline=n->power_shutdown_deadline;
        if(t>=deadline)goto fault;
        int owned=ownership(n,1);if(owned<0)goto fault;if(!owned)return 0;
        enum a733_pins_result p=a733_pins_write_outputs(n->config.pins,&n->pin,n->wiring->vbus_bank,
            1u<<n->wiring->vbus_pin,0,deadline);
        if(p==A733_PINS_BUSY)return 0;
        if(p!=A733_PINS_OK)goto fault;
        atomic_store_explicit(&n->output_state,1,memory_order_release);
        atomic_store_explicit(&n->result,1,memory_order_release);
    }else if(atomic_load_explicit(&n->provider_stopped,memory_order_acquire)==2)goto fault;
    atomic_store_explicit(&n->power_stopped,1,memory_order_release);return 1;
fault:
    n->power_fault=1;a733_typec_revoke(&n->provider);
    atomic_store_explicit(&n->power_stopped,2,memory_order_release);return -1;
}
