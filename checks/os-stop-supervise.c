/* The stop's supervisor pass (apps/os/cpu-return.c os_stop_supervise) and the application's step of it
 * (apps/os/application.c application_quiesce_step), as written there, over the production owner registry. Time, the
 * watchdog and the scheduler are modeled. */
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "quiesce.h"
#include "cpu-return.h"
#include "board-slots.h"
#include "os-services.h"
#include "sunstone_host.h"
static uint64_t now_us=1000;
static struct {atomic_uint fatal;void *handles[BOARD_SLOT_COUNT];} board;
static void *terminal_handle[8];
static atomic_uint parked;
static struct {int unused;} providers __attribute__((unused));
static atomic_uint halted,stopped;
static atomic_uint_fast64_t stop_deadline;
static atomic_uint target;
static int critical,late_critical,fel_policy,policy_failed,reload_failed;
static int stalled,slow_final;
static unsigned renewed_after_limit;
static void *current=&board;
static void *xTaskGetCurrentTaskHandle(void){return current;}
static void xTaskNotifyGive(void *task)
{
    if(task==&board)return;
    const unsigned core=(unsigned)(uintptr_t)task;
    assert(core&&core<8);
    if(!slow_final||core!=7)atomic_fetch_or(&parked,1u<<core);
}
static jmp_buf ended;
static unsigned ending,workers;
static void *const main_task=&workers;
uint64_t a733_smp_counter(void){return now_us*24;}
int os_stop_requested(void){return target!=OS_STOP_NONE;}
enum os_stop_target os_stop_target(void){return target;}
uint64_t os_stop_deadline_us(void){return atomic_load(&stop_deadline);}
static int os_watchdog_policy(void *s,int running){(void)s;fel_policy=!running;return !policy_failed;}
static int board_resident_halt_renew(void *s){(void)s;return 1;}
static void halt_led(void){}
static uint64_t return_lock_deadline(void *);
static int os_watchdog_reload(void *s)
{
    assert(current==s);
    /* Model a free register mutex. A late device must still see the expired limit. */
    uint64_t limit=return_lock_deadline(NULL);
    if(reload_failed||(limit&&now_us>=limit))return 0;
    if(os_stop_deadline_us()&&now_us>=os_stop_deadline_us()){
        current=main_task;
        assert(return_lock_deadline(NULL)==os_stop_deadline_us());
        current=s;
        ++renewed_after_limit;
    }
    return 1;
}
static int reply_drained(void){return !slow_final;}
static void stop_record(void){}
static int secondaries_parked(void)
{
    /* A thermal task past its stop deadline reports a trip just before its core parks. */
    if(late_critical&&target==OS_STOP_REBOOT)assert(os_stop_critical(1,0,NULL));
    return atomic_load(&parked)==0xfeu;
}
static unsigned portGET_CORE_ID(void){return 0;}
static _Noreturn void fail(unsigned detail){(void)detail;assert(!"stop failed");__builtin_unreachable();}
static _Noreturn void a733_smp_exit_privileged(unsigned status,unsigned detail){(void)status;ending=detail;longjmp(ended,1);}
void board_fail_note(uint32_t site,uint32_t value,const void *caller){(void)site;(void)value;(void)caller;}
static int os_application_finished(void){return !stalled;}  /* A stalled main task never reaches ss_finish. */
static unsigned os_space_stop_application(void){const unsigned left=workers;if(workers&&!stalled)--workers;return left;}
#include "stop.inc"
static uint64_t left[OS_QUIESCE_PMIC+1];        /* the deadline less the time, when the class is first asked */
static int queue_stuck,device_fault;
static enum os_quiesce_result asked(struct os_quiesce *q)
{
    if(!left[q->order]){
        assert(os_stop_deadline_us()>now_us);
        left[q->order]=os_stop_deadline_us()-now_us;
        assert(!workers||stalled);
    }
    if(q->order==OS_QUIESCE_THERMAL&&late_critical)return OS_QUIESCE_PENDING;
    /* A critical sample reaches the supervisor during the last pass of a card reboot. */
    if(q->order==OS_QUIESCE_THERMAL&&critical){
        assert(os_stop_critical(1,0,NULL));
        assert(!os_stop_request(OS_STOP_REBOOT));
    }
    if(q->order==OS_QUIESCE_DEVICES&&device_fault){
        if(device_fault==1)os_quiesce_contained(q);
        assert(os_quiesce_fault(q,1,0,NULL));
        return OS_QUIESCE_FAULT;
    }
    return q->order==OS_QUIESCE_QUEUES&&queue_stuck?OS_QUIESCE_PENDING:OS_QUIESCE_DONE;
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
int main(int argc,char **argv)
{
    assert(argc==2);
    board.handles[BOARD_SLOT_SUPERVISOR]=&board;
    for(unsigned c=1;c<8;++c)terminal_handle[c]=(void *)(uintptr_t)c;
    stalled=!strcmp(argv[1],"stalled-core");
    slow_final=!strcmp(argv[1],"slow-final");
    queue_stuck=!strcmp(argv[1],"overrun");
    device_fault=!strcmp(argv[1],"contained")?1:!strcmp(argv[1],"uncontained")?2:0;
    const int late_fault=!strcmp(argv[1],"late-fault");
    workers=2;
    assert(os_quiesce_register(&application)&&os_quiesce_register(&queue)&&os_quiesce_register(&device)&&os_quiesce_register(&thermal)&&
        os_quiesce_register(&clock));
    target=OS_STOP_HALT;
    policy_failed=!strcmp(argv[1],"policy");
    reload_failed=!strcmp(argv[1],"reload");
    if(policy_failed||reload_failed){
        stale_reason=policy_failed?3:4; /* Pending startup or a stale service observation. */
        stale_age_us=policy_failed?0:5000;
        assert(!os_stop_supervise(&board));
        assert(board_resident_stop_record()==(uint64_t)(policy_failed?7:6)<<60);
        printf("PASS stop watchdog %s refusal replaces prior service observation\n",argv[1]);
        return 0;
    }
    passes(1);
    assert(!os_stop_halted()&&!os_stop_snapshot_ready());
    if(stalled){
        passes(OS_FAILURE_RETURN_US/1000-1);
        assert(os_quiesce_result(&application)==OS_QUIESCE_PENDING&&!left[OS_QUIESCE_QUEUES]);
        passes(1);
        assert(os_quiesce_result(&application)==OS_QUIESCE_FAULT&&!os_application_stopped());
    }
    passes(40+OS_FAILURE_RETURN_US*3/2/1000);
    assert(!!workers==stalled&&left[OS_QUIESCE_QUEUES]==5000&&left[OS_QUIESCE_DEVICES]==7000);
    assert(os_quiesce_result(&queue)==(queue_stuck?OS_QUIESCE_FAULT:OS_QUIESCE_DONE)&&
        os_quiesce_result(&device)==(device_fault?OS_QUIESCE_FAULT:OS_QUIESCE_DONE)&&
        os_quiesce_result(&clock)==OS_QUIESCE_DONE);
    assert(os_stop_halted()&&!os_stop_deadline_us()&&!left[OS_QUIESCE_THERMAL]);
    assert(os_stop_snapshot_ready()==(!stalled&&!queue_stuck&&device_fault!=2));
    if(late_fault){
        assert(os_quiesce_fault(&device,1,0,NULL));
        assert(os_stop_halted()&&!os_stop_snapshot_ready());
    }
    /* A reboot after a halt goes on with the classes the halt kept. */
    critical=!strcmp(argv[1],"critical");
    late_critical=!strcmp(argv[1],"critical-while-parking");
    fel_policy=0;
    assert(os_stop_request(OS_STOP_REBOOT));
    assert(!os_stop_snapshot_ready());
    renewed_after_limit=0;
    if(!setjmp(ended)){passes(5+(thermal.bound_us+STOP_REPLY_US+OS_FAILURE_RETURN_US)/1000);assert(!"no reset");}
    if(slow_final)assert(renewed_after_limit&&park_since-drain_since==STOP_REPLY_US&&now_us-park_since==OS_FAILURE_RETURN_US);
    assert(left[OS_QUIESCE_THERMAL]==9000);
    assert(fel_policy==(critical||late_critical));
    const int overrun=stalled||queue_stuck||late_critical;
    assert(ending==((critical||late_critical?OS_STOP_THERMAL:OS_STOP_REBOOT)|(overrun?OS_STOP_DETAIL_OVERRUN:0)|
        (slow_final?OS_STOP_DETAIL_UNPARKED:0)|
        ((overrun||device_fault||late_fault)?OS_STOP_DETAIL_FAULT:0)));
    printf("PASS halt memory admission and bounded reset for %s\n",argv[1]);
}
