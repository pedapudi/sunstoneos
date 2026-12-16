/* SPDX-License-Identifier: Apache-2.0 */
/* Original implementation of Bluetooth Core H4/HCI wire formats.
 * Protocol values and field lengths are checked against separately retained
 * Linux reference structures; no Linux implementation code is included. */
#include "bt_hci.h"
#include "sunstone_stack_callbacks.h"
#include "bt_memory.h"
#include "a733_range.h"
#define HCI_OP_RESET 0x0c03u
#define HCI_OP_READ_LOCAL_VERSION 0x1001u
#define HCI_OP_READ_LOCAL_COMMANDS 0x1002u
#define HCI_OP_READ_LOCAL_FEATURES 0x1003u
#define HCI_OP_READ_BUFFER_SIZE 0x1005u
#define HCI_OP_READ_BD_ADDR 0x1009u
#define HCI_EV_DISCONN_COMPLETE 0x05u
#define HCI_EV_CMD_COMPLETE 0x0eu
#define HCI_EV_CMD_STATUS 0x0fu
#define HCI_EV_HARDWARE_ERROR 0x10u
static const uint16_t opcodes[]={HCI_OP_RESET,HCI_OP_READ_LOCAL_VERSION,
    HCI_OP_READ_LOCAL_COMMANDS,HCI_OP_READ_LOCAL_FEATURES,HCI_OP_READ_BUFFER_SIZE,HCI_OP_READ_BD_ADDR};
static const unsigned returns[]={1,9,65,9,8,7};
static const uint16_t config_opcodes[]={0x0c01,0x0c05,0x0c16,0x0c15,0x0c1c,0x0c1b,0x0c1a,0x0c19};
static const unsigned config_returns[]={1,1,1,3,1,5,1,2};
static const uint16_t audio_opcodes[]={0x0c01,0x0c05,0x0c16,0x0c15,0x0c1c,0x0c1b,0x0c2f,0x0c2e,0x0c5b,0x0c5a,0x0c1a,0x0c19};
static const unsigned audio_returns[]={1,1,1,3,1,5,1,2,1,2,1,2};
static const uint16_t outgoing_audio_opcodes[]={0x0c01,0x0c15,0x0c2f,0x0c2e,0x0c5b,0x0c5a};
static const unsigned outgoing_audio_returns[]={1,3,1,2,1,2};
static unsigned config_count(const struct bt_hci *h)
{return h->outgoing_audio ? 6 : h->incoming_config.synchronous_audio ? 12 : 8;}
static uint16_t config_opcode(const struct bt_hci *h,unsigned stage)
{return h->outgoing_audio ? outgoing_audio_opcodes[stage] :
    h->incoming_config.synchronous_audio ? audio_opcodes[stage] : config_opcodes[stage];}
static unsigned config_return(const struct bt_hci *h,unsigned stage)
{return h->outgoing_audio ? outgoing_audio_returns[stage] :
    h->incoming_config.synchronous_audio ? audio_returns[stage] : config_returns[stage];}
/* Core5.4 §7.3.1: only Classic events a stack owner consumes. Connection,
 * disconnection, authentication, encryption, remote features, hardware error,
 * flush, PIN/link-key, synchronous link, key refresh and SSP events stay
 * enabled. Every other event would occupy a receive slot without an owner.
 * Command Complete/Status and Number Of Completed Packets are unmaskable. */
static const uint8_t config_mask[]={0xbc,0x84,0xe1,0x00,0x00,0x98,0x2f,0x04};
static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0]|((uint16_t)p[1]<<8); }
static int fail(struct bt_hci *h)
{ bt_h4_fail(&h->transport);h->state=BT_HCI_FAULT;return -1; }
static int receive_outside_hci(const struct bt_hci *h,const struct bt_h4_record *records,unsigned count)
{
    const size_t bytes=(size_t)count*sizeof(*records);
    if(count<BT_HCI_BOOT_RX_RECORDS || bytes/sizeof(*records)!=count ||
       !a733_span_incl_nonempty(records,bytes) || (uintptr_t)records%_Alignof(struct bt_h4_record) ||
       !bt_range_disjoint_empty(h,sizeof(*h),records,bytes))return 0;
    for(unsigned i=0;i<count;++i){
        const struct bt_h4_storage *s=&records[i].storage;
        if(!bt_range_disjoint_empty(h,sizeof(*h),s->bytes,s->capacity))return 0;
    }
    return 1;
}
int bt_hci_init(struct bt_hci *h, const struct bt_h4_binding *b,
                struct bt_h4_record *records, unsigned count,
                uint64_t deadline, uint64_t timeout)
{
    if(!h || !b || !timeout || !deadline ||
       h->state!=BT_HCI_CLOSED || !b->uart ||
       !bt_range_disjoint_empty(h,sizeof(*h),b,sizeof(*b)) ||
       !bt_range_disjoint_empty(h,sizeof(*h),b->uart,sizeof(*b->uart)) ||
       !receive_outside_hci(h,records,count))return -1;
    /* H4 validates all storage before mutation; its initial callback may fail
     * after admission. Such failure retains the outer lifetime too. */
    int result=bt_h4_init(&h->transport,b,records,count,deadline);
    if(result!=1) return h->transport.state==BT_H4_FAULT ? fail(h) : -1;
    h->self=h;h->acl_owner=0;h->le_owner=0;h->synchronous_owner=0;h->incoming_config=(struct bt_hci_incoming_config){0};
    SS_STACK_TARGET(bt_hci_incoming_config.current, 0);
    h->configuration_deadline=0;h->configuration_stage=0;h->configured=0;h->synchronous_ready=0;h->outgoing_audio=0;
    h->identity=(struct bt_hci_identity){0};h->initialization_deadline=deadline;
    h->command_timeout_us=timeout;h->command_deadline=0;h->command_tag=0;
    h->stage=0;h->external_command=0;h->answering=0;h->credits=1;h->opcode=0;h->last_status=0;h->command_accepted=0;
    h->return_deadline=0;h->scan_requested=0;h->scan_complete=0;h->stop_requested=0;h->return_command=0;
    h->command=BT_HCI_IDLE;h->state=BT_HCI_INITIALIZING;return 1;
}
size_t bt_hci_receive_capacity(const struct bt_hci *h,unsigned le_acl_length,unsigned incoming_acl_length)
{
    if(!h||h->self!=h||h->state!=BT_HCI_IDENTIFIED||le_acl_length>UINT16_MAX||
       incoming_acl_length>UINT16_MAX)return 0;
    const uint8_t *buffers=h->identity.buffer_size;
    size_t capacity=(size_t)le16(buffers)+4u;
    if(capacity<le_acl_length+4u)capacity=le_acl_length+4u;
    if(capacity<incoming_acl_length+4u)capacity=incoming_acl_length+4u;
    if(capacity<buffers[2]+3u)capacity=buffers[2]+3u;
    if(capacity<BT_H4_EVENT_BYTES)capacity=BT_H4_EVENT_BYTES;
    return capacity;
}
int bt_hci_use_receive(struct bt_hci *h,struct bt_h4_record *records,unsigned count)
{
    if(!h||h->self!=h||h->state!=BT_HCI_IDENTIFIED||h->configured||h->synchronous_owner||
       h->security_owner||!receive_outside_hci(h,records,count))return -1;
    if(h->command!=BT_HCI_IDLE)return 0;
    return bt_h4_use_receive(&h->transport,records,count);
}
int bt_hci_synchronous_supported(const struct bt_hci *h)
{
    if(!h || h->self!=h || h->identity.valid!=63)return 0;
    const uint8_t *c=h->identity.supported_commands,*f=h->identity.features,*b=h->identity.buffer_size;
    return h->identity.version[0]>=7 && h->identity.version[0]<=13 && (c[29]&0x18)==0x18 &&
        (c[2]&0x20) && (c[10]&0x18)==0x18 && (c[18]&0x0c)==0x0c &&
        (c[16]&0x20) && (f[1]&8) && (f[2]&1) && b[2]>=2 && le16(b+5);
}
int bt_hci_configuration_complete(const struct bt_hci *h)
{return h && h->self==h && h->configured && h->configuration_stage==config_count(h) &&
    h->command_tag==6+config_count(h) && h->synchronous_ready==h->incoming_config.synchronous_audio;}
static int config_authority(struct bt_hci *h)
{
    const struct bt_hci_incoming_config *c=&h->incoming_config;
    if(SS_STACK_LOAD(bt_hci_incoming_config.current, c->current)(c->context,&h->transport.binding,c->service_generation,c->receive_latency_us)==1)return 1;
    h->authority_fault=1;
    return fail(h);
}
static int configure_classic(struct bt_hci *h,const struct bt_hci_incoming_config *c,
                             uint64_t deadline,unsigned outgoing_audio)
{
    if(!h || h->self!=h || !c || !c->current || !c->service_generation || !c->receive_latency_us || c->synchronous_audio>1 ||
       (c->synchronous_audio && !bt_hci_synchronous_supported(h)) ||
       h->state!=BT_HCI_IDENTIFIED || h->scan_requested || h->identity.valid!=63 || h->command_tag!=6 ||
       h->acl_owner || h->configured || h->configuration_stage || h->configuration_deadline ||
       h->command!=BT_HCI_IDLE || h->external_command || deadline<=h->transport.now ||
       !bt_range_disjoint_empty(c,sizeof(*c),h,sizeof(*h)) ||
       !bt_range_disjoint_empty(c,sizeof(*c),h->transport.binding.uart,sizeof(struct a733_uart)) ||
       h->transport.state!=BT_H4_ACTIVE || h->transport.staged ||
       h->transport.assembling!=h->transport.count || h->transport.tx_offset!=h->transport.tx_length ||
       (h->identity.features[4]&0x20u) || !(h->identity.supported_commands[5]&0x40u) ||
       !(h->identity.supported_commands[7]&0x04u)) return -1;
    if(outgoing_audio ? (!c->synchronous_audio || c->accept_timeout_slots || c->page_interval_slots || c->page_window_slots) :
       (c->accept_timeout_slots<0x00a0 || c->accept_timeout_slots>0xb540 ||
       c->page_interval_slots<0x0012 || c->page_interval_slots>0x1000 || (c->page_interval_slots&1) ||
       c->page_window_slots<0x0011 || c->page_window_slots>c->page_interval_slots ||
       c->receive_latency_us>=(uint64_t)c->accept_timeout_slots*625-1 ||
       (h->identity.supported_commands[1]&3u)!=3u || !(h->identity.supported_commands[6]&1u) ||
       (h->identity.supported_commands[7]&0xccu)!=0xccu ||
       (h->identity.supported_commands[8]&3u)!=3u)) return -1;
    if(!bt_h4_receive_disjoint(&h->transport,c,sizeof(*c)))return -1;
    for(unsigned i=0;i<h->transport.count;++i)
        if(h->transport.records[i].owner!=BT_H4_FREE)return -1;
    struct bt_hci_incoming_config copied=*c;
    if(SS_STACK_CALL(bt_hci_incoming_config.current, copied.current)(copied.context,&h->transport.binding,copied.service_generation,copied.receive_latency_us)!=1) return -1;
    h->incoming_config=copied;h->configuration_deadline=deadline;h->outgoing_audio=outgoing_audio;
    h->state=BT_HCI_CONFIGURING;return 1;
}
int bt_hci_configure_incoming(struct bt_hci *h,const struct bt_hci_incoming_config *c,
                              uint64_t deadline)
{return configure_classic(h,c,deadline,0);}
int bt_hci_configure_outgoing_audio(struct bt_hci *h,const struct bt_hci_incoming_config *c,
                                   uint64_t deadline)
{return configure_classic(h,c,deadline,1);}
int bt_hci_incoming_bound(struct bt_hci *h,uint64_t response)
{
    if(!h || h->self!=h || h->state!=BT_HCI_IDENTIFIED || !h->configured ||
       h->configuration_stage!=config_count(h) || !response) return 0;
    uint64_t timeout=(uint64_t)h->incoming_config.accept_timeout_slots*625;
    if(h->incoming_config.receive_latency_us>=timeout ||
       response>=timeout-h->incoming_config.receive_latency_us) return 0;
    return config_authority(h);
}
static int request(struct bt_hci *h,uint16_t opcode,const uint8_t *p,size_t n,uint64_t deadline)
{
    if(!h || h->self!=h || !deadline || !p || !bt_range_disjoint_empty(h,sizeof(*h),p,n))return -1;
    if(h->state!=BT_HCI_IDENTIFIED || h->stop_requested) return -1;
    if(h->return_deadline && deadline>h->return_deadline)deadline=h->return_deadline;
    if(h->command!=BT_HCI_IDLE || !h->credits ||
       h->transport.tx_offset<h->transport.tx_length) return 0;
    if(h->command_tag==UINT64_MAX) return fail(h);
    int accepted=bt_h4_command(&h->transport,opcode,p,n,deadline);
    if(accepted!=1) return accepted==0 ? 0 : fail(h);
    ++h->command_tag;h->opcode=opcode;h->command_deadline=deadline;
    h->command_accepted=0;h->external_command=1;h->command=BT_HCI_SENDING;
    --h->credits;return 1;
}
/* Discovery commands that the controller acknowledges with Command Complete: Set Event Mask, Write Inquiry Mode,
 * Inquiry Cancel, LE Set Scan Parameters and LE Set Scan Enable. Inquiry itself is acknowledged with Command Status. */
static int discovery_complete(uint16_t op,size_t n)
{return (op==0x0c01 && n==8) || (op==0x0c45 && n==1) || (op==0x0402 && !n) || (op==0x200b && n==7) || (op==0x200c && n==2);}
/* Legacy advertising on the primary channels (Core 5.4 Vol 4 Part E 7.8.5–7.8.9). */
static int advertising_complete(uint16_t op,size_t n)
{return (op==0x2006 && n==15) || ((op==0x2008 || op==0x2009) && n==32) || (op==0x200a && n==1);}
/* LE connection commands (include/bt_le.h) that complete with Command Complete: LE Set Event Mask, LE Read Buffer
 * Size, local features, data length, LE Create Connection Cancel and the parameter request replies.
 * Other asynchronous LE procedures return Command Status before their LE events. */
static int le_complete(uint16_t op,size_t n)
{
    return (op==0x2001 && n==8) || (op==0x2002 && !n) || (op==0x2003 && !n) ||
        (op==0x200e && !n) || (op==0x2020 && n==14) || (op==0x2021 && n==3) ||
        (op==0x2022 && n==6) || (op==0x202f && !n) ||
        (op==0x2018 && !n) || (op==0x201a && n==18) || (op==0x201b && n==2);
}
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
/* Read-only Classic BR/EDR link diagnostic queries (Core 5.4 Vol 4 Part E
 * §7.1.23, §7.1.24, §7.2.7, §7.3.35, §7.5.1, §7.5.3, §7.5.4). Measurement
 * builds only; never admitted in shipping builds. */
static int classic_diag_complete(uint16_t op,size_t n)
{
    return (op==0x0809 && n==2) || (op==0x0c2d && n==3) ||
        (op==0x1401 && n==2) || (op==0x1403 && n==2) || (op==0x1405 && n==2);
}
static int classic_diag_status(uint16_t op,size_t n)
{return (op==0x041b && n==2) || (op==0x041c && n==3);}
#endif
int bt_hci_request(struct bt_hci *h,uint16_t op,const uint8_t *p,size_t n,uint64_t deadline)
{
    if(h&&h->security_ack_pending)return 0;
    const int complete=(op==0x0408 && n==6) || discovery_complete(op,n) || le_complete(op,n) ||
        advertising_complete(op,n)
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        || classic_diag_complete(op,n)
#endif
        ;
    if((op!=0x0405 || n!=13) && (op!=0x0406 || n!=3) && (op!=0x0409 || n!=7) && (op!=0x040a || n!=7) &&
       (op!=0x0401 || n!=5) && (op!=0x200d || n!=25) && (op!=0x2013 || n!=14) &&
       (op!=0x2016 || n!=2) && (op!=0x2032 || n!=7) &&
       (op!=0x2019 || n!=28) && (op!=0x2025 || n) && (op!=0x2026 || n!=64) &&
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
       !classic_diag_status(op,n) &&
#endif
       !complete)return -1;
    int result=request(h,op,p,n,deadline);
    if(result==1 && complete)h->external_command=2;
    return result;
}
int bt_hci_scan_disable(struct bt_hci *h,uint64_t deadline)
{
    if(!h || h->self!=h || !deadline || h->state==BT_HCI_CLOSED || h->state==BT_HCI_FAULT)return -1;
    if(h->state==BT_HCI_STOPPED)return 1;
    if(!h->return_deadline || deadline<h->return_deadline)h->return_deadline=deadline;
    h->scan_requested=1;
    return deadline>h->transport.now ? 1 : fail(h);
}
int bt_hci_scan_disabled(const struct bt_hci *h)
{
    if(!h || h->self!=h || h->state==BT_HCI_FAULT || h->state==BT_HCI_CLOSED)return -1;
    return h->scan_complete ? 1 : 0;
}
int bt_hci_stop(struct bt_hci *h,uint64_t deadline)
{
    if(bt_hci_scan_disable(h,deadline)!=1)return -1;
    h->stop_requested=1;return 1;
}
int bt_hci_stopped(const struct bt_hci *h)
{
    if(!h || h->self!=h || h->state==BT_HCI_FAULT || h->state==BT_HCI_CLOSED)return -1;
    return h->state==BT_HCI_STOPPED;
}
static int transport_empty(const struct bt_hci *h)
{
    const struct bt_h4 *t=&h->transport;
    if(t->state!=BT_H4_ACTIVE || t->staged || t->assembling!=t->count || t->tx_offset!=t->tx_length)return 0;
    for(unsigned i=0;i<t->count;++i)if(t->records[i].owner!=BT_H4_FREE)return 0;
    return 1;
}
int bt_hci_synchronous_request(struct bt_hci *h,const void *owner,uint16_t op,const uint8_t *p,size_t n,uint64_t deadline)
{
    if(h&&h->security_ack_pending)return 0;
    if(!h || !owner || h->synchronous_owner!=owner || !h->synchronous_ready ||
       ((op!=0x041b || n!=2) && (op!=0x043d || n!=59) && (op!=0x043e || n!=63) &&
        (op!=0x042a || n!=7) && (op!=0x0406 || n!=3)))return -1;
    return request(h,op,p,n,deadline);
}
int bt_hci_security_register(struct bt_hci *h,const void *owner)
{
    if(!h||h->self!=h||!owner||h->security_owner||h->state!=BT_HCI_IDENTIFIED||
        h->command!=BT_HCI_IDLE||!bt_range_disjoint_empty(h,sizeof(*h),owner,1))return -1;
    h->security_owner=owner;return 1;
}
int bt_hci_security_acknowledge(struct bt_hci *h,const void *owner,uint64_t tag)
{
    if(!h||h->self!=h||h->security_owner!=owner||!owner||!h->security_ack_pending||h->answering==1||
        (!h->answering&&(h->command!=BT_HCI_IDLE||tag!=h->command_tag)))return -1;
    h->security_ack_pending=0;h->answering=0;return 1;
}
int bt_hci_security_request(struct bt_hci *h,const void *owner,uint16_t op,const uint8_t *p,size_t n,uint64_t deadline)
{
    unsigned status=op==0x0411||op==0x0413;
    size_t bytes=op==0x040b?22:op==0x040c?6:op==0x040d?23:op==0x040e?6:
        op==0x0411?2:op==0x0413?3:op==0x042b?9:op==0x042c?6:op==0x042d?6:
        op==0x042e?10:op==0x042f?6:op==0x0434?7:op==0x1408?2:
        op==0x0c56?1:op==0x0c55?0:op==0x1004?1:op==0x0c7a?1:op==0x0c79?0:
        op==0x0c1a&&p&&n==1&&(p[0]==0||p[0]==2)?1:SIZE_MAX;
    if(!h||h->security_owner!=owner||!owner||bytes!=n)return -1;
    if(h->security_ack_pending)return 0;
    if(h->command==BT_HCI_WAITING&&bt_hci_answers(op)){
        if(h->state!=BT_HCI_IDENTIFIED||h->stop_requested)return -1;
        if(!h->credits)return 0;
        int sent=bt_h4_command(&h->transport,op,p,n,deadline);
        if(sent!=1)return sent==0?0:fail(h);
        --h->credits;h->answer_opcode=op;h->answering=1;h->security_ack_pending=1;return 1;
    }
    int result=request(h,op,p,n,deadline);
    if(result==1){h->external_command=status?1:2;h->security_ack_pending=1;}
    return result;
}
static int retain(struct bt_hci *h, const struct bt_h4_record *r)
{ return bt_h4_own(&h->transport,r->serial)==1 ? 1 : fail(h); }
static int bad_record(struct bt_hci *h, const struct bt_h4_record *r)
{
    h->fault_record=r->serial;
    (void)retain(h,r);
    return fail(h);
}
static void copy(uint8_t *to, const uint8_t *from, unsigned n)
{ for(unsigned i=0;i<n;++i) to[i]=from[i]; }
static int dispatch(struct bt_hci *h, const struct bt_h4_record *r)
{
    const uint8_t *p=r->storage.bytes;
    if(r->type!=4) return retain(h,r);
    unsigned event=p[0], n=p[1];
    if(event==HCI_EV_HARDWARE_ERROR) return bad_record(h,r);
    if(event==HCI_EV_DISCONN_COMPLETE) {
        if(n!=4 || (le16(p+3)&0xf000u)) return bad_record(h,r);
        return retain(h,r);
    }
    if(event!=HCI_EV_CMD_COMPLETE && event!=HCI_EV_CMD_STATUS) return retain(h,r);
    unsigned cs=event==HCI_EV_CMD_STATUS;
    if((cs && n!=4) || (!cs && n<3)) return bad_record(h,r);
    unsigned credits=p[cs ? 3 : 2];
    uint16_t opcode=le16(p+(cs ? 4 : 3));
    /* Opcode zero is an independent credit update, never a completion. */
    if(!opcode) {
        if((cs && p[2]) || (!cs && n!=3)) return bad_record(h,r);
        h->credits=credits;
        return bt_h4_release(&h->transport,r->serial)==1 ? 1 : fail(h);
    }
    if(h->answering==1 && opcode==h->answer_opcode) {
        h->credits=credits;h->answering=2;return retain(h,r);
    }
    if(h->command!=BT_HCI_WAITING || opcode!=h->opcode || r->tag!=h->command_tag)
        return retain(h,r);
    h->credits=credits;
    if(h->return_command) {
        if(h->return_command>2 || cs || n!=4 || p[5])return bad_record(h,r);
        if(bt_h4_release(&h->transport,r->serial)!=1)return fail(h);
        h->command=BT_HCI_IDLE;
        if(h->return_command==1){h->scan_complete=1;h->return_command=0;}
        else h->return_command=3;
        return 1;
    }
    if(h->state==BT_HCI_CONFIGURING) {
        unsigned stage=h->configuration_stage;
        if(stage>=config_count(h) || cs || n!=3+config_return(h,stage)) return bad_record(h,r);
        h->last_status=p[5];
        if(p[5]) return bad_record(h,r);
        struct bt_hci_incoming_config *c=&h->incoming_config;
        unsigned op=config_opcode(h,stage);
        if(h->outgoing_audio && op==0x0c15) {
            const uint16_t slots=le16(p+6);
            if(slots<0x00a0 || slots>0xb540 || c->receive_latency_us>=(uint64_t)slots*625-1)
                return bad_record(h,r);
            c->accept_timeout_slots=slots;
        }
        if((op==0x0c15 && le16(p+6)!=c->accept_timeout_slots) ||
           (op==0x0c1b && (le16(p+6)!=c->page_interval_slots || le16(p+8)!=c->page_window_slots)) ||
           (op==0x0c19 && p[6]!=2) || ((op==0x0c2e || op==0x0c5a) && p[6]!=1)) return bad_record(h,r);
        if(bt_h4_release(&h->transport,r->serial)!=1) return fail(h);
        ++h->configuration_stage;h->command=BT_HCI_IDLE;
        if(h->configuration_stage==config_count(h)) {h->configured=1;h->synchronous_ready=c->synchronous_audio;h->state=BT_HCI_IDENTIFIED;}
        return 1;
    }
    if(h->external_command) {
        /* Link commands require Status then their separate terminal event.
         * Unknown-command refusal may instead use Complete with status. */
        if(h->external_command==2){
            if(cs||n<4)return bad_record(h,r);
        } else if(!cs && (n!=4 || !p[5])) return bad_record(h,r);
        h->last_status=p[cs ? 2 : 5];h->command_accepted=!h->last_status;
        h->external_command=0;h->command=BT_HCI_IDLE;
        return retain(h,r);
    }
    if(cs) {
        h->last_status=p[2];
        if(p[2]) return bad_record(h,r);
        h->command_accepted=1;
        return bt_h4_release(&h->transport,r->serial)==1 ? 1 : fail(h);
    }
    if(n<4) return bad_record(h,r);
    h->last_status=p[5];
    if(p[5] || n!=3+returns[h->stage]) return bad_record(h,r);
    switch(h->stage) {
    case 1:copy(h->identity.version,p+6,8);break;
    case 2:copy(h->identity.supported_commands,p+6,64);break;
    case 3:copy(h->identity.features,p+6,8);break;
    case 4:copy(h->identity.buffer_size,p+6,7);break;
    case 5:copy(h->identity.address,p+6,6);break;
    default:break;
    }
    h->identity.valid|=1u<<h->stage;
    if(bt_h4_release(&h->transport,r->serial)!=1) return fail(h);
    ++h->stage;h->command=BT_HCI_IDLE;
    if(h->stage==6) h->state=BT_HCI_IDENTIFIED;
    return 1;
}
int bt_hci_step(struct bt_hci *h, unsigned budget, uint64_t deadline)
{
    if(!h || h->self!=h || !deadline || !budget || budget>BT_H4_BUDGET || h->state==BT_HCI_CLOSED) return -1;
    if(h->state==BT_HCI_FAULT) return -1;
    if(h->state==BT_HCI_STOPPED)return 1;
    if((h->state==BT_HCI_CONFIGURING || h->configured) && config_authority(h)!=1) return -1;
    if(!h->scan_requested && h->state==BT_HCI_CONFIGURING && deadline>h->configuration_deadline)
        deadline=h->configuration_deadline;
    if(!h->scan_requested && h->state==BT_HCI_INITIALIZING && deadline>h->initialization_deadline)
        deadline=h->initialization_deadline;
    if(h->command!=BT_HCI_IDLE && deadline>h->command_deadline) deadline=h->command_deadline;
    if(h->return_deadline && deadline>h->return_deadline)deadline=h->return_deadline;
    uint64_t tag=h->command==BT_HCI_WAITING ? h->command_tag : 0;
    if(bt_h4_step(&h->transport,budget,tag,deadline)!=1) return fail(h);
    if(h->command==BT_HCI_SENDING && h->transport.tx_offset==h->transport.tx_length)
        h->command=BT_HCI_WAITING;
    const struct bt_h4_record *r=bt_h4_next(&h->transport,BT_H4_COMPLETE);
    if(r){
        BT_MEASURE_BEGIN(measure);
        const int result=dispatch(h,r);
        bt_measure_record(measure,r->type,r->length,0);
        if(result!=1)return -1;
    }
    if(!h->scan_requested && h->state==BT_HCI_INITIALIZING && h->command==BT_HCI_IDLE && h->credits &&
       !h->transport.staged && h->transport.assembling==h->transport.count &&
       !bt_h4_next(&h->transport,BT_H4_COMPLETE)) {
        uint64_t now=h->transport.now;
        if(!a733_deadline_after(now,h->command_timeout_us,&h->command_deadline)) return fail(h);
        if(h->command_deadline>h->initialization_deadline) h->command_deadline=h->initialization_deadline;
        h->opcode=opcodes[h->stage];h->command_tag=h->stage+1;h->command_accepted=0;
        if(bt_h4_command(&h->transport,h->opcode,0,0,h->command_deadline)!=1) return fail(h);
        --h->credits;h->command=BT_HCI_SENDING;
    }
    if(!h->scan_requested && h->state==BT_HCI_CONFIGURING && h->command==BT_HCI_IDLE && h->credits &&
       !h->transport.staged && h->transport.assembling==h->transport.count &&
       !bt_h4_next(&h->transport,BT_H4_COMPLETE)) {
        const struct bt_hci_incoming_config *c=&h->incoming_config;
        unsigned stage=h->configuration_stage;uint8_t params[8]={0};size_t n=0;
        if(stage>=config_count(h))return fail(h);
        unsigned op=config_opcode(h,stage);
        if(op==0x0c01) {
            copy(params,config_mask,8);n=8;
            if(h->outgoing_audio){params[0]|=1u;params[5]|=0x40u;}
            if(c->low_energy)params[7]|=0x20u;
        }
        else if(op==0x0c05) n=1;
        else if(op==0x0c16) {params[0]=(uint8_t)c->accept_timeout_slots;params[1]=(uint8_t)(c->accept_timeout_slots>>8);n=2;}
        else if(op==0x0c1c) {
            params[0]=(uint8_t)c->page_interval_slots;params[1]=(uint8_t)(c->page_interval_slots>>8);
            params[2]=(uint8_t)c->page_window_slots;params[3]=(uint8_t)(c->page_window_slots>>8);n=4;
        } else if(op==0x0c1a) {params[0]=2;n=1;}
        else if(op==0x0c2f || op==0x0c5b) {params[0]=1;n=1;}
        if(!a733_deadline_after(h->transport.now,h->command_timeout_us,&h->command_deadline)) return fail(h);
        if(h->command_deadline>h->configuration_deadline) h->command_deadline=h->configuration_deadline;
        h->opcode=(uint16_t)op;++h->command_tag;h->command_accepted=0;
        if(bt_h4_command(&h->transport,h->opcode,params,n,h->command_deadline)!=1) return fail(h);
        --h->credits;h->command=BT_HCI_SENDING;
    }
    if(h->return_command==3 && transport_empty(h)) {h->state=BT_HCI_STOPPED;return 1;}
    if(h->scan_requested && !h->return_command && h->command==BT_HCI_IDLE && h->credits &&
       !h->security_ack_pending && !h->transport.staged && h->transport.assembling==h->transport.count &&
       h->transport.tx_offset==h->transport.tx_length && !bt_h4_next(&h->transport,BT_H4_COMPLETE) &&
       !bt_h4_next(&h->transport,BT_H4_OWNED) &&
       (!h->scan_complete || (h->stop_requested && transport_empty(h)))) {
        unsigned reset=h->scan_complete;uint8_t scan=0;
        if(h->command_tag==UINT64_MAX || !a733_deadline_after(h->transport.now,h->command_timeout_us,&h->command_deadline))return fail(h);
        if(h->command_deadline>h->return_deadline)h->command_deadline=h->return_deadline;
        h->opcode=reset ? HCI_OP_RESET : 0x0c1a;
        if(bt_h4_command(&h->transport,h->opcode,&scan,reset ? 0 : 1,h->command_deadline)!=1)return fail(h);
        ++h->command_tag;h->command_accepted=0;h->return_command=reset ? 2 : 1;
        --h->credits;h->command=BT_HCI_SENDING;
    }
    return 1;
}
const struct bt_h4_record *bt_hci_next(const struct bt_hci *h)
{ return h && h->self==h ? bt_h4_next(&h->transport,BT_H4_OWNED) : 0; }
int bt_hci_release(struct bt_hci *h, uint64_t serial)
{
    if(!h || h->self!=h || h->state==BT_HCI_CLOSED || h->state==BT_HCI_FAULT) return -1;
    /* Only application-owned packets may be released through this interface. */
    for(unsigned i=0;i<h->transport.count;++i)
        if(h->transport.records[i].serial==serial && h->transport.records[i].owner==BT_H4_OWNED)
            return bt_h4_release(&h->transport,serial);
    return -1;
}
