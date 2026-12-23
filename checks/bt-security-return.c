#define main incoming_regression_main
#include "bt-classic-fixture.h"
#include "bt-acl-incoming.c"
#undef main
#include "bt_security.h"
#include <stdlib.h>
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (TaskHandle_t)(uintptr_t)1;}
static void setup(struct fixture *f,struct bt_acl *a,struct bt_security *s,atomic_uint *recovery,
                  struct bt_keys_link_key *keys,unsigned count,unsigned report_refusal)
{
    init(f);
    const unsigned ops[]={HCI_OP_RESET,HCI_OP_READ_LOCAL_VERSION,HCI_OP_READ_LOCAL_COMMANDS,
        HCI_OP_READ_LOCAL_FEATURES,HCI_OP_READ_BUFFER_SIZE,HCI_OP_READ_BD_ADDR};
    const unsigned sizes[]={1,9,65,9,8,7};
    for(unsigned i=0;i<6;++i){
        send(f,ops[i]);
        if(i==3){uint8_t p[12]={1,3,16,0};p[10]=8;event(f,HCI_EV_CMD_COMPLETE,p,sizeof(p));}
        else cc(f,ops[i],1,sizes[i],0);
        for(unsigned j=0;j<4 && f->hci.stage==i;++j)step(f,64);
    }
    memset(a,0,sizeof(*a));assert(fixture_acl_init(a,&f->hci)==1);
    struct bt_security_policy policy={.peer={1,2,3,4,5,6},.allow_just_works=1,.minimum_level=2,.deadline=10000,
        .report_refusal=report_refusal};
    memset(s,0,sizeof(*s));atomic_init(recovery,0);
    static struct bt_conn connections[FIXTURE_ACL_LINKS];
    assert(bt_security_init(s,a,xTaskGetCurrentTaskHandle(),recovery,&policy,500,connections,keys,count)==1);
}
static void configure_security(struct fixture *f,struct bt_acl *a,struct bt_security *s,int sc)
{
    for(unsigned pass=0;!s->configured && pass<12;++pass){
        assert(bt_security_service(s,10000)==1);if(!s->pending)continue;
        astep(a);unsigned op=f->hci.opcode;
        if(op==0x0c55 || op==0x0c79){uint8_t p[]={1,(uint8_t)op,0x0c,0,1};event(f,HCI_EV_CMD_COMPLETE,p,sizeof(p));}
        else if(op==0x1004){
            uint8_t page=s->commands[s->first].bytes[0];
            uint8_t p[14]={1,4,16,0,page,sc ? 2 : 0,0,page==2 ? 1 : 0};
            event(f,HCI_EV_CMD_COMPLETE,p,sizeof(p));
        }else cc(f,op,1,1,0);
        astep(a);
    }
    assert(s->configured && !s->count && !s->pending);
}
/* A host that accepts incoming connections enables page scan only after the
 * Secure Connections write: the modeled controller answers that write with
 * Command Disallowed (0x0c) once it scans (Core 5.4 Vol 4 Part E 7.3.92). */
static void page_scan_last(struct fixture *f,struct bt_acl *a,struct bt_security *s)
{
    s->policy.page_scan=1;
    unsigned scanning=0,written=0,count=0;uint16_t ops[12];
    for(unsigned pass=0;!s->configured && pass<16;++pass){
        assert(bt_security_service(s,10000)==1);if(!s->pending)continue;
        astep(a);unsigned op=f->hci.opcode;assert(count<12);ops[count++]=(uint16_t)op;
        if(op==0x0c55 || op==0x0c79){uint8_t p[]={1,(uint8_t)op,0x0c,0,1};event(f,HCI_EV_CMD_COMPLETE,p,sizeof(p));}
        else if(op==0x1004){
            uint8_t page=s->commands[s->first].bytes[0];
            uint8_t p[14]={1,4,16,0,page,2,0,page==2 ? 1 : 0};
            event(f,HCI_EV_CMD_COMPLETE,p,sizeof(p));
        }else if(op==0x0c7a){written=1;cc(f,op,1,1,scanning ? 0x0c : 0);}
        else{if(op==0x0c1a)scanning=1;cc(f,op,1,1,0);}
        astep(a);
    }
    assert(s->configured && !s->count && !s->pending && written && scanning);
    assert(count>=2 && ops[count-1]==0x0c1a && f->tx[f->tn-1]==2);
}
static void configured(struct fixture *f,struct bt_acl *a,struct bt_security *s)
{
    configure_security(f,a,s,0);
}
static void security_command(struct fixture *f,struct bt_acl *a,struct bt_security *s,
                    uint16_t opcode,const void *body,size_t length)
{
    size_t before=f->tn;
    assert(bt_security_service(s,10000)==1 && s->pending);
    astep(a);
    uint8_t header[]={HCI_COMMAND_PKT,(uint8_t)opcode,(uint8_t)(opcode>>8),(uint8_t)length};
    assert(f->tn==before+sizeof(header)+length);
    assert(!memcmp(f->tx+before,header,sizeof(header)));
    assert(!memcmp(f->tx+before+sizeof(header),body,length));
}
/* Core 5.4 Vol 4 E 7.1.15, 7.1.29, 7.1.30, 7.7.24 and 7.7.45.
 * Model the Just Works HCI transactions before publishing the link key. */
static void confirmation(struct fixture *f,struct bt_acl *a,struct bt_security *s,
                         const uint8_t address[6])
{
    event(f,0x17,address,6);astep(a);
    security_command(f,a,s,0x040c,address,6);
    uint8_t complete[]={1,0x0c,0x04,0,0,0,0,0,0,0};
    memcpy(complete+4,address,6);
    event(f,HCI_EV_CMD_COMPLETE,complete,sizeof(complete));astep(a);
    event(f,0x31,address,6);astep(a);
    /* Core 5.4 Vol 3 Part C 6.5.3.1: service setup uses General Bonding. */
    uint8_t capabilities[]={0,0,0,0,0,0,0x03,0,0x04};
    memcpy(capabilities,address,6);
    security_command(f,a,s,0x042b,capabilities,sizeof(capabilities));
    complete[1]=0x2b;
    event(f,HCI_EV_CMD_COMPLETE,complete,sizeof(complete));astep(a);
    /* The peer also offers General Bonding. */
    event(f,0x32,capabilities,sizeof(capabilities));astep(a);
    uint8_t request[10]={0};
    memcpy(request,address,6);
    event(f,0x33,request,sizeof(request));astep(a);
    security_command(f,a,s,0x042c,address,6);
    complete[1]=0x2c;
    event(f,HCI_EV_CMD_COMPLETE,complete,sizeof(complete));astep(a);
    assert(!s->pending && !s->count && !s->connections[0].authenticated);
    const struct ss_classic_pairing_trace trace={
        .steps=SS_CLASSIC_PAIR_AUTH_REQUEST|SS_CLASSIC_PAIR_KEY_REQUEST|
            SS_CLASSIC_PAIR_KEY_NEGATIVE|SS_CLASSIC_PAIR_LOCAL_IO|SS_CLASSIC_PAIR_REMOTE_IO|
            SS_CLASSIC_PAIR_CONFIRM_REQUEST|SS_CLASSIC_PAIR_CONFIRM_REPLY,
        .local_io=3,.local_auth=4,.remote_io=3,.remote_auth=4,
    };
    assert(!memcmp(&s->trace,&trace,sizeof(trace)));
}
static unsigned key_while_ending;
static void secure_bond(struct fixture *f,struct bt_acl *a,struct bt_security *s,int use_saved,int sc)
{
    const struct ss_classic_bond bond={.address={1,2,3,4,5,6},
        .flags=sc ? SS_CLASSIC_BOND_SECURE_CONNECTIONS : 0,
        .key={0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,0xaa}};
    if(use_saved)
        assert(bt_security_import_bond(s,&bond)==1);
    configure_security(f,a,s,sc);
    uint64_t gen=begin_connect_types(f,a,1,0x331e);
    assert(bt_security_attach(s,gen)==1);
    connected(f,a,gen,0x23);
    assert(bt_security_import_bond(s,&bond)==-1);
    struct ss_classic_bond result={0};
    unsigned restored=99;
    assert(bt_security_bond(s,gen,&result,&restored)==0 && restored==99);
    assert(bt_security_start(s,gen)==1);
    const uint8_t handle[]={0x23,0};
    security_command(f,a,s,BT_HCI_OP_AUTH_REQUESTED,handle,sizeof(handle));
    cs(f,BT_HCI_OP_AUTH_REQUESTED,1,0);astep(a);

    if(use_saved){
        event(f,0x17,bond.address,sizeof(bond.address));astep(a);
        struct bt_hci_cp_link_key_reply reply={0};
        memcpy(reply.bdaddr.val,bond.address,sizeof(bond.address));
        memcpy(reply.link_key,bond.key,sizeof(bond.key));
        security_command(f,a,s,BT_HCI_OP_LINK_KEY_REPLY,&reply,sizeof(reply));
        uint8_t ack[]={1,0x0b,0x04,0,1,2,3,4,5,6};
        event(f,HCI_EV_CMD_COMPLETE,ack,sizeof(ack));astep(a);
    }else{
        confirmation(f,a,s,bond.address);
        uint8_t complete[7]={0};
        memcpy(complete+1,bond.address,sizeof(bond.address));
        event(f,0x36,complete,sizeof(complete));astep(a);
        struct bt_hci_evt_link_key_notify key={.key_type=sc ? BT_LK_UNAUTH_COMBINATION_P256 : BT_LK_UNAUTH_COMBINATION_P192};
        memcpy(key.bdaddr.val,bond.address,sizeof(bond.address));
        memcpy(key.link_key,bond.key,sizeof(bond.key));
        event(f,0x18,&key,sizeof(key));astep(a);
    }
    assert(bt_security_bond(s,gen,&result,&restored)==0 && restored==99);
    const uint8_t authenticated[]={0,0x23,0};
    event(f,0x06,authenticated,sizeof(authenticated));astep(a);
    const uint8_t enable[]={0x23,0,1};
    security_command(f,a,s,BT_HCI_OP_SET_CONN_ENCRYPT,enable,sizeof(enable));
    cs(f,BT_HCI_OP_SET_CONN_ENCRYPT,1,0);astep(a);
    const uint8_t encrypted[]={0,0x23,0,sc ? 2 : 1};
    event(f,0x08,encrypted,sizeof(encrypted));astep(a);
    security_command(f,a,s,0x1408,handle,sizeof(handle));
    assert(bt_security_bond(s,gen,&result,&restored)==0 && restored==99);
    const uint8_t size[]={1,0x08,0x14,0,0x23,0,SS_CLASSIC_LINK_KEY_BYTES};
    event(f,HCI_EV_CMD_COMPLETE,size,sizeof(size));astep(a);
    assert(bt_security_bond(s,gen,&result,&restored)==1 && restored==(unsigned)use_saved);
    assert(!memcmp(&result,&bond,sizeof(result)));
    const unsigned terminal=SS_CLASSIC_PAIR_AUTH_COMPLETE|SS_CLASSIC_PAIR_ENCRYPTION|SS_CLASSIC_PAIR_KEY_SIZE;
    assert((s->trace.steps&terminal)==terminal && !s->trace.auth_status && s->trace.encryption==encrypted[3]);
    if(use_saved)
        assert((s->trace.steps&SS_CLASSIC_PAIR_KEY_REPLY) && !(s->trace.steps&SS_CLASSIC_PAIR_NEW_KEY));
    else
        assert((s->trace.steps&SS_CLASSIC_PAIR_NEW_KEY) && s->trace.key_type==
            (sc ? BT_LK_UNAUTH_COMBINATION_P256 : BT_LK_UNAUTH_COMBINATION_P192));
    assert(bt_security_bond(s,gen+1,&result,&restored)==0);
    /* Core 5.4 Vol 4 Part E 7.7.39: the controller paused and resumed encryption on the live link. The link stays
     * authorized, so an open voice link carries on, from the event through the new key size. */
    uint64_t owner=0;
    unsigned secure=9;
    const uint8_t refreshed[]={0,0x23,0};
    event(f,0x30,refreshed,sizeof(refreshed));astep(a);
    assert(bt_security_authorized(s,gen,&owner,&secure)==1 && owner==gen && secure==(unsigned)sc);
    security_command(f,a,s,0x1408,handle,sizeof(handle));
    assert(bt_security_authorized(s,gen,&owner,&secure)==1);
    event(f,HCI_EV_CMD_COMPLETE,size,sizeof(size));astep(a);
    assert(bt_security_authorized(s,gen,&owner,&secure)==1 && !s->fatal && !s->pending);
    /* 7.7.8: Encryption Change is an encryption that started, so the link waits for its key size. */
    event(f,0x08,encrypted,sizeof(encrypted));astep(a);
    assert(bt_security_authorized(s,gen,&owner,&secure)==0);
    security_command(f,a,s,0x1408,handle,sizeof(handle));
    assert(bt_security_authorized(s,gen,&owner,&secure)==0);
    event(f,HCI_EV_CMD_COMPLETE,size,sizeof(size));astep(a);
    assert(bt_security_authorized(s,gen,&owner,&secure)==1);
    /* 7.7.23: the peer authenticates too. It gets the key in use, and the link stays authorized. */
    event(f,0x17,bond.address,sizeof(bond.address));astep(a);
    struct bt_hci_cp_link_key_reply held={0};
    memcpy(held.bdaddr.val,bond.address,sizeof(bond.address));
    memcpy(held.link_key,bond.key,sizeof(bond.key));
    security_command(f,a,s,BT_HCI_OP_LINK_KEY_REPLY,&held,sizeof(held));
    const uint8_t replied[]={1,0x0b,0x04,0,1,2,3,4,5,6};
    event(f,HCI_EV_CMD_COMPLETE,replied,sizeof(replied));astep(a);
    assert(bt_security_authorized(s,gen,&owner,&secure)==1 && !s->fatal && !s->pending);
    /* It may ask while a command waits, and hold that command's status until it has the key: the answer goes beside the
     * command once a credit allows it, also for a link whose Disconnect is the waiting command. */
    for(unsigned ending=0;ending<1u+key_while_ending;++ending){
        const uint8_t inquiry[]={0x33,0x8b,0x9e,1,0},none[]={0,0,0},room[]={4,0,0};
        if(ending)assert(bt_acl_disconnect(a,gen,10000)==1);
        else assert(bt_hci_request(&f->hci,0x0401,inquiry,5,10000)==1);
        astep(a);astep(a);assert(f->hci.command==BT_HCI_WAITING);const uint64_t waiting=f->hci.command_tag;
        event(f,HCI_EV_CMD_COMPLETE,none,3);astep(a);
        event(f,0x17,bond.address,sizeof(bond.address));astep(a);
        const size_t sent=f->tn;assert(bt_security_service(s,10000)==1 && !s->pending);astep(a);assert(f->tn==sent);
        event(f,HCI_EV_CMD_COMPLETE,room,3);astep(a);
        security_command(f,a,s,BT_HCI_OP_LINK_KEY_REPLY,&held,sizeof(held));
        assert(f->hci.command==BT_HCI_WAITING && f->hci.command_tag==waiting && f->hci.credits==3);
        event(f,HCI_EV_CMD_COMPLETE,replied,sizeof(replied));astep(a);
        assert(!s->pending && !s->count && !s->fatal && f->hci.command==BT_HCI_WAITING);
        if(ending)return;
        const uint8_t accepted[]={0,1,1,4};event(f,HCI_EV_CMD_STATUS,accepted,4);astep(a);
        assert(f->hci.command==BT_HCI_IDLE && !s->fatal);
        for(unsigned i=0;i<f->hci.transport.count;++i)if(f->hci.transport.records[i].owner==BT_H4_OWNED)
            assert(bt_hci_release(&f->hci,f->hci.transport.records[i].serial)==1);
    }
    {   /* The answer goes before this link's other commands, which wait for the same status. */
        const uint8_t inquiry[]={0x33,0x8b,0x9e,1,0},room[]={4,0,0},accepted[]={0,1,1,4};
        assert(bt_hci_request(&f->hci,0x0401,inquiry,5,10000)==1);astep(a);astep(a);
        event(f,HCI_EV_CMD_COMPLETE,room,3);astep(a);
        event(f,0x08,encrypted,sizeof(encrypted));astep(a);
        event(f,0x17,bond.address,sizeof(bond.address));astep(a);
        security_command(f,a,s,BT_HCI_OP_LINK_KEY_REPLY,&held,sizeof(held));
        event(f,HCI_EV_CMD_COMPLETE,replied,sizeof(replied));astep(a);
        event(f,HCI_EV_CMD_STATUS,accepted,4);astep(a);
        for(unsigned i=0;i<f->hci.transport.count;++i)if(f->hci.transport.records[i].owner==BT_H4_OWNED)
            assert(bt_hci_release(&f->hci,f->hci.transport.records[i].serial)==1);
        security_command(f,a,s,0x1408,handle,sizeof(handle));
        event(f,HCI_EV_CMD_COMPLETE,size,sizeof(size));astep(a);
        assert(bt_security_authorized(s,gen,&owner,&secure)==1 && !s->fatal && !s->count);
    }
    assert(bt_security_bond(s,gen,&result,&restored)==1 && restored==(unsigned)use_saved);
    if(use_saved){
        /* A refresh that leaves a short key still ends it. */
        const uint8_t brief[]={1,0x08,0x14,0,0x23,0,SS_CLASSIC_LINK_KEY_BYTES-1};
        event(f,0x30,refreshed,sizeof(refreshed));astep(a);
        security_command(f,a,s,0x1408,handle,sizeof(handle));
        event(f,HCI_EV_CMD_COMPLETE,brief,sizeof(brief));
        assert(bt_acl_step(a,64,10000)==-1 && s->fatal && bt_security_authorized(s,gen,&owner,&secure)==-1);
        assert(s->encryption_changes==3 && s->encryption_refreshes==2);
        return;
    }
    /* The link is lost (Connection Timeout). The ended generation detaches,
     * its slot retires, and the peer's next connection restores this
     * session's new key from the key table with no new pairing. */
    assert(bt_security_detach(s,gen)==-1); /* Still connected. */
    struct hci_ev_disconn_complete lost={0,0x23,0x08};
    event(f,HCI_EV_DISCONN_COMPLETE,&lost,sizeof(lost));astep(a);
    assert(slot_of(a,gen)->state==BT_ACL_CLOSED && s->connections[0].br.link_key);
    assert(bt_security_detach(s,gen)==1 && bt_security_detach(s,gen)==-1 && !s->connections[0].attached);
    assert(bt_acl_retire(a,gen)==1 && !slot_of(a,gen));
    uint64_t again=begin_connect_types(f,a,1,0x331e);
    assert(again>gen && bt_security_attach(s,again)==1);
    connected(f,a,again,0x24);
    assert(!s->connections[0].key_verified && bt_security_authorized(s,again,&owner,&secure)==0);
    assert(bt_security_start(s,again)==1);
    const uint8_t next[]={0x24,0};
    security_command(f,a,s,BT_HCI_OP_AUTH_REQUESTED,next,sizeof(next));
    cs(f,BT_HCI_OP_AUTH_REQUESTED,1,0);astep(a);
    event(f,0x17,bond.address,sizeof(bond.address));astep(a);
    struct bt_hci_cp_link_key_reply reply={0};
    memcpy(reply.bdaddr.val,bond.address,sizeof(bond.address));
    memcpy(reply.link_key,bond.key,sizeof(bond.key));
    security_command(f,a,s,BT_HCI_OP_LINK_KEY_REPLY,&reply,sizeof(reply));
    uint8_t ack[]={1,0x0b,0x04,0,1,2,3,4,5,6};
    event(f,HCI_EV_CMD_COMPLETE,ack,sizeof(ack));astep(a);
    const uint8_t again_authenticated[]={0,0x24,0};
    event(f,0x06,again_authenticated,sizeof(again_authenticated));astep(a);
    const uint8_t again_enable[]={0x24,0,1};
    security_command(f,a,s,BT_HCI_OP_SET_CONN_ENCRYPT,again_enable,sizeof(again_enable));
    cs(f,BT_HCI_OP_SET_CONN_ENCRYPT,1,0);astep(a);
    const uint8_t again_encrypted[]={0,0x24,0,sc ? 2 : 1};
    event(f,0x08,again_encrypted,sizeof(again_encrypted));astep(a);
    assert(bt_security_authorized(s,again,&owner,&secure)==0);
    security_command(f,a,s,0x1408,next,sizeof(next));
    const uint8_t again_size[]={1,0x08,0x14,0,0x24,0,SS_CLASSIC_LINK_KEY_BYTES};
    event(f,HCI_EV_CMD_COMPLETE,again_size,sizeof(again_size));astep(a);
    assert(bt_security_bond(s,again,&result,&restored)==1 && restored==1);
    assert(!memcmp(&result,&bond,sizeof(result)));
    assert((s->trace.steps&SS_CLASSIC_PAIR_KEY_REPLY) && !(s->trace.steps&SS_CLASSIC_PAIR_NEW_KEY));
}
static void refused_bond(struct fixture *f,struct bt_acl *a,struct bt_security *s,unsigned mode)
{
    configured(f,a,s);
    uint64_t gen=begin_connect_types(f,a,1,0x331e);
    assert(bt_security_attach(s,gen)==1);
    connected(f,a,gen,0x23);
    assert(bt_security_start(s,gen)==1);
    const uint8_t handle[]={0x23,0};
    security_command(f,a,s,BT_HCI_OP_AUTH_REQUESTED,handle,sizeof(handle));
    cs(f,BT_HCI_OP_AUTH_REQUESTED,1,0);astep(a);
    confirmation(f,a,s,s->policy.peer);
    const uint8_t auth[]={0x05,0x23,0}; /* Authentication Failure. */
    uint8_t pairing[]={0x05,0,0,0,0,0,0};
    memcpy(pairing+1,s->policy.peer,6);
    if(mode==2)++pairing[1];
    if(mode==1)event(f,0x06,auth,sizeof(auth));
    else event(f,0x36,pairing,sizeof(pairing));
    if(mode==2){    /* Another peer's, whose link has gone: no link ends. */
        astep(a);assert(!bt_security_refusal(s,gen) && !s->fatal && !bt_acl_receive(a));
        return;
    }
    if(mode==3){
        assert(bt_acl_step(a,64,10000)==-1 && s->fatal && a->fault_record);
        return;
    }
    astep(a);
    assert(bt_security_refusal(s,gen)==0x05 && !s->fatal);
    if(mode==1)
        assert((s->trace.steps&SS_CLASSIC_PAIR_AUTH_COMPLETE) && s->trace.auth_status==0x05);
    else
        assert((s->trace.steps&SS_CLASSIC_PAIR_SSP_COMPLETE) && s->trace.ssp_status==0x05);
    struct ss_classic_bond bond={0};
    unsigned restored=9;
    assert(!bt_security_bond(s,gen,&bond,&restored) && restored==9);
    assert(bt_acl_disconnect(a,gen,3000)==1);
    astep(a);astep(a);
    assert(f->hci.opcode==HCI_OP_DISCONNECT);
    cs(f,HCI_OP_DISCONNECT,1,0);astep(a);
    /* The other completion can follow Disconnect's Command Status. */
    if(mode==0)event(f,0x06,auth,sizeof(auth));
    else event(f,0x36,pairing,sizeof(pairing));
    astep(a);
    assert(bt_security_refusal(s,gen)==0x05 && !s->fatal);
    disconnect_event(f,0x23);astep(a);
    assert(bt_security_stop(s,3000)==1 && bt_acl_stop(a,3000)==1);
    assert(bt_acl_quiescent(a)==1 && bt_security_quiescent(s)==1);
}

static void expire_pairing(struct fixture *f,struct bt_acl *a,struct bt_security *s)
{
    configured(f,a,s);
    uint64_t gen=begin_connect_types(f,a,1,0x331e);
    assert(bt_security_attach(s,gen)==1);
    connected(f,a,gen,0x23);
    assert(bt_security_start(s,gen)==1);
    const uint8_t handle[]={0x23,0};
    security_command(f,a,s,BT_HCI_OP_AUTH_REQUESTED,handle,sizeof(handle));
    cs(f,BT_HCI_OP_AUTH_REQUESTED,1,0);astep(a);
    assert(s->trace.steps==SS_CLASSIC_PAIR_AUTH_REQUEST);
    assert(bt_security_stop(s,3000)==1 && bt_acl_disconnect(a,gen,3000)==1);
    astep(a);astep(a);
    assert(f->hci.opcode==HCI_OP_DISCONNECT);
    cs(f,HCI_OP_DISCONNECT,1,0);astep(a);

    /* Late events may arrive while the Disconnect is pending. They cannot
     * queue a new SSP command or publish an authenticated connection. */
    event(f,0x17,s->policy.peer,sizeof(s->policy.peer));astep(a);
    /* The controller may hold its Disconnect for the key, so it hears that there is none. */
    security_command(f,a,s,BT_HCI_OP_LINK_KEY_NEG_REPLY,s->policy.peer,6);
    const uint8_t none[]={1,0x0c,0x04,0,1,2,3,4,5,6};
    event(f,HCI_EV_CMD_COMPLETE,none,sizeof(none));astep(a);
    const uint8_t auth[]={0x02,0x23,0}; /* Unknown Connection Identifier. */
    event(f,0x06,auth,sizeof(auth));astep(a);
    assert(s->trace.steps==(SS_CLASSIC_PAIR_AUTH_REQUEST|SS_CLASSIC_PAIR_KEY_REQUEST|
        SS_CLASSIC_PAIR_KEY_NEGATIVE|SS_CLASSIC_PAIR_AUTH_COMPLETE) && s->trace.auth_status==0x02);
    assert(!s->count && !s->pending && !s->connections[0].authenticated && !s->connections[0].br.link_key);
    disconnect_event(f,0x23);astep(a);
    assert(bt_security_quiescent(s)==1 && !bt_security_unbind(s));
    assert(bt_security_detach(s,gen)==1 && bt_acl_retire(a,gen)==1);
    const struct bt_security_policy next={.peer={6,5,4,3,2,1},.minimum_level=3,.deadline=3000};
    assert(bt_security_unbind(s)==1 && s->configured && !s->stopping);
    assert(bt_security_bind(s,&next)==1 && !s->trace.steps);
    assert(bt_security_service(s,3000)==1 && s->configured && !s->pending);
}

/* What a peer does, or its link's end at that moment, refuses that link only: the owner then disconnects it. */
static void link_refusals(struct fixture *f,struct bt_acl *a,struct bt_security *s,unsigned which)
{
    configured(f,a,s);
    uint64_t gen=begin_connect_types(f,a,1,0x331e);assert(bt_security_attach(s,gen)==1);connected(f,a,gen,0x23);
    uint8_t key[23]={1,2,3,4,5,6};for(unsigned i=6;i<22;++i)key[i]=(uint8_t)i;key[22]=4;
    const uint8_t handle[]={0x23,0},authenticated[]={0,0x23,0},enable[]={0x23,0,1},encrypted[]={0,0x23,0,1};
    unsigned expected=0;
    if(which==0){key[22]=6;event(f,0x18,key,sizeof(key));astep(a);expected=0x18;}     /* a kind of key nobody asked for */
    else {
        event(f,0x18,key,sizeof(key));astep(a);assert(bt_security_start(s,gen)==1);
        security_command(f,a,s,BT_HCI_OP_AUTH_REQUESTED,handle,2);
        if(which==1){cs(f,BT_HCI_OP_AUTH_REQUESTED,1,2);astep(a);expected=2;}         /* the link has just ended */
        else {
            cs(f,BT_HCI_OP_AUTH_REQUESTED,1,0);astep(a);event(f,0x06,authenticated,3);astep(a);
            security_command(f,a,s,BT_HCI_OP_SET_CONN_ENCRYPT,enable,3);
            if(which==2){cs(f,BT_HCI_OP_SET_CONN_ENCRYPT,1,2);astep(a);expected=2;}
            else {
                cs(f,BT_HCI_OP_SET_CONN_ENCRYPT,1,0);astep(a);
                const uint8_t failed[]={0x06,0x23,0,0};
                if(which==3){event(f,0x08,failed,4);astep(a);expected=6;}
                else {
                    event(f,0x08,encrypted,4);astep(a);security_command(f,a,s,0x1408,handle,2);
                    const uint8_t gone[]={1,0x08,0x14,2,0x23,0,0},brief[]={1,0x08,0x14,0,0x23,0,7},size[]={1,0x08,0x14,0,0x23,0,16};
                    event(f,HCI_EV_CMD_COMPLETE,which==4?gone:which==5?brief:size,7);astep(a);
                    expected=which==4?2:5;
                    if(which>=6){
                        uint64_t owner;unsigned secure;assert(bt_security_authorized(s,gen,&owner,&secure)==1);
                        const uint8_t off[]={0,0x23,0,0};
                        if(which==6){event(f,0x08,off,4);astep(a);}                /* the peer turns encryption off */
                        else {event(f,0x31,s->policy.peer,6);astep(a);expected=0x18;}    /* or pairs again */
                        assert(!bt_security_authorized(s,gen,&owner,&secure));
                    }
                }
            }
        }
    }
    assert(!s->fatal && !s->count && !s->pending && bt_security_refusal(s,gen)==(int)expected);
    /* A refused link's key is not used again, and the controller hears so. */
    event(f,0x17,s->policy.peer,6);astep(a);
    security_command(f,a,s,BT_HCI_OP_LINK_KEY_NEG_REPLY,s->policy.peer,6);
    const uint8_t none[]={1,0x0c,0x04,0,1,2,3,4,5,6};event(f,HCI_EV_CMD_COMPLETE,none,sizeof(none));astep(a);
    assert(!s->fatal && !s->count && !s->pending && bt_security_refusal(s,gen)==(int)expected);
    assert(bt_acl_disconnect(a,gen,3000)==1);astep(a);astep(a);
    const uint8_t off[]={0,0x23,0,0};event(f,0x08,off,4);astep(a);                 /* a late event of the ending link */
    cs(f,HCI_OP_DISCONNECT,1,0);astep(a);disconnect_event(f,0x23);astep(a);
    event(f,0x31,s->policy.peer,6);astep(a);                                       /* and one after its end */
    assert(!s->fatal && bt_security_detach(s,gen)==1 && bt_acl_retire(a,gen)==1);
}

/* Unbind turns page scan off and empties the key table; bind names another peer and turns it on again. Nothing else is sent. */
static void another_peer(struct fixture *f,struct bt_acl *a,struct bt_security *s)
{
    page_scan_last(f,a,s);
    struct ss_classic_bond record={.address={1,2,3,4,5,6},.key={0x41}};
    assert(bt_security_import_bond(s,&record)==1 && s->keys[0].val[0]==0x41);
    struct bt_security_policy next={.peer={6,5,4,3,2,1},.minimum_level=2,.deadline=s->deadline,.report_refusal=1,.page_scan=1};
    assert(bt_security_bind(s,&next)==-1 && bt_security_unbind(s)==1 && !s->configured);
    for(unsigned i=0;i<s->key_count;++i)for(unsigned j=0;j<16;++j)assert(!s->keys[i].val[j]);
    assert(bt_security_bind(s,&next)==-1 && bt_security_unbind(s)==-1);
    for(unsigned scan=0;scan<=2;scan+=2){
        assert(bt_security_service(s,10000)==1 && s->pending);astep(a);
        assert(f->hci.opcode==0x0c1a && f->tx[f->tn-1]==scan);cc(f,0x0c1a,1,1,0);astep(a);
        assert(bt_security_service(s,10000)==1 && s->configured && !s->pending && !s->count);
        if(!scan)assert(bt_security_bind(s,&next)==1 && !s->configured && !memcmp(s->policy.peer,next.peer,6));
    }
    assert(bt_security_bind(s,&next)==-1 && bt_security_import_bond(s,&record)==1);
}

/* A saved peer opens the link and secures it. This side asks for nothing, or (both) its channel request came first and
 * this side's own authentication crosses the peer's. */
static void peer_secures(struct fixture *f,struct bt_acl *a,struct bt_security *s,int both)
{
    const struct ss_classic_bond bond={.address={1,2,3,4,5,6},.key={0x91,0x92,0x93}};
    assert(bt_security_import_bond(s,&bond)==1);
    configure_security(f,a,s,0);
    uint64_t gen=begin_connect_types(f,a,1,0x331e);assert(bt_security_attach(s,gen)==1);connected(f,a,gen,0x23);
    const uint8_t handle[]={0x23,0},authenticated[]={0,0x23,0},encrypted[]={0,0x23,0,1};
    assert(bt_security_expect(s,gen)==1 && bt_security_expect(s,gen)==1);
    astep(a);assert(bt_security_service(s,3000)==1 && !s->count && !s->pending);
    if(both){
        assert(bt_security_start(s,gen)==1);security_command(f,a,s,BT_HCI_OP_AUTH_REQUESTED,handle,2);
        cs(f,BT_HCI_OP_AUTH_REQUESTED,1,0);astep(a);
    }
    event(f,0x17,bond.address,6);astep(a);
    struct bt_hci_cp_link_key_reply reply={0};
    memcpy(reply.bdaddr.val,bond.address,6);memcpy(reply.link_key,bond.key,sizeof(bond.key));
    security_command(f,a,s,BT_HCI_OP_LINK_KEY_REPLY,&reply,sizeof(reply));
    const uint8_t replied[]={1,0x0b,0x04,0,1,2,3,4,5,6},size[]={1,0x08,0x14,0,0x23,0,16};
    event(f,HCI_EV_CMD_COMPLETE,replied,sizeof(replied));astep(a);
    uint64_t owner;unsigned secure;
    event(f,0x08,encrypted,4);astep(a);security_command(f,a,s,0x1408,handle,2);
    assert(bt_security_authorized(s,gen,&owner,&secure)==0);
    event(f,HCI_EV_CMD_COMPLETE,size,7);astep(a);
    assert(bt_security_authorized(s,gen,&owner,&secure)==1 && owner==gen);
    if(both){event(f,0x06,authenticated,3);astep(a);}
    assert(bt_security_service(s,3000)==1 && !s->count && !s->pending && !bt_security_refusal(s,gen));
    assert(bt_security_authorized(s,gen,&owner,&secure)==1);
}
int main(int argc,char **argv)
{
    (void)incoming_regression_main;assert(argc==2);unsigned which=(unsigned)atoi(argv[1]);
    struct fixture f;struct bt_acl a;struct bt_security s;atomic_uint recovery;
    enum { KEYS = 5 };
    struct bt_keys_link_key keys[KEYS];
    setup(&f,&a,&s,&recovery,keys,KEYS,(which>=12 && which<=14)||which==16||which>=20);
    if(which==0){
        f.current=0;assert(bt_security_stop(&s,3000)==1);f.current=1;
        assert(bt_security_service(&s,3000)==1 && !s.count && !s.pending && !s.configured);
        assert(bt_acl_stop(&a,3000)==1 && bt_security_quiescent(&s)==1);
    }else if(which==1 || which==2){
        assert(bt_security_service(&s,10000)==1 && s.pending);astep(&a);
        uint64_t original=s.command_deadline;assert(bt_security_stop(&s,3000)==1);
        assert(bt_security_stop(&s,5000)==1 && s.deadline==3000 && s.command_deadline==original);
        assert(bt_security_quiescent(&s)==0);
        if(which==2){f.now=original;assert(bt_security_step(&s,64,3000)==-1 && bt_security_quiescent(&s)==-1);}
        else{
            cc(&f,0x0c56,1,1,0);astep(&a);assert(bt_security_service(&s,3000)==1);
            assert(s.configuration_stage==1 && !s.configured && !s.count && !s.pending);
            assert(bt_acl_stop(&a,3000)==1 && bt_security_quiescent(&s)==1);
        }
    }else if(which==7){
        struct ss_classic_bond record={.key={0x41}};
        for(unsigned i=0;i<KEYS;++i){
            record.address[0]=(uint8_t)(i+1);
            assert(bt_security_import_bond(&s,&record)==1);
            assert(keys[i].addr.val[0]==record.address[0] && keys[i].val[0]==0x41);
        }
        record.address[0]=KEYS+1;
        assert(bt_security_import_bond(&s,&record)==0);
        record.address[0]=1;record.key[0]=0x42;
        record.flags=SS_CLASSIC_BOND_AUTHENTICATED|SS_CLASSIC_BOND_SECURE_CONNECTIONS;
        assert(bt_security_import_bond(&s,&record)==1);
        assert(keys[0].val[0]==0x42 && keys[0].flags==(BT_LINK_KEY_AUTHENTICATED|BT_LINK_KEY_SC));
        record.flags=0x80;
        assert(bt_security_import_bond(&s,&record)==-1);
    }else if(which==8 || which==9 || which==10 || which==11){
        secure_bond(&f,&a,&s,which==9 || which==11,which>=10);
    }else if(which==19){
        key_while_ending=1;secure_bond(&f,&a,&s,0,1);
    }else if(which>=12 && which<=15){
        refused_bond(&f,&a,&s,which-12);
    }else if(which==16){
        expire_pairing(&f,&a,&s);
    }else if(which==17){
        page_scan_last(&f,&a,&s);
    }else if(which==18){
        another_peer(&f,&a,&s);
    }else if(which>=28){
        peer_secures(&f,&a,&s,which==29);
    }else if(which>=20){
        link_refusals(&f,&a,&s,which-20);
    }else if(which==5 || which==6){
        configured(&f,&a,&s);uint64_t gen=begin_connect_types(&f,&a,1,0x331e);
        assert(bt_security_attach(&s,gen)==1);
        cs(&f,HCI_OP_CREATE_CONN,1,0x0c);astep(&a);assert(a.links[0].state==BT_ACL_CLOSED);
        struct bt_acl_peer peer={{1,2,3,4,5,6},1,0,0x8123};uint64_t replacement=0;
        assert(bt_acl_connect(&a,&peer,5000,&replacement)==1 && replacement!=gen);
        if(which==6)assert(bt_security_attach(&s,replacement)==1);
        assert(bt_security_stop(&s,3000)==1 && bt_acl_stop(&a,3000)==1);
        assert(bt_acl_quiescent(&a)==1 && bt_security_quiescent(&s)==(which==6?1:-1));
    }else{
        configured(&f,&a,&s);uint64_t gen=begin_connect_types(&f,&a,1,0x331e);
        assert(bt_security_attach(&s,gen)==1);connected(&f,&a,gen,0x23);
        uint8_t key[23]={1,2,3,4,5,6};for(unsigned i=6;i<22;++i)key[i]=(uint8_t)i;key[22]=4;
        event(&f,0x18,key,sizeof(key));astep(&a);
        struct bt_keys_link_key *saved=s.connections[0].br.link_key;assert(saved);
        uint8_t retained_key[16];memcpy(retained_key,saved->val,16);
        assert(bt_security_start(&s,gen)==1 && bt_security_service(&s,10000)==1);astep(&a);
        assert(f.hci.opcode==0x0411);cs(&f,0x0411,1,0);astep(&a);
        assert(bt_security_stop(&s,3000)==1 && bt_security_start(&s,gen)==-1);
        if(which==4){event(&f,0x31,key,6);assert(bt_acl_step(&a,64,3000)==-1 && bt_security_quiescent(&s)==-1);}
        else{
            uint8_t authenticated[]={0,0x23,0};event(&f,0x06,authenticated,sizeof(authenticated));astep(&a);
            assert(s.connections[0].authenticated && !s.count && !s.pending);
            assert(bt_acl_stop(&a,3000)==1);astep(&a);astep(&a);
            cs(&f,HCI_OP_DISCONNECT,1,0);astep(&a);disconnect_event(&f,0x23);astep(&a);
            assert(bt_acl_quiescent(&a)==1 && bt_security_quiescent(&s)==1);
            assert(!s.connections[0].authenticated && !s.connections[0].encrypt);
            assert(s.connections[0].br.link_key==saved && !memcmp(saved->val,retained_key,16));
        }
    }
    printf("Bluetooth security return case %u passed.\n",which);return 0;
}
