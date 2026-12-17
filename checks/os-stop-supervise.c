/* The stop's supervisor pass (apps/os/cpu-return.c os_stop_supervise) and the application's step of it
 * (apps/os/application.c application_quiesce_step), as written there, over the production owner registry. Time, the
 * watchdog and the scheduler are modeled. */
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "quiesce.h"
#include "cpu-return.h"
#define SS_STACK_TARGET(...) ((void)0)
#define STOP_REPLY_US 1000u
static uint64_t now_us=1000;
static struct {atomic_uint fatal;} board;
static struct {int unused;} providers __attribute__((unused));
static atomic_uint halted,stopped;
static atomic_uint_fast64_t stop_deadline;
static enum os_stop_target target;
static jmp_buf ended;
static unsigned ending,workers;
static void *const main_task=&workers;
uint64_t a733_smp_counter(void){return now_us*24;}
int os_stop_requested(void){return target!=OS_STOP_NONE;}
enum os_stop_target os_stop_target(void){return target;}
uint64_t os_stop_deadline_us(void){return atomic_load(&stop_deadline);}
static int os_watchdog_policy(void *s,int running){(void)s;(void)running;return 1;}
static int board_resident_halt_renew(void *s){(void)s;return 1;}
static void halt_led(void){}
static int stop_renew(void *s,uint64_t now){(void)s;(void)now;return 1;}
static int reply_drained(void){return 1;}
static void stop_record(void){}
static int secondaries_parked(void){return 1;}
static unsigned portGET_CORE_ID(void){return 0;}
static _Noreturn void fail(unsigned detail){(void)detail;assert(!"stop failed");__builtin_unreachable();}
static _Noreturn void a733_smp_exit_privileged(unsigned status,unsigned detail){(void)status;ending=detail;longjmp(ended,1);}
void board_fail_note(uint32_t site,uint32_t value,const void *caller){(void)site;(void)value;(void)caller;}
static int os_application_finished(void){return 1;}     /* ss_finish has returned; the tasks it created run on */
static unsigned os_space_stop_application(void){const unsigned left=workers;if(workers)--workers;return left;}
#include "stop.inc"
static uint64_t left[OS_QUIESCE_PMIC+1];        /* the deadline less the time, when the class is first asked */
static enum os_quiesce_result asked(struct os_quiesce *q)
{
    if(!left[q->order]){
        assert(os_stop_deadline_us()>now_us);
        left[q->order]=os_stop_deadline_us()-now_us;
        assert(!workers);
    }
    return q->order==OS_QUIESCE_QUEUES?OS_QUIESCE_PENDING:OS_QUIESCE_DONE;    /* the queue owner never stops */
}
/* An owner that counts its work only once asked (apps/os/storage.c storage_quiesce_step): the bound it states in its
 * first step is longer than the shared one, and the class's deadline follows it. */
static uint64_t counted_at;
static unsigned counted;
static enum os_quiesce_result counts(struct os_quiesce *q)
{
    if(counted)return OS_QUIESCE_DONE;
    if(!counted_at){counted_at=now_us;q->bound_us=2*OS_FAILURE_RETURN_US;return OS_QUIESCE_PENDING;}
    assert(os_stop_deadline_us()==counted_at+2*OS_FAILURE_RETURN_US);
    counted=now_us-counted_at>=OS_FAILURE_RETURN_US*3/2;
    return counted?OS_QUIESCE_DONE:OS_QUIESCE_PENDING;
}
static struct os_quiesce application={.owner=OS_QUIESCE_APPLICATION,.order=OS_QUIESCE_WORK,.step=application_quiesce_step},
    queue={.owner=OS_QUIESCE_STORAGE_SERVICE,.order=OS_QUIESCE_QUEUES,.step=asked,.bound_us=5000},
    device={.owner=OS_QUIESCE_AUDIO,.order=OS_QUIESCE_DEVICES,.step=asked,.bound_us=7000},
    thermal={.owner=OS_QUIESCE_THERMAL_OWNER,.order=OS_QUIESCE_THERMAL,.step=asked,.bound_us=9000},
    clock={.owner=OS_QUIESCE_CPU_CLOCK,.order=OS_QUIESCE_CLOCK,.step=counts};
static void passes(unsigned n){while(n--){assert(os_stop_supervise(&board)==1);now_us+=1000;}}
int main(void)
{
    workers=2;
    assert(os_quiesce_register(&application)&&os_quiesce_register(&queue)&&os_quiesce_register(&device)&&os_quiesce_register(&thermal)&&
        os_quiesce_register(&clock));
    target=OS_STOP_HALT;
    passes(40+OS_FAILURE_RETURN_US*3/2/1000);
    assert(!workers&&left[OS_QUIESCE_QUEUES]==5000&&left[OS_QUIESCE_DEVICES]==7000);
    assert(os_quiesce_result(&queue)==OS_QUIESCE_FAULT&&os_quiesce_result(&device)==OS_QUIESCE_DONE&&
        os_quiesce_result(&clock)==OS_QUIESCE_DONE);
    assert(atomic_load(&halted)&&!os_stop_deadline_us()&&!left[OS_QUIESCE_THERMAL]);
    /* A reboot after a halt goes on with the classes the halt kept. */
    target=OS_STOP_REBOOT;
    if(!setjmp(ended)){passes(5);assert(!"no reset");}
    assert(left[OS_QUIESCE_THERMAL]==9000);
    assert(ending==(OS_STOP_REBOOT|OS_STOP_DETAIL_OVERRUN|OS_STOP_DETAIL_FAULT));
    puts("PASS stop: every class is asked under its own deadline, grown to a bound an owner states once asked; a finished "
        "application's tasks stop first");
}
