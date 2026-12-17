/* os_owner_rail (apps/os/device-owner.c) when the PMIC answers late: the request is still pending at the caller's deadline
 * and expires at the provider's next pass. The caller reports the failure, and the request does not stay with the provider. */
#include <assert.h>
#include <stdio.h>
#include "a733_pmic.h"
#include "a733_power_domains.h"
#include "sunstone_deadline.h"
static struct{
    struct{struct a733_rail_leases rails;struct a733_pmic pmic;}shared;
    struct{struct{uint64_t tick_us;}config;}domains;
}providers;
static uint64_t now=1000,expires;
static unsigned held;
static uint64_t lease_now(void){return now;}
static void os_owner_sleep_us(uint64_t us){now+=us;}
enum a733_rail_result a733_rail_acquire(struct a733_rail_leases *l,uint64_t owner,a733_rail_mask_t shared,
    a733_rail_mask_t exclusive,uint64_t deadline,struct a733_rail_token *t)
{(void)l;(void)shared;(void)exclusive;(void)deadline;t->id=1;t->owner=owner;return A733_RAIL_READY;}
enum a733_rail_result a733_rail_poll(struct a733_rail_leases *l,const struct a733_rail_token *t)
{(void)l;assert(t->id);return A733_RAIL_READY;}
enum a733_pmic_status a733_pmic_submit(struct a733_pmic *p,uint64_t owner,const struct a733_rail_token *t,enum a733_rail rail,
    uint64_t deadline,struct a733_pmic_request *r)
{(void)p;(void)owner;(void)t;(void)rail;expires=deadline+400;r->id=1;held=1;return A733_PMIC_PENDING;}
enum a733_pmic_status a733_pmic_result(struct a733_pmic *p,const struct a733_pmic_request *r,struct a733_pmic_snapshot *s)
{(void)p;(void)r;(void)s;return now<expires?A733_PMIC_PENDING:A733_PMIC_EXPIRED;}
enum a733_pmic_status a733_pmic_reap(struct a733_pmic *p,const struct a733_pmic_request *r)
{(void)p;(void)r;if(now<expires)return A733_PMIC_PENDING;held=0;return A733_PMIC_COMPLETE;}
#define OS_OWNER_LEASE_US 50000u   /* apps/os/device-owner.h */
#include "rail.inc"
int main(void)
{
    /* The waits double from 100 us, so the last one ends past the deadline by the provider's tick at most. */
    for(providers.domains.config.tick_us=0;providers.domains.config.tick_us<4000;providers.domains.config.tick_us+=50){
        struct a733_rail_token lease={0};unsigned enabled;uint32_t uv;
        assert(!os_owner_rail(7,A733_RAIL_BLDO1,&lease,&enabled,&uv));
        assert(lease.id&&!held);
    }
    return 0;
}
