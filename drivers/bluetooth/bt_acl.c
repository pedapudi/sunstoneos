/* SPDX-License-Identifier: Apache-2.0 */
/* Original implementation of Bluetooth Core HCI packet flow control and
 * BR/EDR link commands. Reference structures remain external. */
#include "sunstone_stack_callbacks.h"
#include "bt_acl.h"
#include "bt_classic_memory.h"
#include "a733_range.h"
static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0]|((uint16_t)p[1]<<8); }
static int private(const struct bt_acl *a,const void *p,size_t n)
{
    if(!a733_span_incl_nonempty(p,n)||!bt_acl_lower_disjoint(a,p,n))return 0;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) if(a->packets[i].state!=BT_ACL_TX_FREE &&
       !bt_range_disjoint_empty(p,n,a->packets[i].bytes,a->packets[i].length)) return 0;
    return 1;
}
static int fault(struct bt_acl *a)
{ a->state=BT_ACL_FAULT;bt_h4_fail(&a->hci->transport);a->hci->state=BT_HCI_FAULT;return -1; }
static int step_fault(struct bt_acl *a,enum bt_acl_fault_stage stage)
{
    if(!a->fault_stage)a->fault_stage=stage;
    return fault(a);
}
static struct bt_acl_link *link(struct bt_acl *a,uint64_t generation)
{
    for(unsigned i=0;i<a->link_count;++i)
        if(generation && a->links[i].generation==generation) return &a->links[i];
    return 0;
}
static struct bt_acl_link *handle(struct bt_acl *a,unsigned value)
{
    for(unsigned i=0;i<a->link_count;++i)
        if(a->links[i].handle_valid && a->links[i].handle==value) return &a->links[i];
    return 0;
}
static int equal(const uint8_t *a,const uint8_t *b)
{ for(unsigned i=0;i<6;++i) if(a[i]!=b[i]) return 0;return 1; }
static int live(enum bt_acl_link_state s)
{ return s>=BT_ACL_CONNECTED && s<=BT_ACL_DISCONNECTING; }
static int pending(enum bt_acl_link_state s)
{ return s!=BT_ACL_UNUSED && s!=BT_ACL_CONNECTED && s!=BT_ACL_CLOSED && s!=BT_ACL_WAIT_REQUEST; }

/* Core Vol 4 Part E 7.1.5 enables BR types with set bits and disables
 * EDR types with set bits. Vol 2 Part C 3.3 and 3.5.1 give the local feature
 * bits and their dependencies. The Link Manager selects the usable type
 * for the remote peer after paging. */
static uint16_t acl_packet_types(const uint8_t features[8])
{
    enum {
        DM1 = 1u << 3, DH1 = 1u << 4,
        BR_3_SLOT = (1u << 10) | (1u << 11),
        BR_5_SLOT = (1u << 14) | (1u << 15),
        EDR_2_DH1 = 1u << 1, EDR_3_DH1 = 1u << 2,
        EDR_2_DH3 = 1u << 8, EDR_3_DH3 = 1u << 9,
        EDR_2_DH5 = 1u << 12, EDR_3_DH5 = 1u << 13,
    };
    const unsigned br = (DM1 | DH1) |
        ((features[0] & 0x01u) ? BR_3_SLOT : 0) |
        ((features[0] & 0x02u) ? BR_5_SLOT : 0);
    const unsigned disable_edr = EDR_2_DH1 | EDR_3_DH1 | EDR_2_DH3 | EDR_3_DH3 | EDR_2_DH5 | EDR_3_DH5;
    unsigned edr = 0;
    if (features[3] & 0x02u) {
        edr = EDR_2_DH1;
        if (features[4] & 0x80u) edr |= EDR_2_DH3;
        if (features[5] & 0x01u) edr |= EDR_2_DH5;
        if (features[3] & 0x04u) {
            edr |= EDR_3_DH1;
            if (features[4] & 0x80u) edr |= EDR_3_DH3;
            if (features[5] & 0x01u) edr |= EDR_3_DH5;
        }
    }
    return (uint16_t)(br | (disable_edr & ~edr));
}

/* An attempt that closed before any handle existed: no handle, packet or
 * upper-layer state can name it. A retained rejection keeps its nonzero reason. */
static int unconnected(const struct bt_acl_link *l)
{ return l->state==BT_ACL_CLOSED && !l->handle_valid && !l->reason; }
/* The only slot this peer address may take: its own unconnected attempt, else
 * a free slot. -1 when the address is still retained, 0 when none is free. */
static int peer_slot(struct bt_acl *a,const uint8_t address[6],struct bt_acl_link **out)
{
    *out=0;
    for(unsigned i=0;i<a->link_count;++i) {
        struct bt_acl_link *l=&a->links[i];
        if(l->state==BT_ACL_UNUSED || !equal(address,l->peer.address)) continue;
        if(!unconnected(l)) return -1;
        *out=l;return 1;
    }
    for(unsigned i=0;i<a->link_count;++i) if(a->links[i].state==BT_ACL_UNUSED) {*out=&a->links[i];return 1;}
    return 0;
}
int bt_acl_init(struct bt_acl *a,struct bt_hci *h,struct bt_acl_link *links,unsigned count)
{
    if(!a || !h || h->self!=h || h->acl_owner || a->state!=BT_ACL_OFF ||
       h->state!=BT_HCI_IDENTIFIED || h->scan_requested || h->identity.valid!=63 || h->external_command) return -1;
    if(!count||count>BT_CLASSIC_HANDLES||!bt_classic_span(links,count,struct bt_acl_link)||
       !bt_range_disjoint(a,sizeof(*a),links,count*sizeof(*links))||
       !bt_range_disjoint(h,sizeof(*h),links,count*sizeof(*links))||
       !bt_range_disjoint(h->transport.binding.uart,sizeof(struct a733_uart),links,count*sizeof(*links)))return -1;
    unsigned configured=bt_hci_configuration_complete(h);
    if((!configured && (h->configured || h->command_tag!=6 || h->configuration_deadline)) ||
       h->command!=BT_HCI_IDLE || h->transport.state!=BT_H4_ACTIVE ||
       (!configured && (h->transport.staged || h->transport.assembling!=h->transport.count)) ||
       h->transport.tx_offset!=h->transport.tx_length ||
       !bt_range_disjoint_empty(a,sizeof(*a),h,sizeof(*h)) ||
       !bt_range_disjoint_empty(a,sizeof(*a),h->transport.binding.uart,sizeof(struct a733_uart)) ||
       !le16(h->identity.buffer_size) || !le16(h->identity.buffer_size+3) ||
       (h->identity.features[4]&0x20u) || (h->identity.supported_commands[0]&0x30u)!=0x30u) return -1;
    if(!bt_h4_receive_disjoint(&h->transport,a,sizeof(*a))||
       !bt_h4_receive_disjoint(&h->transport,links,count*sizeof(*links)))return -1;
    if(!configured)for(unsigned i=0;i<h->transport.count;++i)
        if(h->transport.records[i].owner!=BT_H4_FREE)return -1;
    if(configured && bt_hci_incoming_bound(h,1)!=1) return -1;
    /* One serialized owner: after every admission check, neither assignment
     * calls external code or can fail. The claimed address cannot be reused. */
    for(unsigned i=0;i<count;++i)links[i]=(struct bt_acl_link){0};
    h->acl_owner=a;
    SS_STACK_TARGET(bt_acl_synchronous_ops.prepare, 0);
    SS_STACK_TARGET(bt_acl_synchronous_ops.acknowledgement_pending, 0);
    SS_STACK_TARGET(bt_acl_synchronous_ops.owns, 0);
    SS_STACK_TARGET(bt_acl_synchronous_ops.validate_credits, 0);
    SS_STACK_TARGET(bt_acl_synchronous_ops.commit_credits, 0);
    SS_STACK_TARGET(bt_acl_synchronous_ops.validate_disconnect, 0);
    SS_STACK_TARGET(bt_acl_synchronous_ops.commit_disconnect, 0);
    SS_STACK_TARGET(bt_acl_synchronous_ops.event, 0);
    SS_STACK_TARGET(bt_acl_security_ops.prepare, 0);
    SS_STACK_TARGET(bt_acl_security_ops.event, 0);
    *a=(struct bt_acl){.hci=h,.next_link=1,.next_packet=1,
        .capacity=le16(h->identity.buffer_size+3),.credits=le16(h->identity.buffer_size+3),
        .mtu=le16(h->identity.buffer_size),.active_tx=BT_ACL_TX_SLOTS,
        .links=links,.link_count=count,.command_link=count,.state=BT_ACL_ACTIVE};return 1;
}
int bt_acl_security_register(struct bt_acl *a,const struct bt_acl_security_ops *op,void *ctx)
{
    if(!a||a->state!=BT_ACL_ACTIVE||!op||!ctx||a->security||!op->prepare||!op->event||
        !private(a,op,sizeof(*op))||a->hci->security_owner!=ctx)return -1;
    a->security=op;a->security_context=ctx;return 1;
}
int bt_acl_synchronous_register(struct bt_acl *a,const struct bt_acl_synchronous_ops *op,void *ctx,unsigned links)
{
    if(!a || a->state!=BT_ACL_ACTIVE || !op || !ctx || a->synchronous || a->hci->synchronous_owner ||
       !a->hci->synchronous_ready || !links || links>BT_CLASSIC_HANDLES-a->link_count ||
       !op->prepare || !op->acknowledgement_pending || !op->owns || !op->validate_credits || !op->commit_credits ||
       !op->validate_disconnect || !op->commit_disconnect || !op->event ||
       !private(a,op,sizeof(*op)))return -1;
    a->synchronous=op;a->synchronous_context=ctx;a->synchronous_links=links;a->hci->synchronous_owner=ctx;return 1;
}
int bt_acl_connect(struct bt_acl *a,const struct bt_acl_peer *p,uint64_t deadline,uint64_t *generation)
{
    if(a && a->admission_closed)return -1;
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE || !p || !generation || !private(a,p,sizeof(*p)) ||
       !private(a,generation,sizeof(*generation)) || !bt_range_disjoint_empty(p,sizeof(*p),generation,sizeof(*generation)) ||
       deadline<=a->hci->transport.now || p->page_scan_mode>2 || p->role_switch>1) return -1;
    unsigned any=0;for(unsigned i=0;i<6;++i) any|=p->address[i];
    if(!any) return -1;
    struct bt_acl_link *l;int found=peer_slot(a,p->address,&l);
    if(found<0) return -1;
    /* Serialize terminal link operations, beyond the HCI command credit slot. */
    for(unsigned i=0;i<a->link_count;++i) if(pending(a->links[i].state)) return 0;
    if(!found) return 0;
    *l=(struct bt_acl_link){.peer=*p,.generation=a->next_link++,
        .deadline=deadline,.handle=0xffff,.state=BT_ACL_CONNECT_QUEUED};
    *generation=l->generation;return 1;
}
int bt_acl_incoming(struct bt_acl *a,uint64_t timeout)
{
    if(a && a->admission_closed)return -1;
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE || !timeout || a->incoming_timeout_us ||
       a->next_link!=1 || a->hci->command!=BT_HCI_IDLE ||
       (a->hci->identity.supported_commands[1]&3u)!=3u ||
       timeout>UINT64_MAX-a->hci->transport.now) return -1;
    int bound=bt_hci_incoming_bound(a->hci,timeout);
    if(bound<0) return fault(a);
    if(bound!=1) return -1;
    a->incoming_timeout_us=timeout;return 1;
}
int bt_acl_listen(struct bt_acl *a,const uint8_t address[6],uint64_t deadline,uint64_t *generation)
{
    if(a && a->admission_closed)return -1;
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE || !a->incoming_timeout_us ||
       !private(a,address,6) || !private(a,generation,sizeof(*generation)) ||
       !bt_range_disjoint_empty(address,6,generation,sizeof(*generation)) || deadline<=a->hci->transport.now ||
       equal(address,a->hci->identity.address)) return -1;
    unsigned any=0;for(unsigned i=0;i<6;++i) any|=address[i];
    if(!any) return -1;
    struct bt_acl_link *l;int found=peer_slot(a,address,&l);
    if(found!=1) return found;
    *l=(struct bt_acl_link){.generation=a->next_link++,.deadline=deadline,
        .handle=0xffff,.incoming=1,.state=BT_ACL_WAIT_REQUEST};
    for(unsigned j=0;j<6;++j) l->peer.address[j]=address[j];
    *generation=l->generation;return 1;
}
int bt_acl_disconnect(struct bt_acl *a,uint64_t generation,uint64_t deadline)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE || deadline<=a->hci->transport.now) return -1;
    struct bt_acl_link *l=link(a,generation);
    if(!l || l->state!=BT_ACL_CONNECTED) return -1;
    for(unsigned i=0;i<a->link_count;++i) if(pending(a->links[i].state)) return 0;
    l->state=BT_ACL_DISCONNECT_QUEUED;l->deadline=deadline;l->status=0;l->reason=0;
    return 1;
}
int bt_acl_submit(struct bt_acl *a,uint64_t generation,unsigned pb,const uint8_t *bytes,
                  size_t n,uint64_t deadline,uint64_t *serial)
{
    if(a && a->stopping)return -1;
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE || !serial || (pb!=1 && pb!=2) ||
       !n || n>a->mtu || deadline<=a->hci->transport.now ||
       !private(a,bytes,n) || !private(a,serial,sizeof(*serial)) || !bt_range_disjoint_empty(bytes,n,serial,sizeof(*serial))) return -1;
    struct bt_acl_link *l=link(a,generation);
    if(!l || l->state!=BT_ACL_CONNECTED || l->flush_seen) return -1;
    if(a->next_packet==UINT64_MAX) return fault(a);
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) if(a->packets[i].state==BT_ACL_TX_FREE) {
        a->packets[i]=(struct bt_acl_packet){.bytes=bytes,.length=n,.serial=a->next_packet++,
            .link_generation=generation,.deadline=deadline,.handle_flags=(uint16_t)(l->handle|(pb<<12)),
            .state=BT_ACL_QUEUED};*serial=a->packets[i].serial;return 1;
    }
    return 0;
}
int bt_acl_close_admission(struct bt_acl *a,uint64_t deadline)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a ||
       a->state!=BT_ACL_ACTIVE || !deadline)return -1;
    if(!a->return_deadline || deadline<a->return_deadline)a->return_deadline=deadline;
    a->admission_closed=1;
    if(deadline<=a->hci->transport.now)return fault(a);
    for(unsigned i=0;i<a->link_count;++i){
        struct bt_acl_link *l=&a->links[i];
        if(l->state==BT_ACL_CONNECT_QUEUED || l->state==BT_ACL_WAIT_REQUEST)l->state=BT_ACL_CLOSED;
        if(l->state==BT_ACL_ACCEPT_QUEUED){l->state=BT_ACL_REJECT_QUEUED;l->reason=0x0e;}
    }
    return 1;
}
int bt_acl_stop(struct bt_acl *a,uint64_t deadline)
{
    if(bt_acl_close_admission(a,deadline)!=1)return -1;
    a->stopping=1;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)
        if(a->packets[i].state==BT_ACL_QUEUED)a->packets[i].state=BT_ACL_NOT_SENT;
    return 1;
}
int bt_acl_quiescent(const struct bt_acl *a)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a ||
       a->state!=BT_ACL_ACTIVE || a->hci->state==BT_HCI_FAULT)return -1;
    if(!a->stopping || a->command_link<a->link_count || a->active_tx<BT_ACL_TX_SLOTS ||
       a->hci->command!=BT_HCI_IDLE || a->hci->security_ack_pending ||
       a->hci->transport.state!=BT_H4_ACTIVE ||
       a->hci->transport.staged || a->hci->transport.assembling!=a->hci->transport.count ||
       a->hci->transport.tx_offset!=a->hci->transport.tx_length || a->credits!=a->capacity ||
       (a->synchronous && SS_STACK_LOAD(bt_acl_synchronous_ops.acknowledgement_pending, a->synchronous->acknowledgement_pending)(a->synchronous_context)))return 0;
    for(unsigned i=0;i<a->link_count;++i)
        if(a->links[i].state!=BT_ACL_UNUSED && a->links[i].state!=BT_ACL_CLOSED)return 0;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)
        if(a->packets[i].state>=BT_ACL_QUEUED && a->packets[i].state<=BT_ACL_SENT)return 0;
    for(unsigned i=0;i<a->hci->transport.count;++i)
        if(a->hci->transport.records[i].owner!=BT_H4_FREE)return 0;
    return 1;
}
static int release_record(struct bt_acl *a,const struct bt_h4_record *r)
{ return bt_hci_release(a->hci,r->serial)==1 ? 1 : fault(a); }
static int credit_event(struct bt_acl *a,const struct bt_h4_record *r)
{
    const uint8_t *p=r->storage.bytes;unsigned n=p[1],count=p[2],total=0;
    if(n!=1+4*count || count>a->link_count+a->synchronous_links) return fault(a);
    /* Validate every handle/count, including duplicates, before changing any
     * packet or credit. Retired handles cannot identify a new generation. */
    for(unsigned i=0;i<count;++i) {
        unsigned h=le16(p+3+4*i),c=le16(p+5+4*i),owned=0;
        struct bt_acl_link *l=handle(a,h);
        if(h>0xeff) return fault(a);
        for(unsigned j=0;j<i;++j) if(le16(p+3+4*j)==h) return fault(a);
        if(!l){if(!a->synchronous || SS_STACK_LOAD(bt_acl_synchronous_ops.owns, a->synchronous->owns)(a->synchronous_context,(uint16_t)h)!=1)return fault(a);continue;}
        if(!live(l->state))return fault(a);
        for(unsigned j=0;j<BT_ACL_TX_SLOTS;++j)
            if(a->packets[j].state==BT_ACL_SENT && a->packets[j].link_generation==l->generation) ++owned;
        if(c>owned) return fault(a);
        total+=c;
    }
    if(total>a->capacity-a->credits || (a->synchronous &&
       SS_STACK_LOAD(bt_acl_synchronous_ops.validate_credits, a->synchronous->validate_credits)(a->synchronous_context,p+3,count)!=1)) return fault(a);
    for(unsigned i=0;i<count;++i) {
        struct bt_acl_link *l=handle(a,le16(p+3+4*i));
        if(!l)continue;
        for(unsigned c=le16(p+5+4*i);c;--c) {
            struct bt_acl_packet *oldest=0;
            for(unsigned j=0;j<BT_ACL_TX_SLOTS;++j) {
                struct bt_acl_packet *t=&a->packets[j];
                if(t->state==BT_ACL_SENT && t->link_generation==l->generation &&
                   (!oldest || t->serial<oldest->serial)) oldest=t;
            }
            oldest->state=BT_ACL_CREDIT_RETIRED;
        }
    }
    a->credits+=total;
    if(a->synchronous)SS_STACK_LOAD(bt_acl_synchronous_ops.commit_credits, a->synchronous->commit_credits)(a->synchronous_context,p+3,count);
    return release_record(a,r);
}
static int incoming_request(struct bt_acl *a,const struct bt_h4_record *r)
{
    const uint8_t *p=r->storage.bytes;
    if(p[1]!=10 || p[11]>2) return fault(a);
    /* A registered synchronous owner has already answered its own requests.
     * Without incoming ACL or audio service, no host reply is sent; the
     * controller's connection accept timeout refuses the peer on air. */
    if(p[11]!=1 || !a->incoming_timeout_us)
        return a->admission_closed ? fault(a) : release_record(a,r);
    unsigned any=0;for(unsigned j=0;j<6;++j) any|=p[2+j];
    uint64_t deadline;
    if(!any || !a733_deadline_after(a->hci->transport.now,a->incoming_timeout_us,&deadline)) return fault(a);
    if(a->return_deadline && deadline>a->return_deadline)deadline=a->return_deadline;
    struct bt_acl_link *l=0,*unused=0;
    for(unsigned i=0;i<a->link_count;++i) {
        struct bt_acl_link *candidate=&a->links[i];
        if(candidate->state==BT_ACL_UNUSED) {if(!unused) unused=candidate;}
        else if(equal(candidate->peer.address,p+2)) l=candidate;
    }
    if(l) {
        /* Until the caller reserves this peer again, its new page gets no reply
         * and the controller's accept timeout refuses it. */
        if(unconnected(l) && !a->admission_closed)return release_record(a,r);
        if(unconnected(l) && a->admission_closed){l->state=BT_ACL_WAIT_REQUEST;l->deadline=deadline;}
        if(l->state!=BT_ACL_WAIT_REQUEST || l->deadline<=a->hci->transport.now) return fault(a);
        if(l->deadline>deadline) l->deadline=deadline;
        l->state=a->admission_closed ? BT_ACL_REJECT_QUEUED : BT_ACL_ACCEPT_QUEUED;
        if(a->admission_closed)l->reason=0x0e;
    } else {
        /* With every slot busy, an unknown peer gets no reply: the controller's
         * accept timeout refuses it and its failed completion is released. */
        if(!unused)return a->admission_closed ? fault(a) : release_record(a,r);
        l=unused;
        *l=(struct bt_acl_link){.generation=a->next_link++,.deadline=deadline,
            .handle=0xffff,.incoming=1,.reason=0x0e,.state=BT_ACL_REJECT_QUEUED};
        if(equal(p+2,a->hci->identity.address)) l->reason=0x0f;
        for(unsigned j=0;j<6;++j) l->peer.address[j]=p[2+j];
    }
    for(unsigned j=0;j<3;++j) l->class_of_device[j]=p[8+j];
    l->request_serial=r->serial;
    return release_record(a,r);
}
/* Exact parameter length of a link event no owner consumes. These carry no
 * credit or terminal state, so the link worker releases them after
 * validation; vendor events have no fixed length. 0 marks other events. */
static unsigned informational(unsigned event)
{
    switch(event){
    case 0x0c:case 0x12:return 8;
    case 0x14:return 6;
    case 0x1b:return 3;
    case 0x1d:return 5;
    case 0x20:return 7;
    case 0x23:return 13;
    case 0x2e:return 11;
    case 0x38:return 4;
    case 0x3d:return 14;
    default:return 0;
    }
}
static int dispatch(struct bt_acl *a,const struct bt_h4_record *r)
{
    if(a->security){
        int owned=SS_STACK_LOAD(bt_acl_security_ops.event, a->security->event)(a->security_context,r);
        if(owned)return owned==1?1:fault(a);
    }
    if(a->synchronous && !(r->type==4 && (r->storage.bytes[0]==0x13 || r->storage.bytes[0]==0x05))){
        int owned=SS_STACK_LOAD(bt_acl_synchronous_ops.event, a->synchronous->event)(a->synchronous_context,r);
        if(owned)return owned==1 ? 1 : fault(a);
    }
    if(r->type!=4) return 1;
    const uint8_t *p=r->storage.bytes;unsigned event=p[0],n=p[1];
    if(event==0x04) return incoming_request(a,r);
    if(event==0x13) { if(n<1) return fault(a);return credit_event(a,r); }
    if(event==0xff) return release_record(a,r);
    if(informational(event)) return n==informational(event) ? release_record(a,r) : fault(a);
    if(event==0x0b) return n==11 ? release_record(a,r) : fault(a);
    /* Completions no worker owns, such as a status acquired before its command
     * was sent, neither change command state nor return credits. */
    if(event==0x0f || event==0x0e) {
        if(a->command_link==a->link_count) return release_record(a,r);
        struct bt_acl_link *l=&a->links[a->command_link];
        unsigned op=le16(p+(event==0x0f ? 4 : 3));
        unsigned expected=l->state==BT_ACL_CONNECT_STATUS ? 0x0405 :
            l->state==BT_ACL_ACCEPT_STATUS ? 0x0409 :
            l->state==BT_ACL_REJECT_STATUS ? 0x040a :
            l->state==BT_ACL_CANCEL_STATUS ? 0x0408 : 0x0406;
        if(op!=expected || r->tag!=l->command_tag) return release_record(a,r);
        if(a->hci->command!=BT_HCI_IDLE) return fault(a);
        l->status=p[event==0x0f ? 2 : 5];l->acknowledgement=r->serial;
        if(l->state==BT_ACL_CANCEL_STATUS){
            /* Core6.0 Vol4 E7.1.7: Complete carries the peer address; success
             * still requires the subsequent failed Connection Complete. A
             * connection that raced cancellation needs the 0x0b refusal and
             * its successful connection event before Disconnect. */
            if(event!=0x0e || n!=10 || !equal(p+6,l->peer.address) ||
               (l->status!=0 && l->status!=0x0b) ||
               (l->cancel_event && (!l->status || l->cancel_event!=2)))return fault(a);
            l->state=l->cancel_event ? BT_ACL_CONNECTED : BT_ACL_CANCELLING;
        } else if(l->state==BT_ACL_CONNECT_STATUS)
            l->state=l->status ? BT_ACL_CLOSED : BT_ACL_CONNECTING;
        else if(l->state==BT_ACL_ACCEPT_STATUS)
            l->state=l->status ? BT_ACL_CLOSED : BT_ACL_ACCEPTING;
        else if(l->state==BT_ACL_REJECT_STATUS)
            l->state=l->status ? BT_ACL_CLOSED : BT_ACL_REJECTING;
        else if(l->state==BT_ACL_DISCONNECT_STATUS)
            l->state=l->status ? BT_ACL_CONNECTED : BT_ACL_DISCONNECTING;
        else return fault(a);
        if(l->status && a->admission_closed && (expected==0x0409 || expected==0x040a || expected==0x0406))return fault(a);
        a->command_link=a->link_count;return release_record(a,r);
    }
    if(event==0x03) {
        if(n!=11) return fault(a);
        struct bt_acl_link *l=0;
        for(unsigned i=0;i<a->link_count;++i) if(equal(a->links[i].peer.address,p+5) &&
            (a->links[i].state==BT_ACL_CONNECTING || a->links[i].state==BT_ACL_CONNECT_STATUS ||
             a->links[i].state==BT_ACL_ACCEPTING || a->links[i].state==BT_ACL_ACCEPT_STATUS ||
             a->links[i].state==BT_ACL_REJECTING || a->links[i].state==BT_ACL_REJECT_STATUS ||
             a->links[i].state==BT_ACL_CANCEL_QUEUED || a->links[i].state==BT_ACL_CANCEL_STATUS ||
             a->links[i].state==BT_ACL_CANCELLING)) l=&a->links[i];
        if(!l) return p[2] ? release_record(a,r) : fault(a);
        unsigned cancelling=l->state==BT_ACL_CANCEL_STATUS || l->state==BT_ACL_CANCELLING;
        unsigned cancel_wait=l->state==BT_ACL_CANCEL_STATUS;
        if(cancelling){
            if(l->cancel_event || r->serial<=l->acknowledgement ||
               (cancel_wait && p[2]) ||
               (!cancel_wait && ((!l->status && p[2]!=2) || (l->status==0x0b && p[2]))))return fault(a);
            l->cancel_event=p[2] ? 1 : 2;
        }
        if((l->state!=BT_ACL_CONNECTING && l->state!=BT_ACL_ACCEPTING &&
            l->state!=BT_ACL_REJECTING && l->state!=BT_ACL_CANCEL_QUEUED && !cancelling) || r->serial<=l->acknowledgement) return fault(a);
        if(l->state==BT_ACL_REJECTING && !p[2]) return fault(a);
        /* A matched rejection never had a handle, packet or caller generation,
         * so its slot returns to the pool and the peer may be refused again. */
        if(l->state==BT_ACL_REJECTING) {
            if(a->admission_closed)l->state=BT_ACL_CLOSED;
            else *l=(struct bt_acl_link){0};
            return release_record(a,r);
        }
        if(p[2]) {l->status=p[2];l->state=BT_ACL_CLOSED;return release_record(a,r);}
        unsigned h=le16(p+3);
        if(h>0xeff || handle(a,h) || (a->synchronous && SS_STACK_LOAD(bt_acl_synchronous_ops.owns, a->synchronous->owns)(a->synchronous_context,(uint16_t)h)) || p[11]!=1 || p[12]>1) return fault(a);
        l->handle=(uint16_t)h;l->handle_valid=1;l->encryption=p[12];
        if(!cancel_wait)l->state=BT_ACL_CONNECTED;
        return release_record(a,r);
    }
    if(event==0x05 || event==0x11) {
        if(n!=(event==0x05 ? 4u : 2u)) return fault(a);
        unsigned h=le16(p+(event==0x05 ? 3 : 2));
        struct bt_acl_link *l=handle(a,h);
        if(h>0xeff)return fault(a);
        if(!l && event==0x05 && a->synchronous && SS_STACK_LOAD(bt_acl_synchronous_ops.owns, a->synchronous->owns)(a->synchronous_context,(uint16_t)h)==1){
            if(SS_STACK_LOAD(bt_acl_synchronous_ops.validate_disconnect, a->synchronous->validate_disconnect)(a->synchronous_context,r)!=1)return fault(a);
            SS_STACK_LOAD(bt_acl_synchronous_ops.commit_disconnect, a->synchronous->commit_disconnect)(a->synchronous_context,r);return release_record(a,r);
        }
        if(!l || !live(l->state))return fault(a);
        if(event==0x05 && p[2]) {
            if(l->state!=BT_ACL_DISCONNECTING) return fault(a);
            l->status=p[2];l->state=BT_ACL_CONNECTED;
            return a->stopping ? fault(a) : release_record(a,r);
        }
        /* A remote disconnect can precede our local command acknowledgement.
         * Keep that operation uncertain instead of reusing its command slot. */
        if(l->state==BT_ACL_DISCONNECT_STATUS) return fault(a);
        for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)
            if(a->packets[i].link_generation==l->generation && a->packets[i].state==BT_ACL_PARTIAL)
                return fault(a);
        for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) {
            struct bt_acl_packet *t=&a->packets[i];
            if(t->link_generation!=l->generation) continue;
            if(t->state==BT_ACL_QUEUED) t->state=BT_ACL_NOT_SENT;
            if(t->state==BT_ACL_SENT) {
                t->uncertain=1;
                if(event==0x05) {t->state=BT_ACL_FLUSHED;++a->credits;}
            }
        }
        if(event==0x05) {l->state=BT_ACL_CLOSED;l->reason=p[5];}
        else l->flush_seen=1;
        return release_record(a,r);
    }
    /* Failed synchronous setup that no audio owner claimed, such as after an
     * unanswered request. A successful one would be an unowned handle. */
    if(event==0x2c) return n==17 && p[2] ? release_record(a,r) : fault(a);
    return 1;
}
int bt_acl_step(struct bt_acl *a,unsigned budget,uint64_t deadline)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE ||
       !deadline || !budget || budget>BT_H4_BUDGET)return -1;
    if(a->return_deadline && deadline>a->return_deadline)deadline=a->return_deadline;
    for(unsigned i=0;i<a->link_count;++i) if((pending(a->links[i].state) ||
        a->links[i].state==BT_ACL_WAIT_REQUEST) && deadline>a->links[i].deadline)
        deadline=a->links[i].deadline;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) if(a->packets[i].state>=BT_ACL_QUEUED &&
        a->packets[i].state<=BT_ACL_SENT && deadline>a->packets[i].deadline) deadline=a->packets[i].deadline;
    if(a->security&&SS_STACK_LOAD(bt_acl_security_ops.prepare, a->security->prepare)(a->security_context)!=1)
        return step_fault(a,BT_ACL_FAULT_SECURITY_BEFORE_HCI);
    if(a->synchronous && SS_STACK_LOAD(bt_acl_synchronous_ops.prepare, a->synchronous->prepare)(a->synchronous_context)!=1)
        return step_fault(a,BT_ACL_FAULT_SYNC_BEFORE_HCI);
    if(bt_hci_step(a->hci,budget,deadline)!=1)return step_fault(a,BT_ACL_FAULT_HCI_STEP);
    if(a->security&&SS_STACK_LOAD(bt_acl_security_ops.prepare, a->security->prepare)(a->security_context)!=1)
        return step_fault(a,BT_ACL_FAULT_SECURITY_AFTER_HCI);
    if(a->synchronous && SS_STACK_LOAD(bt_acl_synchronous_ops.prepare, a->synchronous->prepare)(a->synchronous_context)!=1)
        return step_fault(a,BT_ACL_FAULT_SYNC_AFTER_HCI);
    if(a->active_tx<BT_ACL_TX_SLOTS && a->hci->transport.tx_offset==a->hci->transport.tx_length) {
        a->packets[a->active_tx].state=BT_ACL_SENT;a->active_tx=BT_ACL_TX_SLOTS;
    }
    const struct bt_h4_record *r=0;
    for(unsigned i=0;i<a->hci->transport.count;++i) {
        const struct bt_h4_record *candidate=&a->hci->transport.records[i];
        if(candidate->owner==BT_H4_OWNED && candidate->serial>a->seen_record &&
           (!r || candidate->serial<r->serial)) r=candidate;
    }
    if (r) {
        BT_MEASURE_BEGIN(measure);
        a->seen_record = r->serial;
        const int handled = dispatch(a, r);
        bt_measure_record(measure, r->type, r->length, 1);
        if (handled != 1) {
            a->fault_record = r->serial;
            a->fault_stage = BT_ACL_FAULT_DISPATCH;
            return -1;
        }
    }
    if(a->stopping)for(unsigned i=0;i<a->link_count;++i){
        struct bt_acl_link *l=&a->links[i];
        if(l->state==BT_ACL_CONNECTING)l->state=BT_ACL_CANCEL_QUEUED;
        if(l->state==BT_ACL_CONNECTED){l->state=BT_ACL_DISCONNECT_QUEUED;l->deadline=a->return_deadline;}
    }
    if(a->active_tx<BT_ACL_TX_SLOTS || a->hci->command!=BT_HCI_IDLE ||
       a->command_link<a->link_count || (a->synchronous &&
       SS_STACK_LOAD(bt_acl_synchronous_ops.acknowledgement_pending, a->synchronous->acknowledgement_pending)(a->synchronous_context))) return 1;
    for(unsigned i=0;i<a->link_count;++i) {
        struct bt_acl_link *l=&a->links[i];
        if(l->state!=BT_ACL_CONNECT_QUEUED && l->state!=BT_ACL_DISCONNECT_QUEUED &&
           l->state!=BT_ACL_ACCEPT_QUEUED && l->state!=BT_ACL_REJECT_QUEUED && l->state!=BT_ACL_CANCEL_QUEUED) continue;
        uint8_t params[13]={0};size_t n;unsigned opcode;
        if(l->state==BT_ACL_CONNECT_QUEUED) {
            for(unsigned j=0;j<6;++j) params[j]=l->peer.address[j];
            const uint16_t types=acl_packet_types(a->hci->identity.features);
            params[6]=(uint8_t)types;params[7]=(uint8_t)(types>>8);params[8]=l->peer.page_scan_mode;
            params[10]=(uint8_t)l->peer.clock_offset;params[11]=(uint8_t)(l->peer.clock_offset>>8);
            params[12]=l->peer.role_switch;n=13;opcode=0x0405;
        } else if(l->state==BT_ACL_CANCEL_QUEUED){
            for(unsigned j=0;j<6;++j)params[j]=l->peer.address[j];
            n=6;opcode=0x0408;
        } else if(l->state==BT_ACL_ACCEPT_QUEUED || l->state==BT_ACL_REJECT_QUEUED) {
            for(unsigned j=0;j<6;++j) params[j]=l->peer.address[j];
            params[6]=l->state==BT_ACL_ACCEPT_QUEUED ? 1 : l->reason;
            n=7;opcode=l->state==BT_ACL_ACCEPT_QUEUED ? 0x0409 : 0x040a;
        } else {params[0]=(uint8_t)l->handle;params[1]=(uint8_t)(l->handle>>8);params[2]=0x13;n=3;opcode=0x0406;}
        uint64_t bound=l->deadline;
        if(a->return_deadline){
            uint64_t command_bound=a733_deadline_after_saturating(a->hci->transport.now,a->hci->command_timeout_us);
            if(bound>command_bound)bound=command_bound;
            if(bound>a->return_deadline)bound=a->return_deadline;
        }
        int accepted=bt_hci_request(a->hci,(uint16_t)opcode,params,n,bound);
        if(accepted<0)return step_fault(a,BT_ACL_FAULT_LINK_COMMAND);
        if(accepted==1) {l->state=opcode==0x0405 ? BT_ACL_CONNECT_STATUS :
            opcode==0x0409 ? BT_ACL_ACCEPT_STATUS : opcode==0x040a ? BT_ACL_REJECT_STATUS :
            opcode==0x0408 ? BT_ACL_CANCEL_STATUS : BT_ACL_DISCONNECT_STATUS;
            l->command_tag=a->hci->command_tag;a->command_link=i;}
        return 1;
    }
    if(!a->credits) return 1;
    struct bt_acl_packet *t=0;unsigned index=0;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) if(a->packets[i].state==BT_ACL_QUEUED &&
        (!t || a->packets[i].serial<t->serial)) {t=&a->packets[i];index=i;}
    if(!t) return 1;
    struct bt_acl_link *l=link(a,t->link_generation);
    if(l->state!=BT_ACL_CONNECTED || l->flush_seen) {t->state=BT_ACL_NOT_SENT;return 1;}
    int accepted=bt_h4_acl(&a->hci->transport,t->handle_flags,t->bytes,t->length,t->deadline);
    if(accepted<0)return step_fault(a,BT_ACL_FAULT_TRANSMIT);
    if(accepted==1) {--a->credits;t->state=BT_ACL_PARTIAL;a->active_tx=index;}
    return 1;
}
const struct bt_acl_packet *bt_acl_result(const struct bt_acl *a)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state==BT_ACL_OFF) return 0;
    const struct bt_acl_packet *p=0;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) if(a->packets[i].state>=BT_ACL_CREDIT_RETIRED &&
        (!p || a->packets[i].serial<p->serial)) p=&a->packets[i];
    return p;
}
int bt_acl_release(struct bt_acl *a,uint64_t serial)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE || !serial) return -1;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) if(a->packets[i].serial==serial &&
        a->packets[i].state>=BT_ACL_CREDIT_RETIRED) {a->packets[i].state=BT_ACL_TX_FREE;return 1;}
    return -1;
}
const struct bt_h4_record *bt_acl_receive(const struct bt_acl *a)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state==BT_ACL_OFF) return 0;
    const struct bt_h4_record *r=bt_hci_next(a->hci);
    return r && r->serial<=a->seen_record ? r : 0;
}
int bt_acl_receive_release(struct bt_acl *a,uint64_t serial)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE || !serial || serial>a->seen_record) return -1;
    return bt_hci_release(a->hci,serial);
}
