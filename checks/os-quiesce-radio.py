#!/usr/bin/env python3
"""Exercise radio return coordination, retained faults and source mutations."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECK_INPUTS = ['apps/os/board-slots.h', 'apps/os/radio.c', 'apps/os/quiesce.c', 'apps/os/quiesce.h',
                'apps/os/radio_scan.c', 'apps/os/main.c',
                'apps/radio-scan/main.c', 'cmake/a733-os.cmake']
PRELUDE = r'''
#include "board-slots.h"
#include "quiesce.h"
#include <assert.h>
#include <stdlib.h>
static unsigned requested,returning=1,failing=1,notifications,fatal;
static uint64_t deadline=2500000;
static struct { void *handles[BOARD_SLOT_COUNT]; } board;
#undef SUNSTONE_CRUMB_HERE
#define SUNSTONE_CRUMB_HERE() ((const void *)1)
int os_stop_requested(void){return requested;}
static uint64_t os_stop_deadline_us(void){return deadline;}
static int os_returning(void){return returning;}
static void xTaskNotifyGive(void *task){assert(task);++notifications;}
static void platform_exit(unsigned detail){(void)detail;abort();}
static void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{(void)site;(void)value;(void)caller;++fatal;}
#include "quiesce.c"
enum a733_radio_state {A733_STATION_PENDING,A733_STATION_BUSY,A733_STATION_DOWN,A733_STATION_FAILED,A733_STATION_INVALID};
enum board_radio_result {BOARD_RADIO_DOWN,BOARD_RADIO_RETAINED,BOARD_RADIO_INVALID};
struct board_radio {
    struct {unsigned scan_only,associate;} config;
    struct {unsigned fail_line,fail_stage,aborting,abort_done;} platform;
    struct {unsigned fail_line,fail_stage,stop_requested;} station;
    atomic_uint failed;
};
/* The progress trail that the return's bound records for an owner that has stopped. */
static uint32_t trail_word;
static struct board_radio stalled_radio;
static uint32_t board_radio_trail(const struct board_radio *r){assert(r==&stalled_radio);return trail_word;}
struct board_radio *os_board_radio(void){return &stalled_radio;}
/* The failure shutdown: each external-failure pass on the owner task advances it; it ends clean or not. */
static unsigned clean,abort_passes,abort_left;
static int a733_radio_platform_clean(const void *p){(void)p;return clean;}
static enum board_radio_result board_radio_external_failure(struct board_radio *r)
{++abort_passes;if(abort_left&&!--abort_left){r->platform.aborting=0;r->platform.abort_done=1;}return BOARD_RADIO_RETAINED;}
static unsigned stop_calls,poll_calls,retain_calls,released,stop_accept=1;
static uint64_t accepted_deadline;
static enum a733_radio_state station_result=A733_STATION_PENDING;
static enum board_radio_result board_radio_stop_result(struct board_radio *r,enum a733_radio_state status)
{(void)r;return status==A733_STATION_DOWN?BOARD_RADIO_DOWN:BOARD_RADIO_RETAINED;}
static int a733_radio_stop(void *s,uint64_t d)
{(void)s;++stop_calls;accepted_deadline=d;return stop_accept;}
static enum a733_radio_state a733_radio_poll(void *s){(void)s;++poll_calls;return station_result;}
static enum a733_radio_state a733_radio_fail(void *s){(void)s;++retain_calls;return A733_STATION_FAILED;}
/* The networks read from the volume leave memory with the module (apps/os/wifi_card.c). */
static void os_wifi_card_release(void){++released;}
static void os_radio_scan_step(struct board_radio *r,int result){(void)r;(void)result;}
'''
CASES = r'''
static void reset(void)
{
    atomic_store(&radio_quiesce.result,OS_QUIESCE_PENDING);
    atomic_store(&radio_quiesce.requested,1);
    atomic_store(&radio_quiesce.fault_state,0);
    atomic_store(&armed_classes,1u<<OS_QUIESCE_DEVICES);
    shutdown_started=stop_calls=poll_calls=retain_calls=0;
    released=0;
    stop_accept=1;failing=1;deadline=2500000;
    station_result=A733_STATION_PENDING;clean=abort_passes=abort_left=0;
}
int main(void)
{
    board.handles[BOARD_SLOT_RADIO]=(void *)1;board.handles[BOARD_SLOT_NETWORK]=(void *)2;
    /* Every image registers the radio's return step: the service is opened on demand, not granted. */
    assert(os_radio_start()&&radio_quiesce.registered);
    struct board_radio r={.config.scan_only=1};
    assert(!os_radio_quiesce_poll(&r,0));requested=1;
    /* A radio that was never opened holds no hardware: the stop closes it at once and wakes no task. */
    assert(os_quiesce_step_to(NULL,OS_QUIESCE_PMIC,NULL)==OS_QUIESCE_DONE&&!notifications&&atomic_load(&built)==RADIO_CLOSED);
    /* A built radio: the stop wakes its owner and client tasks, which run the shutdown. */
    atomic_store(&built,RADIO_BUILT);atomic_store(&radio_quiesce.result,OS_QUIESCE_PENDING);
    assert(os_quiesce_step_to(NULL,OS_QUIESCE_PMIC,NULL)==OS_QUIESCE_PENDING&&notifications==2);
    reset();
    assert(os_radio_quiesce_poll(&r,0)==1&&stop_calls==1&&poll_calls==1);
    assert(accepted_deadline==deadline); /* The remaining supervisor window, not now+3s. */
    assert(os_radio_quiesce_poll(&r,0)==1&&stop_calls==1&&poll_calls==2);
    station_result=A733_STATION_DOWN;
    assert(os_radio_quiesce_poll(&r,0)==2&&released==1&&os_radio_quiesce_parked());
    assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_DONE&&!fatal&&!retain_calls);
    reset();deadline=0;assert(os_radio_quiesce_poll(&r,0)==1&&!stop_calls&&!poll_calls);
    reset();station_result=A733_STATION_FAILED;r.platform.fail_line=19;r.platform.fail_stage=7;
    assert(os_radio_quiesce_poll(&r,0)==2&&radio_quiesce.value==(19u<<16|7));
    assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_FAULT&&!fatal);
    os_quiesce_complete(&radio_quiesce);assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_FAULT);
    /* Association: the networks leave memory with the module and the return completes; the CE retires in its own
     * owner's return (apps/os/ce.c), so nothing here waits for it. */
    reset();r.config.scan_only=1;r.config.associate=1;station_result=A733_STATION_DOWN;
    assert(os_radio_quiesce_poll(&r,0)==2&&released==1);
    assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_DONE&&!fatal);
    /* A failed scan station closes before it reports (docs/designs/failure-return-audit.md). Board run
     * 1794712987077481541-5b26ea3e failed in MANAGEMENT and its quiesce kept FAULT until the 3 s bound (0x742). */
    reset();r.config.scan_only=1;r.config.associate=0;atomic_store(&r.failed,1);
    r.platform.fail_line=0;r.station.fail_line=328;r.station.fail_stage=9;
    r.platform.aborting=1;r.platform.abort_done=0;abort_left=2;clean=1;
    assert(os_radio_quiesce_poll(&r,0)==1&&abort_passes==1&&!stop_calls); /* the shutdown continues on this task */
    assert(os_radio_quiesce_poll(&r,0)==1&&abort_passes==2&&r.platform.abort_done&&!released);
    assert(os_radio_quiesce_poll(&r,0)==2&&abort_passes==2&&released==1&&!stop_calls&&!poll_calls);
    assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_DONE&&!fatal);
    /* Association: the closed station completes and releases the networks. */
    reset();r.config.associate=1;r.platform.aborting=0;r.platform.abort_done=1;clean=1;
    assert(os_radio_quiesce_poll(&r,0)==2&&released==1&&os_quiesce_result(&radio_quiesce)==OS_QUIESCE_DONE);
    /* A shutdown step that failed to read back keeps FAULT with the station's site. */
    reset();r.config.associate=0;r.platform.abort_done=1;clean=0;
    assert(os_radio_quiesce_poll(&r,0)==2&&radio_quiesce.value==(328u<<16|0x100u|9u));
    assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_FAULT&&!stop_calls&&!fatal);
    atomic_store(&r.failed,0);r.station.fail_line=0;r.station.fail_stage=0;
    reset();failing=0;station_result=A733_STATION_FAILED;
    assert(os_radio_quiesce_poll(&r,0)==2&&os_quiesce_result(&radio_quiesce)==OS_QUIESCE_FAULT&&!fatal);
    /* The return's bound with the owner stopped: the radio's quiesce is still PENDING, so the bound records the trail
     * (code 0x90b). A quiesce that already reported a fault or completed keeps its own result. */
    reset();trail_word=0x83a1c245u;os_quiesce_expire();
    assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_FAULT&&radio_quiesce.value==trail_word&&
        radio_quiesce.site==(SUNSTONE_CRUMB_FAIL_BOARD<<12|0x90bu));
    reset();radio_quiesce_refuse(0x904u);os_quiesce_expire();assert(radio_quiesce.value==0x904u);
    reset();os_quiesce_complete(&radio_quiesce);os_quiesce_expire();
    assert(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_DONE&&atomic_load(&radio_quiesce.fault_state)==0);
    /* Outside a stop the radio is a device that failed: its record is kept with its own site, the board is not failed and
     * the result stays PENDING, so a later stop still steps the radio's shutdown (apps/os/quiesce.c os_quiesce_fault_at). */
    reset();failing=0;atomic_store(&radio_quiesce.requested,0);radio_quiesce_refuse(1);
    assert(!fatal&&os_quiesce_recorded(&radio_quiesce)&&radio_quiesce.value==1&&radio_quiesce.own_site&&
        os_quiesce_result(&radio_quiesce)==OS_QUIESCE_PENDING);
    return 0;
}
'''


def application(out, compiler):
    """Run the actual application with normal and forced-success termination."""
    fixture = out / 'scan-failure.c'
    fixture.write_text(r'''
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include "sunstone_app.h"
static jmp_buf terminal;
static struct ss_radio_status status;
static unsigned failure,finished,progress,waits,polls;
void radio_scan_main(void);
int ss_main_task(unsigned priority,uint32_t stack_bytes,uint32_t affinity){(void)priority;(void)stack_bytes;(void)affinity;return 0;}
void ss_progress(void){++progress;}
void ss_radio_status(struct ss_radio_status *s){*s=status;if(!polls++)s->done=0;}
/* The application waits for a status publication, with no deadline of its own. */
uint64_t ss_counter_ticks(void){return 24u*1000000u;}
void ss_wait_until(uint64_t us){assert(us==UINT64_MAX);++waits;}
_Noreturn void ss_fail(uint32_t value){failure=value;longjmp(terminal,1);}
_Noreturn void ss_finish(const void *p,size_t n)
{const uint32_t *r=p;assert(n==16&&r[0]==status.stage&&r[1]==status.failed&&r[2]==1&&!r[3]);++finished;longjmp(terminal,1);}
int main(int argc,char **argv)
{
    assert(argc==4);status.stage=(unsigned)strtoul(argv[1],0,0);status.failed=(unsigned)strtoul(argv[2],0,0);status.done=1;
    if(!setjmp(terminal))radio_scan_main();
    if(strtoul(argv[3],0,0)){assert(failure==0x524107&&!finished);}else assert(!failure&&finished==1);
    assert(progress==2&&waits==1&&polls==2);return 0;
}
''')
    for forced in (False, True):
        binary = out / ('scan-forced' if forced else 'scan-normal')
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I'+str(ROOT / 'include'),
                        *(['-DSUNSTONE_RADIO_SCAN_FAILURE_TEST=1'] if forced else []),
                        str(ROOT / 'apps/radio-scan/main.c'), str(fixture), '-o', str(binary)], check=True)
        for stage, failed in ((7, 0), (7, 1), (6, 0)):
            subprocess.run([str(binary), str(stage), str(failed), str(int(forced and stage == 7 and not failed))], check=True)


def observer(out, compiler):
    source = (ROOT / 'apps/os/radio_scan.c').read_text()
    body = source[source.index('void os_radio_scan_step('):source.index('void ss_radio_status(')]
    # Each state publication wakes the application's main task (its status wait).
    publisher = source[source.index('static void publish_state('):source.index('static void clean(')]
    fixture = out / 'scan-observer.c'
    fixture.write_text(r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
enum {RUNNING,SCANNED,DOWN,FAILED};
enum {BOARD_RADIO_SCANNED,BOARD_RADIO_DOWN,BOARD_RADIO_RETAINED,BOARD_RADIO_INVALID};
static _Atomic unsigned state,stage_seen;
static unsigned requested,published,noted;
struct a733_radio_assoc {unsigned stage,link,status,eapol_rx,eapol_tx;};
struct board_radio {struct {unsigned associate;} config;struct {unsigned fail_line,fail_stage;} platform,station;
    struct a733_radio_assoc assoc;unsigned address_started;};
static uint32_t board_radio_trail(const struct board_radio *r){(void)r;return 0;}
struct a733_radio_report {struct {unsigned stage;} head;};
static struct a733_radio_report report={.head.stage=7};
static const struct a733_radio_report *board_radio_report(struct board_radio *r){(void)r;return &report;}
static void publish(struct board_radio *r){(void)r;++published;}
static uint32_t fault_value;
static int os_radio_quiesce_fault(uint32_t value,const void *caller){(void)caller;fault_value=value;return requested;}
#define SUNSTONE_CRUMB_FAIL_SITE(x) 0
#define SUNSTONE_CRUMB_FAIL_RETURN 0
static void board_fail_note(uint32_t site,uint32_t value,const void *caller){(void)site;(void)caller;fault_value=value;++noted;}
static unsigned wakes;
static void os_application_wake_main(void){++wakes;}
static unsigned closed;
static int os_radio_failure_closed(const struct board_radio *r){(void)r;return closed;}
''' + publisher + body + r'''
int main(void)
{
    struct board_radio r={0};
    os_radio_scan_step(&r,BOARD_RADIO_SCANNED);assert(atomic_load(&state)==SCANNED&&atomic_load(&stage_seen)==7&&wakes==1);
    os_radio_scan_step(&r,BOARD_RADIO_SCANNED);assert(wakes==1);
    os_radio_scan_step(&r,BOARD_RADIO_DOWN);assert(atomic_load(&state)==DOWN&&published==1&&wakes==2);
    /* An association miss names its codes in the first failure record: status 17, link down, one EAPOL frame each way,
     * stage 5 (securing). */
    struct board_radio a={.config.associate=1,.assoc={.stage=5,.link=0,.status=17,.eapol_rx=1,.eapol_tx=1}};
    requested=0;atomic_store(&state,RUNNING);os_radio_scan_step(&a,BOARD_RADIO_RETAINED);
    assert(atomic_load(&state)==FAILED&&fault_value==(17u<<16|0x8000u|1u<<8|1u<<4|5u));
    /* A failure whose shutdown closed the station publishes FAILED and the record, and no fault. */
    struct board_radio c={.station={.fail_line=328,.fail_stage=9}};
    closed=1;fault_value=0;noted=0;unsigned before=published;atomic_store(&state,RUNNING);
    os_radio_scan_step(&c,BOARD_RADIO_RETAINED);
    assert(atomic_load(&state)==FAILED&&!fault_value&&!noted&&published==before+1);
    return 0;
}
''')
    binary = out / 'scan-observer'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', str(fixture), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)


def owner_loop(out, compiler):
    """Execute real passes of the OS image's radio owner (apps/os/main.c radio_owner), each ending at its wait or park."""
    path = ROOT / 'apps/os/main.c'
    (out / 'owner-loop-inputs.json').write_text(json.dumps({str(path): hashlib.sha256(path.read_bytes()).hexdigest()},
                                                           indent=2) + '\n')
    source = path.read_text()
    body = source[source.index('static void radio_owner('):source.index('static void radio_client(')]
    before = '''        if(os_radio_quiesce_requested()){
            parked=os_radio_quiesce_poll(&radio,0)==2;
            goto radio_return_wait;
        }
'''
    after = '''            os_radio_scan_step(&radio,(int)r);
'''
    assert body.count(before) == body.count(after) == 1
    mutant = body.replace(before, '').replace(after, after + '''            int returning=os_radio_quiesce_poll(&radio,(int)r);
            if(returning==2){parked=1;goto radio_return_wait;}
''')
    prelude = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include "board-slots.h"
#define OS_SERVICE_RADIO 5u
#define OS_TASK_RADIO 7u
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
#define AIC8800_FW_START_CONFIRMED 9u
#define SUNSTONE_CRUMB_HERE() ((const void *)1)
enum board_radio_result {BOARD_RADIO_PENDING,BOARD_RADIO_SCANNED,BOARD_RADIO_RETAINED,BOARD_RADIO_INVALID};
static struct {unsigned platform;struct {struct {unsigned state;} firmware;} station;} radio;
static struct {_Atomic unsigned radio_result,watchdog_state;struct {unsigned provider;} typec;void *handles[BOARD_SLOT_COUNT];} board;
static struct {struct {_Atomic unsigned pmic_ready;} shared;} providers;
static jmp_buf pass_end;
static unsigned requested,terminal,live=1,quiesce_result=1,bring_up=1;
static unsigned board_polls,quiesce_polls,scan_steps,waits,parks,progress,external,revokes,notified,readies,absents;
/* The service's open: the owner waits for it, builds the radio and publishes the result. */
static void os_service_await(unsigned service){assert(service==OS_SERVICE_RADIO);}
static void os_service_ready(unsigned service){assert(service==OS_SERVICE_RADIO);++readies;}
static void os_service_absent(unsigned service){assert(service==OS_SERVICE_RADIO);++absents;}
static int os_radio_bring_up(void *r,void *owner,void *client,_Atomic unsigned *watchdog)
{assert(r==&radio&&owner==board.handles[BOARD_SLOT_RADIO]&&client==board.handles[BOARD_SLOT_NETWORK]&&watchdog==&board.watchdog_state);return (int)bring_up;}
static void xTaskNotifyGive(void *task){assert(task==board.handles[BOARD_SLOT_NETWORK]);++notified;}
static int os_radio_quiesce_parked(void){return terminal;}
static int os_radio_quiesce_requested(void){return requested;}
static int os_radio_quiesce_poll(void *r,int result)
{assert(r==&radio);(void)result;++quiesce_polls;return requested?(int)quiesce_result:0;}
/* The Bluetooth controller service (apps/os/bluetooth.c): polled on every pass, and the owner parks only once it has
 * closed its port. */
static unsigned bluetooth_open,bluetooth_polls;
static void bluetooth_step(void){++bluetooth_polls;}
static int bluetooth_closed(void){return !bluetooth_open;}
static void (*os_bluetooth_poll)(void)=bluetooth_step;
static int (*os_bluetooth_closed)(void)=bluetooth_closed;
static uint64_t (*os_bluetooth_next_deadline)(uint64_t)=NULL;
static int board_live(void *unused){assert(!unused);return live;}
static int board_radio_external_failure(void *r){assert(r==&radio);++external;return 0;}
static enum board_radio_result board_radio_poll(void *r){assert(r==&radio);++board_polls;return BOARD_RADIO_SCANNED;}
static void os_radio_scan_step(void *r,int result){assert(r==&radio&&result==BOARD_RADIO_SCANNED);++scan_steps;}
static int a733_radio_platform_clean(void *p){assert(p==&radio.platform);return 1;}
static int os_radio_quiesce_fault(uint32_t value,const void *caller){(void)value;(void)caller;return requested;}
static int os_cpu_return_owner_failure(uint32_t site,uint32_t value,const void *caller)
{(void)site;(void)value;(void)caller;assert(0);return 0;}
static void a733_typec_revoke(void *p){assert(p==&board.typec.provider);++revokes;}
static void board_progress(unsigned service){assert(service==OS_TASK_RADIO);++progress;}
#define BOARD_PROGRESS(service) board_progress(service)
static _Noreturn void park(void){++parks;longjmp(pass_end,1);}
/* The owner's wait ends the pass. */
static int board_radio_owner_wait(void *r,uint64_t until)
{assert(r==&radio&&until==OS_NO_DEADLINE_US);++waits;longjmp(pass_end,1);}
static void vTaskDelay(unsigned ticks){(void)ticks;assert(0);}
/* After a failed bring-up the owner waits here for the controller service's next call; it ends the pass. */
enum { pdTRUE=1 };
#define portMAX_DELAY UINT32_MAX
static uint32_t ulTaskNotifyTake(int clear,uint32_t ticks)
{assert(clear==pdTRUE&&ticks==portMAX_DELAY&&!bring_up);++parks;longjmp(pass_end,1);}
#define SUNSTONE_CRUMB_FAIL_BOARD 0x1u
static unsigned board_fails;
static uint32_t board_radio_trail(void *r){assert(r==&radio);return 0;}
static void board_fail_at(uint32_t site,uint32_t value,const void *caller){(void)site;(void)value;(void)caller;++board_fails;}
/* The board's park records a stop outside a return (board_park_at, checked in event-misc-radio-wiring); every pass
 * here parks inside one. */
#define PARK(value) ((void)(value),park())
'''
    cases = r'''
static void pass(unsigned request,unsigned done,unsigned result,unsigned admitted)
{
    requested=request;terminal=done;quiesce_result=result;live=admitted;
    board_polls=quiesce_polls=bluetooth_polls=scan_steps=waits=parks=progress=external=revokes=notified=0;
    atomic_store(&board.radio_result,0);atomic_store(&providers.shared.pmic_ready,1);
    if(!setjmp(pass_end))radio_owner(NULL);
    assert(notified==1&&!external&&!revokes&&!board_fails);
    assert(bluetooth_polls==1);
    unsigned stopped=done||(request&&result==2);
    assert(parks==(stopped&&!bluetooth_open)&&waits==!parks&&progress==!parks);
    assert(board_polls==(!request&&!done)&&scan_steps==board_polls);
    assert(quiesce_polls==(request&&!done));
}
int main(void)
{
    board.handles[BOARD_SLOT_RADIO]=(void *)5;board.handles[BOARD_SLOT_NETWORK]=(void *)6;
    /* A bring-up that fails (files or module absent) fails the open: the client is told and the owner parks. */
    bring_up=0;
    if(!setjmp(pass_end))radio_owner(NULL);
    assert(atomic_load(&board.radio_result)==3&&absents==1&&!readies&&parks==1&&notified==1);
    bring_up=1;absents=0;
    /* The service runs once the module's firmware has started, and not before. */
    pass(0,0,1,1);assert(!readies&&!absents&&atomic_load(&board.radio_result)==1);
    radio.station.firmware.state=AIC8800_FW_START_CONFIRMED;
    pass(0,0,1,1);assert(readies==1&&!absents);
    pass(1,0,1,1); /* Pending return submits no ordinary radio work. */
    pass(1,0,2,1); /* Immediate terminal result still polls the Bluetooth controller service, then parks. */
    pass(1,1,2,1); /* A terminal radio parks without another stop. */
    pass(1,0,1,0); /* Return bypasses the old external-failure path too. */
    pass(0,0,1,1); /* An opened radio polls the module and its observer. */
    bluetooth_open=1;
    pass(1,0,2,1); /* A terminal radio does not park while Bluetooth still holds UART1. */
    pass(1,1,2,1); /* Subsequent passes keep serving Bluetooth until it closes. */
    bluetooth_open=0;
    return 0;
}
'''
    results = []
    for name, variant in [('owner-loop', body), ('owner-loop-post-poll-mutation', mutant)]:
        fixture = out / (name + '.c')
        fixture.write_text(prelude + variant + cases)
        binary = out / name
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-function', '-I'+str(ROOT / 'apps/os'), str(fixture), '-o', str(binary)], check=True)
        run = subprocess.run([str(binary)], capture_output=True, text=True)
        results.append({'case': name, 'returncode': run.returncode, 'stderr': run.stderr})
        assert (run.returncode == 0) == (name == 'owner-loop'), results[-1]
    (out / 'owner-loop-results.json').write_text(json.dumps(results, indent=2) + '\n')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = (ROOT / 'apps/os/radio.c').read_text()
    body = source[source.index('static enum os_quiesce_result radio_quiesce_step'):source.index('void os_radio_irq(')]
    body += source[source.index('int os_radio_start(void)'):source.index('/* The Wi-Fi station and the Bluetooth controller share')]
    marker = '    if(!os_radio_quiesce_requested())return 0;'
    variants = {'radio': body,
                'removed-registration': body.replace('os_quiesce_register(&radio_quiesce)', '1'),
                'exit-in-window': body.replace(marker, marker + '\n    platform_exit(6);')}
    assert body.count('os_quiesce_register(&radio_quiesce)') == 1 and body.count(marker) == 1
    compiler = shutil.which('clang-21') or shutil.which('clang')
    results = []
    for name, variant in variants.items():
        path = out / (name + '.c')
        path.write_text(PRELUDE + variant + CASES)
        binary = out / name
        command = [compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                   '-I'+str(ROOT / 'apps/os'), '-I'+str(ROOT / 'include'), str(path), '-o', str(binary)]
        subprocess.run(command, check=True)
        run = subprocess.run([str(binary)], capture_output=True, text=True)
        results.append({'case': name, 'returncode': run.returncode, 'stderr': run.stderr})
        assert (run.returncode == 0) == (name == 'radio'), results[-1]
    (out / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    application(out, compiler)
    observer(out, compiler)
    owner_loop(out, compiler)
    print('PASS radio return, Bluetooth port closure, network release, three caught mutations, scan injection and actual owner loop')


if __name__ == '__main__':
    main()
