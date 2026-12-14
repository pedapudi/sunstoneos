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
 * keeps its use until its close succeeds, so the reset stays released under a block that may still run. */
#include "device-owner.h"
#include "task.h"

#define DE_SYS_WORD UINT32_C(0x02002a74)
#define DE_SYS_RESET (UINT32_C(1)<<16)   /* 1 releases the reset */
#define DE_SYS_OWNER UINT64_C(0x4445535953000001)   /* "DESYS": the users together */

/* users: the uses held. changing: one user is taking the lease (the first) or returning it (the last); the others
 * wait for it, so that no user joins under a reset about to assert or before the lease is held. */
static unsigned users, changing;
static struct a733_clock_token lease;

/* A change holds `changing` for one os_owner_clock or os_owner_clock_release, each bounded by 50 ms of registry
 * retries (apps/os/device-owner.c), and one register write; a waiter gives up after twice that. */
#define CHANGE_WAIT_US 100000u

int os_de_sys_get(unsigned *held)
{
    if(*held)return 1;
    const uint64_t until=os_owner_now_us()+CHANGE_WAIT_US;
    for(;;){
        taskENTER_CRITICAL();
        const int in=!changing&&users;
        const int first=!changing&&!users;
        if(in)++users;
        if(first)changing=1;
        taskEXIT_CRITICAL();
        if(in){*held=1;return 1;}
        if(first){
            struct a733_clock_token t={0};
            const int ok=os_owner_clock(DE_SYS_OWNER,0,A733_CLOCK_DE_SYS,&t);
            taskENTER_CRITICAL();
            if(ok){lease=t;users=1;}
            changing=0;
            taskEXIT_CRITICAL();
            if(ok)*held=1;
            return ok;
        }
        if(os_owner_now_us()>=until)return 0;
        os_owner_sleep_us(50);
    }
}

int os_de_sys_put(unsigned *held)
{
    if(!*held)return 1;
    const uint64_t until=os_owner_now_us()+CHANGE_WAIT_US;
    for(;;){
        taskENTER_CRITICAL();
        const int last=!changing&&users==1,other=!changing&&users>1;
        if(other)--users;
        if(last)changing=1;
        taskEXIT_CRITICAL();
        if(other){*held=0;return 1;}
        if(last)break;
        if(os_owner_now_us()>=until)return 0;
        os_owner_sleep_us(50);
    }
    /* The last user, whose gates are closed: the shared reset asserted, then the lease returned. On a failure the use
     * stays held, and the caller's close fails with it. */
    struct a733_clock_token t=lease;
    const int ok=os_owner_update(DE_SYS_WORD,DE_SYS_RESET,0)&&os_owner_clock_release(&t);
    taskENTER_CRITICAL();
    lease=t;
    if(ok)users=0;
    changing=0;
    taskEXIT_CRITICAL();
    if(ok)*held=0;
    return ok;
}
