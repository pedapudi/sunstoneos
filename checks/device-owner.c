/* The stop of a device owner (apps/os/device-owner.c), with the OS's own stop protocol (apps/os/quiesce.c): the owner
 * task runs when its turn is given, so a stop can arrive at each point of a call. */
#include <assert.h>
#include <stdio.h>
#include <setjmp.h>
#define xTaskNotifyGive(task) notify(task)
static void notify(void *);
#include "device-owner.h"
#include "sunstone_deadline.h"
#include "sunstone_stack_callbacks.h"
#include <stddef.h>
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context);
void os_application_wake_task(TaskHandle_t task);
int os_service_started(enum os_service);
int os_service_open(enum os_service);
void os_service_ready(enum os_service);
void os_service_absent(enum os_service);
void vTaskSuspend(TaskHandle_t);
#include "calls.inc"   /* the call queue and its stop, from apps/os/device-owner.c (checks/device-owner.py) */

static jmp_buf asleep;
static int stopping,started;
static unsigned wakes,ran,closes;
static int close_result=1;
static struct os_owner owner;
int os_stop_requested(void){return stopping;}
int os_service_started(enum os_service s){assert(s==OS_SERVICE_PCIE);return started;}
/* The service's state as services.c keeps it: opened once (0 while coming up), ready when its owner says so, and absent for
 * good once a fault has made it so. */
static unsigned absents,readies,opens;
static int ready_now;
int os_service_open(enum os_service s){assert(s==OS_SERVICE_PCIE);++opens;started=1;return absents?-1:ready_now?1:0;}
void os_service_ready(enum os_service s){assert(s==OS_SERVICE_PCIE);if(!absents){++readies;ready_now=1;}}
void os_service_absent(enum os_service s){assert(s==OS_SERVICE_PCIE);++absents;}
static int deadline_slots=1;
int sunstone_deadline_register(void){return deadline_slots;}
void vTaskSuspend(TaskHandle_t t){(void)t;longjmp(asleep,1);}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return &stopping;}
static void notify(void *task){assert(task==&owner);++wakes;}
void os_application_wake_task(TaskHandle_t task){assert(task==&stopping);}
static uint64_t slept_until;
static int wake_returns;
int sunstone_deadline_wait_until(uint64_t until){slept_until=until;if(wake_returns)return 0;longjmp(asleep,1);}

static int dispatch(unsigned op,void *arg){assert(!closes);++ran;if(op==2)stopping=1;return (int)op+*(int *)arg;}
static int device_close(void){++closes;return close_result;}
/* The owner's turn: its own loop, until it would sleep. */
static void turn(void)
{
    if(!setjmp(asleep))OS_OWNER_SERVE(&owner,dispatch,device_close());
}
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context)
{(void)until;turn();assert(ready(context));return 1;}
static enum os_quiesce_result pass(void)
{unsigned at;return os_quiesce_step_to(NULL,OS_QUIESCE_PMIC,&at);}

int main(int count,char **arguments)
{
    int ten=10;
    assert(count==2);
    const char which=arguments[1][0];
    assert(os_owner_register(&owner,OS_QUIESCE_PCIE,OS_SERVICE_PCIE)==1);
    assert(os_owner_call(&owner,1,&ten)==-1&&!ran);
    owner.task=&owner;
    if(which=='b'){
        /* No deadline slot is left: the owner can run no call. The call that was queued returns -1, later calls return -1
         * without a wake, the device is never touched, the service is unavailable, and a stop finds the owner done. */
        deadline_slots=0;
        assert(os_owner_call(&owner,1,&ten)==-1&&!ran&&!closes&&absents==1&&os_quiesce_recorded(&owner.quiesce));
        const unsigned before=wakes;
        assert(os_owner_call(&owner,1,&ten)==-1&&wakes==before&&os_owner_open(&owner,1,&ten)==-1&&!readies);
        stopping=1;
        assert(pass()==OS_QUIESCE_DONE&&!closes);
        return 0;
    }
    if(which=='r'){
        /* The order of an open: started before the owner touches the device, ready only once the open has succeeded. An open
         * that fails leaves the service started and not ready, and a retry may succeed. */
        int refuse=-2,accept=0;
        assert(os_owner_open(&owner,1,&refuse)==-1&&opens==1&&started&&!readies);
        assert(os_owner_open(&owner,1,&accept)==1&&readies==1&&ran==2);
        /* A probe before any open starts the service and does not make it ready. */
        assert(os_owner_start(&owner)==1&&readies==1);
        /* A fault is recorded once, the service becomes unavailable, and no later open reaches the owner. */
        os_owner_fault(&owner,3,0x123456);
        os_owner_fault(&owner,4,0);
        assert(absents==1&&os_quiesce_recorded(&owner.quiesce)&&owner.quiesce.value==(3u<<24|0x123456u));
        assert(os_owner_open(&owner,1,&accept)==-1&&os_owner_start(&owner)==0&&ran==2&&readies==1);
        return 0;
    }
    if(which=='s'){
        /* In a stop the close's result is the record: a fault reported by the device's own steps is left to it. */
        started=1;stopping=1;
        assert(pass()==OS_QUIESCE_PENDING);
        os_owner_fault(&owner,3,0);
        assert(!absents&&!os_quiesce_recorded(&owner.quiesce));
        return 0;
    }
    if(which=='u'){
        /* Never opened: the stop neither wakes the owner nor closes the device. */
        stopping=1;
        assert(pass()==OS_QUIESCE_DONE&&!wakes&&!closes);
        assert(os_owner_call(&owner,1,&ten)==-1&&!ran);
        return 0;
    }
    started=1;
    if(which=='t'){
        /* An owner with work of its own: a wake with no call returns to it with its time passed on, and not as a stop;
         * a stop is told apart and, once the owner reports it closed, ends the stop. */
        int stop=1;
        wake_returns=1;
        assert(os_owner_next_until(&owner,77,&stop)==NULL&&!stop&&slept_until==77);
        stopping=1;
        assert(pass()==OS_QUIESCE_PENDING);
        assert(os_owner_next_until(&owner,77,&stop)==NULL&&stop==1);
        os_owner_closed(&owner,1);
        assert(pass()==OS_QUIESCE_DONE);
        return 0;
    }
    assert(os_owner_call(&owner,1,&ten)==11&&ran==1&&!closes);
    if(which=='f')close_result=-1;
    /* The stop arrives while call 2 runs: that call ends with its own result, then the device closes once. */
    assert(os_owner_call(&owner,2,&ten)==12&&ran==2&&!closes);
    assert(pass()==OS_QUIESCE_PENDING);
    turn();
    assert(closes==1);
    assert(pass()==(which=='f'?OS_QUIESCE_FAULT:OS_QUIESCE_DONE));
    assert(os_owner_call(&owner,1,&ten)==-1&&ran==2&&closes==1);
    return 0;
}
