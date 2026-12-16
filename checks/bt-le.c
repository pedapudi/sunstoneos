/* The LE links (drivers/bluetooth/bt_le.c) over the UART-composed H4 transport and HCI worker of checks/bt-hci.c, whose
 * fixture and wire helpers it reuses (the HCI cases are compiled but not called here); the GATT client
 * (drivers/bluetooth/bt_gatt.c) on its own; and the host's scan duplicate filter (drivers/bluetooth/bt_unique.c). */
#define main bt_hci_cases_main
#include "bt-hci.c"
#undef main
#include "bt_le.h"
#include "bt_gatt.h"
#include "bt_gatts.h"
#include "bt_unique.h"
#include "bt-le-ref.h"
#include "bt_acl.h"

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
static uint64_t clock_ticks, last_acl_received_ticks;
static unsigned cpu_generation;

uint64_t bt_measure_ticks(void) { return ++clock_ticks; }
unsigned ss_account_core0_generation(void) { return cpu_generation; }

static void measures(void)
{
    struct ss_bluetooth_measurement before, after;
    assert(bt_measure_snapshot(&before));
    assert(before.core == 0 && before.baud == 3125000u &&
           before.hci_events && before.acl_packets && before.acl_payload_bytes && before.rx_bytes && before.tx_bytes);
    const unsigned path = SS_BT_MEASURE_HCI_ACL;
    const struct bt_measure_start clean = bt_measure_begin();
    bt_measure_record(clean, HCI_ACLDATA_PKT, sizeof(struct hci_acl_hdr) + 6, 0);
    const struct bt_measure_start interrupted = bt_measure_begin();
    cpu_generation += 2;
    bt_measure_record(interrupted, HCI_ACLDATA_PKT, sizeof(struct hci_acl_hdr) + 9, 0);
    bt_measure_interrupt();
    assert(bt_measure_snapshot(&after));
    assert(after.uart_interrupts == before.uart_interrupts + 1u);
    assert(after.acl_packets == before.acl_packets + 2u && after.acl_payload_bytes == before.acl_payload_bytes + 15u);
    assert(after.path[path].count == before.path[path].count + 2u &&
           after.path[path].interrupted == before.path[path].interrupted + 1u &&
           after.path[path].cpu_ticks == before.path[path].cpu_ticks + 1u);
    puts("Bluetooth measurement: clean samples counted, interrupted time excluded, ACL payload bytes matched.");
}
#endif

/* Number Of Completed Packets (Core 5.4 Vol 4 Part E 7.7.19). */
#define EV_COMPLETED_PACKETS 0x13u
/* Two links with an ATT_MTU of 247: each receive store holds 7 PDUs of 251 bytes, six of them kept for the bounded kinds. */
#define MTU 247u
#define LINKS 2u
#define STRIDE ((sizeof(struct bt_le_link) + BT_LE_LINK_BUFFERS(LINKS, MTU) + 15u) & ~(size_t)15u)
static _Alignas(16) uint8_t storage[LINKS][STRIDE];

/* ACL data from the controller: the 12-bit handle with its flags, then the payload. */
static void acl_in(struct fixture *f,unsigned handle_flags,const void *p,unsigned n)
{
    const uint8_t header[5]={HCI_ACLDATA_PKT,(uint8_t)handle_flags,(uint8_t)(handle_flags>>8),(uint8_t)n,(uint8_t)(n>>8)};
    bytes(f,header,5);bytes(f,p,n);
}
/* Every retained record to the links, which must take each one. */
static void route(struct fixture *f,struct bt_le *le)
{
    step(f,64);step(f,64);
    for(const struct bt_h4_record *r;(r=bt_hci_next(&f->hci));){
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        if(r->type==HCI_ACLDATA_PKT){
            assert(r->received_ticks>last_acl_received_ticks);
            last_acl_received_ticks=r->received_ticks;
        }
#endif
        assert(bt_le_record(le,r)==1);assert(bt_hci_release(&f->hci,r->serial)==1);step(f,64);
    }
}
/* The next transmission: advance, then the bytes that reach the UART; returns where they start. */
static size_t sent(struct fixture *f,struct bt_le *le)
{
    const size_t before=f->tn;
    assert(bt_le_advance(le,f->now)==1);step(f,64);step(f,64);
    assert(bt_le_advance(le,f->now)==1);
    return before;
}
static void command_at(const struct fixture *f,size_t at,unsigned opcode,const void *params,unsigned n)
{
    const uint8_t head[4]={HCI_COMMAND_PKT,(uint8_t)opcode,(uint8_t)(opcode>>8),(uint8_t)n};
    assert(f->tn==at+4+n && !memcmp(f->tx+at,head,4) && (!n || !memcmp(f->tx+at+4,params,n)));
}
static void complete(struct fixture *f,unsigned opcode,const void *ret,unsigned n)
{
    uint8_t p[16]={1,(uint8_t)opcode,(uint8_t)(opcode>>8)};memcpy(p+3,ret,n);
    event(f,HCI_EV_CMD_COMPLETE,p,3+n);
}
/* Setup: LE Read Buffer Size (27-byte packets, 3 of them), then the LE event mask with Remote Connection Parameter
 * Request. No host flow control: this controller refuses Host Buffer Size. */
static void setup_storage(struct fixture *f, struct bt_le *le, unsigned security, void *records, unsigned count)
{
    init(f);initialize_all(f);
    f->hci.identity.supported_commands[25]&=~4u; /* Pre-feature-read fixture. */
    assert(bt_le_init(le,&f->hci,500,records,STRIDE,count,MTU)==1 && f->hci.le_owner==le && le->state==BT_LE_SETUP);
    le->security=security;
    size_t at=sent(f,le);command_at(f,at,0x2002,0,0);
    const uint8_t buffers[4]={0,27,0,3};complete(f,0x2002,buffers,4);route(f,le);
    assert(le->acl_length==27 && le->acl_capacity==3);
    const uint8_t ok=0;
    at=sent(f,le);const uint8_t mask[8]={security?0xbfu:0x3fu,(uint8_t)security};
    command_at(f,at,0x2001,mask,8);complete(f,0x2001,&ok,1);route(f,le);
    assert(le->state==BT_LE_IDLE && bt_le_link(le,0)->rx_capacity==7*251);
}
static void setup_mode(struct fixture *f,struct bt_le *le,unsigned security)
{
    setup_storage(f, le, security, storage, LINKS);
}
static void setup(struct fixture *f,struct bt_le *le){setup_mode(f,le,0);}
/* A setup command the controller refuses ends the session with a fault that names the command and its status. */
static void setup_refused(void)
{
    static struct fixture f;static struct bt_le le;
    init(&f);initialize_all(&f);
    f.hci.identity.supported_commands[25]&=~4u;
    assert(bt_le_init(&le,&f.hci,500,storage,STRIDE,LINKS,MTU)==1);
    sent(&f,&le);
    const uint8_t buffers[4]={0,27,0,3};complete(&f,0x2002,buffers,4);route(&f,&le);
    sent(&f,&le);
    const uint8_t invalid=0x12;complete(&f,0x2001,&invalid,1);step(&f,64);step(&f,64);
    const struct bt_h4_record *r=bt_hci_next(&f.hci);
    assert(r && bt_le_record(&le,r)==-2 && bt_hci_release(&f.hci,r->serial)==1);
    assert(le.state==BT_LE_FAULT && le.fault_detail==(0x2001u<<16|0x0eu<<8|0x12u));
}
static const uint8_t peer[6]={1,2,3,4,5,0xc6};
/* Link i to the peer as handle, with Linux's parameters. */
static void connect(struct fixture *f,struct bt_le *le,unsigned i,unsigned handle)
{
    const struct bt_le_params q={0x18,0x28,0,0x2a};
    assert(bt_le_connect(le,i,1,peer,&q,f->now+100000)==1);
    size_t at=sent(f,le);
    assert(f->tn==at+29 && f->tx[at+1]==0x0d && f->tx[at+2]==0x20 && f->tx[at+3]==25);
    const uint8_t *p=f->tx+at+4;
    assert(p[0]==0x60 && p[2]==0x60 && !p[4] && p[5]==1 && !memcmp(p+6,peer,6) && !p[12]);
    assert(p[13]==0x18 && p[15]==0x28 && !p[17] && p[19]==0x2a);
    cs(f,0x200d,1,0);route(f,le);
    uint8_t done[19]={1,0,(uint8_t)handle,(uint8_t)(handle>>8),0,1};memcpy(done+6,peer,6);done[12]=0x28;done[16]=0x2a;
    event(f,0x3e,done,19);route(f,le);
    const struct bt_le_link *l=bt_le_link(le,i);
    assert(l->state==BT_LE_CONNECTED && l->handle==handle && l->current.interval_min==0x28 && l->current.supervision==0x2a);
}
static void le_meta(struct fixture *f,unsigned subevent,const void *data,unsigned n)
{
    uint8_t p[13]={(uint8_t)subevent};
    assert(n<sizeof(p));memcpy(p+1,data,n);
    event(f,0x3e,p,n+1);
}
static void transport_setup(struct fixture *f,struct bt_le *le)
{
    init(f);initialize_all(f);
    uint8_t *commands=f->hci.identity.supported_commands;
    commands[25]|=0x04u;commands[27]|=0x20u;commands[33]|=0x40u;commands[35]|=0x48u;
    assert(bt_le_init(le,&f->hci,500,storage,STRIDE,LINKS,MTU)==1);
    size_t at=sent(f,le);command_at(f,at,0x2002,0,0);
    const uint8_t buffers[4]={0,251,0,14};complete(f,0x2002,buffers,4);route(f,le);
    at=sent(f,le);command_at(f,at,BT_HCI_OP_LE_READ_LOCAL_FEATURES,0,0);
    const struct bt_hci_rp_le_read_local_features features={.features={0x28,1}};
    complete(f,BT_HCI_OP_LE_READ_LOCAL_FEATURES,&features,sizeof(features));route(f,le);
    at=sent(f,le);command_at(f,at,BT_HCI_OP_LE_READ_MAX_DATA_LEN,0,0);
    const struct bt_hci_rp_le_read_max_data_len maximum={0,251,2120,251,17040};
    complete(f,BT_HCI_OP_LE_READ_MAX_DATA_LEN,&maximum,sizeof(maximum));route(f,le);
    at=sent(f,le);
    const uint8_t mask[8]={0x7f,0x08};command_at(f,at,0x2001,mask,8);
    const uint8_t ok=0;complete(f,0x2001,&ok,1);route(f,le);
    assert(le->state==BT_LE_IDLE&&le->acl_capacity==14);
}
static void read_peer_features(struct fixture *f,struct bt_le *le,unsigned handle,uint8_t dle,uint8_t phy)
{
    const struct bt_hci_cp_le_read_remote_features read={.handle=(uint16_t)handle};
    const size_t at=sent(f,le);command_at(f,at,BT_HCI_OP_LE_READ_REMOTE_FEATURES,&read,sizeof(read));
    cs(f,BT_HCI_OP_LE_READ_REMOTE_FEATURES,1,0);route(f,le);
    const struct bt_hci_evt_le_remote_feat_complete features={.handle=(uint16_t)handle,.features={dle,phy}};
    le_meta(f,BT_HCI_EVT_LE_REMOTE_FEAT_COMPLETE,&features,sizeof(features));route(f,le);
}
static void request_phy(struct fixture *f,struct bt_le *le,unsigned handle,unsigned status)
{
    const struct bt_hci_cp_le_set_phy phy={.handle=(uint16_t)handle,.tx_phys=BT_HCI_LE_PHY_PREFER_2M,
                                         .rx_phys=BT_HCI_LE_PHY_PREFER_2M};
    const size_t at=sent(f,le);command_at(f,at,BT_HCI_OP_LE_SET_PHY,&phy,sizeof(phy));
    cs(f,BT_HCI_OP_LE_SET_PHY,1,status);route(f,le);
}
static void request_length(struct fixture *f,struct bt_le *le,unsigned handle,unsigned status)
{
    const struct bt_hci_cp_le_set_data_len length={(uint16_t)handle,251,2120};
    const size_t at=sent(f,le);command_at(f,at,BT_HCI_OP_LE_SET_DATA_LEN,&length,sizeof(length));
    const struct bt_hci_rp_le_set_data_len accepted={(uint8_t)status,(uint16_t)handle};
    complete(f,BT_HCI_OP_LE_SET_DATA_LEN,&accepted,sizeof(accepted));route(f,le);
}
static void transport_properties(void)
{
    static struct fixture f;struct bt_le le;
    transport_setup(&f,&le);connect(&f,&le,0,0x40);
    const struct ss_ble_transport *first=&bt_le_link(&le,0)->transport;
    assert(first->tx_phy==BT_HCI_LE_PHY_1M&&first->length.tx_octets==27&&first->maximum.tx_octets==251);
    read_peer_features(&f,&le,0x40,0x20,1);
    assert(first->peer_features==(SS_BLE_DATA_LENGTH|SS_BLE_PHY_2M));
    request_phy(&f,&le,0x40,0);
    const size_t idle=sent(&f,&le);
    assert(f.tn==idle&&first->phy_status==SS_BLE_TRANSPORT_PENDING);
    const struct bt_hci_evt_le_phy_update_complete phy={0,0x40,BT_HCI_LE_PHY_2M,BT_HCI_LE_PHY_2M};
    le_meta(&f,BT_HCI_EVT_LE_PHY_UPDATE_COMPLETE,&phy,sizeof(phy));route(&f,&le);
    request_length(&f,&le,0x40,0);
    assert(!first->length_status&&first->length.tx_octets==27&&first->tx_phy==BT_HCI_LE_PHY_2M);
    const struct bt_hci_evt_le_data_len_change length={0x40,251,1064,185,800};
    le_meta(&f,BT_HCI_EVT_LE_DATA_LEN_CHANGE,&length,sizeof(length));route(&f,&le);
    assert(first->length.tx_octets==251&&first->length.rx_octets==185&&first->length.rx_us==800);

    connect(&f,&le,1,0x41);read_peer_features(&f,&le,0x41,0,0);
    const struct ss_ble_transport *second=&bt_le_link(&le,1)->transport;
    assert(second->phy_status==SS_BLE_TRANSPORT_UNAVAILABLE&&second->length_status==SS_BLE_TRANSPORT_UNAVAILABLE);
    assert(second->tx_phy==BT_HCI_LE_PHY_1M&&second->length.tx_octets==27&&first->length.tx_octets==251);
    assert(f.tn==sent(&f,&le));

    transport_setup(&f,&le);connect(&f,&le,0,0x42);read_peer_features(&f,&le,0x42,0x20,1);
    request_phy(&f,&le,0x42,0x1a);request_length(&f,&le,0x42,0x11);
    assert(first->phy_status==0x1a&&first->length_status==0x11);
    assert(bt_le_link(&le,0)->state==BT_LE_CONNECTED&&first->tx_phy==BT_HCI_LE_PHY_1M&&first->length.tx_octets==27);

    transport_setup(&f,&le);connect(&f,&le,0,0x43);read_peer_features(&f,&le,0x43,0x20,1);
    request_phy(&f,&le,0x43,0);
    const uint64_t expires=bt_le_next_deadline(&le,UINT64_MAX);
    assert(expires==f.now+40000000u);
    assert(bt_le_advance(&le,expires)==1);request_length(&f,&le,0x43,0);
    assert(first->phy_status==SS_BLE_TRANSPORT_TIMEOUT&&bt_le_link(&le,0)->state==BT_LE_CONNECTED);
    puts("LE transport: optional PHY and data length, independent links, fallback and procedure deadline.");
}
static void exact_interval(void)
{
    struct fixture f;struct bt_le le;setup(&f,&le);connect(&f,&le,0,0x40);
    struct bt_le_link *l=bt_le_link(&le,0);
    const struct bt_le_params desired={6,6,0,0x2a};
    assert(l->connected.interval_min==0x28&&l->timing_generation==0);

    /* A Linux peripheral's 30–50 ms proposal is refused before the DUT
     * starts its explicit update. The L2CAP result does not change the link. */
    const uint8_t peer_request[16]={12,0,5,0,0x12,7,8,0,0x18,0,0x28,0,0,0,0x2a,0};
    acl_in(&f,0x2040,peer_request,sizeof(peer_request));route(&f,&le);
    assert(bt_le_update_params(&le,0,&desired,f.now+1000)==0);
    assert(bt_le_param_reply(&le,0,0,NULL)==1);
    const size_t rejection=sent(&f,&le);
    const uint8_t refused[]={HCI_ACLDATA_PKT,0x40,0,10,0,6,0,5,0,0x13,7,2,0,1,0};
    assert(f.tn==rejection+sizeof(refused)&&!memcmp(f.tx+rejection,refused,sizeof(refused)));
    assert(l->current.interval_min==0x28);

    const struct hci_cp_le_conn_update wire={.handle=0x40,.conn_interval_min=6,.conn_interval_max=6,
                                             .supervision_timeout=0x2a};
    assert(bt_le_update_params(&le,0,&desired,f.now+1000)==1);
    command_at(&f,sent(&f,&le),BT_HCI_OP_LE_CONN_UPDATE,&wire,sizeof(wire));
    cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,0);route(&f,&le);
    assert(l->update==BT_LE_UPDATE_WAIT&&l->current.interval_min==0x28);
    assert(bt_le_update_params(&le,0,&desired,f.now+1000)==0);
    struct bt_hci_evt_le_conn_update_complete applied={.handle=0x40,.interval=6,.supv_timeout=0x2a};
    le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
    assert(l->update==BT_LE_UPDATE_DONE&&!l->update_status&&!l->update_command_status);
    assert(l->update_result.interval_min==6&&l->update_generation==1&&l->timing_generation==1);

    /* A return to the same interval cannot hide a change during a stream. */
    applied.interval=11;
    le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
    applied.interval=6;
    le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
    assert(l->current.interval_min==6&&l->update_generation==1&&l->timing_generation==3);

    l->update=BT_LE_UPDATE_IDLE;
    assert(bt_le_update_params(&le,0,&desired,f.now+1000)==1);
    (void)sent(&f,&le);cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,0x0c);route(&f,&le);
    assert(l->update==BT_LE_UPDATE_DONE&&l->update_status==0x0c&&l->update_command_status==0x0c);
    l->update=BT_LE_UPDATE_IDLE;
    assert(bt_le_update_params(&le,0,&desired,f.now+1000)==1);
    (void)sent(&f,&le);cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,0);route(&f,&le);
    applied.status=0x3b;
    le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
    assert(l->update==BT_LE_UPDATE_DONE&&l->update_status==0x3b&&!l->update_command_status);
    l->update=BT_LE_UPDATE_IDLE;
    const uint64_t deadline=f.now+1000;
    assert(bt_le_update_params(&le,0,&desired,deadline)==1);
    assert(bt_le_next_deadline(&le,UINT64_MAX)==deadline);
    (void)sent(&f,&le);cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,0);route(&f,&le);
    assert(bt_le_next_deadline(&le,UINT64_MAX)==deadline);
    f.now=deadline;
    const uint8_t disconnect[3]={0x40,0,0x13};
    command_at(&f,sent(&f,&le),0x0406,disconnect,sizeof(disconnect));
    assert(l->update==BT_LE_UPDATE_DONE&&l->update_status==SS_BLE_PARAM_UPDATE_TIMEOUT&&!l->update_command_status);
    assert(l->state==BT_LE_DISCONNECTING&&bt_le_update_params(&le,0,&desired,f.now+1000)==-1);
    /* The late old event can still report what the link used. It cannot replace the timeout or complete a retry. */
    applied.status=0;applied.interval=7;
    le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
    assert(l->current.interval_min==7&&l->update_result.interval_min==6&&l->update_status==SS_BLE_PARAM_UPDATE_TIMEOUT);
    cs(&f,0x0406,1,0);route(&f,&le);
    const uint8_t gone[4]={0,0x40,0,0x16};event(&f,HCI_EV_DISCONN_COMPLETE,gone,4);route(&f,&le);
    bt_le_link_free(&le,0);connect(&f,&le,0,0x40);
    assert(bt_le_update_params(&le,0,&desired,f.now+1000)==1);
    (void)sent(&f,&le);cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,0);route(&f,&le);
    applied.interval=6;
    le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
    assert(l->update==BT_LE_UPDATE_DONE&&!l->update_status&&l->update_result.interval_min==6);

    /* An expired queued operation never leaves HCI and does not have to close the link. */
    l->update=BT_LE_UPDATE_IDLE;
    assert(bt_le_update_params(&le,0,&desired,f.now)==1);
    assert(f.tn==sent(&f,&le));
    assert(l->state==BT_LE_CONNECTED&&l->update==BT_LE_UPDATE_DONE&&
           l->update_status==SS_BLE_PARAM_UPDATE_TIMEOUT&&l->update_command_status==0xff);
    puts("LE interval: peer refusal, explicit central command, transient changes, caller deadline and handle retirement.");
}

static void update_acknowledgements(void)
{
    struct fixture f;struct bt_le le;
    const struct bt_le_params desired={6,6,0,0x2a};
    const uint8_t peer_request[11]={0x06,0x40,0,6,0,6,0,0,0,0x2a,0};
    const uint8_t reply[3]={0,0x40,0};
    const uint8_t wrong_handle[3]={0,0x41,0};

    for(unsigned mode=0;mode<3;++mode){
        setup(&f,&le);connect(&f,&le,0,0x40);
        const unsigned opcode=mode==0?BT_HCI_OP_LE_CONN_UPDATE:BT_HCI_OP_LE_CONN_PARAM_REQ_REPLY;
        if(mode==0)assert(bt_le_update_params(&le,0,&desired,f.now+1000)==1);
        else{
            event(&f,0x3e,peer_request,sizeof(peer_request));route(&f,&le);
            assert(bt_le_param_reply(&le,0,1,0)==1);
        }
        (void)sent(&f,&le);
        if(mode==0){
            const uint8_t disallowed=0x0c;
            complete(&f,opcode,&disallowed,1);
        }
        if(mode==1){
            cs(&f,opcode,1,0);
            assert(bt_hci_step(&f.hci,64,10000)==-1&&f.hci.state==BT_HCI_FAULT);
            continue;
        }
        if(mode==2)complete(&f,opcode,wrong_handle,sizeof(wrong_handle));
        step(&f,64);step(&f,64);
        const struct bt_h4_record *r=bt_hci_next(&f.hci);
        assert(r&&bt_le_record(&le,r)==-2&&le.state==BT_LE_FAULT);
        assert(le.fault_detail==((opcode<<16)|(HCI_EV_CMD_COMPLETE<<8)|(mode==0?0x0cu:0)));
        assert(bt_hci_release(&f.hci,r->serial)==1);
    }

    setup(&f,&le);connect(&f,&le,0,0x40);
    event(&f,0x3e,peer_request,sizeof(peer_request));route(&f,&le);
    assert(bt_le_param_reply(&le,0,1,0)==1);
    (void)sent(&f,&le);complete(&f,BT_HCI_OP_LE_CONN_PARAM_REQ_REPLY,reply,sizeof(reply));route(&f,&le);
    const uint64_t deadline=bt_le_next_deadline(&le,UINT64_MAX);
    assert(deadline==f.now+40000000u);
    const uint8_t disconnect[3]={0x40,0,0x13};
    const size_t close_at=f.tn;
    assert(bt_le_advance(&le,deadline)==1);
    step(&f,64);step(&f,64);
    command_at(&f,close_at,0x0406,disconnect,sizeof(disconnect));
    assert(bt_le_link(&le,0)->state==BT_LE_DISCONNECTING);
    struct bt_hci_evt_le_conn_update_complete late={.status=0x22,.handle=0x40};
    le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&late,sizeof(late));route(&f,&le);
    assert(bt_le_update_params(&le,0,&desired,f.now+1000)==-1);
    puts("LE interval: command reply type and handle checks, late peer update on a retiring link.");
}
static void declared_multiple_links(void)
{
    static struct fixture f;
    struct bt_le le;
    enum { DECLARED = 6, ACCEPTED = DECLARED - 1 };
    static _Alignas(16) uint8_t records[DECLARED][STRIDE];
    setup_storage(&f, &le, 0, records, DECLARED);

    /* Packet credits limit in-flight packets. The controller separately
     * accepts links and can refuse a later Create Connection with 0x09. */
    for (unsigned link = 0; link < ACCEPTED; ++link)
        connect(&f, &le, link, 0x40 + link);
    const struct bt_le_params params = {0x18, 0x28, 0, 0x2a};
    assert(bt_le_connect(&le, ACCEPTED, 1, peer, &params, f.now + 100000) == 1);
    (void)sent(&f, &le);
    cs(&f, 0x200d, 1, 0x09);
    route(&f, &le);
    assert(bt_le_link(&le, ACCEPTED)->state == BT_LE_CLOSED && bt_le_link(&le, ACCEPTED)->status == 0x09);
    for (unsigned link = 0; link < ACCEPTED; ++link)
        assert(bt_le_link(&le, link)->state == BT_LE_CONNECTED);
    assert(le.acl_capacity == 3 && le.acl_credits == 3);
    puts("LE connection storage: five links share three packet credits; controller refusal leaves them open.");
}

/* Whether the bytes since from contain p. */
static int contains(const struct fixture *f,size_t from,const void *p,size_t n)
{
    for(size_t at=from;at+n<=f->tn;++at)if(!memcmp(f->tx+at,p,n))return 1;
    return 0;
}
/* Without host flow control every packet is taken at once. */
static void receive_store(void)
{
    struct fixture f;struct bt_le le;setup(&f,&le);connect(&f,&le,0,0x40);
    struct bt_le_link *l=bt_le_link(&le,0);
    /* A 247-byte ATT response in 27-byte fragments is reassembled. */
    uint8_t pdu[251]={247,0,4,0,0x0b};
    for(unsigned i=5;i<251;++i)pdu[i]=(uint8_t)i;
    acl_in(&f,0x2040,pdu,27);
    for(unsigned at=27;at<251;at+=27)acl_in(&f,0x1040,pdu+at,at+27<=251?27:251-at);
    route(&f,&le);
    size_t n=0;const uint8_t *att=bt_le_receive(&le,0,&n);
    assert(att && n==247 && att[0]==0x0b && att[246]==250 && l->frames_in==1);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    assert(bt_le_receive_ticks(&le,0)==last_acl_received_ticks);
#endif
    bt_le_receive_release(&le,0);assert(!l->rx_used);
    /* Notifications the upper layer does not take enter while the store keeps 6 x 251 bytes for the bounded kinds:
     * ten of 24 bytes (1757 - 10 x 24 = 1517 < 1530), then the next is dropped and counted. */
    const uint8_t note[24]={20,0,4,0,0x1b,0x21,0};
    const unsigned used=10u*(sizeof(note)+BT_LE_RX_TIMESTAMP_BYTES);
    for(unsigned k=0;k<11;++k){acl_in(&f,0x2040,note,24);route(&f,&le);}
    assert(l->overflow==1 && l->rx_used==used && l->frames_in==11 && !l->dropped);
    /* A long notification is refused at its first packet and the rest of its packets are skipped. */
    uint8_t long_note[251]={247,0,4,0,0x1b,0x21,0};
    acl_in(&f,0x2040,long_note,27);
    for(unsigned at=27;at<251;at+=27)acl_in(&f,0x1040,long_note+at,at+27<=251?27:251-at);
    route(&f,&le);
    assert(l->overflow==2 && !l->skip && l->rx_used==used && !l->dropped);
    /* A first packet with only the L2CAP header waits for the opcode: a notification is then refused, a response
     * kept. */
    acl_in(&f,0x2040,note,4);route(&f,&le);assert(l->undecided && l->rx_used==used+4u);
    acl_in(&f,0x1040,note+4,20);route(&f,&le);assert(l->overflow==3 && l->rx_used==used && !l->undecided);
    const uint8_t response[9]={5,0,4,0,0x0b,1,2,3,4};
    acl_in(&f,0x2040,response,4);acl_in(&f,0x1040,response+4,5);route(&f,&le);
    assert(l->frames_in==12 && l->rx_used==used+sizeof(response)+BT_LE_RX_TIMESTAMP_BYTES);
    /* Bounded kinds keep their room: an indication and a full-size response enter beside the notifications. */
    const uint8_t indication[8]={4,0,4,0,0x1d,0x21,0,9};acl_in(&f,0x2040,indication,8);
    acl_in(&f,0x2040,pdu,27);
    for(unsigned at=27;at<251;at+=27)acl_in(&f,0x1040,pdu+at,at+27<=251?27:251-at);
    route(&f,&le);
    assert(l->frames_in==14 && l->overflow==3 && !l->dropped);
    /* Taking the PDUs frees the store, and notifications enter again. */
    unsigned taken=0;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    uint64_t last_ticks=0;
#endif
    while(bt_le_receive(&le,0,&n)){
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        const uint64_t ticks=bt_le_receive_ticks(&le,0);
        assert(ticks>last_ticks);
        last_ticks=ticks;
#endif
        bt_le_receive_release(&le,0);++taken;
    }
    assert(taken==13 && !l->rx_used); /* ten notifications, two responses and the indication */
    acl_in(&f,0x2040,note,24);route(&f,&le);assert(l->frames_in==15 && l->overflow==3);
    while(bt_le_receive(&le,0,&n))bt_le_receive_release(&le,0);
    /* A fragment that does not continue a PDU, and a PDU longer than the ATT_MTU allows, are dropped; the long PDU's
     * continuation is skipped. */
    acl_in(&f,0x1040,note,24);
    uint8_t large[27]={250,0,4,0};acl_in(&f,0x2040,large,27);acl_in(&f,0x1040,large,27);route(&f,&le);
    assert(l->dropped==2 && !l->rx_used && l->skip==250-23-27);
    puts("LE receive store: fragments reassembled, notifications dropped and counted once the bounded room is "
         "reached, bounded kinds always kept, header-only fragments decided by their opcode.");
}
static void link_cases(void)
{
    struct fixture f;struct bt_le le;setup(&f,&le);connect(&f,&le,0,0x40);
    struct bt_le_link *l=bt_le_link(&le,0);
    /* A frame longer than the controller's packets leaves in fragments: PB 0b00, then 0b01, one credit each. */
    uint8_t payload[100];for(unsigned i=0;i<100;++i)payload[i]=(uint8_t)i;
    assert(bt_le_send(&le,0,BT_LE_CID_ATT,0,payload,100)==1 && bt_le_send(&le,0,BT_LE_CID_ATT,0,payload,1)==0);
    size_t at=sent(&f,&le);
    const uint8_t first[9]={HCI_ACLDATA_PKT,0x40,0x00,27,0,100,0,4,0};
    assert(f.tn==at+32 && !memcmp(f.tx+at,first,9) && !memcmp(f.tx+at+9,payload,23));
    at=sent(&f,&le);assert(f.tn==at+32 && f.tx[at+2]==0x10 && !memcmp(f.tx+at+5,payload+23,27));
    at=sent(&f,&le);assert(f.tn==at+32 && f.tx[at+2]==0x10);
    assert(le.acl_credits==0 && l->unacked==3);
    at=sent(&f,&le);assert(f.tn==at); /* no credit */
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    assert(le.credit_stalls==1 && le.nocp_events==0 && le.nocp_packets==0);
#endif
    const uint8_t back[5]={1,0x40,0,3,0};event(&f,EV_COMPLETED_PACKETS,back,5);route(&f,&le);
    assert(le.acl_credits==3 && !l->unacked);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    assert(le.credit_stalls==1 && le.nocp_events==1 && le.nocp_packets==3);
#endif
    at=sent(&f,&le);assert(f.tn==at+28 && f.tx[at+2]==0x10 && f.tx[at+3]==23 && !memcmp(f.tx+at+5,payload+77,23));
    sent(&f,&le);assert(l->frames_out==1 && !l->large_used);
    /* The link layer's parameter request is accepted with the peer's values. */
    const uint8_t request[11]={0x06,0x40,0,0x10,0,0x20,0,0,0,0x2c,0x01};event(&f,0x3e,request,11);route(&f,&le);
    assert(l->request==BT_LE_REQUEST_LL && l->request_params.supervision==300);
    assert(bt_le_param_reply(&le,0,1,0)==1 && l->request==BT_LE_REQUEST_NONE);
    at=sent(&f,&le);
    const uint8_t reply[14]={0x40,0,0x10,0,0x20,0,0,0,0x2c,0x01,0,0,0,0};command_at(&f,at,0x2020,reply,14);
    const uint8_t replied[3]={0,0x40,0};complete(&f,0x2020,replied,3);route(&f,&le);
    const uint8_t updated[10]={0x03,0,0x40,0,0x20,0,0,0,0x2c,0x01};event(&f,0x3e,updated,10);route(&f,&le);
    assert(l->current.interval_min==0x20 && l->current.supervision==300 && l->timing_generation==1 && l->params_changed &&
           l->connected.supervision==0x2a);
    /* A signalling update request: the response, then the central's LE Connection Update. */
    const uint8_t update[16]={12,0,5,0,0x12,7,8,0,0x18,0,0x28,0,0,0,0x2a,0};acl_in(&f,0x2040,update,16);route(&f,&le);
    assert(l->request==BT_LE_REQUEST_L2CAP && l->request_id==7);
    /* Before the application answers, the peripheral's link layer asks too: the first request is refused for it. */
    at=f.tn;event(&f,0x3e,request,11);route(&f,&le);
    assert(le.state!=BT_LE_FAULT && l->request==BT_LE_REQUEST_LL && l->request_params.interval_min==0x10);
    sent(&f,&le);
    const uint8_t superseded[15]={HCI_ACLDATA_PKT,0x40,0,10,0,6,0,5,0,0x13,7,2,0,1,0};
    assert(contains(&f,at,superseded,15) && l->signal_replies==1);
    assert(bt_le_param_reply(&le,0,0,0)==1);
    at=sent(&f,&le);const uint8_t refusal[3]={0x40,0,0x3b};command_at(&f,at,0x2021,refusal,3);
    complete(&f,0x2021,replied,3);route(&f,&le);
    const uint8_t settled[5]={1,0x40,0,1,0};event(&f,EV_COMPLETED_PACKETS,settled,5);route(&f,&le);
    l->signal_replies=0;
    acl_in(&f,0x2040,update,16);route(&f,&le);
    assert(l->request==BT_LE_REQUEST_L2CAP && l->request_id==7);
    assert(bt_le_param_reply(&le,0,1,0)==1);
    at=sent(&f,&le);
    const uint8_t conn_update[14]={0x40,0,0x18,0,0x28,0,0,0,0x2a,0,0,0,0,0};
    assert(!memcmp(f.tx+at,(const uint8_t[]){HCI_COMMAND_PKT,0x13,0x20,14},4) && !memcmp(f.tx+at+4,conn_update,14));
    cs(&f,0x2013,1,0);route(&f,&le);sent(&f,&le);
    const uint8_t accepted[15]={HCI_ACLDATA_PKT,0x40,0,10,0,6,0,5,0,0x13,7,2,0,0,0};
    assert(contains(&f,at,accepted,15) && l->signal_replies==1);
    /* A Security Request is answered with Pairing Not Supported. */
    at=f.tn;
    const uint8_t security[6]={2,0,6,0,0x0b,0x01};acl_in(&f,0x2040,security,6);route(&f,&le);sent(&f,&le);sent(&f,&le);
    const uint8_t failed[11]={HCI_ACLDATA_PKT,0x40,0,6,0,2,0,6,0,0x05,0x05};
    assert(contains(&f,at,failed,11) && l->smp_replies==1 && l->tx_head==l->tx_tail);
    /* Disconnect with reason 0x13; Disconnection Complete closes the link and gives back its unacknowledged credits. */
    assert(bt_le_send(&le,0,BT_LE_CID_ATT,0,payload,10)==1);sent(&f,&le);
    assert(le.acl_credits<3 && l->unacked);
    assert(bt_le_disconnect(&le,0)==1);
    at=sent(&f,&le);
    const uint8_t disconnect[3]={0x40,0,0x13};command_at(&f,at,0x0406,disconnect,3);
    cs(&f,0x0406,1,0);route(&f,&le);
    const uint8_t gone[4]={0,0x40,0,0x16};event(&f,HCI_EV_DISCONN_COMPLETE,gone,4);route(&f,&le);
    assert(l->state==BT_LE_CLOSED && l->reason==0x16 && le.acl_credits==3 && !l->unacked);
    bt_le_link_free(&le,0);assert(l->state==BT_LE_FREE);
    /* An attempt past its deadline is cancelled; the failed completion closes it with its status. */
    const struct bt_le_params q={0x18,0x28,0,0x2a};
    assert(bt_le_connect(&le,1,0,peer,&q,f.now+10)==1 && bt_le_connect(&le,0,0,peer,&q,f.now+10)==0);
    sent(&f,&le);cs(&f,0x200d,1,0);route(&f,&le);
    f.now+=20;at=sent(&f,&le);
    assert(bt_le_link(&le,1)->state==BT_LE_CANCELLING);command_at(&f,at,0x200e,0,0);
    const uint8_t ok=0;complete(&f,0x200e,&ok,1);route(&f,&le);
    uint8_t refused[19]={1,0x02};event(&f,0x3e,refused,19);route(&f,&le);
    assert(bt_le_link(&le,1)->state==BT_LE_CLOSED && bt_le_link(&le,1)->status==0x02);
    puts("LE links: setup, connection, fragmented transmission and credits, both parameter "
         "requests, signalling and SMP replies, disconnection and cancellation.");
}

static void peripheral_cases(void)
{
    struct fixture f;struct bt_le le;setup(&f,&le);
    const uint8_t incoming[19]={1,0,0x40,0,1,1,1,2,3,4,5,0xc6,0x28,0,0,0,0x2a,0,0};
    assert(bt_le_accept(&le,0)==1&&bt_le_accept(&le,1)==0);
    event(&f,0x3e,incoming,sizeof(incoming));route(&f,&le);
    const struct bt_le_link *l=bt_le_link(&le,0);
    assert(l->state==BT_LE_CONNECTED&&l->peripheral&&l->handle==0x40&&l->peer_type==1);
    const uint8_t write[8]={4,0,4,0,0x12,1,0,7}, confirm[5]={1,0,4,0,0x1e};
    acl_in(&f,0x2040,write,sizeof(write));
    acl_in(&f,0x2040,confirm,4);
    acl_in(&f,0x1040,confirm+4,1);
    route(&f,&le);
    size_t n=0;
    const uint8_t *p=bt_le_receive(&le,0,&n);
    assert(l->confirmed&&p&&n==4&&!memcmp(p,write+4,n));
    bt_le_receive_release(&le,0);
    assert(!bt_le_receive(&le,0,&n));
    const uint8_t gone[4]={0,0x40,0,0x13};
    event(&f,HCI_EV_DISCONN_COMPLETE,gone,sizeof(gone));route(&f,&le);
    bt_le_link_free(&le,0);
    /* A connection completing after the host has released its advertising reservation. */
    assert(bt_le_accept(&le,0)==1);
    bt_le_accept_cancel(&le);
    event(&f,0x3e,incoming,sizeof(incoming));route(&f,&le);
    const size_t at=sent(&f,&le);
    const uint8_t disconnect[3]={0x40,0,0x13};
    command_at(&f,at,0x0406,disconnect,sizeof(disconnect));
    cs(&f,0x0406,1,0);route(&f,&le);
    assert(le.reject&&l->state==BT_LE_FREE);
    event(&f,HCI_EV_DISCONN_COMPLETE,gone,sizeof(gone));route(&f,&le);
    assert(!le.reject&&bt_le_accept(&le,0)==1);
    event(&f,0x3e,incoming,sizeof(incoming));route(&f,&le);
    assert(l->state==BT_LE_CONNECTED&&!l->confirmed&&l->peripheral);
    puts("LE peripheral: incoming connection, confirmation behind an ATT request, late connection retirement and link reuse.");
}

static void peripheral_update(void)
{
    struct fixture f;struct bt_le le;
    const uint8_t incoming[19]={1,0,0x40,0,1,1,1,2,3,4,5,0xc6,0x28,0,0,0,0x2a,0,0};
    const struct bt_le_params desired={6,6,0,0x2a};
    const uint8_t sent_request[]={HCI_ACLDATA_PKT,0x40,0,16,0,12,0,5,0,0x12,1,8,0,6,0,6,0,0,0,0x2a,0};
    const uint8_t accepted[]={6,0,5,0,0x13,1,2,0,0,0};
    const uint8_t wrong_id[]={6,0,5,0,0x13,2,2,0,0,0};
    const uint8_t rejected[]={6,0,5,0,0x13,1,2,0,1,0};
    const struct bt_hci_evt_le_conn_update_complete applied={.handle=0x40,.interval=6,.supv_timeout=0x2a};
    const struct hci_cp_le_conn_update wire={.handle=0x40,.conn_interval_min=6,.conn_interval_max=6,
                                             .supervision_timeout=0x2a};
    for(unsigned mode=0;mode<7;++mode){
        setup(&f,&le);
        le.ll_param_request=mode>=4;
        assert(bt_le_accept(&le,0)==1);
        event(&f,0x3e,incoming,sizeof(incoming));route(&f,&le);
        const struct bt_le_link *l=bt_le_link(&le,0);
        const uint64_t deadline=f.now+2000000;
        assert(bt_le_update_params(&le,0,&desired,deadline)==1);
        if(mode>=4){
            command_at(&f,sent(&f,&le),BT_HCI_OP_LE_CONN_UPDATE,&wire,sizeof(wire));
            assert(l->update_method==SS_BLE_PARAM_UPDATE_HCI);
            cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,mode==5?0x1a:0);route(&f,&le);
            if(mode==4){
                le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
                assert(l->update==BT_LE_UPDATE_DONE&&!l->update_status&&l->update_result.interval_min==6);
                continue;
            }
            if(mode==6){
                struct bt_hci_evt_le_conn_update_complete declined=applied;
                declined.status=0x1a;
                le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&declined,sizeof(declined));route(&f,&le);
            }
        }
        const size_t start=sent(&f,&le);
        assert(f.tn==start+sizeof(sent_request)&&!memcmp(f.tx+start,sent_request,sizeof(sent_request)));
        assert(l->update_method==SS_BLE_PARAM_UPDATE_L2CAP);
        acl_in(&f,0x2040,wrong_id,sizeof(wrong_id));route(&f,&le);
        assert(l->update==BT_LE_UPDATE_L2CAP_WAIT&&l->update_command_status==0xff);
        assert(bt_le_update_params(&le,0,&desired,deadline)==0);
        if(mode==2){
            acl_in(&f,0x2040,rejected,sizeof(rejected));route(&f,&le);
            assert(l->update==BT_LE_UPDATE_DONE&&l->update_status==0x3b&&l->update_command_status==1);
            continue;
        }
        if(mode==1){
            struct bt_hci_evt_le_conn_update_complete unrelated=applied;
            unrelated.interval=0x18;
            le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&unrelated,sizeof(unrelated));route(&f,&le);
            assert(l->update==BT_LE_UPDATE_L2CAP_WAIT&&l->current.interval_min==0x18);
            le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
            assert(l->update==BT_LE_UPDATE_L2CAP_WAIT&&!l->update_status&&l->update_result.interval_min==6);
        }
        acl_in(&f,0x2040,accepted,sizeof(accepted));route(&f,&le);
        assert(!l->update_command_status);
        if(mode==3){
            assert(bt_le_next_deadline(&le,UINT64_MAX)==deadline);
            const uint8_t disconnect[3]={0x40,0,0x13};
            const size_t close_at=f.tn;
            assert(bt_le_advance(&le,deadline)==1);
            step(&f,64);step(&f,64);
            command_at(&f,close_at,0x0406,disconnect,sizeof(disconnect));
            le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
            assert(l->state==BT_LE_DISCONNECTING&&l->update_status==SS_BLE_PARAM_UPDATE_TIMEOUT);
            continue;
        }
        if(mode==0||mode>=5){
            assert(l->update==BT_LE_UPDATE_L2CAP_WAIT&&l->current.interval_min==0x28);
            /* The central can implement the accepted change using the LL parameter request. */
            const uint8_t ll_request[11]={0x06,0x40,0,6,0,6,0,0,0,0x2a,0};
            const uint8_t reply[14]={0x40,0,6,0,6,0,0,0,0x2a,0,0,0,0,0};
            const uint8_t replied[3]={0,0x40,0};
            event(&f,0x3e,ll_request,sizeof(ll_request));route(&f,&le);
            assert(bt_le_param_reply(&le,0,1,NULL)==1);
            command_at(&f,sent(&f,&le),BT_HCI_OP_LE_CONN_PARAM_REQ_REPLY,reply,sizeof(reply));
            complete(&f,BT_HCI_OP_LE_CONN_PARAM_REQ_REPLY,replied,sizeof(replied));route(&f,&le);
            assert(l->update==BT_LE_UPDATE_L2CAP_WAIT);
            le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));route(&f,&le);
        }
        assert(l->update==BT_LE_UPDATE_DONE&&!l->update_status&&l->update_result.interval_min==6);
    }
    puts("LE peripheral update: LL request, L2CAP fallback, refusal, matching outcomes and deadline.");
}

static void owner_update_deadline(void)
{
    struct fixture f;struct bt_le le;
    const uint8_t incoming[19]={1,0,0x40,0,1,1,1,2,3,4,5,0xc6,0x28,0,0,0,0x2a,0,0};
    const uint8_t accepted[]={6,0,5,0,0x13,1,2,0,0,0};
    const struct bt_le_params desired={6,6,0,0x2a};
    const struct bt_hci_evt_le_conn_update_complete applied={.handle=0x40,.interval=6,.supv_timeout=0x2a};
    for(unsigned mode=0;mode<3;++mode){
        setup(&f,&le);
        const int l2cap=mode==2;
        if(l2cap){
            assert(bt_le_accept(&le,0)==1);
            event(&f,0x3e,incoming,sizeof(incoming));route(&f,&le);
        }else connect(&f,&le,0,0x40);
        const struct bt_le_link *l=bt_le_link(&le,0);
        const uint64_t deadline=f.now+(l2cap?2000000u:100u);
        assert(bt_le_update_params(&le,0,&desired,deadline)==1);
        (void)sent(&f,&le);
        if(mode==0){
            cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,0);route(&f,&le);
            assert(l->update==BT_LE_UPDATE_WAIT);
        }

        /* The radio owner receives a result before its next timer pass, exactly at the caller's deadline. */
        f.now=deadline;
        if(mode==0)le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));
        if(mode==1)cs(&f,BT_HCI_OP_LE_CONN_UPDATE,1,0);
        if(l2cap)acl_in(&f,0x2040,accepted,sizeof(accepted));
        for(unsigned event_index=0;event_index<2;++event_index){
            if(event_index)le_meta(&f,BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,&applied,sizeof(applied));
            assert(bt_hci_step(&f.hci,64,f.now+10000)==1);
            const struct bt_h4_record *r=bt_hci_next(&f.hci);
            assert(r&&bt_le_record(&le,r)==1&&bt_hci_release(&f.hci,r->serial)==1);
            assert(l->state==BT_LE_DISCONNECTING&&l->update==BT_LE_UPDATE_DONE);
            assert(l->update_status==SS_BLE_PARAM_UPDATE_TIMEOUT&&l->update_command_status==(mode==0?0:0xff));
            assert(l->update_result.interval_min==0x28&&!l->update_generation);
        }
        assert(l->current.interval_min==6&&l->timing_generation==1&&l->params_changed);
        assert(bt_le_update_params(&le,0,&desired,deadline+1000000u)==-1);
    }
    puts("LE update deadline: late HCI status, applied HCI event and L2CAP response retain one timeout.");
}

static void security_store(void)
{
    struct fixture f;struct bt_le le;setup_mode(&f,&le,1);connect(&f,&le,0,0x40);
    const uint8_t read[]={3,0,4,0,0x0a,1,0};
    const uint8_t identity[]={8,0,6,0,0x09,0,1,2,3,4,5,6};
    acl_in(&f,0x2040,read,sizeof(read));
    acl_in(&f,0x2040,identity,sizeof(identity));
    route(&f,&le);
    bt_le_link(&le,0)->security=SS_BLE_ENCRYPTED;
    size_t length=0;unsigned security=0xff;
    const uint8_t *p=bt_le_receive_smp(&le,0,&length,&security);
    assert(p&&length==8&&p[0]==0x09&&security==SS_BLE_OPEN);
    bt_le_receive_smp_release(&le,0);
    assert(bt_le_receive(&le,0,&length)&&length==3&&bt_le_receive_security(&le,0)==SS_BLE_OPEN);
    bt_le_receive_release(&le,0);
    assert(!bt_le_receive(&le,0,&length)&&!bt_le_receive_smp(&le,0,&length,&security));
    acl_in(&f,0x2040,identity,sizeof(identity));route(&f,&le);
    p=bt_le_receive_smp(&le,0,&length,&security);
    assert(p&&length==8&&security==SS_BLE_ENCRYPTED);
    uint8_t key[65]={0x0c};
    assert(bt_le_send(&le,0,BT_LE_CID_SMP,0,key,sizeof(key))==1);
    assert(bt_le_send(&le,0,BT_LE_CID_SMP,0,key,sizeof(key))==0);
    puts("LE security: ECC event mask, independent SMP delivery, and ACL security at receipt.");
}

/* --- GATT client --------------------------------------------------------------------------------------------------- */
static void request_is(const struct bt_gatt *g,const void *p,size_t n)
{size_t m=0;const uint8_t *r=bt_gatt_request(g,&m);assert(r && m==n && !memcmp(r,p,n));}
/* Feed a response; collect events up to the PDU's consumption. */
static unsigned feed(struct bt_gatt *g,const void *p,size_t n,struct ss_ble_event *events)
{
    unsigned count=0;
    for(int r;(r=bt_gatt_response(g,p,n,&events[count]))==1;)++count;
    return count;
}
static uint16_t done(struct bt_gatt *g,struct ss_ble_event *e)
{assert(bt_gatt_response(g,0,0,e)==1 && e->type==SS_BLE_EVENT_GATT_DONE && g->state==BT_GATT_IDLE);return e->status;}
static void gatt(void)
{
    struct bt_gatt g;struct ss_ble_event e[8];
    /* Exchange MTU: ours 247, the server's 256, so 247. */
    bt_gatt_init(&g,247);
    const uint8_t mtu[3]={0x02,0xf7,0x00};request_is(&g,mtu,3);bt_gatt_sent(&g);assert(bt_gatt_waiting(&g));
    struct ss_ble_gatt_op op={.kind=SS_BLE_DISCOVER_SERVICES,.start=1,.end=0xffff};
    assert(bt_gatt_start(&g,&op)==0);
    const uint8_t mtu_rsp[3]={0x03,0x00,0x01};assert(feed(&g,mtu_rsp,3,e)==0 && g.mtu==247 && g.state==BT_GATT_IDLE);
    /* All primary services: two in the first response, then Attribute Not Found from handle 11. */
    assert(bt_gatt_start(&g,&op)==1);
    const uint8_t all[7]={0x10,1,0,0xff,0xff,0x00,0x28};request_is(&g,all,7);bt_gatt_sent(&g);
    const uint8_t services[14]={0x11,6,1,0,5,0,0x0f,0x18,6,0,10,0,0x0a,0x18};
    assert(feed(&g,services,14,e)==2 && e[0].type==SS_BLE_EVENT_GATT_SERVICE && e[0].handle==1 && e[0].end_handle==5 &&
           e[0].uuid_length==2 && e[0].uuid[0]==0x0f && e[1].handle==6 && e[1].end_handle==10);
    const uint8_t next[7]={0x10,11,0,0xff,0xff,0x00,0x28};request_is(&g,next,7);bt_gatt_sent(&g);
    const uint8_t none[5]={0x01,0x10,11,0,0x0a};assert(feed(&g,none,5,e)==0 && done(&g,e)==0);
    /* A response that names the wrong request is not this client's. */
    assert(bt_gatt_start(&g,&op)==1);bt_gatt_sent(&g);
    const uint8_t wrong[5]={0x01,0x08,1,0,0x0a};assert(bt_gatt_response(&g,wrong,5,e)==-1 && bt_gatt_waiting(&g));
    /* A response that does not advance ends the procedure as malformed. */
    const uint8_t stale[8]={0x11,6,0,0,5,0,0x0f,0x18};
    assert(feed(&g,stale,8,e)==0 && done(&g,e)==SS_BLE_GATT_MALFORMED);
    /* Characteristics in 6..10: one 128-bit, then the end of the range. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_DISCOVER_CHARACTERISTICS,.start=6,.end=10};
    assert(bt_gatt_start(&g,&op)==1);
    const uint8_t chars[7]={0x08,6,0,10,0,0x03,0x28};request_is(&g,chars,7);bt_gatt_sent(&g);
    uint8_t long_char[23]={0x09,21,7,0,0x1a,8,0};for(unsigned i=0;i<16;++i)long_char[7+i]=(uint8_t)(0xa0+i);
    assert(feed(&g,long_char,23,e)==1 && e[0].type==SS_BLE_EVENT_GATT_CHARACTERISTIC && e[0].handle==7 &&
           e[0].value_handle==8 && e[0].properties==0x1a && e[0].uuid_length==16 && e[0].uuid[15]==0xaf);
    const uint8_t chars2[7]={0x08,8,0,10,0,0x03,0x28};request_is(&g,chars2,7);bt_gatt_sent(&g);
    const uint8_t end[5]={0x01,0x08,8,0,0x0a};assert(feed(&g,end,5,e)==0 && done(&g,e)==0);
    /* Descriptors in 9..10: the Client Characteristic Configuration at 9, and 10 ends the range. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_DISCOVER_DESCRIPTORS,.start=9,.end=10};
    assert(bt_gatt_start(&g,&op)==1);bt_gatt_sent(&g);
    const uint8_t info[10]={0x05,1,9,0,0x02,0x29,10,0,0x01,0x29};
    assert(feed(&g,info,10,e)==2 && e[0].type==SS_BLE_EVENT_GATT_DESCRIPTOR && e[0].handle==9 && e[0].uuid[1]==0x29 &&
           done(&g,e)==0);
    /* A long read at ATT_MTU 23: a full first response, one Read Blob, then the value as one event. */
    struct bt_gatt s;bt_gatt_init(&s,23);assert(s.state==BT_GATT_IDLE);
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_READ,.handle=8};
    assert(bt_gatt_start(&s,&op)==1);
    const uint8_t read[3]={0x0a,8,0};request_is(&s,read,3);bt_gatt_sent(&s);
    uint8_t part[23]={0x0b};for(unsigned i=1;i<23;++i)part[i]=(uint8_t)i;
    assert(feed(&s,part,23,e)==0);
    const uint8_t blob[5]={0x0c,8,0,22,0};request_is(&s,blob,5);bt_gatt_sent(&s);
    const uint8_t rest[4]={0x0d,23,24,25};assert(feed(&s,rest,4,e)==0 && s.state==BT_GATT_VALUE);
    assert(bt_gatt_response(&s,0,0,e)==1 && e->type==SS_BLE_EVENT_GATT_VALUE && e->length==25 && e->data[24]==25);
    assert(done(&s,e)==0);
    /* A write and its response; a write longer than ATT_MTU - 3 is refused; a Write Command ends once sent. */
    const uint8_t value[2]={0x01,0x00};
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_WRITE,.handle=9,.length=2,.data=value};
    assert(bt_gatt_start(&s,&op)==1);
    const uint8_t write[5]={0x12,9,0,1,0};request_is(&s,write,5);bt_gatt_sent(&s);
    const uint8_t written[1]={0x13};assert(feed(&s,written,1,e)==0 && done(&s,e)==0);
    uint8_t big[21]={0};op=(struct ss_ble_gatt_op){.kind=SS_BLE_WRITE,.handle=9,.length=21,.data=big};
    assert(bt_gatt_start(&s,&op)==-1);
    op.kind=SS_BLE_WRITE_COMMAND;op.length=20;assert(bt_gatt_start(&s,&op)==1);
    assert(s.request[0]==0x52);bt_gatt_sent(&s);assert(!bt_gatt_waiting(&s) && done(&s,e)==0);
    /* An error other than the procedure's end is reported. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_READ,.handle=3};assert(bt_gatt_start(&s,&op)==1);bt_gatt_sent(&s);
    const uint8_t denied[5]={0x01,0x0a,3,0,0x02};assert(feed(&s,denied,5,e)==0 && done(&s,e)==0x02);
    /* Read by UUID: values with their handles. */
    op=(struct ss_ble_gatt_op){.kind=SS_BLE_READ_BY_UUID,.start=1,.end=20,.uuid_length=2,.uuid={0x19,0x2a}};
    assert(bt_gatt_start(&s,&op)==1);
    const uint8_t by_uuid[7]={0x08,1,0,20,0,0x19,0x2a};request_is(&s,by_uuid,7);bt_gatt_sent(&s);
    const uint8_t values[6]={0x09,4,12,0,0x55,0x66};
    assert(feed(&s,values,6,e)==1 && e[0].type==SS_BLE_EVENT_GATT_VALUE && e[0].handle==12 && e[0].length==2 &&
           e[0].data[1]==0x66);
    bt_gatt_sent(&s);
    const uint8_t over[5]={0x01,0x08,13,0,0x0a};assert(feed(&s,over,5,e)==0 && done(&s,e)==0);
    /* The peer's own Exchange MTU sets the smaller of the two offers. */
    bt_gatt_peer_mtu(&g,100);assert(g.mtu==100);bt_gatt_peer_mtu(&g,10);assert(g.mtu==23);
    puts("GATT client: MTU exchange, service, characteristic and descriptor discovery across responses, long reads, "
         "writes, errors, foreign and malformed responses.");
}
static void server_response(struct bt_gatts_result *r, const uint8_t *expected, unsigned length)
{
    assert(r->length == length && !memcmp(r->pdu, expected, length));
}

static void gatt_server(void)
{
    uint8_t value[25] = {42}, ccc[10] = {0};
    uint16_t length = sizeof(value);
    struct ss_ble_attribute table[] = {
        {.kind = SS_BLE_PRIMARY, .uuid_length = 2, .uuid = {0x0f, 0x18}},
        {.kind = SS_BLE_CHARACTERISTIC},
        {.kind = SS_BLE_VALUE, .uuid_length = 2, .uuid = {0x19, 0x2a},
         .properties = SS_BLE_PROP_READ | SS_BLE_PROP_WRITE | SS_BLE_PROP_WRITE_COMMAND | SS_BLE_PROP_NOTIFY,
         .capacity = sizeof(value), .length = &length, .data = value},
        {.kind = SS_BLE_CCC},
        {.kind = SS_BLE_PRIMARY, .uuid_length = 16, .uuid = {0xa1, 0xb2, 0xc3}},
        {.kind = SS_BLE_CHARACTERISTIC},
        {.kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = {0x4e, 0x5f},
         .properties = SS_BLE_PROP_READ | SS_BLE_PROP_WRITE, .deferred = 1, .capacity = 7},
        {.kind = SS_BLE_CHARACTERISTIC},
        {.kind = SS_BLE_VALUE, .uuid_length = 2, .uuid = {0x29, 0x2a}, .properties = SS_BLE_PROP_READ,
         .read_security = SS_BLE_ENCRYPTED, .capacity = sizeof(value), .length = &length, .data = value},
    };
    const unsigned count = sizeof(table) / sizeof(table[0]);
    assert(bt_gatts_validate(NULL, 0) && bt_gatts_validate(table, count));
    table[3].kind = SS_BLE_CHARACTERISTIC;
    assert(!bt_gatts_validate(table, count));
    table[3].kind = SS_BLE_CCC;
    struct bt_gatts_result r;
    unsigned security = SS_BLE_OPEN;
#define SERVER(...) do { \
        const uint8_t pdu[] = {__VA_ARGS__}; \
        bt_gatts_request(table, count, ccc, 23, security, pdu, sizeof(pdu), &r); \
    } while (0)
#define EXPECT(...) do { \
        const uint8_t expected[] = {__VA_ARGS__}; \
        server_response(&r, expected, sizeof(expected)); \
    } while (0)

    /* Primary service discovery separates the short and long UUIDs and returns each whole group. */
    SERVER(0x10, 1, 0, 0xff, 0xff, 0x00, 0x28);
    EXPECT(0x11, 6, 1, 0, 4, 0, 0x0f, 0x18);
    SERVER(0x10, 5, 0, 5, 0, 0x00, 0x28);
    EXPECT(0x11, 20, 5, 0, 9, 0, 0xa1, 0xb2, 0xc3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    SERVER(0x06, 1, 0, 0xff, 0xff, 0x00, 0x28, 0x0f, 0x18);
    EXPECT(0x07, 1, 0, 4, 0);
    SERVER(0x08, 1, 0, 0xff, 0xff, 0x03, 0x28);
    EXPECT(0x09, 7, 2, 0, 0x1e, 3, 0, 0x19, 0x2a);
    SERVER(0x04, 4, 0, 4, 0);
    EXPECT(0x05, 1, 4, 0, 0x02, 0x29);
    SERVER(0x04, 7, 0, 9, 0);
    EXPECT(0x05, 2, 7, 0, 0x4e, 0x5f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    SERVER(0x08, 1, 0, 0xff, 0xff, 0xfb, 0x34, 0x9b, 0x5f, 0x80, 0, 0, 0x80, 0, 0x10, 0, 0, 0x19, 0x2a, 0, 0);
    assert(r.length == 23 && r.pdu[0] == 0x09 && r.pdu[1] == 21 && r.pdu[4] == 42);

    /* Reads use the negotiated MTU and accept an offset exactly at the end. */
    SERVER(0x0a, 3, 0);
    assert(r.length == 23 && r.pdu[0] == 0x0b && r.pdu[1] == 42);
    SERVER(0x0c, 3, 0, 22, 0);
    EXPECT(0x0d, 0, 0, 0);
    SERVER(0x0c, 3, 0, 25, 0);
    EXPECT(0x0d);
    SERVER(0x0c, 3, 0, 26, 0);
    EXPECT(0x01, 0x0c, 3, 0, 0x07);
    SERVER(0x0a, 9, 0);
    EXPECT(0x01, 0x0a, 9, 0, 0x0f);
    security = SS_BLE_ENCRYPTED;
    SERVER(0x0a, 9, 0);
    assert(r.pdu[0] == 0x0b && r.length > 1);
    table[8].read_security = SS_BLE_AUTHENTICATED;
    SERVER(0x0a, 9, 0);
    EXPECT(0x01, 0x0a, 9, 0, 0x05);
    security = SS_BLE_AUTHENTICATED;
    SERVER(0x0a, 9, 0);
    assert(r.pdu[0] == 0x0b && r.length > 1);
    security = SS_BLE_OPEN;
    SERVER(0x0a, 3);
    EXPECT(0x01, 0x0a, 0, 0, 0x04);
    SERVER(0x10, 1, 0, 9, 0, 0x03, 0x28);
    EXPECT(0x01, 0x10, 1, 0, 0x10);

    /* The owner applies writes only after it has room for their completion event and any response. */
    SERVER(0x12, 3, 0, 0x99);
    EXPECT(0x13);
    assert(r.action == BT_GATTS_WRITE && r.handle == 3 && length == sizeof(value) && value[0] == 42);
    SERVER(0x52, 3, 0, 0x99);
    assert(r.action == BT_GATTS_WRITE && r.handle == 3 && !r.length);
    SERVER(0x12, 4, 0, 2, 0);
    EXPECT(0x01, 0x12, 4, 0, 0x13);
    SERVER(0x12, 4, 0, 1, 0);
    EXPECT(0x13);
    assert(r.action == BT_GATTS_CCC && r.handle == 4 && !ccc[3]);
    ccc[3] = 1;
    SERVER(0x0a, 4, 0);
    EXPECT(0x0b, 1, 0);
    SERVER(0x52, 4, 0, 0, 0);
    assert(r.action == BT_GATTS_IGNORE && !r.length);
    SERVER(0x0c, 7, 0, 2, 0);
    assert(r.action == BT_GATTS_READ_DEFERRED && r.handle == 7 && r.offset == 2 && !r.length);
    SERVER(0x08, 1, 0, 9, 0, 0x4e, 0x5f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    assert(r.action == BT_GATTS_READ_DEFERRED && r.handle == 7 && !r.offset && !r.length);
    SERVER(0x12, 7, 0, 0x6a);
    assert(r.action == BT_GATTS_WRITE_DEFERRED && r.handle == 7 && !r.length);
    SERVER(0x12, 7, 0, 0, 1, 2, 3, 4, 5, 6, 7);
    EXPECT(0x01, 0x12, 7, 0, 0x0d);
#undef EXPECT
#undef SERVER
    puts("GATT server: mixed UUID discovery, MTU-limited reads and offsets, write actions, CCC, and deferred access.");
}

/* Two HID reports of one UUID, told apart by their Report Reference descriptors. */
static void gatt_descriptors(void)
{
    uint8_t report[2][8] = {{0}}, reference[2][2] = {{0, 1}, {0, 2}}, ccc[8] = {0};
    uint16_t length[2] = {8, 1}, two = 2;
    struct ss_ble_attribute table[] = {
        {.kind = SS_BLE_PRIMARY, .uuid_length = 2, .uuid = {0x12, 0x18}},
        {.kind = SS_BLE_CHARACTERISTIC},
        {.kind = SS_BLE_VALUE, .uuid_length = 2, .uuid = {0x4d, 0x2a}, .properties = SS_BLE_PROP_READ | SS_BLE_PROP_NOTIFY,
         .capacity = 8, .length = &length[0], .data = report[0]},
        {.kind = SS_BLE_CCC},
        {.kind = SS_BLE_DESCRIPTOR, .uuid_length = 2, .uuid = {0x08, 0x29}, .read_security = SS_BLE_ENCRYPTED,
         .capacity = 2, .length = &two, .data = reference[0]},
        {.kind = SS_BLE_CHARACTERISTIC},
        {.kind = SS_BLE_VALUE, .uuid_length = 2, .uuid = {0x4d, 0x2a}, .properties = SS_BLE_PROP_READ | SS_BLE_PROP_WRITE,
         .capacity = 1, .length = &length[1], .data = report[1]},
        {.kind = SS_BLE_DESCRIPTOR, .uuid_length = 2, .uuid = {0x08, 0x29}, .capacity = 2, .length = &two, .data = reference[1]},
    };
    const unsigned count = sizeof(table) / sizeof(table[0]);
    assert(bt_gatts_validate(table, count));
    struct bt_gatts_result r;
#define SERVER(security, ...) do { \
        const uint8_t pdu[] = {__VA_ARGS__}; \
        bt_gatts_request(table, count, ccc, 23, security, pdu, sizeof(pdu), &r); \
    } while (0)
#define EXPECT(...) do { \
        const uint8_t expected[] = {__VA_ARGS__}; \
        server_response(&r, expected, sizeof(expected)); \
    } while (0)
    SERVER(SS_BLE_OPEN, 0x04, 4, 0, 5, 0);
    EXPECT(0x05, 1, 4, 0, 0x02, 0x29, 5, 0, 0x08, 0x29);
    SERVER(SS_BLE_OPEN, 0x0a, 8, 0);
    EXPECT(0x0b, 0, 2);
    SERVER(SS_BLE_OPEN, 0x0a, 5, 0);
    EXPECT(0x01, 0x0a, 5, 0, 0x0f);
    SERVER(SS_BLE_ENCRYPTED, 0x08, 1, 0, 8, 0, 0x08, 0x29);
    EXPECT(0x09, 4, 5, 0, 0, 1, 8, 0, 0, 2);
    SERVER(SS_BLE_ENCRYPTED, 0x12, 8, 0, 1, 1);
    EXPECT(0x01, 0x12, 8, 0, 0x03);
#undef EXPECT
#undef SERVER
    struct ss_ble_attribute moved = table[7];
    table[7].length = NULL;
    assert(!bt_gatts_validate(table, count));
    table[7] = moved;
    table[1] = moved;                                    /* a descriptor of a service */
    assert(!bt_gatts_validate(table, count));
    puts("GATT descriptors: discovery beside the CCC, reads with their security, no writes, and placement after a value.");
}

/* The host's duplicate filter: each address and address type once, a full table reports -1 and records nothing. */
static void unique(void)
{
    uint64_t memory[17];struct bt_unique set;uint8_t a[6]={1,2,3,4,5,6};
    bt_unique_init(&set,(char *)memory+3,8*16+5);assert(set.capacity==16);
    for(unsigned i=0;i<16;++i){a[0]=(uint8_t)i;assert(bt_unique_add(&set,1,a)==1);}
    for(unsigned i=0;i<16;++i){a[0]=(uint8_t)i;assert(bt_unique_add(&set,1,a)==0);}
    a[0]=0;assert(bt_unique_add(&set,0,a)==-1);
    a[0]=99;assert(bt_unique_add(&set,1,a)==-1 && set.count==16);
    bt_unique_init(&set,memory,7);assert(!set.capacity && bt_unique_add(&set,0,a)==-1);
    puts("Duplicate filter: one report per address and address type, a full table records nothing.");
}
/* Three client/notify ATT slots (0, 2, 3) pipeline frames in order beside reserved server slot 1. */
static void tx_pipeline(void)
{
    struct fixture f;struct bt_le le;transport_setup(&f,&le);connect(&f,&le,0,0x40);
    read_peer_features(&f,&le,0x40,0,0);
    struct bt_le_link *l=bt_le_link(&le,0);
    const unsigned slots[4]={0,2,3,1};
    uint8_t frames[4][16];
    for(unsigned k=0;k<4;++k){
        memset(frames[k],(int)(0x30+k),sizeof(frames[k]));
        assert(bt_le_send(&le,0,BT_LE_CID_ATT,slots[k],frames[k],sizeof(frames[k]))==1);
        assert(bt_le_send(&le,0,BT_LE_CID_ATT,slots[k],frames[k],sizeof(frames[k]))==0);
    }
    assert(l->large_used==0x0fu && l->tx_head-l->tx_tail==4u);
    for(unsigned k=0;k<4;++k){
        const size_t at=sent(&f,&le);
        assert(f.tn==at+9+sizeof(frames[k]) && !memcmp(f.tx+at+9,frames[k],sizeof(frames[k])));
    }
    assert(l->frames_out==4 && !l->large_used && l->unacked==4 && le.acl_credits==10);
    puts("LE TX pipeline: four large ATT slots queue in order without starving server responses.");
}
/* One controller, both hosts (include/bt_acl.h bt_acl_le_ops), as apps/os/bluetooth.c joins them. */
static void host_prepare(void *le){bt_le_sent(le);}
static int host_take(void *le,const struct bt_h4_record *r){const int t=bt_le_record(le,r);return t==-2?-1:t==1;}
static int host_owns(void *le,uint16_t handle){return bt_le_owns(le,handle);}
static void both_step(struct fixture *f,struct bt_acl *a,struct bt_le *le)
{for(unsigned i=0;i<4;++i){assert(bt_acl_step(a,64,f->now+10000)==1);assert(bt_le_advance(le,f->now)==1);}}
static void shared_controller(void)
{
    static const struct bt_acl_le_ops ops={host_prepare,host_take,host_owns};
    enum { CLASSIC=0x23, LOW=0x40 };
    for(unsigned own=0;own<2;++own){
        static struct fixture f;static struct bt_le le;static struct bt_acl a;static struct bt_acl_link links[1];
        init(&f);initialize_all(&f);memset(&a,0,sizeof(a));
        f.hci.identity.supported_commands[25]&=~4u;
        /* BR/EDR supported, Create Connection and Disconnect, and four 64-byte Classic buffers. */
        f.hci.identity.features[4]&=(uint8_t)~0x20u;f.hci.identity.supported_commands[0]|=0x30u;
        memcpy(f.hci.identity.buffer_size,(const uint8_t[7]){64,0,0,4,0,0,0},7);
        assert(bt_acl_init(&a,&f.hci,links,1)==1);
        assert(bt_acl_le_register(&a,&ops,&le,1)==1 && bt_acl_le_register(&a,&ops,&le,1)==-1);
        assert(bt_le_init(&le,&f.hci,500,storage,STRIDE,LINKS,MTU)==1);
        both_step(&f,&a,&le);
        /* Zero LE buffers mean the pool is Classic's, whose credits Classic counts alone. */
        const uint8_t shared[4]={0,0,0,0},buffers[4]={0,27,0,3},ok=0;
        complete(&f,0x2002,own?buffers:shared,4);
        if(!own){
            int r=1;for(unsigned i=0;i<4&&r==1;++i)r=bt_acl_step(&a,64,f.now+10000);
            assert(r==-1 && le.state==BT_LE_FAULT && le.fault_detail==(0x2002u<<16|0x0eu<<8|0xffu));
            continue;
        }
        both_step(&f,&a,&le);complete(&f,0x2001,&ok,1);both_step(&f,&a,&le);assert(le.state==BT_LE_IDLE);
        /* Both ask for the one command slot; each gets its own acknowledgement. */
        const struct bt_le_params q={0x18,0x28,0,0x2a};
        struct bt_acl_peer far={{9,2,3,4,5,6},1,0,0x8123};uint64_t generation=0;
        assert(bt_acl_connect(&a,&far,f.now+5000,&generation)==1 && bt_le_connect(&le,0,1,peer,&q,f.now+100000)==1);
        both_step(&f,&a,&le);assert(links[0].state==BT_ACL_CONNECT_STATUS && !le.awaiting);
        cs(&f,0x0405,1,0);both_step(&f,&a,&le);assert(links[0].state==BT_ACL_CONNECTING && le.awaiting);
        const uint8_t up[11]={0,CLASSIC,0,9,2,3,4,5,6,1,0}; /* Connection Complete, ACL, not encrypted */
        event(&f,0x03,up,sizeof(up));both_step(&f,&a,&le);assert(links[0].state==BT_ACL_CONNECTED);
        cs(&f,0x200d,1,0);both_step(&f,&a,&le);
        uint8_t done[19]={1,0,LOW,0,0,1};memcpy(done+6,peer,6);done[12]=0x28;done[16]=0x2a;
        event(&f,0x3e,done,19);both_step(&f,&a,&le);assert(bt_le_link(&le,0)->state==BT_LE_CONNECTED);
        /* Data goes to the handle's host. */
        const uint8_t att[]={3,0,4,0,0x0a,1,0},other[]={1,2,3};size_t n;
        acl_in(&f,0x2000|LOW,att,sizeof(att));both_step(&f,&a,&le);
        const uint8_t *got=bt_le_receive(&le,0,&n);assert(got && n==3 && !bt_acl_receive(&a));bt_le_receive_release(&le,0);
        acl_in(&f,0x2000|CLASSIC,other,sizeof(other));both_step(&f,&a,&le);
        const struct bt_h4_record *r=bt_acl_receive(&a);
        assert(r && r->storage.bytes[0]==CLASSIC && !bt_le_receive(&le,0,&n) && bt_acl_receive_release(&a,r->serial)==1);
        /* One packet each, and one report for both. Credits return to their own pools. */
        const uint8_t mine[3]={0x0b,1,2};uint64_t serial=0;
        const unsigned classic=a.credits,low=le.acl_credits;
        assert(bt_le_send(&le,0,BT_LE_CID_ATT,0,mine,3)==1 && bt_acl_submit(&a,generation,2,other,3,f.now+5000,&serial)==1);
        for(unsigned i=0;i<4;++i)both_step(&f,&a,&le);
        assert(a.credits==classic-1 && le.acl_credits==low-1 && !le.sending);
        const uint8_t report[9]={2,LOW,0,1,0,CLASSIC,0,1,0};
        event(&f,EV_COMPLETED_PACKETS,report,9);both_step(&f,&a,&le);
        assert(a.credits==classic && le.acl_credits==low && bt_acl_result(&a)->serial==serial && bt_acl_release(&a,serial)==1);
        /* Each disconnection ends one host's link, and LE may then get the number of the ended Classic link. */
        const uint8_t low_gone[4]={0,LOW,0,0x13},classic_gone[4]={0,CLASSIC,0,0x13};
        event(&f,HCI_EV_DISCONN_COMPLETE,low_gone,4);both_step(&f,&a,&le);
        assert(bt_le_link(&le,0)->state==BT_LE_CLOSED && links[0].state==BT_ACL_CONNECTED);
        event(&f,HCI_EV_DISCONN_COMPLETE,classic_gone,4);both_step(&f,&a,&le);assert(links[0].state==BT_ACL_CLOSED);
        bt_le_link_free(&le,0);assert(bt_le_connect(&le,0,1,peer,&q,f.now+100000)==1);both_step(&f,&a,&le);
        cs(&f,0x200d,1,0);both_step(&f,&a,&le);done[2]=CLASSIC;event(&f,0x3e,done,19);both_step(&f,&a,&le);
        assert(bt_le_link(&le,0)->state==BT_LE_CONNECTED);
        assert(bt_le_send(&le,0,BT_LE_CID_ATT,0,mine,3)==1);for(unsigned i=0;i<4;++i)both_step(&f,&a,&le);
        const uint8_t reused[9]={2,CLASSIC,0,1,0,LOW,0,0,0}; /* and a late entry of the link that ended */
        event(&f,EV_COMPLETED_PACKETS,reused,9);both_step(&f,&a,&le);assert(le.acl_credits==low && a.credits==classic);
    }
    puts("One controller, both hosts: commands, data, mixed credits, ends and a reused handle reach their own host.");
}
int main(void)
{
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    bt_measure_setup(0,BT_TEST_UART_BAUD);
#endif
    setup_refused();
    transport_properties();
    exact_interval();
    update_acknowledgements();
    receive_store();
    link_cases();
    tx_pipeline();
    declared_multiple_links();
    peripheral_cases();
    peripheral_update();
    owner_update_deadline();
    security_store();
    gatt();
    gatt_server();
    gatt_descriptors();
    shared_controller();
    unique();
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    measures();
#endif
    return 0;
}
