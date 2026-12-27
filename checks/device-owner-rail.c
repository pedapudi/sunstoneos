/* The real device owner and HDMI supply adapter with a modeled PMIC. */
#include <assert.h>
#include <stdio.h>
#include "device-owner.h"
#include "display-power.h"
#include "board.h"
#include "sunstone_deadline.h"
struct board_provider providers;
static uint64_t now=1000,submitted,expires,limit=UINT64_MAX;
static unsigned held;
static enum a733_pmic_status reap=A733_PMIC_COMPLETE;
int a733_counter_clock_now(void *context,uint64_t *out){(void)context;*out=now;return 1;}
uint64_t sunstone_deadline_now_us(void){return now;}
int sunstone_deadline_wait_until(uint64_t until)
{assert(now<until&&until<=limit);now=until;return SUNSTONE_DEADLINE_EXPIRED;}
enum a733_rail_result a733_rail_acquire(struct a733_rail_leases *l,uint64_t owner,a733_rail_mask_t shared,
    a733_rail_mask_t exclusive,uint64_t deadline,struct a733_rail_token *t)
{(void)l;(void)deadline;assert(!exclusive);t->shared=shared;t->id=1;t->owner=owner;return A733_RAIL_READY;}
enum a733_rail_result a733_rail_poll(struct a733_rail_leases *l,const struct a733_rail_token *t)
{(void)l;assert(t->id);return A733_RAIL_READY;}
enum a733_pmic_status a733_pmic_submit(struct a733_pmic *p,uint64_t owner,const struct a733_rail_token *t,enum a733_rail rail,
    uint64_t deadline,struct a733_pmic_request *r)
{
    assert(p==&providers.shared.pmic&&t->owner==owner&&t->id&&!held);
    if(rail==A733_RAIL_CLDO2){
        assert(t->shared==(A733_RAIL_BIT(A733_RAIL_DCDC2)|A733_RAIL_BIT(A733_RAIL_CLDO2)));
        assert(deadline==now+A733_POWER_SUPPLY_BUDGET_US);
    }
    submitted=now;expires=deadline+400;r->id=1;held=1;return A733_PMIC_PENDING;
}
enum a733_pmic_status a733_pmic_result(struct a733_pmic *p,const struct a733_pmic_request *r,struct a733_pmic_snapshot *s)
{
    (void)p;(void)r;(void)s;
    if(reap==A733_PMIC_BUSY&&now>submitted){
        assert(now-submitted==50);
        return A733_PMIC_COMPLETE;
    }
    return now<expires?A733_PMIC_PENDING:A733_PMIC_EXPIRED;
}
enum a733_pmic_status a733_pmic_reap(struct a733_pmic *p,const struct a733_pmic_request *r)
{
    (void)p;(void)r;
    if(reap!=A733_PMIC_COMPLETE)return reap;
    if(now<expires)return A733_PMIC_PENDING;
    held=0;return A733_PMIC_COMPLETE;
}
int main(void)
{
    /* The provider expires a late request on its next pass. */
    for(providers.domains.config.tick_us=0;providers.domains.config.tick_us<4000;providers.domains.config.tick_us+=50){
        struct a733_rail_token lease={0};unsigned enabled;uint32_t uv;
        assert(!os_owner_rail(7,A733_RAIL_BLDO1,&lease,&enabled,&uv));
        assert(lease.id&&!held&&now==expires);
    }

    providers.domains.config.tick_us=997;
    providers.domains.pmic=&providers.shared.pmic;
    providers.shared.pmic.pmic_bus_ops.now=a733_counter_clock_now;
    a733_power_authority_set(&providers.shared.rails.authority,A733_POWER_DCDC2_VERIFIED);
    uint32_t detail;
    assert(os_display_supply(&detail));
    /* A successful read with a busy reap and a pending read with a pending
     * reap share the same cutoff. The tick is not a multiple of 50 us. */
    const enum a733_pmic_status blocked[]={A733_PMIC_BUSY,A733_PMIC_PENDING};
    for(unsigned i=0;i<2;++i){
        struct a733_pmic_snapshot shot;
        held=0;reap=blocked[i];
        limit=now+A733_POWER_SUPPLY_BUDGET_US+providers.domains.config.tick_us;
        assert(os_display_cldo2(&shot,&detail)==-1&&detail==(0x900u|reap));
        assert(held&&now==limit);
    }
    puts("HDMI busy and pending cleanup retained the borrow at 100997 us");
    return 0;
}
