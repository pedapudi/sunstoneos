/* Actual component queries and publications; device and lower-pass boundaries
 * are modeled. Real queue admission and SDP server scans execute. */
#include "host_rtos.h"
#ifndef HEADSET_SOURCE
#define HEADSET_SOURCE "../apps/bluetooth/headset.c"
#endif
#include HEADSET_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef CHECK_CLASSIC_REGISTRATION
SS_BLUETOOTH_CLASSIC_DECLARE(5,6,2,5);
int main(void)
{
    struct bluetooth_profile profile={.headset={.incoming=1}};
    const size_t shared_bytes=bluetooth_headset_state_bytes();
    const size_t owner_bytes=bluetooth_headset_classic_bytes(&profile);
    void *shared=aligned_alloc(64,(shared_bytes+63)&~(size_t)63);
    void *owner=aligned_alloc(64,(owner_bytes+63)&~(size_t)63);
    assert(shared&&owner&&owner_bytes);
    assert(!bluetooth_headset_memory(&profile,shared,shared_bytes,owner,owner_bytes-1));
    assert(!bluetooth_headset_memory(&profile,owner,shared_bytes,owner,owner_bytes));
    assert(bluetooth_headset_memory(&profile,shared,shared_bytes,owner,owner_bytes));
    assert(classic.backing.counts.links==5&&classic.backing.counts.channels==6&&
           classic.backing.counts.synchronous_links==2&&classic.backing.counts.pairings==5);
    assert(!bt_range_disjoint(owner,owner_bytes,classic.backing.keys,5*sizeof(*classic.backing.keys)));
    assert(bt_range_disjoint(shared,shared_bytes,classic.backing.keys,5*sizeof(*classic.backing.keys)));
    struct bluetooth_work_geometry geometry=bluetooth_headset_work_geometry(&profile);
    assert(geometry.records==BLUETOOTH_RX_RECORDS&&geometry.links==5&&geometry.channels==6&&geometry.audio==2);
    puts("PASS linked Classic declaration sizes owner-only backing and progress");
    free(shared);free(owner);
    return 0;
}
#else
static struct bluetooth_application app;
static struct bt_h4_record mock_records[BLUETOOTH_RX_RECORDS];
static struct bluetooth_profile profile;
static struct a733_native_usb shared;
static atomic_uint recovery;
static struct bluetooth_work_state *before,*after;
static size_t work_bytes;
static unsigned lower_passes,observed,expected;
static uint8_t payload[4]={1,2,3,4};
/* The server follows its lower-layer pass. No device or fake time advancement
 * is needed to decide whether that pass enqueues work for the next one. */
int bt_l2cap_step(struct bt_l2cap *q,unsigned budget,uint64_t until)
{assert(q==&classic.l2cap&&budget&&until);++lower_passes;return 1;}
int bt_hci_step(struct bt_hci *h,unsigned budget,uint64_t until)
{assert(h==&app.hci&&budget&&until);return 1;}
static int queue_policy(void *v,uint64_t link,uint16_t psm,unsigned incoming)
{(void)v;assert(link==1&&psm==1&&incoming);return 1;}
static void baseline(void)
{
    memset(&app,0,sizeof(app));memset(&profile,0,sizeof(profile));
    memset(&voice,0,sizeof(voice));memset(&classic,0,sizeof(classic));memset(&context,0,sizeof(context));
    atomic_store(&recovery,0);
    app.self=&app;app.profile=&profile;app.shared=&shared;app.recovery_state=&recovery;
    app.owner=xTaskGetCurrentTaskHandle();profile.version=3;profile.headset.mode=2;profile.headset.incoming=1;
    memset(&native_classic,0,sizeof(native_classic));
    classic_native_bind(&classic.backing,&profile);
    classic.acl.links=classic.backing.acl;classic.acl.link_count=classic.backing.counts.links;
    classic.security.connections=classic.backing.connections;
    classic.l2cap.links=classic.backing.l2cap;
    classic.l2cap.channels=classic.backing.channels;classic.l2cap.channel_count=classic.backing.counts.channels;
    classic.server.sessions=classic.backing.sdp;classic.server.session_count=NATIVE_ACL;
    app.hci.self=&app.hci;app.hci.state=BT_HCI_IDENTIFIED;app.hci.acl_owner=&classic.acl;
    app.hci.transport.state=BT_H4_ACTIVE;app.hci.transport.count=BLUETOOTH_RX_RECORDS;app.hci.transport.assembling=BLUETOOTH_RX_RECORDS;
    memset(mock_records,0,sizeof(mock_records));app.hci.transport.records=mock_records;
    app.hci.transport.binding.uart=&app.uart.uart;
    voice.app=&app;voice.segment_app=&app;voice.segment_consumer=app.owner;
    classic.acl.hci=&app.hci;classic.acl.state=BT_ACL_ACTIVE;
    classic.acl.active_tx=BT_ACL_TX_SLOTS;classic.acl.command_link=classic.acl.link_count;
    classic.acl.l2cap_owner=&classic.l2cap;
    classic.acl.links[0].state=BT_ACL_CONNECTED;classic.acl.links[0].generation=1;
    classic.l2cap.acl=&classic.acl;classic.l2cap.state=BT_L2CAP_ACTIVE;classic.l2cap.next_serial=1;
    classic.l2cap.timeout_us=1000000;classic.l2cap.ertx_us=60000000;
    for(unsigned i=0;i<classic.server.session_count;++i){
        classic.l2cap.channels[i]=(struct bt_l2cap_channel){.state=BT_L2CAP_OPEN,.generation=i+1,
            .link=1,.psm=1,.remote_cid=0x40+i,.remote_mtu=1024};
        classic.server.sessions[i]=(struct bt_sdp_server_session){.link=1,.channel=i+1,.deadline=1000000};
    }
    classic.server.l2cap=&classic.l2cap;classic.server.initialized=classic.server.lower_checked=1;
    classic.server.policy=queue_policy;
}
static void snap(struct bluetooth_work_state *out)
{assert(bluetooth_application_work_state(&app,out,work_bytes)==1);}
static void wrong_query(void *p)
{*(int *)p=bluetooth_application_work_state(&app,after,work_bytes);}
static void wrong_request(void *p)
{*(int *)p=bluetooth_headset_segment_request(&app,BLUETOOTH_SEGMENT_START,0);}
static void notifier(void *unused)
{
    (void)unused;
    for(;;){
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        if(expected==1)assert(atomic_load_explicit(&voice.segment_request,memory_order_acquire)==BLUETOOTH_SEGMENT_START);
        else if(expected==2)assert(atomic_load_explicit(&voice.segment_tail,memory_order_acquire)==1);
        else if(expected==3)assert(atomic_load_explicit(&voice.segment_stop,memory_order_acquire)==1);
        else assert(0);
        ++observed;
    }
}
static void test(void *unused)
{
    (void)unused;baseline();
    work_bytes=bluetooth_application_work_bytes(&profile);
    before=malloc(work_bytes);after=malloc(work_bytes);
    assert(before&&after);
    snap(before);
    app.started=1;app.hci.transport.now=100;voice.last_owner=100;classic.security.now=100;
    voice.pcm[0]^=1;classic.security.commands[0].bytes[0]^=1;
    classic.l2cap.links[0].requests[0].sequence=23;
    snap(after);assert(!memcmp(before,after,work_bytes));
    assert(!ulTaskNotifyTake(pdTRUE,0));
    memset(after,0xa5,work_bytes);TaskHandle_t other=host_server_create("other",4);int result=9;
    host_call(other,wrong_query,&result);assert(!result&&((uint8_t *)after)[0]==0xa5);
    assert(!bluetooth_application_work_state(&app,(void *)voice.pcm,work_bytes)&&voice.pcm[0]==1);
    context.app=&app;assert(!bluetooth_application_work_state(&app,(void *)&context,work_bytes)&&context.app==&app);
    atomic_store(&recovery,1);
    assert(!bluetooth_application_work_state(&app,(void *)&recovery,work_bytes)&&atomic_load(&recovery)==1);
    baseline();voice.app=NULL;app.hci=(struct bt_hci){0};snap(after);
    assert(!after->hci.state&&!after->h4.count);
    assert(bluetooth_application_rx_unclassified(&app)==-1);
    app.hci.state=BT_HCI_STOPPED;app.stop_phase=3;snap(after);assert(after->application.stop_phase==3);
    atomic_store(&app.failed,1);assert(!bluetooth_application_work_state(&app,after,work_bytes));
    puts("PASS exact metadata, bootstrap/stop, caller/alias/failure guards and ignored clocks/payload/history");

    baseline();assert(!bluetooth_application_rx_unclassified(&app));
    app.hci.state=BT_HCI_STOPPED;assert(!bluetooth_application_rx_unclassified(&app));
    app.hci.transport.state=BT_H4_CLOSED;assert(bluetooth_application_rx_unclassified(&app)==-1);
    app.hci.transport.state=BT_H4_ACTIVE;
    app.hci.transport.staged=1;assert(bluetooth_application_rx_unclassified(&app)==1);
    app.hci.transport.staged=0;app.hci.transport.assembling=0;assert(bluetooth_application_rx_unclassified(&app)==1);
    app.hci.transport.assembling=app.hci.transport.count;app.hci.transport.records[0].owner=BT_H4_PARTIAL;
    assert(bluetooth_application_rx_unclassified(&app)==1);
    app.hci.transport.records[0].owner=BT_H4_COMPLETE;assert(bluetooth_application_rx_unclassified(&app)==1);
    app.hci.transport.records[0].owner=BT_H4_OWNED;app.hci.transport.records[0].serial=8;
    classic.acl.seen_record=7;assert(bluetooth_application_rx_unclassified(&app)==1);
    classic.acl.seen_record=8;assert(!bluetooth_application_rx_unclassified(&app));
    app.hci.transport.records[1].owner=BT_H4_OWNED;app.hci.transport.records[1].serial=9;
    assert(bluetooth_application_rx_unclassified(&app)==1);
    classic.acl.hci=NULL;classic.acl.seen_record=99;assert(bluetooth_application_rx_unclassified(&app)==1);
    atomic_store(&app.failed,1);assert(bluetooth_application_rx_unclassified(&app)==-1);
    puts("PASS RX age retained across staging, partial, COMPLETE and unclassified OWNED records");

    baseline();classic.acl.packets[0].state=BT_ACL_QUEUED;classic.acl.packets[0].serial=1;
    classic.acl.packets[0].deadline=1000000;
    snap(before);
    for(unsigned i=0;i<8;++i){assert(bt_acl_step(&classic.acl,64,1000)==1);snap(after);assert(!memcmp(before,after,work_bytes));}
    assert(!ulTaskNotifyTake(pdTRUE,0));
    baseline();uint64_t serial=0;
    for(unsigned i=0;i<BT_L2CAP_PDUS;++i)classic.l2cap.tx[i].state=BT_L2CAP_TRANSMITTING;
    snap(before);
    assert(!bt_l2cap_send(&classic.l2cap,2,payload,sizeof(payload),1000,&serial));
    snap(after);assert(!memcmp(before,after,work_bytes));
    for(unsigned pending=0;pending<2;++pending){
        for(unsigned i=0;i<classic.server.session_count;++i)classic.server.sessions[i].pending_length=pending?2:0;
        snap(before);unsigned rotations=0,old=classic.server.rotation;
        for(unsigned i=0;i<8;++i){
            assert(bt_sdp_server_step(&classic.server,64,1000)==1);
            rotations+=old!=classic.server.rotation;old=classic.server.rotation;
            snap(after);assert(!memcmp(before,after,work_bytes));
        }
        assert(rotations);
    }
    assert(!ulTaskNotifyTake(pdTRUE,0));
    classic.l2cap.tx[0].state=BT_L2CAP_FREE;snap(before);unsigned passes=lower_passes;
    assert(bt_sdp_server_step(&classic.server,64,1000)==1&&lower_passes==passes+1);
    snap(after);assert(memcmp(before,after,work_bytes)&&classic.l2cap.tx[0].state==BT_L2CAP_TRANSMITTING);
    puts("PASS unchanged blocked credit/full pool and rotating server; lower enqueue after its pass changes snapshot");

    baseline();app.uart.config.deferred_irq=1;
    app.owner=host_task_create("notify-owner",notifier,NULL,4);
    expected=1;assert(bluetooth_headset_segment_request(&app,BLUETOOTH_SEGMENT_START,0)==1&&observed==1);
    assert(bluetooth_headset_segment_request(&app,BLUETOOTH_SEGMENT_START,0)==1&&observed==1);
    host_call(other,wrong_request,&result);assert(result==-1&&observed==1);
    atomic_store(&voice.segment_head,1);expected=2;
    assert(bluetooth_headset_segment_ack(&app,1)==1&&observed==2);
    assert(bluetooth_headset_segment_ack(&app,1)==-1&&observed==2);
    expected=3;assert(bluetooth_headset_segment_stop(&app)==1&&observed==3);
    assert(bluetooth_headset_segment_stop(&app)==1&&observed==3);
    atomic_store(&voice.segment_stop,0);atomic_store(&voice.segment_request,0);app.uart.config.deferred_irq=0;
    assert(bluetooth_headset_segment_request(&app,BLUETOOTH_SEGMENT_START,1)==1&&observed==3);
    puts("PASS changed publications precede deferred-owner hints; idempotent/refused/legacy calls stay silent");
    printf("PASS snapshot_bytes=%zu pair_bytes=%zu\n",work_bytes,2*work_bytes);
    free(before);free(after);
}
int main(void){host_rtos_run(test,NULL,2,1000000);return 0;}
#endif
