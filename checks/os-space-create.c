/* Task tag and affinity selection before scheduler publication. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "os_space.h"
struct tcb { const void *pxTaskTag; uint64_t uxCoreAffinityMask; };
volatile uint8_t os_space_app_init_active;
const uint64_t os_space_application_tag = 1;

int main(void)
{
    uint64_t table_a=1, table_b=2;
    const void *space_a=&table_a, *space_b=&table_b, *kernel=NULL;
    struct tcb application={space_a,0}, service={NULL,0}, a={0,0}, b={0,0}, c={0,0xc0};
    struct tcb *boot=NULL;
    os_space_inherit(boot,&a);
    assert(!a.pxTaskTag);
    /* A direct FreeRTOS creation in the application's init hook is the application's. */
    os_space_app_init_active=1;
    os_space_inherit(boot,&c);
    assert(c.pxTaskTag==&os_space_application_tag);
    os_space_assign(boot,&a,&space_a);
    os_space_assign(boot,&b,&kernel);
    assert(a.pxTaskTag==space_a && !b.pxTaskTag);
    assert(os_space_default_affinity(boot)==EXPECTED_APPLICATION_MASK);
    os_space_app_init_active=0;
    /* Two in-flight creations can resume in reverse order on the same core.
     * An application also starts a kernel worker, and a kernel worker starts
     * a child in a different application table. Each call owns its argument. */
    os_space_assign(&service,&b,&space_b);
    os_space_assign(&application,&a,&kernel);
    assert(!a.pxTaskTag && b.pxTaskTag==space_b);
    a.pxTaskTag=NULL; b.pxTaskTag=NULL;
    os_space_inherit(&application,&a);
    os_space_inherit(&service,&b);
    assert(a.pxTaskTag==space_a && !b.pxTaskTag);
    os_space_inherit(&service,&a);
    assert(a.pxTaskTag==space_a);
    assert(os_space_default_affinity(boot)==EXPECTED_SERVICE_MASK);
    assert(os_space_default_affinity(&service)==EXPECTED_SERVICE_MASK);
    assert(os_space_default_affinity(&application)==EXPECTED_APPLICATION_MASK);
    assert(os_space_affinity(kernel)==EXPECTED_SERVICE_MASK);
    assert(os_space_affinity(space_b)==EXPECTED_APPLICATION_MASK);
    assert(A733_SMP_SERVICE_CORE==0u);
    /* Every application task is capped below every OS owner on every core; OS tasks keep their full priority. */
    const uint64_t service_mask=EXPECTED_SERVICE_MASK;
    assert(os_space_placed_priority(space_a,7,1,service_mask)==OS_SPACE_APPLICATION_PRIORITY);
    assert(os_space_placed_priority(space_a,2,0x3,service_mask)==OS_SPACE_APPLICATION_PRIORITY);
    assert(os_space_placed_priority(space_a,1,1,service_mask)==1 && os_space_placed_priority(space_a,0,1,service_mask)==0);
    assert(os_space_placed_priority(space_a,7,EXPECTED_APPLICATION_MASK,service_mask)==OS_SPACE_APPLICATION_PRIORITY);
    assert(os_space_placed_priority(space_a,6,0xc0u,service_mask)==OS_SPACE_APPLICATION_PRIORITY);
    assert(os_space_placed_priority(kernel,4,1,service_mask)==4);
    assert(os_space_placed_priority(kernel,7,1,service_mask)==7);
    assert(os_space_placed_priority(kernel,7,EXPECTED_APPLICATION_MASK,service_mask)==7);
    assert(OS_SPACE_APPLICATION_PRIORITY<2u);  /* strictly below every OS owner */
    /* Application affinity admission: refuses empty/out-of-range masks and masks straddling declared real-time cores
     * and bulk cores; without ss_rt_cores declared, no core is reserved. */
    assert(os_space_affinity_allowed(EXPECTED_APPLICATION_MASK, 0u));
    assert(os_space_affinity_allowed(0x40u, 0u));
    assert(!os_space_affinity_allowed(0u, 0u));
    assert(!os_space_affinity_allowed(0x100u, 0u));
    assert(os_space_affinity_allowed(0x40u, 0xc2u));
    assert(os_space_affinity_allowed(0x3cu, 0xc2u));
    assert(!os_space_affinity_allowed(0x44u, 0xc2u));
    assert(a733_rt_effective_rt_mask()==0u);
#ifdef A733_SMP_ELASTIC_POOL
    assert(A733_SMP_DEDICATED_MASK==0u);
    assert(A733_SMP_ELASTIC_MASK==0x3Eu);
    assert(A733_SMP_RADIO_OWNER_MASK==0x3Eu);
    assert(A733_SMP_RADIO_IRQ_CORE==A733_SMP_SERVICE_CORE);
    assert(A733_SMP_BLUETOOTH_IRQ_CORE==A733_SMP_SERVICE_CORE);
#endif
    puts("os-space-create host case passed");
}
