/* Race the DE_SYS users' gets and puts (apps/os/de-sys.c) in host threads.
 *
 * Each of THREADS threads plays a DE_SYS user (the display, the G2D, the DI) for ROUNDS rounds: it takes a use,
 * releases the shared reset in its bring-up as the services do, runs (a few yields), and returns its use. The
 * users' mutex is a pthread mutex; the registry, the CCU and the critical sections are a model under one lock of its
 * own, with yields inside the helper's calls so that one thread's lease or reset write can be overtaken by another's
 * get or put. The model refuses:
 * - a second DE_SYS lease while one is held (the registry's scope is exclusive);
 * - a gate closing or a reset assertion while any thread runs its block (between its get and its put), or outside
 *   the users' mutex;
 * - a lease returned with the reset released, or a reset assertion with a block's gates open;
 * - a running thread that finds the reset asserted.
 * At the end the count is zero, the lease returned and the reset asserted, and every lease taken was returned.
 * The mutex is created by one serial get and put before the threads start: the model's critical section, which
 * guards that creation on the board, is empty here. */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "../apps/os/de-sys.c"

#define THREADS 4
#define ROUNDS 20000

static pthread_mutex_t model=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t users_lock=PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int users_lock_held;  /* this thread holds users_lock */
static unsigned running, leased, leases_taken, leases_returned, asserts;
static uint32_t ccu[0x78/4];              /* CCU 0xa00 to 0xa74 */
static unsigned yield_seed=1;

void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
static void wobble(void)
{
    pthread_mutex_lock(&model);
    const unsigned n=(yield_seed=yield_seed*1103515245u+12345u)>>28;
    pthread_mutex_unlock(&model);
    for(unsigned i=0;i<n;++i)sched_yield();
}

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s){s->model=&users_lock;return s;}
BaseType_t xSemaphoreTake(SemaphoreHandle_t m,TickType_t t)
{
    assert(m&&m->model==&users_lock&&t==portMAX_DELAY);
    pthread_mutex_lock(&users_lock);users_lock_held=1;return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t m)
{
    assert(m&&users_lock_held);
    users_lock_held=0;pthread_mutex_unlock(&users_lock);return pdTRUE;
}

int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    wobble();
    pthread_mutex_lock(&model);
    assert(id==UINT64_C(0x4445535953000001)&&!shared&&exclusive==A733_CLOCK_DE_SYS&&users_lock_held);
    assert(!leased);                       /* the registry's DE_SYS scope is exclusive */
    leased=1;++leases_taken;
    *t=(struct a733_clock_token){.id=leases_taken,.owner=id,.exclusive=exclusive};
    pthread_mutex_unlock(&model);
    wobble();
    return 1;
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    wobble();
    pthread_mutex_lock(&model);
    assert(t->id&&leased&&users_lock_held&&!(ccu[0x74/4]&0x10000));
    leased=0;++leases_returned;*t=(struct a733_clock_token){0};
    pthread_mutex_unlock(&model);
    return 1;
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    wobble();
    pthread_mutex_lock(&model);
    assert(a>=UINT32_C(0x02002a00)&&a<=UINT32_C(0x02002a74)&&leased);
    uint32_t *r=&ccu[(a-UINT32_C(0x02002a00))/4];
    const uint32_t next=(*r&~mask)|(value&mask);
    if(a==UINT32_C(0x02002a74)&&(*r&0x10000)&&!(next&0x10000)){
        assert(users_lock_held&&!running);
        for(unsigned b=0;b<0x60;b+=0x20)assert(!(ccu[b/4]>>31)&&!(ccu[b/4+1]&1));
        ++asserts;
    }
    if(a!=UINT32_C(0x02002a74)){assert(users_lock_held&&!running&&!value);}
    *r=next;
    pthread_mutex_unlock(&model);
    return 1;
}

static void *user(void *arg)
{
    (void)arg;
    for(unsigned i=0;i<ROUNDS;++i){
        unsigned held=0;
        assert(os_de_sys_get(&held)==1&&held);
        assert(os_owner_update(UINT32_C(0x02002a74),0x10000,0x10000));      /* the service's bring-up release */
        pthread_mutex_lock(&model);++running;pthread_mutex_unlock(&model);
        for(unsigned k=0;k<3;++k){
            wobble();
            pthread_mutex_lock(&model);assert(ccu[0x74/4]&0x10000);pthread_mutex_unlock(&model);
        }
        pthread_mutex_lock(&model);--running;pthread_mutex_unlock(&model);
        assert(os_de_sys_put(&held)==1&&!held);
    }
    return NULL;
}

int main(void)
{
    /* Boot: every block's gates open, the reset released (its reset value). */
    for(unsigned b=0;b<0x60;b+=0x20){ccu[b/4]=UINT32_C(0x80000000);ccu[b/4+1]=0x10001;}
    ccu[0x74/4]=0x10000;
    unsigned held=0;
    assert(os_de_sys_get(&held)==1&&asserts==1&&leased);
    for(unsigned b=0;b<0x60;b+=0x20)assert(!(ccu[b/4]>>31)&&!(ccu[b/4+1]&1));
    assert(os_de_sys_put(&held)==1&&!leased&&asserts==1);   /* already asserted: no second assertion */
    pthread_t t[THREADS];
    for(unsigned i=0;i<THREADS;++i)assert(!pthread_create(&t[i],NULL,user,NULL));
    for(unsigned i=0;i<THREADS;++i)assert(!pthread_join(t[i],NULL));
    assert(!running&&!leased&&leases_taken==leases_returned&&!(ccu[0x74/4]&0x10000));
    printf("PASS de-sys-users: %u threads x %u uses, %u first uses, %u reset assertions\n",THREADS,ROUNDS,
           leases_taken,asserts);
    return 0;
}
