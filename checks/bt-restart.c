/* SPDX-License-Identifier: Apache-2.0 */
/* A restart of the Bluetooth controller against the application's calls: the LE service of apps/os/bluetooth.c with its
 * port already closed. The application runs on another core; a call is interrupted at the copy of its address. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../apps/bluetooth-check/cases.h"
#include "a733_mmio.h"
static inline void a733_mmio_dsb_sy(void){}
static inline uint32_t a733_mmio_read32_dsb_sy_both(uintptr_t a){(void)a;assert(!"no register of a closed port");return 0;}
static inline void a733_mmio_write32_dsb_sy_both(uintptr_t a,uint32_t v){(void)a;(void)v;assert(!"no register of a closed port");}
static void (*meanwhile)(void);
static void *copied(void *to,const void *from,size_t n)
{
    if(meanwhile){void (*other)(void)=meanwhile;meanwhile=0;other();}
    return memcpy(to,from,n);
}
#define memcpy(to,from,n) copied(to,from,n)
#include "../apps/os/bluetooth.c"
#undef memcpy

enum { LINKS=2 };
SS_BLE_DECLARE(SS_BLE_CENTRAL|SS_BLE_PERIPHERAL,LINKS,16,0,65);
static uint64_t now=1000;
static unsigned timer_reads;
uint64_t sunstone_deadline_now_us(void){++timer_reads;return now;}
uint64_t a733_counter_time_us(uint64_t t){return t;}
void os_application_wake_main(void){}
void os_classic_failed(void){assert(!bt.classic);}
static unsigned worker,wakes,local_post;
static TaskHandle_t current=&now;
int os_application_live(void){return 1;}
void os_application_wake_task(TaskHandle_t t){assert(t==current);++wakes;}
TaskHandle_t os_application_main_task(void){return &now;}
const struct a733_uart_port_data *a733_uart_port_data(unsigned port){(void)port;return 0;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return current;}
void os_service_ready(enum os_service s){(void)s;}
static unsigned radio_absent,absent;
void os_service_absent(enum os_service s)
{
    assert((radio_absent||bt.phase==RETAINED)&&s==OS_SERVICE_BLUETOOTH);
    if(bt.phase==RETAINED)assert(atomic_load(&ble.head)-atomic_load(&ble.tail)==1);
    ++absent;
}
int os_service_failed(enum os_service s){assert(s==OS_SERVICE_RADIO);return (int)radio_absent;}
static struct board_radio *module;
struct board_radio *os_board_radio(void){return module;}
int a733_counter_clock_now(void *c,uint64_t *t){(void)c;*t=now;return 1;}
/* Exercise the radio owner's real wake, drain and rearm paths with an empty
 * HCI queue. A UART interrupt can arrive during a software request. */
struct board_application board;
static unsigned refuse_mask,masks,rearms,interrupt_during_step,can_rearm=1,notifications;
void radio_notify(TaskHandle_t task){assert(task==&notifications);++notifications;}
uint64_t bt_h4_deadline(const struct bt_h4 *t,uint64_t until){assert(t==&bt.hci.transport);return until;}
int gicv3_spi_mask(const struct gicv3_spi *line)
{
    assert(line==&bt.gic&&masks==rearms);
    ++masks;
    return !refuse_mask;
}
int gicv3_spi_rearm(const struct gicv3_spi *line)
{
    assert(line==&bt.gic&&masks==rearms+1);
    ++rearms;
    return 1;
}
static int hci_fails;
int bt_hci_step(struct bt_hci *h,unsigned budget,uint64_t deadline)
{
    assert(h==&bt.hci&&budget&&deadline>now);
    if(interrupt_during_step){interrupt_during_step=0;os_bluetooth_irq();}
    return !hci_fails&&(h->command==BT_HCI_IDLE||now<h->command_deadline);
}
static struct bt_h4_record completion;
const struct bt_h4_record *bt_hci_next(const struct bt_hci *h)
{
    assert(h==&bt.hci);
    return completion.owner==BT_H4_COMPLETE?&completion:NULL;
}
int bt_hci_release(struct bt_hci *h,uint64_t serial)
{
    assert(h==&bt.hci&&serial==completion.serial);
    completion.owner=BT_H4_FREE;
    return 1;
}
void bt_measure_interrupt(void){}
unsigned ss_account_core0_generation(void){return 0;}
uint64_t bt_measure_ticks(void){return now*24;}
void bt_measure_record(struct bt_measure_start s,unsigned type,size_t bytes,int owner)
{(void)s;assert(type==4&&bytes==6&&owner);}
int bt_h4_irq_ready(const struct bt_h4 *t){assert(t==&bt.hci.transport);return can_rearm;}

static void interrupt_waits(void)
{
    struct ss_bluetooth_irq_wait wait,expected={0};
    board.handles[BOARD_SLOT_RADIO]=&notifications;
    bt.phase=OPEN;
    os_classic_notify();
    assert(notifications==1&&bluetooth_due());
    os_bluetooth_poll();
    assert(ss_bluetooth_irq_wait(&wait)&&!memcmp(&wait,&expected,sizeof wait));
    os_bluetooth_irq();
    os_classic_notify();
    now+=9;
    os_bluetooth_poll();
    expected.max_us=9;
    expected.bins[3]=1;
    assert(rearms==1&&ss_bluetooth_irq_wait(&wait)&&!memcmp(&wait,&expected,sizeof wait));

    now+=1000000;
    os_classic_notify();
    interrupt_during_step=1;
    os_bluetooth_poll();
    assert(notifications==5&&rearms==1&&bluetooth_due());
    assert(ss_bluetooth_irq_wait(&wait)&&!memcmp(&wait,&expected,sizeof wait));
    now+=3;
    can_rearm=0;
    os_bluetooth_poll();
    expected.bins[1]=1;
    assert(rearms==1);
    can_rearm=1;
    os_classic_notify();
    os_bluetooth_poll();
    assert(rearms==2&&ss_bluetooth_irq_wait(&wait)&&!memcmp(&wait,&expected,sizeof wait));

    /* Enable the service deadline and keep the same IRQ timestamp
     * through an H4 receive stall. */
    static struct board_radio radio;
    module=&radio;
    radio.station.firmware.state=AIC8800_FW_START_CONFIRMED;
    radio.station.firmware.bt_patch_applied=1;
    bt.hci.transport.deferred_irq=1;
    bt.hci.transport.binding.firmware_generation=1;
    bt.hci.transport.binding.uart_generation=bt.clock.id=1;
    bt.uart.plan.mcr=0x22;
    atomic_store(&bt.live,1);
    atomic_store(&bt.hfp_irq_bound,1000);
    os_classic_notify();
    timer_reads=0;
    os_bluetooth_irq();
    assert(timer_reads==1);
    now+=20;
    can_rearm=0;
    os_bluetooth_poll();
    expected.hfp_max_us=expected.max_us=20;
    expected.hfp_bins[4]=expected.bins[4]=1;
    assert(ss_bluetooth_irq_wait(&wait)&&!memcmp(&wait,&expected,sizeof wait));
    assert(atomic_load(&bt.hfp_irq_at)==now-20+1);
    can_rearm=1;
    os_classic_notify();
    os_bluetooth_poll();
    assert(rearms==3&&!atomic_load(&bt.hfp_irq_at));
    os_bluetooth_irq();
    os_classic_notify();
    module=NULL;
    atomic_store(&bt.live,0);
    forget_controller();
    assert(bluetooth_due()&&!atomic_load(&bt.hfp_irq_at));
    now+=1000;
    os_bluetooth_poll();
    assert(ss_bluetooth_irq_wait(&wait)&&!memcmp(&wait,&expected,sizeof wait));
    board.handles[BOARD_SLOT_RADIO]=NULL;
    puts("UART waits exclude task posts and survive coalesced notifications and delayed rearm.");
}

static const uint8_t address[6]={1,2,3,4,5,6};
/* The service as configure() and the first commands leave it. */
static void serving(void)
{
    ble.ring=ble_config->event_storage;ble.data_limit=ble_config->events;
    ble.capacity=ble_config->events+SS_BLE_LINK_EVENTS*ble_config->links+3u;
    bt.hci.self=&bt.hci;bt.hci.state=BT_HCI_IDENTIFIED;bt.hci.credits=1;
    assert(bt_le_init(&ble.le,&bt.hci,COMMAND_US,&link_at(0)->le,ble_config->link_bytes,ble_config->links,ble_config->att_mtu)==1);
    ble.declared=1;bt.phase=OPEN;bt.status.ready_us=now;
    publish(SS_BLUETOOTH_READY);
}
static int ended;
static void controller_fails(void)
{
    fail(F_LINK,0);
    assert(bt.phase==ENDING);
    ended=links_ended();
}
/* The other core reads every event that the restart queued. */
static unsigned read_all(unsigned type)
{
    struct ss_ble_event e;unsigned found=0;
    while(ss_ble_event(&e)==1)found+=e.type==type;
    return found;
}
static void restart(void)
{
    for(unsigned i=0;i<4&&!links_ended();++i)(void)read_all(0);
    assert(links_ended()==1);
    forget_controller();
    serving();
    for(unsigned i=0;i<LINKS;++i)
        assert(atomic_load(&link_at(i)->phase)==L_FREE&&!atomic_load(&link_at(i)->wanted)&&link_at(i)->le.state==BT_LE_FREE);
    assert(!atomic_load(&adv.running)&&!atomic_load(&adv.wanted)&&!atomic_load(&scan.running));
}

/* A connect request that the failure meets half written: the application reads one failed connection, and the controller
 * that starts next is asked for nothing. */
static void connect_meets_restart(void)
{
    unsigned link=9;
    meanwhile=controller_fails;
    assert(ss_ble_connect(0,address,NULL,1000,&link)==1&&link==0);
    assert(!ended);
    assert(links_ended()==0);
    assert(read_all(SS_BLE_EVENT_CONNECTED)==1);
    restart();
}
/* A link closed with a packet under way, and its slot was taken again: the closed port sends the rest of it no more. */
static void packet_under_way(void)
{
    unsigned link;
    link_at(0)->le.state=BT_LE_CLOSED;
    ble.le.sending=2;ble.le.sending_link=0;
    assert(ss_ble_connect(0,address,NULL,1000,&link)==1&&link==0);
    controller_fails();
    assert(read_all(SS_BLE_EVENT_CONNECTED)==1);
    restart();
}
/* Requests that met the end of a link are not those of the next link in its slot. */
static void late_requests(void)
{
    unsigned link;
    atomic_store(&link_at(0)->wanted,W_DISCONNECT|W_UPDATE);
    atomic_store(&link_at(0)->update_busy,1);
    assert(ss_ble_connect(0,address,NULL,1000,&link)==1&&link==0);
    assert(atomic_load(&link_at(0)->wanted)==W_CONNECT&&!atomic_load(&link_at(0)->update_busy));
    controller_fails();
    restart();
}
/* A controller-only application can still read status. The owner fails
 * between the state load and the identity copy, then needs a wake to restart. */
static void status_meets_restart(void)
{
    struct ss_bluetooth_status s;
    ble.declared=0;
    bt.status.ready_us=now;
    publish(SS_BLUETOOTH_READY);
    count(&bt.counts.reports_received);
    atomic_store(&bt.pending,0);
    meanwhile=controller_fails;
    assert(ss_bluetooth_status(&s)&&!meanwhile&&!ended&&s.state==SS_BLUETOOTH_READY);
    assert(!s.restarts&&!s.fault&&s.ready_us==now&&s.reports_received==1);
    assert(!atomic_load(&bt.callers)&&atomic_exchange(&bt.pending,0)==TASK_PENDING);
    assert(ss_bluetooth_status(&s)&&s.state==SS_BLUETOOTH_STARTING&&!atomic_load(&bt.pending));
    assert(links_ended());
    forget_controller();
    now+=RESTART_US;
    serving();
    assert(ss_bluetooth_status(&s)&&s.state==SS_BLUETOOTH_READY&&s.restarts==1);
    assert(s.ready_us==now&&s.fault==F_LINK&&s.reports_received==1);
}
static unsigned scan_commands,scan_attempts,credit_case,withheld;
static uint64_t sent;
int bt_measure_snapshot(struct ss_bluetooth_measurement *out)
{
    *out=(struct ss_bluetooth_measurement){.tx_bytes=sent};
    return 1;
}
int bt_hci_request(struct bt_hci *h,uint16_t op,const uint8_t *p,size_t n,uint64_t deadline)
{
    assert(h==&bt.hci&&p&&deadline>now);
    assert((op==0x200b&&n==7&&!p[0])||(op==0x200c&&n==2&&p[0]==(scan.step==SC_ENABLE)));
    if(op==0x200b)assert(p[6]==credit_case);
    ++scan_attempts;
    if(!h->credits){
        if(credit_case){
            assert(scan_commands==1&&op==0x200c&&p[0]);
            ++withheld;
        }
        return 0;
    }
    sent+=4+n;
    h->command_deadline=deadline;
    h->command_tag=++scan_commands;
    return 1;
}
static void stop_scan_during_setup(void)
{
    const struct ss_ble_scan request={.interval=16,.window=8,.duration_ms=1000};
    struct ss_ble_event e;
    ble.le.state=BT_LE_IDLE;
    current=&worker;
    assert(ss_ble_event_wait_until(now)==0);
    assert(ss_ble_scan(&request)==1&&ss_ble_scan_stop()==1);
    assert(ss_ble_event_wait_until(now+1000)==1&&wakes==1);
    current=&now;
    assert(ss_ble_event_wait_until(now)==-1&&!ss_ble_event(&e));
    current=&worker;
    assert(ss_ble_event_wait_until(now)==1);
    assert(!scan_commands&&ss_ble_event(&e)==1&&e.type==SS_BLE_EVENT_SCAN_DONE&&!e.status);
    ss_ble_event_wake();
    ss_ble_event_wake();
    assert(wakes==2&&ss_ble_event_wait_until(now)==SS_BLE_WAKE_LOCAL);
    assert(ss_ble_event_wait_until(now)==0);
    local_post=1;
    assert(ss_ble_event_wait_until(now+1000)==SS_BLE_WAKE_LOCAL&&wakes==3&&!local_post);
    assert(ss_ble_event_wait_until(now)==0);
    assert(!ss_ble_event(&e));

    /* A fresh scan can start. Stop it while Set Scan Parameters is in flight. */
    assert(ss_ble_scan(&request)==1);
    scan_advance();
    assert(scan_commands==1&&ss_ble_scan_stop()==1);
    scan_advance();
    assert(!ss_ble_event(&e));
    uint8_t cc[]={0x0e,4,1,0x0b,0x20,0};
    struct bt_h4_record rec={.storage={cc,sizeof(cc)},.type=4,.length=sizeof(cc),.tag=bt.hci.command_tag};
    assert(scan_record(&rec)==1);
    scan_advance();
    assert(scan_commands==1&&ss_ble_event(&e)==1&&e.type==SS_BLE_EVENT_SCAN_DONE&&!e.status);
    assert(!ss_ble_event(&e));
}
static void adv_disable_raced(void)
{
    uint8_t cc[]={0x0e,4,1,0x0a,0x20,0x0c};
    struct bt_h4_record rec={.storage={cc,sizeof(cc)},.type=4,.length=sizeof(cc),.tag=7};
    adv.step=ADV_DISABLE;adv.awaiting=1;adv.op=0x200a;adv.tag=7;adv.link=ADV_NO_LINK;
    assert(adv_record(&rec)==1&&adv.step==ADV_IDLE&&!adv.awaiting&&bt.phase==OPEN&&!bt.status.fault);
}
/* An HCI fault can consume the owner's last wake when Wi-Fi is idle. */
static void idle_restart(void)
{
    bt.status.hci_version=13;
    bt.status.address_present=1;
    bt.status.firmware_us=bt.status.open_us=now;
    ble.le.acl_length=251;
    ble.le.acl_capacity=14;
    publish(SS_BLUETOOTH_READY);
    os_classic_notify();
    hci_fails=1;
    os_bluetooth_poll();
    hci_fails=0;
    assert(bt.phase==ENDING&&!atomic_load(&bt.pending));
    assert(os_bluetooth_next_deadline(UINT64_MAX)==now+RESTART_US);
    now+=RESTART_US-1;
    os_bluetooth_poll();
    assert(bt.phase==ENDING&&os_bluetooth_next_deadline(UINT64_MAX)==now+1);
    ++now;
    os_bluetooth_poll();
    assert(bt.phase==WAITING&&!ble.declared);
    /* A failed reopen can still retry because the controller once served. */
    bt.status.open_us=now;
    fail(F_BEGIN,7);
    assert(bt.phase==ENDING&&bt.status.fault==F_BEGIN&&bt.status.fault_detail==7);
    now+=RESTART_US;
    os_bluetooth_poll();
    assert(bt.phase==WAITING);
}
/* The radio's bring-up failed, so there is no radio to ask: the service fails at once, and a stop finds it closed. */
static void no_radio(void)
{
    struct ss_bluetooth_status status;
    bt.phase=WAITING;
    os_bluetooth_poll();
    assert(ss_bluetooth_status(&status)==1&&status.state==SS_BLUETOOTH_STARTING&&!os_bluetooth_closed());
    radio_absent=1;
    wakes=0;
    os_bluetooth_poll();
    assert(wakes==1&&ss_ble_event_wait_until(now)==-1);
    assert(ss_bluetooth_status(&status)==1&&status.state==SS_BLUETOOTH_FAILED&&absent==1&&os_bluetooth_closed()==1);
    assert(status.fault==F_RADIO&&status.restarts==bt.ready.restarts+2);
    assert(!status.firmware_us&&!status.open_us&&!status.ready_us&&!status.address_present);
    assert(!status.hci_version&&!status.le_acl_length&&!status.le_acl_packets);
}
/* Run the board case through the owner, replacing the UART and identification.
 * Each scan command completes on a later poll. No Wi-Fi activity wakes the owner. */
void ss_radio_status(struct ss_radio_status *out){*out=(struct ss_radio_status){.stage=5,.done=1};}
void ss_progress(void){}
uint64_t ss_counter_ticks(void){return now*24;}
static uint8_t command_status;
void ss_wait_until(uint64_t until)
{
    uint8_t cc[]={0x0e,4,1,(uint8_t)scan.op,(uint8_t)(scan.op>>8),command_status};
    if(scan.awaiting){
        now+=50;
        completion=(struct bt_h4_record){.storage={cc,sizeof(cc)},.type=4,.length=sizeof(cc),.tag=scan.tag,.owner=BT_H4_COMPLETE};
        os_classic_notify();
    }else if(!atomic_load(&bt.pending)){
        now=os_bluetooth_next_deadline(until);
        assert(now<until);
    }
    os_bluetooth_poll();
    if(bt.phase==ENDING){
        assert(completion.owner==BT_H4_COMPLETE&&bt.status.fault==F_LINK&&!atomic_load(&bt.pending));
        completion.owner=BT_H4_FREE;
    }else if(bt.phase==WAITING){
        bt.status.firmware_us=bt.status.open_us=now;
        now+=WAKE_GAP_US;
        serving();
        ble.le.state=BT_LE_IDLE;
    }
}
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context)
{
    if(current==&worker){
        if(local_post){local_post=0;ss_ble_event_wake();}
        else os_bluetooth_poll(); /* A scan completes just before the wait registers. */
        assert(ready(context));
    }else if(!ready(context))ss_wait_until(until);
    return SUNSTONE_DEADLINE_NOTIFIED;
}
static const struct ss_ble_scan passive={.interval=16,.window=8,.duration_ms=1000};
static uint64_t disable_without_credit(int cancel)
{
    ble.le.state=BT_LE_IDLE;
    bt.hci.credits=1;
    assert(ss_ble_scan(&passive)==1);
    os_bluetooth_poll();
    assert(scan.awaiting&&scan.step==SC_PARAMS);
    ss_wait_until(UINT64_MAX);
    assert(scan.awaiting&&scan.step==SC_ENABLE);
    ss_wait_until(UINT64_MAX);
    assert(scan.step==SC_SCANNING);
    if(cancel)assert(ss_ble_scan_stop()==1);
    else now+=passive.duration_ms*1000u;
    bt.hci.credits=0;
    os_bluetooth_poll();
    assert(scan.step==SC_DISABLE&&!scan.awaiting&&os_bluetooth_next_deadline(UINT64_MAX)==now+COMMAND_US);
    return now+COMMAND_US;
}
/* A Command Complete can leave zero credits. Subsequent independent
 * credit updates must not renew a command's original deadline. */
static void scan_credit_waits(void)
{
    struct ss_ble_event e;
    ble.le.state=BT_LE_IDLE;
    bt.hci.credits=0;
    assert(ss_ble_scan(&passive)==1);
    os_bluetooth_poll();
    assert(scan.step==SC_PARAMS&&!scan.awaiting&&os_bluetooth_next_deadline(UINT64_MAX)==now+COMMAND_US);
    const unsigned attempts=scan_attempts;
    os_bluetooth_poll();
    assert(scan_attempts==attempts); /* no work or timer due */
    now+=COMMAND_US;
    os_bluetooth_poll();
    assert(bt.phase==OPEN&&ss_ble_event(&e)&&e.type==SS_BLE_EVENT_SCAN_DONE&&e.status==0x1f&&!ss_ble_event(&e));

    const uint64_t end=disable_without_credit(1);
    now+=COMMAND_US/2;
    os_classic_notify();
    os_bluetooth_poll();
    assert(os_bluetooth_next_deadline(UINT64_MAX)==end&&!ss_ble_event(&e));
    bt.hci.credits=1;
    os_classic_notify();
    os_bluetooth_poll();
    assert(scan.awaiting&&bt.hci.command_deadline==end);
    ss_wait_until(UINT64_MAX);
    assert(ss_ble_event(&e)&&e.type==SS_BLE_EVENT_SCAN_DONE&&!e.status&&!ss_ble_event(&e));

    now=disable_without_credit(0);
    os_bluetooth_poll();
    assert(bt.phase==ENDING&&bt.status.fault==F_DEADLINE&&os_bluetooth_next_deadline(UINT64_MAX)==now+RESTART_US);
    assert(ss_ble_event(&e)&&e.type==SS_BLE_EVENT_SCAN_DONE&&e.status==0x1f&&!ss_ble_event(&e));
    restart();

    disable_without_credit(1);
    bt.hci.credits=1;
    os_classic_notify();
    os_bluetooth_poll();
    command_status=0x0c; /* Command Disallowed */
    ss_wait_until(UINT64_MAX);
    command_status=0;
    assert(bt.phase==ENDING&&bt.status.fault==F_LINK&&bt.status.fault_detail==0x200c0e0c);
    assert(ss_ble_event(&e)&&e.type==SS_BLE_EVENT_SCAN_DONE&&e.status==0x0c&&!ss_ble_event(&e));
    restart();
    puts("Scan setup expires without a command. Missing credits or a refused disable trigger recovery.");
}
/* WORK suspended the caller between posting its scan and leaving the call.
 * DEVICES must report the hardware outcome without waiting for that task. */
static void shutdown_during_scan(int retained)
{
    serving();
    assert(ble_enter()==1);
    atomic_store(&scan.running,1);
    scan.request=passive;
    atomic_store(&scan.wanted,1);
    if(retained){bt.stage=S_IRQ;refuse_mask=1;}
    hci_fails=1;
    os_classic_notify();
    os_bluetooth_poll();
    assert(!os_bluetooth_closed()&&bt.phase==(retained?RETAINED:ENDING));
    atomic_store(&bt.close_wanted,1);
    os_bluetooth_poll();
    assert(os_bluetooth_closed()==(retained?-1:1));
    assert(atomic_load(&bt.callers)==1&&atomic_load(&scan.wanted)&&!atomic_load(&ble.head));
    assert(os_bluetooth_next_deadline(UINT64_MAX)==UINT64_MAX);
}
/* Refuse teardown before the owner starts a scan or while it is disabling one. */
static void retained_scan(const char *when)
{
    serving();
    struct ss_ble_event e;
    struct ss_bluetooth_status s;
    const int late=!strcmp(when,"late"),blocked=!strcmp(when,"blocked");
    if(late||!strcmp(when,"posted")){
        if(late)assert(ble_enter()==1);
        else assert(ss_ble_scan(&passive)==1);
        hci_fails=1;
        os_classic_notify();
    }else{
        const uint64_t deadline=disable_without_credit(1);
        if(!blocked){
            bt.hci.credits=1;
            os_classic_notify();
            os_bluetooth_poll();
            assert(scan.awaiting&&bt.hci.command_deadline==deadline);
            bt.hci.command=BT_HCI_WAITING;
        }
        now=deadline;
    }
    bt.stage=S_IRQ;
    refuse_mask=1;
    os_bluetooth_poll();
    if(late){
        /* Resume a caller that saw READY before the fault. Its first
         * notification may reach the owner before it leaves the call. */
        assert(!absent&&ble_ready()==0&&!ss_ble_event(&e));
        atomic_store(&scan.running,1);
        scan.request=passive;
        atomic_store(&scan.wanted,1);
        wake_owner();
        os_bluetooth_poll();
        assert(!absent&&!ss_ble_event(&e));
        atomic_store(&bt.pending,0);
        ble_leave(NULL);
        assert(atomic_load(&bt.pending)==TASK_PENDING);
        os_bluetooth_poll();
    }
    assert(masks==1&&absent==1&&bt.phase==RETAINED&&os_bluetooth_closed()==-1);
    assert(ss_bluetooth_status(&s)&&s.state==SS_BLUETOOTH_FAILED&&!s.restarts);
    assert(s.fault==(blocked?F_DEADLINE:F_HCI)&&!atomic_load(&scan.wanted));
    assert(ss_ble_event_wait_until(now)==1);
    assert(ss_ble_event(&e)&&e.type==SS_BLE_EVENT_SCAN_DONE&&e.status==0x1f);
    assert(ss_ble_event_wait_until(now)==-1);
    assert(!atomic_load(&scan.running)&&ss_ble_scan(&passive)==-1);
    now+=RESTART_US;
    os_bluetooth_poll();
    assert(bt.phase==RETAINED&&masks==1&&!ss_ble_event(&e)&&os_bluetooth_next_deadline(UINT64_MAX)==UINT64_MAX);
}
void ss_fail(uint32_t detail){fprintf(stderr,"case failed at %u\n",detail);abort();}
void ss_finish(const void *out,size_t bytes)
{
    assert(!atomic_load(&scan.running)&&bt.hci.credits==1);
    if(credit_case)assert(withheld&&scan_commands==4&&!bt.status.restarts);
    else assert(scan_commands==6&&bt.status.restarts==1);
    assert(fwrite(out,1,bytes,stdout)==bytes);
    exit(0);
}
int main(int argc,char **argv)
{
    atomic_store(&wanted_flag,1);
    credit_case=argc==2&&!strcmp(argv[1],"credit");
    if(credit_case||(argc==2&&!strcmp(argv[1],"restart"))){
        serving();
        ble.le.state=BT_LE_IDLE;
        if(credit_case)bt_check_le_credit();
        bt_check_le_restart();
    }
    if(argc==2){
        if(!strcmp(argv[1],"shutdown"))shutdown_during_scan(0);
        else if(!strcmp(argv[1],"shutdown-retained"))shutdown_during_scan(1);
        else retained_scan(argv[1]);
        return 0;
    }
    interrupt_waits();
    serving();
    stop_scan_during_setup();
    adv_disable_raced();
    status_meets_restart();
    connect_meets_restart();
    packet_under_way();
    late_requests();
    assert(ss_ble_disconnect(0)==-1&&!atomic_load(&bt.callers));
    scan_credit_waits();
    idle_restart();
    no_radio();
    puts("A Bluetooth restart waits for the application's calls, ends each link once and leaves no request behind.");
    return 0;
}
