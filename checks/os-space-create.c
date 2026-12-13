/* Task-space and affinity selection before scheduler publication. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "os_space.h"
struct tcb { const void *pxTaskTag; };
volatile uint8_t os_space_app_init_active;
static unsigned refusals;
void os_space_refuse_create(void) { ++refusals; }

int main(void)
{
    uint64_t table_a=1, table_b=2;
    const void *space_a=&table_a, *space_b=&table_b, *kernel=NULL;
    struct tcb application={space_a}, service={NULL}, a={0}, b={0};
    struct tcb *boot=NULL;
    os_space_inherit(boot,&a);
    assert(!a.pxTaskTag && !refusals);
    os_space_app_init_active=1;
    os_space_inherit(boot,&a);
    assert(!a.pxTaskTag && refusals==1);
    os_space_assign(boot,&a,&space_a);
    os_space_assign(boot,&b,&kernel);
    assert(a.pxTaskTag==space_a && !b.pxTaskTag && refusals==1);
    os_space_app_init_active=0;
    /* Two in-flight creations can resume in reverse order on the same core.
     * An application also starts a kernel worker, and a kernel worker starts
     * a child in a different application table. Each call owns its argument. */
    os_space_assign(&service,&b,&space_b);
    os_space_assign(&application,&a,&kernel);
    assert(!a.pxTaskTag && b.pxTaskTag==space_b && refusals==1);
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
    /* An application task whose mask touches a service core runs below every service task there; an OS task and an
     * application task off the service cores keep their priority. */
    const uint64_t service_mask=EXPECTED_SERVICE_MASK;
    assert(os_space_placed_priority(space_a,7,1,service_mask)==OS_SPACE_SERVICE_CORE_PRIORITY);
    assert(os_space_placed_priority(space_a,2,0x3,service_mask)==OS_SPACE_SERVICE_CORE_PRIORITY);
    assert(os_space_placed_priority(space_a,1,1,service_mask)==1 && os_space_placed_priority(space_a,0,1,service_mask)==0);
    assert(os_space_placed_priority(kernel,4,1,service_mask)==4);
    assert(os_space_placed_priority(space_a,7,EXPECTED_APPLICATION_MASK,service_mask)==7);
    assert(OS_SPACE_SERVICE_CORE_PRIORITY<2u);  /* below the SD owner and the console, the lowest service tasks */
    puts("os-space-create host case passed");
}
