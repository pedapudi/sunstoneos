/* The OS's radio owner and network client loops (apps/os/main.c radio_owner, radio_client, board_park_at) and the
 * radio service's wait shims (apps/os/radio.c), on the host kernel and deadline runtime. The radio, the board and the
 * service table around them are the fixture's. The task and service ids are the OS's (apps/os/os-services.h). */
#include "../apps/os/board-slots.h"
#include "host_rtos.h"
#include "sunstone_deadline.h"
#include "os-services.h"
#include "aic8800_firmware.h"
#include "radio-limits.h"
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#define SUNSTONE_A733_OS 1
#define SUNSTONE_A733_RADIO_IRQ 1
#define SUNSTONE_CRUMB_HERE() ((const void *)1)
#define SUNSTONE_CRUMB_FAIL_BOARD 0x1u
#define SUNSTONE_CRUMB_FAIL_SITE(group) (SUNSTONE_CRUMB_FAIL_##group<<12|((uint32_t)__LINE__&0xfffu))
enum board_radio_result {BOARD_RADIO_PENDING,BOARD_RADIO_RETAINED,BOARD_RADIO_INVALID};
static struct {unsigned platform;struct {struct {enum aic8800_firmware_state state;} firmware;} station;} radio;
static struct {TaskHandle_t handles[BOARD_SLOT_COUNT];_Atomic unsigned radio_result,radio_bytes,watchdog_state,fatal;struct {unsigned provider;} typec;} board;
static struct {struct {_Atomic unsigned pmic_ready;} shared;} providers;
static jmp_buf pass_end;
static unsigned mode,requested,terminal,live=1,faults,revokes,waits,polls,progress,parks,board_fails,notices,registered[OS_TASKS],certificates[OS_TASKS];
static int os_radio_quiesce_parked(void){return terminal;}
static int os_radio_quiesce_requested(void){return requested;}
static int os_radio_quiesce_poll(void *r,int result){assert(r==&radio);(void)result;return 1;}
/* An image without the Bluetooth controller service, except in mode 5. */
static void (*os_bluetooth_poll)(void);
static unsigned bluetooth_polls;
/* After the failed bring-up the owner still serves the controller service: at once, and again when it is woken. */
static void bluetooth_poll(void)
{assert(host_time_us()==(bluetooth_polls?2000000u:0u));if(++bluetooth_polls==2)longjmp(pass_end,1);}
static uint64_t (*os_bluetooth_next_deadline)(uint64_t);
static int (*os_bluetooth_closed)(void);
static int board_live(void *unused){assert(!unused);return live;}
/* The radio service: opened before the owner runs, so the owner's wait for the open returns at once. Mode 5: the
 * bring-up fails (no files or no module), which publishes the service absent and is not a board failure. */
static unsigned awaits,bring_ups,published;
static void os_service_await(enum os_service s){assert(s==OS_SERVICE_RADIO);++awaits;}
static void os_service_ready(enum os_service s){assert(s==OS_SERVICE_RADIO&&!published);published=2;}
static void os_service_absent(enum os_service s){assert(s==OS_SERVICE_RADIO&&!published);published=3;}
static int os_radio_bring_up(void *r,TaskHandle_t owner,TaskHandle_t client,_Atomic unsigned *watchdog_state)
{
    assert(r==&radio&&owner==xTaskGetCurrentTaskHandle()&&owner==board.handles[BOARD_SLOT_RADIO]&&client==board.handles[BOARD_SLOT_NETWORK]&&
           watchdog_state==&board.watchdog_state);
    ++bring_ups;return mode==5?0:1;
}
static int board_radio_external_failure(void *r){assert(r==&radio);return 0;}
static enum board_radio_result board_radio_poll(void *r){assert(r==&radio);++polls;return BOARD_RADIO_PENDING;}
/* The scan publication (apps/os/radio.c) is outside these loops' wiring: a pending result publishes nothing. */
static void os_radio_scan_step(void *r,int result){assert(r==&radio&&result==BOARD_RADIO_PENDING);}
static int board_radio_client_poll(void *r){assert(r==&radio);++polls;return 1;}
static int board_radio_client_result(void *r,unsigned *verified){assert(r==&radio);*verified=0;return 0;}
static int a733_radio_platform_clean(void *p){assert(p==&radio.platform);return 1;}
static int os_radio_quiesce_fault(uint32_t value,const void *caller){assert(value==0x909||value==0x90a);(void)caller;++faults;return requested;}
static uint32_t board_radio_trail(void *r){assert(r==&radio);return 0x5eedu;}
/* A wait refused outside a stop fails the board with the owner's trail; the owner never parks silently. */
static void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{assert((site==(1u<<12|0x909u)||site==(1u<<12|0x90au))&&value==0x5eedu);(void)caller;++board_fails;atomic_store(&board.fatal,1);}
static int os_stop_requested(void){return requested;}
static void a733_typec_revoke(void *p){assert(p==&board.typec.provider);++revokes;}
static void board_progress(unsigned service){assert(service==(mode==1||mode==3||mode==4?OS_TASK_NETWORK:OS_TASK_RADIO));++progress;}
#define BOARD_PROGRESS(service) board_progress(service)
static _Noreturn void park(void){++parks;longjmp(pass_end,1);}
static void observe(void *unused)
{(void)unused;assert(waits==1&&polls==1&&eTaskGetState(xTaskGetCurrentTaskHandle())==eRunning);assert(eTaskGetState(board.handles[mode==1?BOARD_SLOT_NETWORK:BOARD_SLOT_RADIO])==eBlocked);}
static void publication(void *unused)
{(void)unused;xTaskNotifyGive(board.handles[mode==1?BOARD_SLOT_NETWORK:BOARD_SLOT_RADIO]);}
/* The other radio task: woken by each result the failing task publishes, it must see the failure (3) before 5 s. A
 * failed wait fails the board (watchdog state 4); a failed bring-up does not. */
static void notice_peer(void *unused)
{
    (void)unused;assert(sunstone_deadline_register());
    while(atomic_load(&board.radio_result)!=3)assert(sunstone_deadline_wait_until(5000000)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(atomic_load(&board.watchdog_state)==(mode==5?0u:4u));++notices;
    vTaskSuspend(NULL);
}
/* The owner waits with no deadline of its own (OS_NO_DEADLINE_US): its events, not a bound, wake it. */
static int board_radio_owner_wait(void *r,uint64_t until)
{
    assert(r==&radio&&until==OS_NO_DEADLINE_US);assert(host_time_us()==0);++waits;
    if(mode==2)return -1;
    assert(sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(host_time_us()==2000000);longjmp(pass_end,1);
}
static int board_radio_client_wait(void *r)
{
    assert(r==&radio&&host_time_us()==0);++waits;
    if(mode==3)return -1;
    assert(sunstone_deadline_wait_until(5000000)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(host_time_us()==2000000);longjmp(pass_end,1);
}
#include "radio-loops.inc"
static int board_service_deadline_register(unsigned service){assert(service==OS_TASK_RADIO||service==OS_TASK_NETWORK);++registered[service];return 1;}
static int board_service_blocked_until(unsigned service,uint64_t until){assert(until>host_time_us());++certificates[service];return 1;}
static int board_service_blocked_wait(unsigned service,uint64_t until,uint64_t cutoff){assert(cutoff==UINT64_MAX);return board_service_blocked_until(service,until);}
static void *os_board_radio(void){return &radio;}
static unsigned irq_calls;
static void board_radio_irq(void *r){assert(r==&radio);++irq_calls;}
#include "radio-shims.inc"
static void owner(void *unused)
{
    (void)unused;TaskHandle_t self=xTaskGetCurrentTaskHandle();assert(sunstone_deadline_register());
    const int client=mode==1||mode==3||mode==4;
    const unsigned service=client?OS_TASK_NETWORK:OS_TASK_RADIO;
    const enum board_task_slot peer=client?BOARD_SLOT_RADIO:BOARD_SLOT_NETWORK;
    board.handles[client?BOARD_SLOT_NETWORK:BOARD_SLOT_RADIO]=self;
    int (*wait)(uint64_t)=client?os_radio_client_blocked_until:os_radio_owner_blocked_until;
    int (*other)(uint64_t)=client?os_radio_owner_blocked_until:os_radio_client_blocked_until;
    assert(!other(4000000));
    assert(wait(4000000)&&wait(4000000));
    assert(registered[service]==1&&certificates[service]==2);os_radio_irq();assert(irq_calls==1);
    atomic_store(&providers.shared.pmic_ready,1);
    /* The module's firmware has started, so the owner publishes the service ready; the client runs once the owner's
     * bring-up has published its result (1). */
    radio.station.firmware.state=AIC8800_FW_START_CONFIRMED;
    if(client)atomic_store(&board.radio_result,1);
    if(mode<2){host_run_at(1000000,observe,NULL);host_run_at(2000000,publication,NULL);}
    if(mode==5){os_bluetooth_poll=bluetooth_poll;host_run_at(2000000,publication,NULL);}
    if(mode==2||mode==3||mode==5){
        board.handles[peer]=host_task_create("peer",notice_peer,NULL,5);
        taskYIELD();
    }
    if(mode==4)requested=1;
    if(!setjmp(pass_end)){if(client)radio_client(NULL);else radio_owner(NULL);}
    if(!client)assert(awaits==1&&bring_ups==1&&published==(mode==5?3u:2u));
    else assert(!awaits&&!bring_ups&&!published);
    if(mode<2)assert(waits==1&&polls==1&&!parks&&!faults&&!revokes&&progress==1);
    else if(mode==4)assert(parks==1&&!waits&&!polls&&!faults);
    else if(mode==5){
        assert(bluetooth_polls==2&&!parks&&!waits&&!polls&&!progress&&!faults&&!revokes&&!board_fails&&atomic_load(&board.radio_result)==3);
        taskYIELD();assert(notices==1);
    }
    else{assert(parks==1&&waits==1&&faults==1&&revokes==1&&board_fails==1);taskYIELD();assert(notices==1);}
}
int main(int argc,char **argv)
{
    assert(argc==2);mode=(unsigned)strtoul(argv[1],NULL,0);assert(mode<6);
    host_timer_handler(sunstone_deadline_irq);host_rtos_run(owner,NULL,4,6000000);
    puts("PASS generated radio owner/client waits and failure publications");
}
