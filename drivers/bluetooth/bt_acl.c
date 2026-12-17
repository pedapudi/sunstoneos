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
    SS_STACK_TARGET(bt_acl_le_ops.prepare, 0);
    SS_STACK_TARGET(bt_acl_le_ops.take, 0);
    SS_STACK_TARGET(bt_acl_le_ops.owns, 0);
    *a=(struct bt_acl){.hci=h,.next_link=1,.next_packet=1,
        .capacity=le16(h->identity.buffer_size+3),.credits=le16(h->identity.buffer_size+3),
        .mtu=le16(h->identity.buffer_size),.active_tx=BT_ACL_TX_SLOTS,
        .links=links,.link_count=count,.command_link=count,.state=BT_ACL_ACTIVE};
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    a->diag.requested_packet_types=acl_packet_types(h->identity.features);
    for(unsigned i=0;i<8;++i)a->diag.local_features[i]=h->identity.features[i];
    a->diag.status_link_quality=0xffu;a->diag.status_failed_contact=0xffu;
    a->diag.status_rssi=0xffu;a->diag.status_tx_power_cur=0xffu;
    a->diag.status_tx_power_max=0xffu;a->diag.status_role=0xffu;
    a->diag.status_remote_features=0xffu;a->diag.status_remote_ext0=0xffu;
    a->diag.status_remote_ext1=0xffu;
#endif
    return 1;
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
int bt_acl_le_register(struct bt_acl *a,const struct bt_acl_le_ops *op,void *ctx,unsigned links)
{
    if(!a||a->state!=BT_ACL_ACTIVE||!op||!op->prepare||!op->take||!op->owns||!links||a->le||a->hci->le_owner||
       !private(a,op,sizeof(*op)))return -1;
    a->le=op;a->le_context=ctx;a->le_links=links;return 1;
}
void bt_acl_le_prepare(struct bt_acl *a)
{if(a->le)SS_STACK_LOAD(bt_acl_le_ops.prepare, a->le->prepare)(a->le_context);}
int bt_acl_le_take(struct bt_acl *a,const struct bt_h4_record *r)
{return a->le ? SS_STACK_LOAD(bt_acl_le_ops.take, a->le->take)(a->le_context,r) : 0;}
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
int bt_acl_retire(struct bt_acl *a,uint64_t generation)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a || a->state!=BT_ACL_ACTIVE) return -1;
    struct bt_acl_link *l=link(a,generation);
    if(!l || (l->state!=BT_ACL_CLOSED && (l->state!=BT_ACL_WAIT_REQUEST || l->request_serial))) return -1;
    for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i)
        if(a->packets[i].state!=BT_ACL_TX_FREE && a->packets[i].link_generation==generation) return 0;
    *l=(struct bt_acl_link){0};return 1;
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
int bt_acl_cancel(struct bt_acl *a,uint64_t generation,uint64_t deadline)
{
    if(!a || !a->hci || a->hci->self!=a->hci || a->hci->acl_owner!=a ||
       a->state!=BT_ACL_ACTIVE || !deadline || deadline<=a->hci->transport.now)return -1;
    struct bt_acl_link *l=link(a,generation);
    if(!l)return -1;
    if(l->state==BT_ACL_CONNECT_QUEUED || l->state==BT_ACL_WAIT_REQUEST){l->state=BT_ACL_CLOSED;return 1;}
    if(l->state==BT_ACL_CONNECTING){l->state=BT_ACL_CANCEL_QUEUED;l->deadline=deadline;return 1;}
    if(l->state==BT_ACL_CANCEL_QUEUED || l->state==BT_ACL_CANCEL_STATUS || l->state==BT_ACL_CANCELLING)return 0;
    return -1;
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
            .link_generation=generation,.deadline=deadline,
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
            .submit_us=a->hci->transport.now,
#endif
            .handle_flags=(uint16_t)(l->handle|(pb<<12)),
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
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
static void diag_copy8(uint8_t d[8],const uint8_t s[8]){for(unsigned i=0;i<8;++i)d[i]=s[i];}
static unsigned diag_hist_bin(uint64_t us,const uint32_t edges[7])
{
    for(unsigned i=0;i<7;++i)if(us<edges[i])return i;
    return 7;
}
static void diag_record_packet(struct bt_acl_tx_diag *d,const struct bt_acl_packet *t,uint64_t now)
{
    static const uint32_t submit_edges[7]={5000u,10000u,20000u,35000u,50000u,70000u,100000u};
    static const uint32_t sent_edges[7]={4000u,8000u,15000u,25000u,40000u,60000u,90000u};
    const uint64_t sub=now>=t->submit_us ? now-t->submit_us : 0;
    const uint64_t snt=now>=t->sent_us ? now-t->sent_us : 0;
    if(!d->tx_samples || sub<d->submit_to_nocp_min_us)d->submit_to_nocp_min_us=sub;
    if(sub>d->submit_to_nocp_max_us)d->submit_to_nocp_max_us=sub;
    d->submit_to_nocp_sum_us+=sub;
    ++d->submit_to_nocp_hist[diag_hist_bin(sub,submit_edges)];
    if(!d->tx_samples || snt<d->sent_to_nocp_min_us)d->sent_to_nocp_min_us=snt;
    if(snt>d->sent_to_nocp_max_us)d->sent_to_nocp_max_us=snt;
    d->sent_to_nocp_sum_us+=snt;
    ++d->sent_to_nocp_hist[diag_hist_bin(snt,sent_edges)];
    ++d->tx_samples;
}
static void diag_record_nocp(struct bt_acl_tx_diag *d,unsigned retired,uint64_t now)
{
    static const uint32_t gap_edges[7]={2000u,4500u,7000u,10500u,16000u,25000u,40000u};
    ++d->nocp_events;
    d->nocp_packets+=retired;
    if(retired>d->nocp_max_batch)d->nocp_max_batch=retired;
    if(d->nocp_prev_us) {
        const uint64_t gap=now>=d->nocp_prev_us ? now-d->nocp_prev_us : 0;
        if(!d->nocp_gap_count || gap<d->nocp_gap_min_us)d->nocp_gap_min_us=gap;
        if(gap>d->nocp_gap_max_us)d->nocp_gap_max_us=gap;
        d->nocp_gap_sum_us+=gap;
        ++d->nocp_gap_hist[diag_hist_bin(gap,gap_edges)];
        ++d->nocp_gap_count;
    }
    d->nocp_prev_us=now;
}
static void diag_observe_event(struct bt_acl *a,unsigned event,const uint8_t *p)
{
    struct bt_acl_tx_diag *d=&a->diag;
    if(event==0x1b) {
        if(!handle(a,le16(p+2)))return;
        const uint8_t slots=p[4];
        ++d->max_slots_events;d->max_slots_last=slots;
        if(!d->max_slots_min || slots<d->max_slots_min)d->max_slots_min=slots;
    } else if(event==0x1d) {
        if(!handle(a,le16(p+3)))return;
        ++d->pkt_type_events;d->pkt_type_status=p[2];
        if(!p[2])d->pkt_type_last=le16(p+5);
    } else if(event==0x12) {
        /* Match active peer without copying or retaining any address bytes. */
        unsigned matched=0;
        for(unsigned i=0;i<a->link_count;++i)
            if(a->links[i].state!=BT_ACL_UNUSED && equal(a->links[i].peer.address,p+3))matched=1;
        if(!matched)return;
        ++d->role_change_events;
        if(!p[2])d->role_last=p[9];
    } else if(event==0x14) {
        if(!handle(a,le16(p+3)))return;
        ++d->mode_change_events;
        if(!p[2]){d->mode_last=p[5];d->mode_interval=le16(p+6);}
    } else if(event==0x0b) {
        if(!handle(a,le16(p+3)))return;
        d->status_remote_features=p[2];
        if(!p[2])diag_copy8(d->remote_features,p+5);
        if(d->waiting_event==0x0b && d->step==6){d->waiting_event=0;++d->step;}
    } else if(event==0x23) {
        if(!handle(a,le16(p+3)))return;
        const uint8_t page=p[5];
        if(page==0){
            d->status_remote_ext0=p[2];
            if(!p[2]){d->remote_ext_max_page=p[6];diag_copy8(d->remote_ext_features0,p+7);}
        } else if(page==1){
            d->status_remote_ext1=p[2];
            if(!p[2])diag_copy8(d->remote_ext_features1,p+7);
        }
        if(d->waiting_event==0x23 && ((d->step==7 && page==0) || (d->step==8 && page==1))){
            d->waiting_event=0;++d->step;
        }
    }
}
static int diag_command_reply(struct bt_acl *a,const struct bt_h4_record *r,unsigned event,unsigned n,const uint8_t *p)
{
    struct bt_acl_tx_diag *d=&a->diag;
    if(!d->active_cmd)return 0;
    const unsigned op=le16(p+(event==0x0f ? 4 : 3));
    if(op!=d->cmd_opcode || r->tag!=d->cmd_tag)return 0;
    if(a->hci->command!=BT_HCI_IDLE)return fault(a);
    const uint8_t status=p[event==0x0f ? 2 : 5];
    d->active_cmd=0;
    if(d->step==0){
        d->status_link_quality=status;
        if(!status && event==0x0e && n==7)d->link_quality=p[8];
        ++d->step;
    } else if(d->step==1){
        d->status_failed_contact=status;
        if(!status && event==0x0e && n==8)d->failed_contact_counter=le16(p+8);
        ++d->step;
    } else if(d->step==2){
        d->status_rssi=status;
        if(!status && event==0x0e && n==7)d->rssi=(int8_t)p[8];
        ++d->step;
    } else if(d->step==3){
        d->status_tx_power_cur=status;
        if(!status && event==0x0e && n==7)d->tx_power_current=(int8_t)p[8];
        ++d->step;
    } else if(d->step==4){
        d->status_tx_power_max=status;
        if(!status && event==0x0e && n==7)d->tx_power_max=(int8_t)p[8];
        ++d->step;
    } else if(d->step==5){
        d->status_role=status;
        if(!status && event==0x0e && n==7)d->role=p[8];
        ++d->step;
    } else if(d->step==6){
        if(event==0x0f && !status){
            d->waiting_event=0x0b;
            d->event_deadline=a733_deadline_after_saturating(a->hci->transport.now,200000u);
        } else {d->status_remote_features=status ? status : 0xffu;++d->step;}
    } else if(d->step==7){
        if(event==0x0f && !status){
            d->waiting_event=0x23;
            d->event_deadline=a733_deadline_after_saturating(a->hci->transport.now,200000u);
        } else {d->status_remote_ext0=status ? status : 0xffu;++d->step;}
    } else if(d->step==8){
        if(event==0x0f && !status){
            d->waiting_event=0x23;
            d->event_deadline=a733_deadline_after_saturating(a->hci->transport.now,200000u);
        } else {d->status_remote_ext1=status ? status : 0xffu;++d->step;}
    } else {
        ++d->step;
    }
    return release_record(a,r);
}
#endif
static int credit_event(struct bt_acl *a,const struct bt_h4_record *r)
{
    const uint8_t *p=r->storage.bytes;unsigned n=p[1],count=p[2],total=0;
    if(n!=1+4*count) return fault(a);
    /* LE took its entries already (take); the Classic owners see the rest. An
     * entry nobody owns is an LE link's that has just ended, for which LE's
     * rules allow a late report. */
    uint8_t classic[4*63];const uint8_t *entries=p+3; /* 63 entries fill an event's 255 parameter bytes */
    if(a->le){
        unsigned kept=0;
        for(unsigned i=0;i<count;++i){
            const uint8_t *e=p+3+4*i;const uint16_t h=le16(e);
            if(SS_STACK_LOAD(bt_acl_le_ops.owns, a->le->owns)(a->le_context,h)==1 ||
               (!handle(a,h) && (!a->synchronous || SS_STACK_LOAD(bt_acl_synchronous_ops.owns, a->synchronous->owns)(a->synchronous_context,h)!=1)))continue;
            for(unsigned j=0;j<4;++j)classic[4*kept+j]=e[j];
            ++kept;
        }
        entries=classic;count=kept;
    }
    /* Validate every handle/count, including duplicates, before changing any
     * packet or credit. Retired handles cannot identify a new generation. */
    for(unsigned i=0;i<count;++i) {
        unsigned h=le16(entries+4*i),c=le16(entries+2+4*i),owned=0;
        struct bt_acl_link *l=handle(a,h);
        if(h>0xeff) return fault(a);
        for(unsigned j=0;j<i;++j) if(le16(entries+4*j)==h) return fault(a);
        if(!l || !live(l->state) || l->lost)continue; /* late report for a retired, closed or lost handle */
        for(unsigned j=0;j<BT_ACL_TX_SLOTS;++j)
            if(a->packets[j].state==BT_ACL_SENT && a->packets[j].link_generation==l->generation) ++owned;
        if(c>owned) return fault(a);
        total+=c;
    }
    if(total>a->capacity-a->credits || (a->synchronous &&
       SS_STACK_LOAD(bt_acl_synchronous_ops.validate_credits, a->synchronous->validate_credits)(a->synchronous_context,entries,count)!=1)) return fault(a);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    unsigned stream_retired=0;
    const uint64_t now=a->hci->transport.now;
#endif
    for(unsigned i=0;i<count;++i) {
        struct bt_acl_link *l=handle(a,le16(entries+4*i));
        if(!l||!live(l->state)||l->lost)continue;
        for(unsigned c=le16(entries+2+4*i);c;--c) {
            struct bt_acl_packet *oldest=0;
            for(unsigned j=0;j<BT_ACL_TX_SLOTS;++j) {
                struct bt_acl_packet *t=&a->packets[j];
                if(t->state==BT_ACL_SENT && t->link_generation==l->generation &&
                   (!oldest || t->serial<oldest->serial)) oldest=t;
            }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
            if(a->diag.stream_active && oldest->length>=64u) {
                diag_record_packet(&a->diag,oldest,now);
                ++stream_retired;
            }
#endif
            oldest->state=BT_ACL_CREDIT_RETIRED;
        }
    }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    if(stream_retired)diag_record_nocp(&a->diag,stream_retired,now);
#endif
    a->credits+=total;
    if(a->synchronous)SS_STACK_LOAD(bt_acl_synchronous_ops.commit_credits, a->synchronous->commit_credits)(a->synchronous_context,entries,count);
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
        if(unconnected(l) && a->admission_closed){l->state=BT_ACL_WAIT_REQUEST;l->deadline=deadline;}
        /* A page from a peer this slot does not await gets no host reply: the
         * peer is not reserved again since its attempt closed, this host is
         * paging it at the same time, or a link it held has not ended here yet,
         * as after the peer restarted. The controller's accept timeout refuses
         * it (Core 5.4 Vol 4 Part E 7.3.14), and that failed completion is
         * released below. */
        if(l->state!=BT_ACL_WAIT_REQUEST || l->deadline<=a->hci->transport.now) return release_record(a,r);
        if(l->deadline>deadline) l->deadline=deadline;
        l->state=a->admission_closed ? BT_ACL_REJECT_QUEUED : BT_ACL_ACCEPT_QUEUED;
        if(a->admission_closed)l->reason=0x0e;
    } else {
        /* With every slot busy, an unknown peer gets no reply: the controller's
         * accept timeout refuses it and its failed completion is released. */
        if(!unused)return release_record(a,r);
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
    const int le=bt_acl_le_take(a,r);
    if(le)return le==1 ? release_record(a,r) : fault(a);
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
    if(informational(event)) {
        if(n!=informational(event)) return fault(a);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        diag_observe_event(a,event,p);
#endif
        return release_record(a,r);
    }
    if(event==0x0b) {
        if(n!=11) return fault(a);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        diag_observe_event(a,event,p);
#endif
        return release_record(a,r);
    }
    /* Completions no worker owns, such as a status acquired before its command
     * was sent, neither change command state nor return credits. */
    if(event==0x0f || event==0x0e) {
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        int diag_handled=diag_command_reply(a,r,event,n,p);
        if(diag_handled) return diag_handled;
#endif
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
             * its successful connection event before Disconnect. An attempt
             * that had already failed is unknown to the controller (0x02). */
            if(event!=0x0e || n!=10 || !equal(p+6,l->peer.address) ||
               (l->status!=0 && l->status!=0x02 && l->status!=0x0b) ||
               (l->cancel_event==2 && l->status!=0x0b))return fault(a);
            l->state=l->cancel_event==2 ? BT_ACL_CONNECTED :
                l->cancel_event==1 || l->status==0x02 ? BT_ACL_CLOSED : BT_ACL_CANCELLING;
        } else if(l->state==BT_ACL_CONNECT_STATUS)
            l->state=l->status ? BT_ACL_CLOSED : BT_ACL_CONNECTING;
        else if(l->state==BT_ACL_ACCEPT_STATUS)
            l->state=l->status ? BT_ACL_CLOSED : BT_ACL_ACCEPTING;
        else if(l->state==BT_ACL_REJECT_STATUS)
            l->state=l->status ? BT_ACL_CLOSED : BT_ACL_REJECTING;
        else if(l->state==BT_ACL_DISCONNECT_STATUS)
            l->state=l->lost ? BT_ACL_CLOSED : l->status ? BT_ACL_CONNECTED : BT_ACL_DISCONNECTING;
        else return fault(a);
        if(l->status && !l->lost && a->admission_closed && (expected==0x0409 || expected==0x040a || expected==0x0406))return fault(a);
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
        /* Connection Accept Timeout Exceeded ends only an incoming request
         * (Core 5.4 Vol 1 Part F 2.16): here the refused page of a peer this
         * host is itself paging, which leaves the outgoing attempt pending. */
        if(p[2]==0x10 && !l->incoming)return release_record(a,r);
        unsigned cancelling=l->state==BT_ACL_CANCEL_STATUS || l->state==BT_ACL_CANCELLING;
        unsigned cancel_wait=l->state==BT_ACL_CANCEL_STATUS;
        if(cancelling){
            if(l->cancel_event || r->serial<=l->acknowledgement ||
               (!cancel_wait && !l->status && !p[2]))return fault(a);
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
        if(p[2]) {l->status=p[2];if(!cancel_wait)l->state=BT_ACL_CLOSED;return release_record(a,r);}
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
        if(event==0x11 && (!l || !live(l->state) || l->lost))return release_record(a,r);
        if(!l || !live(l->state))return fault(a);
        if(event==0x05 && p[2]) {
            if(l->state!=BT_ACL_DISCONNECTING) return fault(a);
            l->status=p[2];l->state=BT_ACL_CONNECTED;
            return a->stopping ? fault(a) : release_record(a,r);
        }
        for(unsigned i=0;i<BT_ACL_TX_SLOTS;++i) {
            struct bt_acl_packet *t=&a->packets[i];
            if(t->link_generation!=l->generation) continue;
            if(t->state==BT_ACL_QUEUED) t->state=BT_ACL_NOT_SENT;
            if(t->state==BT_ACL_SENT) {
                t->uncertain=1;
                if(event==0x05) {t->state=BT_ACL_FLUSHED;++a->credits;}
            }
        }
        /* The peer's disconnection can precede the status of our own Disconnect. The link keeps its command until then.
         * A packet still on its way through the UART is finished, so the framing holds, and retired after that. */
        if(event==0x05) {
            l->reason=p[5];
            if(l->state==BT_ACL_DISCONNECT_STATUS)l->lost=1;
            else l->state=BT_ACL_CLOSED;
        }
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
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        a->packets[a->active_tx].sent_us=a->hci->transport.now;
#endif
        struct bt_acl_packet *t=&a->packets[a->active_tx];
        t->state=BT_ACL_SENT;a->active_tx=BT_ACL_TX_SLOTS;
        for(unsigned i=0;i<a->link_count;++i)
            if(a->links[i].generation==t->link_generation && (a->links[i].state==BT_ACL_CLOSED || a->links[i].lost)) {
                t->uncertain=1;t->state=BT_ACL_FLUSHED;++a->credits;
            }
    }
    bt_acl_le_prepare(a);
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
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
void bt_acl_diag_stream(struct bt_acl *a,unsigned active)
{
    if(!a)return;
    a->diag.stream_active=active ? 1u : 0u;
    if(active)a->diag.nocp_prev_us=0;
}
int bt_acl_diag_poll(struct bt_acl *a,uint64_t generation,uint64_t deadline)
{
    if(!a || !a->hci)return 1;
    struct bt_acl_tx_diag *d=&a->diag;
    if(d->done)return 1;
    struct bt_acl_link *l=link(a,generation);
    if(a->state!=BT_ACL_ACTIVE || a->stopping || !l || l->state!=BT_ACL_CONNECTED){
        if(!d->active_cmd)d->done=1;
        return d->done ? 1 : 0;
    }
    if(d->active_cmd)return 0;
    const uint64_t now=a->hci->transport.now;
    if(d->waiting_event){
        if(now<d->event_deadline && now<deadline)return 0;
        if(d->step==6)d->status_remote_features=0xfeu;
        else if(d->step==7)d->status_remote_ext0=0xfeu;
        else if(d->step==8)d->status_remote_ext1=0xfeu;
        d->waiting_event=0;
        ++d->step;
    }
    const uint8_t *sc=a->hci->identity.supported_commands;
    while(d->step<9){
        uint16_t op=0;uint8_t params[3]={0};size_t n=2;unsigned supported=0;
        params[0]=(uint8_t)l->handle;params[1]=(uint8_t)(l->handle>>8);
        switch(d->step){
        case 0: op=0x1403;supported=(sc[15]&0x10u)!=0;break;
        case 1: op=0x1401;supported=(sc[15]&0x04u)!=0;break;
        case 2: op=0x1405;supported=(sc[15]&0x20u)!=0;break;
        case 3: op=0x0c2d;params[2]=0;n=3;supported=(sc[10]&0x04u)!=0;break;
        case 4: op=0x0c2d;params[2]=1;n=3;supported=(sc[10]&0x04u)!=0;break;
        case 5: op=0x0809;supported=(sc[4]&0x80u)!=0;break;
        case 6: op=0x041b;supported=(sc[2]&0x20u)!=0 && d->status_remote_features!=0;break;
        case 7: op=0x041c;params[2]=0;n=3;supported=(sc[2]&0x40u)!=0;break;
        case 8: op=0x041c;params[2]=1;n=3;
            supported=(sc[2]&0x40u)!=0 && d->status_remote_ext0==0 && d->remote_ext_max_page>=1;break;
        default: break;
        }
        if(!supported){++d->step;continue;}
        if(now>=deadline){d->done=1;return 1;}
        if(a->active_tx<BT_ACL_TX_SLOTS || a->command_link<a->link_count ||
           a->hci->command!=BT_HCI_IDLE || !a->hci->credits || a->hci->security_ack_pending)
            return 0;
        uint64_t bound=a733_deadline_after_saturating(now,a->hci->command_timeout_us);
        if(bound>deadline)bound=deadline;
        if(bound<=now){d->done=1;return 1;}
        const int accepted=bt_hci_request(a->hci,op,params,n,bound);
        if(accepted==1){d->active_cmd=1;d->cmd_opcode=op;d->cmd_tag=a->hci->command_tag;return 0;}
        if(accepted==0)return 0;
        d->done=1;return 1;
    }
    d->done=1;
    return 1;
}
#endif
