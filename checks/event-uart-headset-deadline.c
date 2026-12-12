/* Read the actual application's private protocol state through its pure timer
 * query. Driver timer activation/retirement predicates are the reference; this
 * fixture performs no UART, radio, provider or clock callback. */
#include "host_rtos.h"
#ifndef HEADSET_SOURCE
#define HEADSET_SOURCE "../apps/bluetooth/headset.c"
#endif
#include HEADSET_SOURCE
#include <assert.h>
#include <stdio.h>

#define LIMIT UINT64_C(1000000)
static struct bluetooth_application application;
static struct bluetooth_profile profile;
static unsigned cases;
static void baseline(void)
{
    memset(&application,0,sizeof(application));memset(&profile,0,sizeof(profile));
    memset(&voice,0,sizeof(voice));memset(&classic,0,sizeof(classic));memset(&context,0,sizeof(context));
    application.self=&application;application.profile=&profile;application.owner=xTaskGetCurrentTaskHandle();
    application.deadline=LIMIT;application.firmware_generation=1;atomic_store(&application.result,1);
    profile.version=2;profile.headset.mode=2;profile.headset.receive_latency_us=1000;
    application.hci.self=&application.hci;application.hci.state=BT_HCI_IDENTIFIED;
    application.hci.transport.state=BT_H4_ACTIVE;application.uart.config.deferred_irq=1;
    memset(&native_classic,0,sizeof(native_classic));
    classic_native_bind(&classic.backing,&profile);
    classic.acl.links=classic.backing.acl;classic.acl.link_count=classic.backing.counts.links;
    classic.l2cap.links=classic.backing.l2cap;
    classic.l2cap.channels=classic.backing.channels;classic.l2cap.channel_count=classic.backing.counts.channels;
    classic.server.sessions=classic.backing.sdp;classic.server.session_count=classic.backing.counts.links;
    classic.audio.links=classic.backing.audio;classic.audio.link_count=classic.backing.counts.synchronous_links;
    voice.app=&application;voice.stage=AG;
    assert(bluetooth_application_next_deadline(&application,UINT64_MAX)==LIMIT);
}
#define CASE(name,activate,field,retire) do{baseline();activate;field=123; \
    assert(bluetooth_application_next_deadline(&application,UINT64_MAX)==123);retire; \
    assert(bluetooth_application_next_deadline(&application,UINT64_MAX)==LIMIT); \
    ++cases;puts("PASS " name);}while(0)
static void test(void *unused)
{
    (void)unused;
    CASE("firmware bootstrap",application.firmware_generation=0,application.bootstrap_deadline,application.firmware_generation=1);
    CASE("HCI identity",atomic_store(&application.result,0),application.hci_deadline,atomic_store(&application.result,1));
    CASE("HCI command",application.hci.command=BT_HCI_WAITING,application.hci.command_deadline,application.hci.command=BT_HCI_IDLE);
    CASE("HCI initialization",application.hci.state=BT_HCI_INITIALIZING,application.hci.initialization_deadline,application.hci.state=BT_HCI_IDENTIFIED);
    CASE("HCI incoming setup",application.hci.state=BT_HCI_CONFIGURING,application.hci.configuration_deadline,application.hci.state=BT_HCI_IDENTIFIED);
    CASE("H4 partial frame",(void)0,application.hci.transport.partial_deadline,application.hci.transport.partial_deadline=0);
    CASE("H4 TX",application.hci.transport.tx_length=4,application.hci.transport.tx_deadline,application.hci.transport.tx_offset=4);
    CASE("application stop",application.stop_phase=1,application.stop_deadline,application.stop_phase=0);
    CASE("headset operation",(void)0,voice.operation_deadline,voice.operation_deadline=0);
    CASE("headset stop",context.stop_phase=STOP_SCAN,context.stop_deadline,context.stop_phase=STOP_DONE);
    CASE("headset close",context.stop_phase=STOP_AUDIO,context.close_deadline,context.stop_phase=STOP_DONE);
    CASE("capture window",voice.stage=IDLE,voice.window,voice.stage=CLOSE);
    CASE("capture deadline",voice.stage=CAPTURE,voice.capture_deadline,voice.stage=CLOSE);
    CASE("silence cadence",voice.stage=CAPTURE,voice.next_silence,voice.stage=CLOSE);
    CASE("security lifetime",classic.security.self=&classic.security,classic.security.deadline,classic.security.self=NULL);
    CASE("security command",classic.security.self=&classic.security;classic.security.pending=1,classic.security.command_deadline,classic.security.pending=0);
    CASE("ACL attempt",classic.acl.state=BT_ACL_ACTIVE;classic.acl.links[0].state=BT_ACL_CONNECTING,classic.acl.links[0].deadline,classic.acl.links[0].state=BT_ACL_CONNECTED);
    CASE("ACL listen",classic.acl.state=BT_ACL_ACTIVE;classic.acl.links[0].state=BT_ACL_WAIT_REQUEST,classic.acl.links[0].deadline,classic.acl.links[0].state=BT_ACL_CLOSED);
    CASE("ACL TX",classic.acl.state=BT_ACL_ACTIVE;classic.acl.packets[0].state=BT_ACL_SENT,classic.acl.packets[0].deadline,classic.acl.packets[0].state=BT_ACL_CREDIT_RETIRED);
    CASE("L2CAP caller",classic.l2cap.state=BT_L2CAP_ACTIVE;classic.l2cap.channels[0].state=BT_L2CAP_CONNECTING,classic.l2cap.channels[0].deadline,classic.l2cap.channels[0].state=BT_L2CAP_OPEN);
    CASE("L2CAP RTX",classic.l2cap.state=BT_L2CAP_ACTIVE;classic.l2cap.channels[0].state=BT_L2CAP_CONFIGURING;classic.l2cap.channels[0].timer=BT_L2CAP_RTX,classic.l2cap.channels[0].timer_deadline,classic.l2cap.channels[0].state=BT_L2CAP_CLOSED);
    CASE("L2CAP ERTX",classic.l2cap.state=BT_L2CAP_ACTIVE;classic.l2cap.channels[0].state=BT_L2CAP_DISCONNECTING;classic.l2cap.channels[0].timer=BT_L2CAP_ERTX,classic.l2cap.channels[0].timer_deadline,classic.l2cap.channels[0].state=BT_L2CAP_QUARANTINED);
    CASE("L2CAP partial RX",classic.l2cap.state=BT_L2CAP_ACTIVE;classic.l2cap.rx[0].state=BT_L2CAP_PARTIAL,classic.l2cap.rx[0].deadline,classic.l2cap.rx[0].state=BT_L2CAP_RECEIVED);
    CASE("L2CAP signal RX",classic.l2cap.state=BT_L2CAP_ACTIVE;classic.l2cap.rx[0].state=BT_L2CAP_SIGNAL,classic.l2cap.rx[0].deadline,classic.l2cap.rx[0].state=BT_L2CAP_FREE);
    CASE("L2CAP TX",classic.l2cap.state=BT_L2CAP_ACTIVE;classic.l2cap.tx[0].state=BT_L2CAP_TRANSMITTING,classic.l2cap.tx[0].deadline,classic.l2cap.tx[0].state=BT_L2CAP_COMPLETED);
    CASE("SDP query",classic.discovery.phase=BT_SDP_RUNNING;classic.discovery.status=BT_SDP_PENDING,classic.discovery.deadline,classic.discovery.status=BT_SDP_COMPLETE);
    CASE("SDP close",classic.discovery.phase=BT_SDP_CLOSING,classic.discovery.close_deadline,classic.discovery.phase=BT_SDP_CLOSED);
    CASE("SDP server response",classic.server.initialized=1;classic.server.sessions[0].channel=1;classic.server.sessions[0].tx_serial=1,classic.server.sessions[0].deadline,classic.server.sessions[0].tx_serial=0);
    CASE("SDP server close",classic.server.initialized=1;classic.server.sessions[0].channel=1;classic.server.sessions[0].closing=1,classic.server.sessions[0].close_deadline,classic.server.sessions[0].close_started=1);
    CASE("RFCOMM opening",classic.rfcomm.phase=BT_RFCOMM_OPENING,classic.rfcomm.deadline,classic.rfcomm.phase=BT_RFCOMM_OPEN);
    CASE("RFCOMM listen",classic.rfcomm.phase=BT_RFCOMM_LISTENING;classic.rfcomm.incoming=1,classic.rfcomm.deadline,classic.rfcomm.channel=1);
    CASE("RFCOMM control timer",classic.rfcomm.phase=BT_RFCOMM_OPEN,classic.rfcomm.timer,classic.rfcomm.phase=BT_RFCOMM_CLOSED);
    CASE("RFCOMM unsent TX",classic.rfcomm.phase=BT_RFCOMM_OPEN;classic.rfcomm.tx[0].state=BT_RFCOMM_QUEUED,classic.rfcomm.tx[0].deadline,classic.rfcomm.tx[0].state=BT_RFCOMM_SUBMITTED);
    CASE("RFCOMM close",classic.rfcomm.phase=BT_RFCOMM_CLOSING,classic.rfcomm.close_deadline,classic.rfcomm.phase=BT_RFCOMM_CLOSED);
    CASE("HFP setup",classic.ag.phase=BT_HFP_AG_INITIALIZING,classic.ag.setup_deadline,classic.ag.phase=BT_HFP_AG_READY);
    CASE("HFP line",classic.ag.phase=BT_HFP_AG_READY,classic.ag.line_deadline,classic.ag.phase=BT_HFP_AG_CLOSING);
    CASE("HFP codec",classic.ag.phase=BT_HFP_AG_READY,classic.ag.codec_deadline,classic.ag.codec_deadline=0);
    CASE("HFP response",classic.ag.phase=BT_HFP_AG_READY;classic.ag.response_length=1,classic.ag.response_deadline,classic.ag.response_accepted=1);
    CASE("SCO setup",classic.audio.initialized=1;classic.audio.links[0].phase=BT_SCO_SETUP_WAIT,classic.audio.links[0].deadline,classic.audio.links[0].phase=BT_SCO_OPEN);
    CASE("SCO TX",classic.audio.initialized=1;classic.audio.tx[0].state=BT_SCO_SENT,classic.audio.tx[0].deadline,classic.audio.tx[0].state=BT_SCO_RETIRED);
    CASE("SCO reject",classic.audio.initialized=1;classic.audio.refuse=3,classic.audio.refuse_deadline,classic.audio.refuse=0);
    baseline();voice.last_owner=1;
    assert(receive_timely(&application,1000000));application.uart.config.deferred_irq=0;
    assert(!receive_timely(&application,1000000)&&receive_timely(&application,1001));
    application.uart.config.deferred_irq=1;assert(!receive_timely(&application,0));
    baseline();profile.headset.mode=4;assert(bluetooth_application_next_deadline(&application,UINT64_MAX)==0);
    printf("PASS %u active/retired protocol timers and event-mode idle gap\n",cases);
}
int main(void){host_rtos_run(test,NULL,2,1000000);return 0;}
