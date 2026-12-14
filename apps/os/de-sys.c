/* The DE_SYS subsystem's users (apps/os/device-owner.h): the HDMI display (apps/os/display.c), the G2D
 * (apps/os/g2d.c) and the deinterlacer (apps/os/deinterlace.c).
 *
 * DE_SYS (manual 2.1, memory map) holds DE0, DI, G2D and EINK. What its blocks share is power domain 1, which the
 * power-domain owner counts by row and never turns off, the DE AHB and MBUS gates, which are critical and which no
 * service writes, and one reset, DE_SYS_BGR bit 16 (CCU 0xa74; manual 4.1.6.113, the register's only field). Nothing
 * in DE_SYS has a rate: each block has a module clock word of its own (DE 0xa00 from PLL_DE, DI 0xa20 and G2D 0xa40
 * from PERI0), which only that block's service writes, and those parents are leased shared and never retuned. So the
 * users never need to agree on a rate; they need the reset released while any of them runs, and asserted only after
 * the last of them has closed its gates, as the vendor drivers assert it for their last consumer.
 *
 * The clock registry's DE_SYS scope is exclusive (include/a733_clock_leases.h, media local scopes). One lease, taken
 * for all the users at the first use and returned at the last, keeps that contract against every other registry
 * client, while the users share the subsystem among themselves. The count is the users' set; a user that has faulted
 * keeps its use until its close succeeds, so the reset stays released under a block that may still run.
 *
 * The first use also asserts the shared reset, so that the first user after boot, or after a failure that left it
 * released, brings its block up from reset; each user then releases it in its own bring-up, after its power domain is
 * on, as before. With no user, no service drives any block of DE_SYS, and the lease makes the first use the
 * subsystem's one writer: it closes the module and then the bus gate of the DE, the DI and the G2D, whatever boot or a
 * failure left open, before it asserts the reset, the order in which each vendor driver disables its block. (EINK has
 * no service and its words are not touched.) A user that joins changes no register.
 *
 * One mutex serialises the gets and puts. Its holder's work is bounded by the registry's own retries: os_owner_clock
 * and os_owner_clock_release each give up after 50 ms (apps/os/device-owner.c), os_owner_update after 10 ms of the
 * register lock. A waiter therefore blocks on the mutex with no bound of its own. */
#include <stdatomic.h>
#include "device-owner.h"
#include "task.h"
#include "semphr.h"

#define DE_SYS_WORD UINT32_C(0x02002a74)
#define DE_SYS_RESET (UINT32_C(1)<<16)   /* 1 releases the reset */
#define DE_SYS_OWNER UINT64_C(0x4445535953000001)   /* "DESYS": the users together */
#define CLOCK_GATE (UINT32_C(1)<<31)
#define BUS_GATE UINT32_C(1)
/* The DE, DI and G2D clock and bus-gate words (manual 4.1.6: 0xa00/0xa04, 0xa20/0xa24, 0xa40/0xa44). */
static const struct { uintptr_t clock, bus; } blocks[3]={
    {UINT32_C(0x02002a00),UINT32_C(0x02002a04)},{UINT32_C(0x02002a20),UINT32_C(0x02002a24)},
    {UINT32_C(0x02002a40),UINT32_C(0x02002a44)}};

static unsigned users;
static struct a733_clock_token lease;
static StaticSemaphore_t lock_storage;
static _Atomic(SemaphoreHandle_t) lock_handle;

/* The first caller creates the mutex (apps/os/obs-registry.c does the same). */
static void enter(void)
{
    SemaphoreHandle_t m=atomic_load_explicit(&lock_handle,memory_order_acquire);
    if(!m){
        taskENTER_CRITICAL();
        m=atomic_load_explicit(&lock_handle,memory_order_relaxed);
        if(!m){
            m=xSemaphoreCreateMutexStatic(&lock_storage);
            configASSERT(m);
            atomic_store_explicit(&lock_handle,m,memory_order_release);
        }
        taskEXIT_CRITICAL();
    }
    const BaseType_t taken=xSemaphoreTake(m,portMAX_DELAY);
    configASSERT(taken==pdTRUE);
}
static void leave(void)
{
    const BaseType_t given=xSemaphoreGive(atomic_load_explicit(&lock_handle,memory_order_relaxed));
    configASSERT(given==pdTRUE);
}

int os_de_sys_get(unsigned *held)
{
    if(*held)return 1;
    enter();
    int ok=1;
    if(!users){
        /* The lease, unless a failed return kept it; then the reset asserted, so that the first user starts from it. */
        if(!lease.id)ok=os_owner_clock(DE_SYS_OWNER,0,A733_CLOCK_DE_SYS,&lease);
        for(unsigned i=0;ok&&i<3;++i)
            ok=os_owner_update(blocks[i].clock,CLOCK_GATE,0)&&os_owner_update(blocks[i].bus,BUS_GATE,0);
        ok=ok&&os_owner_update(DE_SYS_WORD,DE_SYS_RESET,0);
        if(!ok)(void)os_owner_clock_release(&lease);
    }
    if(ok){++users;*held=1;}
    leave();
    return ok;
}

int os_de_sys_put(unsigned *held)
{
    if(!*held)return 1;
    enter();
    int ok=1;
    /* The last user, whose gates are closed: the shared reset asserted, then the lease returned. On a failure the use
     * stays held, and the caller's close fails with it. */
    if(users==1)ok=os_owner_update(DE_SYS_WORD,DE_SYS_RESET,0)&&os_owner_clock_release(&lease);
    if(ok){--users;*held=0;}
    leave();
    return ok;
}
