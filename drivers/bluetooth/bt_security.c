/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_stack_callbacks.h"
#include "bt_security.h"
#include "bt_bond_record.h"
#include "bt_classic_memory.h"
#include "a733_range.h"
_Static_assert(sizeof(((struct bt_keys_link_key *)0)->val) == SS_CLASSIC_LINK_KEY_BYTES,
               "SDK uses the HCI BR/EDR Link Key width");
_Static_assert(sizeof(((struct bt_hci_evt_link_key_notify *)0)->link_key) == SS_CLASSIC_LINK_KEY_BYTES,
               "HCI Link Key Notification width");
enum { AUTHENTICATION_FAILURE=0x05, PAIRING_NOT_ALLOWED=0x18 };   /* Core 5.4 Vol 1 Part F 1.3 */
static struct bt_security *active;
const bt_addr_t bt_security_any_address={{0}};
static int fault(struct bt_security *s)
{if(s&&s->self==s){atomic_fetch_or_explicit(s->recovery,4,memory_order_acq_rel);s->fatal=1;}return -1;}
static int owner(const struct bt_security *s)
{return s&&s->self==s&&s==active&&xTaskGetCurrentTaskHandle()==s->owner;}
struct bt_keys_link_key *bt_security_key_pool(void)
{return owner(active)?active->keys:NULL;}
unsigned bt_security_key_count(void)
{return owner(active)?active->key_count:0;}
static int storage_disjoint(const struct bt_security *s,const void *p,size_t n)
{
    return bt_range_disjoint_empty(s,sizeof(*s),p,n)&&
        bt_range_disjoint_empty(s->connections,s->acl->link_count*sizeof(*s->connections),p,n)&&
        bt_range_disjoint_empty(s->keys,s->key_count*sizeof(*s->keys),p,n);
}
static int live(struct bt_security *s)
{
    if(!owner(s)||s->fatal||(atomic_load_explicit(s->recovery,memory_order_acquire)&4)||
        s->acl->state!=BT_ACL_ACTIVE||s->acl->hci->security_owner!=s||s->acl->security_context!=s)return 0;
    struct bt_h4 *h=&s->acl->hci->transport;
    if(h->binding.firmware_generation!=s->firmware_generation||h->binding.uart_generation!=s->uart_generation||
        SS_STACK_LOAD(bt_h4_binding.current, h->binding.current)(h->binding.context,s->firmware_generation,s->uart_generation)!=1||
        !a733_deadline_admit(h->now,&s->now,s->deadline))return 0;
    return 1;
}
static struct bt_acl_link *actual(struct bt_security *s,const struct bt_conn *c)
{
    for(unsigned i=0;i<s->acl->link_count;++i){struct bt_acl_link *l=&s->acl->links[i];
        if(l->generation==c->acl_generation&&!memcmp(l->peer.address,c->br.dst.val,6)&&
            l->state!=BT_ACL_UNUSED&&l->state!=BT_ACL_CLOSED&&
            (!c->authenticated||(l->state==BT_ACL_CONNECTED&&l->handle_valid&&l->handle==c->handle)))return l;}
    return NULL;
}
static struct bt_conn *connection(struct bt_security *s,uint64_t generation)
{for(unsigned i=0;i<s->acl->link_count;++i)if(s->connections[i].attached&&s->connections[i].acl_generation==generation)return &s->connections[i];return NULL;}
int bt_security_retain(struct bt_security *s)
{if(!owner(s))return -1;return fault(s);}
/* Upstream port functions execute only synchronously inside this sole owner.
 * Ref counts guard callback/lookup borrows, never free or reclaim connections. */
struct bt_conn *bt_conn_lookup_addr_br(const bt_addr_t *address)
{
    struct bt_security *s=active;if(!live(s))return NULL;
    for(unsigned i=0;i<s->acl->link_count;++i){struct bt_conn *c=&s->connections[i];
        if(c->attached&&bt_addr_eq(&c->br.dst,address)&&actual(s,c)){++c->references;return c;}}
    return NULL;
}
struct bt_conn *bt_conn_lookup_handle(uint16_t handle,unsigned type)
{
    struct bt_security *s=active;if(type!=BT_CONN_TYPE_BR||!live(s))return NULL;
    for(unsigned i=0;i<s->acl->link_count;++i){struct bt_conn *c=&s->connections[i];struct bt_acl_link *l=actual(s,c);
        if(c->attached&&l&&l->state==BT_ACL_CONNECTED&&l->handle_valid&&l->handle==handle){c->handle=handle;++c->references;return c;}}
    return NULL;
}
void bt_conn_unref(struct bt_conn *c)
{if(!owner(active)||!c||!c->references){(void)fault(active);return;}--c->references;}
bool bt_conn_is_type(struct bt_conn *c,unsigned type){return c&&c->attached&&type==BT_CONN_TYPE_BR;}
/* The peer's security failed: its link ends, which the owner does on bt_security_refusal(). */
static int refuse(struct bt_security *s,struct bt_conn *c,unsigned status)
{
    if(!s->policy.report_refusal)return fault(s);
    if(c&&!c->refusal)c->refusal=(uint8_t)status;
    return 1;
}
int bt_conn_disconnect(struct bt_conn *c,uint8_t reason)
{return refuse(active,c,reason)==1?0:-1;}
void bt_conn_security_changed(struct bt_conn *c,uint8_t status,enum bt_security_err error)
{(void)error;if(status)(void)refuse(active,c,status);}
enum bt_security_err bt_security_err_get(uint8_t status)
{return status?BT_SECURITY_ERR_AUTHENTICATION:BT_SECURITY_ERR_SUCCESS;}
unsigned bt_l2cap_br_get_max_sec_level(void){return active->policy.minimum_level;}
bool br_sufficient_key_size(struct bt_conn *c)
{
    /* Adapted from Zephyr br.c br_sufficient_key_size: the blocking command
     * has already completed for this exact live handle before this query. */
    return c->key_verified&&(c->required_sec_level==BT_SECURITY_L4?c->key_size==16:c->key_size>=16);
}
struct net_buf *bt_hci_cmd_alloc(int timeout)
{
    (void)timeout;struct bt_security *s=active;
    if(!live(s)||s->allocated||s->count>=BT_SECURITY_COMMANDS){(void)fault(s);return NULL;}
    s->allocation=(struct net_buf){0};s->allocation.data=s->allocation.bytes;s->allocated=1;return &s->allocation;
}
void *net_buf_add(struct net_buf *b,size_t n)
{
    if(!owner(active)||b!=&active->allocation||!active->allocated||n>sizeof(b->bytes)-b->len){(void)fault(active);return NULL;}
    void *p=b->data+b->len;b->len+=n;return p;
}
int bt_hci_cmd_send_sync(uint16_t opcode,struct net_buf *b,struct net_buf **response)
{
    struct bt_security *s=active;
    if(!live(s)||b!=&s->allocation||!s->allocated||response||s->count>=BT_SECURITY_COMMANDS)return fault(s);
    /* This port advertises NoInputNoOutput. Every positive confirmation is
     * Just Works, including the upstream initiator auto-confirm path. */
    if(opcode==BT_HCI_OP_USER_CONFIRM_REPLY&&!s->policy.allow_just_works)
        opcode=BT_HCI_OP_USER_CONFIRM_NEG_REPLY;
    struct bt_security_command *q=&s->commands[(s->first+s->count)%BT_SECURITY_COMMANDS];
    *q=(struct bt_security_command){.opcode=opcode,.length=(unsigned)b->len};memcpy(q->bytes,b->data,b->len);
    ++s->count;s->allocated=0;return 0;
}
void bt_security_pin_entry(struct bt_conn *c,bool secure)
{
    if((secure&&strlen((const char *)active->policy.pin)!=16)||!active->policy.pin[0]){
        if(bt_ssp_auth_cancel(c)) (void)fault(active);
    } else if(bt_conn_auth_pincode_entry(c,(const char *)active->policy.pin))(void)fault(active);
}
void bt_security_pairing_confirm(struct bt_conn *c)
{if((active->policy.allow_just_works?bt_ssp_auth_pairing_confirm(c):bt_ssp_auth_cancel(c))!=0)(void)fault(active);}
static int prepare(void *ctx)
{struct bt_security *s=ctx;return live(s)?1:fault(s);}
static int release(struct bt_security *s,const struct bt_h4_record *r)
{return bt_hci_release(s->acl->hci,r->serial)==1?1:fault(s);}
static unsigned le16(const uint8_t *p){return (unsigned)p[0]|(unsigned)p[1]<<8;}
static int queue(struct bt_security *s,unsigned op,const uint8_t *p,unsigned n)
{
    struct net_buf *b=bt_hci_cmd_alloc(K_FOREVER);if(!b)return -1;
    void *out=net_buf_add(b,n);if(!out&&n)return -1;if(n)memcpy(out,p,n);
    return bt_hci_cmd_send_sync((uint16_t)op,b,NULL)==0?1:fault(s);
}
static void trace_reply(struct ss_classic_pairing_trace *t, const struct bt_security_command *q)
{
    switch(q->opcode) {
    case BT_HCI_OP_AUTH_REQUESTED: t->steps |= SS_CLASSIC_PAIR_AUTH_REQUEST; break;
    case BT_HCI_OP_LINK_KEY_REPLY: t->steps |= SS_CLASSIC_PAIR_KEY_REPLY; break;
    case BT_HCI_OP_LINK_KEY_NEG_REPLY: t->steps |= SS_CLASSIC_PAIR_KEY_NEGATIVE; break;
    case BT_HCI_OP_IO_CAPABILITY_REPLY:
        t->steps |= SS_CLASSIC_PAIR_LOCAL_IO;
        t->local_io=q->bytes[6]; t->local_oob=q->bytes[7]; t->local_auth=q->bytes[8];
        break;
    case BT_HCI_OP_IO_CAPABILITY_NEG_REPLY: t->steps |= SS_CLASSIC_PAIR_IO_NEGATIVE; break;
    case BT_HCI_OP_USER_CONFIRM_REPLY: t->steps |= SS_CLASSIC_PAIR_CONFIRM_REPLY; break;
    case BT_HCI_OP_USER_CONFIRM_NEG_REPLY: t->steps |= SS_CLASSIC_PAIR_CONFIRM_NEGATIVE; break;
    case 0x1408: t->steps |= SS_CLASSIC_PAIR_KEY_SIZE; break;
    }
}

static void trace_event(struct ss_classic_pairing_trace *t, const uint8_t *p)
{
    switch(p[0]) {
    case 0x06: t->steps |= SS_CLASSIC_PAIR_AUTH_COMPLETE; t->auth_status=p[2]; break;
    case 0x08: t->steps |= SS_CLASSIC_PAIR_ENCRYPTION; t->encryption=p[5]; break;
    case 0x16: t->steps |= SS_CLASSIC_PAIR_PIN_REQUEST; break;
    case 0x17: t->steps |= SS_CLASSIC_PAIR_KEY_REQUEST; break;
    case 0x18: t->steps |= SS_CLASSIC_PAIR_NEW_KEY; t->key_type=p[24]; break;
    case 0x32:
        t->steps |= SS_CLASSIC_PAIR_REMOTE_IO;
        t->remote_io=p[8]; t->remote_oob=p[9]; t->remote_auth=p[10];
        break;
    case 0x33: t->steps |= SS_CLASSIC_PAIR_CONFIRM_REQUEST; break;
    case 0x36: t->steps |= SS_CLASSIC_PAIR_SSP_COMPLETE; t->ssp_status=p[2]; break;
    }
}

/* Core 5.4 Vol 4 Part E 7.1.15 leaves detachment after authentication
 * failure to the host. An attached link can still receive pairing events
 * while its Disconnect is pending. A stopping owner records only the
 * protocol fields and waits for the ACL handle to retire. */
static int ending_pairing(struct bt_security *s,const struct bt_h4_record *r)
{
    const uint8_t *p=r->storage.bytes;
    for(unsigned i=0;i<s->acl->link_count;++i){
        struct bt_conn *c=&s->connections[i];
        const struct bt_acl_link *l=&s->acl->links[i];
        if(!c->attached || l->generation!=c->acl_generation || !l->handle_valid)continue;
        if(!s->stopping && ((!c->refusal && l->state!=BT_ACL_CONNECTED) || c->authenticated))continue;
        if(p[0]==0x06 ? l->handle!=le16(p+3) :
           memcmp(c->br.dst.val,p+2+(p[0]==0x36),6)!=0)continue;
        trace_event(&s->trace,p);
        if(!s->stopping && !c->refusal)c->refusal=p[2];
        return release(s,r);
    }
    return release(s,r);        /* the link has gone already */
}
/* The controller asks for the key of a link that is ending or was refused. It may hold its answer to that link's
 * Disconnect until it has a reply, so it always gets one: the key in use, or none. */
static int ending_key(struct bt_security *s,const struct bt_h4_record *r)
{
    const uint8_t *address=r->storage.bytes+2;
    trace_event(&s->trace,r->storage.bytes);
    for(unsigned i=0;i<s->acl->link_count;++i){
        const struct bt_conn *c=&s->connections[i];const struct bt_acl_link *l=&s->acl->links[i];
        if(!c->attached||memcmp(c->br.dst.val,address,6)||l->generation!=c->acl_generation||l->state==BT_ACL_CLOSED)continue;
        uint8_t key[22];memcpy(key,address,6);
        const unsigned known=c->br.link_key&&!c->refusal;
        if(known)memcpy(key+6,c->br.link_key->val,16);
        if(queue(s,known?BT_HCI_OP_LINK_KEY_REPLY:BT_HCI_OP_LINK_KEY_NEG_REPLY,key,known?22:6)!=1)return -1;
        break;
    }
    return release(s,r);
}
static int event(void *ctx,const struct bt_h4_record *r)
{
    struct bt_security *s=ctx;if(r->type!=4)return 0;
    const uint8_t *p=r->storage.bytes;unsigned e=p[0],n=p[1];
    if(e==0x0e||e==0x0f){
        if(!s->pending)return 0;
        struct bt_security_command *q=&s->commands[s->first];unsigned op=le16(p+(e==0x0f?4:3));
        const unsigned answer=s->acl->hci->answering;
        if(op!=q->opcode||(!answer&&r->tag!=s->tag))return 0;
        if(!live(s)||(!answer&&s->acl->hci->command!=BT_HCI_IDLE))return fault(s);
        /* An answer the controller no longer takes came after its link ended, which it reports itself. */
        const unsigned refused=p[e==0x0f?2:5];
        /* Commands that name a link are refused once it has ended, or when the peer's security does not allow them. */
        const unsigned linked=q->opcode==0x0411||q->opcode==0x0413||q->opcode==0x1408;
        if(refused&&!linked&&!bt_hci_answers(q->opcode))return fault(s);
        if(!(linked&&refused)&&((q->opcode==0x0411||q->opcode==0x0413)?(e!=0x0f||n!=4):(e!=0x0e||n<4)))return fault(s);
        if(linked&&refused){
            struct bt_conn *c=bt_conn_lookup_handle((uint16_t)le16(q->bytes),BT_CONN_TYPE_BR);
            if(refuse(s,c,refused)!=1)return -1;
            if(c)bt_conn_unref(c);
        }else if(q->opcode==0x0c55){if(n!=5||p[6]!=1)return fault(s);}
        else if(q->opcode==0x0c79){if(n!=5||p[6]!=1)return fault(s);}
        else if(q->opcode==0x1004){
            if(n!=14||p[6]!=q->bytes[0])return fault(s);s->extended_pages=p[7];
            if(q->bytes[0]==2)s->secure_supported=!!(p[9]&1);
        } else if(q->opcode==0x1408){
            if(n!=7||le16(q->bytes)!=le16(p+6))return fault(s);
            struct bt_conn *c=bt_conn_lookup_handle((uint16_t)le16(p+6),BT_CONN_TYPE_BR);
            if(c){
                c->key_size=p[8];c->key_verified=1;
                (void)bt_br_update_sec_level(c);        /* ends the link of a key that is too short or too weak */
                bt_conn_unref(c);if(s->fatal)return -1;
            }
        } else if(e==0x0e){
            unsigned expected=(q->opcode>=0x040b&&q->opcode<=0x040e)||(q->opcode>=0x042b&&q->opcode<=0x042f)||q->opcode==0x0434?10:4;
            if(n!=expected)return fault(s);
            if(expected==10&&!refused&&memcmp(p+6,q->bytes,6))return fault(s);
        }
        if(release(s,r)!=1||bt_hci_security_acknowledge(s->acl->hci,s,s->tag)!=1)return fault(s);
        trace_reply(&s->trace,q);
        s->pending=0;s->first=(s->first+1)%BT_SECURITY_COMMANDS;--s->count;
        if(!s->configured)++s->configuration_stage;
        return 1;
    }
    if(e==0x05){
        if(n!=4)return fault(s);
        /* Local Disconnect has already moved the ACL out of CONNECTED, so
         * authenticated lookup cannot find it. Bind the observer directly to
         * the retained generation and handle; ACL validates terminal status. */
        if(!p[2])for(unsigned i=0;i<s->acl->link_count;++i){
            struct bt_conn *c=&s->connections[i];if(!c->attached)continue;
            for(unsigned j=0;j<s->acl->link_count;++j){const struct bt_acl_link *l=&s->acl->links[j];
                if(l->generation==c->acl_generation && l->handle_valid && l->handle==le16(p+3)){
                    c->authenticated=0;c->key_verified=0;c->encrypt=0;
                }
            }
        }
        return 0; /* Existing ACL/SCO disconnect owns credit/terminal commit. */
    }
    if(e==0x08||e==0x30){
        uint16_t *seen=e==0x08?&s->encryption_changes:&s->encryption_refreshes;if(*seen<UINT16_MAX)++*seen;
        if(n!=(e==0x08?4u:3u))return fault(s);
        struct bt_conn *c=bt_conn_lookup_handle((uint16_t)le16(p+3),BT_CONN_TYPE_BR);
        if(!c)return release(s,r);      /* the link is ending */
        if(p[2]){const int result=refuse(s,c,p[2]);bt_conn_unref(c);return result==1?release(s,r):-1;}
        /* Encryption Change reports an encryption that started: the link is authorized once its key size is read. A
         * controller may also pause and resume encryption on a live link, which it reports only with Encryption Key
         * Refresh Complete (Core 5.4 Vol 4 Part E 7.7.8, 7.7.39). That link stays authorized while its key size is read
         * again, so an open voice link carries on; a short size faults at the reply. */
        if(e==0x08){c->encrypt=p[5];c->key_verified=0;}
        /* The controller encrypts only with the key both sides hold, which it got from this host. */
        if(c->peer_secures&&c->encrypt&&(c->key_restored||c->key_generated))c->authenticated=1;
        if(s->stopping){bt_conn_unref(c);return release(s,r);}
        if(!c->authenticated||!c->encrypt||c->encrypt>2||!c->br.link_key||
            (!!(c->br.link_key->flags&BT_LINK_KEY_SC)!=(c->encrypt==2))){
            const int result=refuse(s,c,AUTHENTICATION_FAILURE);bt_conn_unref(c);return result==1?release(s,r):-1;}
        trace_event(&s->trace,p);
        uint8_t handle[2]={(uint8_t)c->handle,(uint8_t)(c->handle>>8)};
        int result=queue(s,0x1408,handle,2);bt_conn_unref(c);if(result!=1)return -1;return release(s,r);
    }
    void (*consume)(struct net_buf *)=NULL;unsigned expected=0;
    switch(e){
    case 0x06:consume=SS_STACK_BIND(bt_security.consume, bt_hci_auth_complete);expected=3;break;
    case 0x16:consume=SS_STACK_BIND(bt_security.consume, bt_hci_pin_code_req);expected=6;break;
    case 0x17:consume=SS_STACK_BIND(bt_security.consume, bt_hci_link_key_req);expected=6;break;
    case 0x18:consume=SS_STACK_BIND(bt_security.consume, bt_hci_link_key_notify);expected=23;break;
    case 0x31:consume=SS_STACK_BIND(bt_security.consume, bt_hci_io_capa_req);expected=6;break;
    case 0x32:consume=SS_STACK_BIND(bt_security.consume, bt_hci_io_capa_resp);expected=9;break;
    case 0x33:consume=SS_STACK_BIND(bt_security.consume, bt_hci_user_confirm_req);expected=10;break;
    case 0x34:consume=SS_STACK_BIND(bt_security.consume, bt_hci_user_passkey_req);expected=6;break;
    case 0x36:consume=SS_STACK_BIND(bt_security.consume, bt_hci_ssp_complete);expected=7;break;
    case 0x3b:consume=SS_STACK_BIND(bt_security.consume, bt_hci_user_passkey_notify);expected=10;break;
    default:return 0;
    }
    if(!live(s)||!s->configured||n!=expected)return fault(s);
    if(e==0x17&&s->stopping)return ending_key(s,r);
    if(s->policy.report_refusal && (s->stopping || ((e==0x06||e==0x36)&&p[2])))
        return ending_pairing(s,r);
    if(s->stopping && e!=0x06 && e!=0x18 && e!=0x36 && e!=0x3b)return fault(s);
    struct bt_conn *c=e==0x06?bt_conn_lookup_handle((uint16_t)le16(p+3),BT_CONN_TYPE_BR):
        bt_conn_lookup_addr_br((const bt_addr_t *)(const void *)(p+2+(e==0x36)));
    if(!c)return e==0x17?ending_key(s,r):release(s,r);
    if(e==0x17&&c->refusal){bt_conn_unref(c);return ending_key(s,r);}
    /* This side's own authentication, which ended after the peer had secured the link. */
    if(e==0x06&&!p[2]&&c->peer_secures&&c->authenticated&&!c->refusal){bt_conn_unref(c);return release(s,r);}
    /* A live link's key is not replaced: an existing key or derived proof cannot survive
     * another handshake. The link ends, and the peer may pair on its next one.
     * A Link Key Request on an authenticated link is no such handshake: the peer authenticates this side too, as one
     * that opened the connection itself does, and the controller asks for the key in use (Core 5.4 Vol 4 Part E 7.7.23). */
    if(c->refusal||(e!=0x06&&e!=0x17&&c->authenticated)||(e==0x18&&c->br.link_key)||
        (e==0x06&&(p[2]||c->authenticated))||
        (e==0x18&&p[24]!=0&&p[24]!=4&&p[24]!=5&&p[24]!=7&&p[24]!=8)){
        const int result=refuse(s,c,PAIRING_NOT_ALLOWED);bt_conn_unref(c);return result==1?release(s,r):-1;
    }
    if(e==0x06)c->authenticated=1;
    if(s->stopping && e==0x06){bt_conn_unref(c);return release(s,r);}
    trace_event(&s->trace,p);
    const unsigned before=s->count;
    struct net_buf input={.data=(uint8_t *)(uintptr_t)(p+2),.len=n};SS_STACK_CALL(bt_security.consume, consume)(&input);
    if(e==0x18 && c->br.link_key)c->key_generated=1;
    if(e==0x17 && !c->key_generated && s->count==before+1 &&
       s->commands[(s->first+before)%BT_SECURITY_COMMANDS].opcode==BT_HCI_OP_LINK_KEY_REPLY)
        c->key_restored=1;
    bt_conn_unref(c);
    if(s->fatal)return -1;return release(s,r);
}
static const struct bt_acl_security_ops operations={prepare,event};
int bt_security_init(struct bt_security *s,struct bt_acl *a,TaskHandle_t task,
                    atomic_uint *recovery,const struct bt_security_policy *policy,uint64_t timeout,
                    struct bt_conn *connections,struct bt_keys_link_key *keys,unsigned count)
{
    if(!s||active||!a||!a->hci||a->state!=BT_ACL_ACTIVE||!task||task!=xTaskGetCurrentTaskHandle()||
        !recovery||!policy||!timeout||timeout>60000000||policy->deadline<=a->hci->transport.now||
        policy->minimum_level<2||policy->minimum_level>3||policy->allow_just_works>1||
        policy->report_refusal>1||policy->page_scan>1||policy->pin[16]||!(a->hci->identity.features[6]&8)||
        (atomic_load_explicit(recovery,memory_order_acquire)&4)||
        !bt_acl_lower_disjoint(a,s,sizeof(*s))||
        !bt_range_disjoint_empty(s,sizeof(*s),policy,sizeof(*policy))||!bt_range_disjoint_empty(s,sizeof(*s),recovery,sizeof(*recovery)))return -1;
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=policy->peer[i];if(!any)return -1;
    for(unsigned i=0;i<a->link_count;++i)if(a->links[i].state!=BT_ACL_UNUSED)return -1;
    size_t conn_bytes=a->link_count*sizeof(*connections),key_bytes=count*sizeof(*keys);
    if(!bt_classic_span(connections,a->link_count,struct bt_conn)||
       (count&&!bt_classic_span(keys,count,struct bt_keys_link_key))||
       !bt_range_disjoint_empty(connections,conn_bytes,keys,key_bytes)||
       !bt_range_disjoint_empty(s,sizeof(*s),connections,conn_bytes)||
       !bt_range_disjoint_empty(s,sizeof(*s),keys,key_bytes)||
       !bt_range_disjoint_empty(policy,sizeof(*policy),connections,conn_bytes)||
       !bt_range_disjoint_empty(policy,sizeof(*policy),keys,key_bytes)||
       !bt_range_disjoint_empty(recovery,sizeof(*recovery),connections,conn_bytes)||
       !bt_range_disjoint_empty(recovery,sizeof(*recovery),keys,key_bytes)||
       !bt_acl_lower_disjoint(a,connections,conn_bytes)||!bt_acl_lower_disjoint(a,keys,key_bytes))return -1;
    memset(connections,0,conn_bytes);
    if(key_bytes)memset(keys,0,key_bytes);
    *s=(struct bt_security){.self=s,.acl=a,.owner=task,.recovery=recovery,.policy=*policy,.bound=1,.deadline=policy->deadline,
        .connections=connections,.keys=keys,.key_count=count,
        .timeout_us=timeout,.firmware_generation=a->hci->transport.binding.firmware_generation,
        .uart_generation=a->hci->transport.binding.uart_generation,.now=a->hci->transport.now};
    if(bt_hci_security_register(a->hci,s)!=1)return -1;
    active=s;
    SS_STACK_TABLE(bt_acl_security_ops.prepare, operations, prepare);
    SS_STACK_TABLE(bt_acl_security_ops.event, operations, event);
    if(bt_acl_security_register(a,&operations,s)!=1)return fault(s);
    return 1;
}
/* No link, request or reference may remain of the peer. */
/* The controller has gone, and with it what s guarded: the next start may bind a new owner. */
void bt_security_abandon(struct bt_security *s){if(active==s)active=NULL;}
static int vacant(struct bt_security *s)
{
    if(!live(s)||s->stopping||!s->configured||s->pending||s->count||s->allocated||s->entered)return 0;
    for(unsigned i=0;i<s->acl->link_count;++i)
        if(s->acl->links[i].state!=BT_ACL_UNUSED||s->connections[i].attached||s->connections[i].references)return 0;
    return 1;
}
int bt_security_unbind(struct bt_security *s)
{
    if(!live(s)||s->stopping||!s->bound)return -1;
    if(!vacant(s))return 0;
    memset(s->keys,0,s->key_count*sizeof(*s->keys));
    memset(&s->policy,0,sizeof(s->policy));
    s->bound=0;s->configured=0;s->configuration_stage=7;
    return 1;
}
int bt_security_bind(struct bt_security *s,const struct bt_security_policy *policy)
{
    if(!vacant(s)||s->bound||!policy||!storage_disjoint(s,policy,sizeof(*policy))||
       policy->minimum_level<2||policy->minimum_level>3||policy->allow_just_works>1||
       policy->report_refusal>1||policy->page_scan>1||policy->pin[16]||policy->deadline<=s->now)return -1;
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=policy->peer[i];if(!any)return -1;
    s->policy=*policy;s->deadline=policy->deadline;
    s->bound=1;s->configured=0;s->configuration_stage=6;
    return 1;
}
int bt_security_import_bond(struct bt_security *s,const struct ss_classic_bond *record)
{
    if(!live(s)||s->stopping||!record||!storage_disjoint(s,record,sizeof(*record))||
       !bt_acl_lower_disjoint(s->acl,record,sizeof(*record))||!bt_classic_bond_valid(record))return -1;
    for(unsigned i=0;i<s->acl->link_count;++i)
        if(s->acl->links[i].state!=BT_ACL_UNUSED)return -1;

    bt_addr_t address;
    memcpy(address.val,record->address,sizeof(address.val));
    struct bt_keys_link_key *key=bt_keys_get_link_key(&address);
    if(!key)return 0;
    const unsigned flags=record->flags;
    key->flags=(flags&SS_CLASSIC_BOND_AUTHENTICATED ? BT_LINK_KEY_AUTHENTICATED : 0) |
               (flags&SS_CLASSIC_BOND_SECURE_CONNECTIONS ? BT_LINK_KEY_SC : 0);
    memcpy(key->val,record->key,sizeof(key->val));
    return 1;
}
int bt_security_attach(struct bt_security *s,uint64_t generation)
{
    if(!live(s)||s->stopping||!s->configured||!s->bound||connection(s,generation))return -1;
    unsigned i=0;
    while(i<s->acl->link_count&&s->acl->links[i].generation!=generation)++i;
    if(i==s->acl->link_count)return -1;
    struct bt_acl_link *l=&s->acl->links[i];
    if(memcmp(l->peer.address,s->policy.peer,6)||l->state==BT_ACL_UNUSED||l->state==BT_ACL_CLOSED)return -1;
    struct bt_conn *c=&s->connections[i];
    /* The ACL permits a new generation in a used slot only for the same peer
     * after a handle-free failure. No security state or borrowed reference may survive. */
    if(c->attached&&(actual(s,c)||c->authenticated||c->encrypt||c->br.link_key||c->references||s->pending||s->count))return -1;
    *c=(struct bt_conn){.acl_generation=generation,.firmware_generation=s->firmware_generation,
        .uart_generation=s->uart_generation,.attached=1,
        .required_sec_level=s->policy.minimum_level,.sec_level=BT_SECURITY_L1};
    memcpy(c->br.dst.val,l->peer.address,6);
    atomic_set_bit(c->flags,BT_CONN_BR_BONDABLE);
    s->trace=(struct ss_classic_pairing_trace){0};
    return 1;
}
int bt_security_detach(struct bt_security *s,uint64_t generation)
{
    if(!live(s)||s->entered)return -1;
    struct bt_conn *c=connection(s,generation);if(!c)return -1;
    const struct bt_acl_link *l=NULL;
    for(unsigned i=0;i<s->acl->link_count;++i)if(s->acl->links[i].generation==generation)l=&s->acl->links[i];
    if(!l||(l->state!=BT_ACL_CLOSED&&(l->state!=BT_ACL_WAIT_REQUEST||l->request_serial)))return -1;
    /* A queued or acknowledged command may still name the ended handle. */
    if(c->references||s->pending||s->count||s->allocated)return 0;
    *c=(struct bt_conn){0};return 1;
}
static struct bt_conn *securing(struct bt_security *s,uint64_t generation)
{
    if(!live(s)||s->stopping||!s->configured||s->entered)return NULL;
    struct bt_conn *c=connection(s,generation);struct bt_acl_link *l=c?actual(s,c):NULL;
    if(!l||l->state!=BT_ACL_CONNECTED||!l->handle_valid)return NULL;
    /* This entry secures a selected service. Core 5.4 Vol 3 Part C 6.5.3.1
     * calls this General Bonding, as does Zephyr's L2CAP channel security. */
    if(!c->refusal){atomic_set_bit(c->flags,BT_CONN_BR_GENERAL_BONDING);c->handle=l->handle;}
    return c;
}
int bt_security_expect(struct bt_security *s,uint64_t generation)
{
    struct bt_conn *c=securing(s,generation);
    if(!c)return -1;
    if(c->refusal)return 0;
    c->peer_secures=1;return 1;
}
int bt_security_start(struct bt_security *s,uint64_t generation)
{
    struct bt_conn *c=securing(s,generation);
    if(!c)return -1;
    if(c->refusal)return 0;
    s->entered=1;int result=bt_ssp_start_security(c);s->entered=0;
    return result==0?1:result==-EBUSY?0:fault(s);
}
int bt_security_refusal(struct bt_security *s,uint64_t generation)
{
    if(!live(s))return -1;
    const struct bt_conn *c=connection(s,generation);
    if(!c)return -1;
    return s->pending||s->count ? 0 : c->refusal;
}
int bt_security_service(struct bt_security *s,uint64_t deadline)
{
    if(!live(s)||s->entered||!deadline||deadline<=s->now)return fault(s);
    if(deadline>s->deadline)deadline=s->deadline;
    if(s->pending)return s->now<s->command_deadline?1:fault(s);
    if(!s->stopping&&!s->configured&&!s->count){
        unsigned op;uint8_t byte=1;unsigned n=1;
        switch(s->configuration_stage){
        case 0:op=0x0c56;break;
        case 1:op=0x0c55;n=0;break;
        case 2:op=0x1004;byte=0;break;
        case 3:if(s->extended_pages<2){s->configuration_stage=6;return 1;}op=0x1004;byte=2;break;
        case 4:if(!s->secure_supported){s->configuration_stage=6;return 1;}op=0x0c7a;break;
        case 5:op=0x0c79;n=0;break;
        /* Page scan last: Core 5.4 Vol 4 Part E 7.3.92 refuses the Secure
         * Connections write while the controller scans or pages. */
        case 6:if(!s->policy.page_scan){s->configured=1;return 1;}op=0x0c1a;byte=2;break;
        case 7:if(s->bound){s->configured=1;return 1;}op=0x0c1a;byte=0;break;
        default:s->configured=1;return 1;
        }
        if(queue(s,op,&byte,n)!=1)return -1;
    }
    if(!s->count)return 1;
    struct bt_hci *h=s->acl->hci;
    /* The controller may hold the status of a command for a link until its own request for that link has been answered.
     * The answer then goes before the commands that wait for that status. */
    if(h->command==BT_HCI_WAITING){
        unsigned k=0;while(k<s->count&&!bt_hci_answers(s->commands[(s->first+k)%BT_SECURITY_COMMANDS].opcode))++k;
        if(k&&k<s->count){
            const struct bt_security_command first=s->commands[(s->first+k)%BT_SECURITY_COMMANDS];
            for(;k;--k)s->commands[(s->first+k)%BT_SECURITY_COMMANDS]=s->commands[(s->first+k-1)%BT_SECURITY_COMMANDS];
            s->commands[s->first]=first;
        }
    }
    const unsigned answer=h->command==BT_HCI_WAITING&&bt_hci_answers(s->commands[s->first].opcode);
    if(!answer&&(h->command!=BT_HCI_IDLE||s->acl->command_link<s->acl->link_count||
        (s->acl->synchronous&&SS_STACK_LOAD(bt_acl_synchronous_ops.acknowledgement_pending, s->acl->synchronous->acknowledgement_pending)(s->acl->synchronous_context))))return 1;
    uint64_t bound=a733_deadline_after_saturating(s->now,s->timeout_us);if(bound>deadline)bound=deadline;
    struct bt_security_command *q=&s->commands[s->first];
    int result=bt_hci_security_request(h,s,q->opcode,q->bytes,q->length,bound);
    if(result<0)return fault(s);
    if(result==1){s->pending=1;s->tag=h->command_tag;s->command_deadline=bound;}
    return 1;
}
int bt_security_stop(struct bt_security *s,uint64_t deadline)
{
    if(!owner(s)||s->fatal||s->entered||!deadline||
       (atomic_load_explicit(s->recovery,memory_order_acquire)&4)||
       s->acl->state!=BT_ACL_ACTIVE||s->acl->hci->security_owner!=s||s->acl->security_context!=s)return fault(s);
    if(deadline<s->deadline)s->deadline=deadline;
    s->stopping=1;
    return s->now<s->deadline ? 1 : fault(s);
}
int bt_security_quiescent(const struct bt_security *s)
{
    if(!owner(s)||s->fatal||(atomic_load_explicit(s->recovery,memory_order_acquire)&4)||
       s->acl->state!=BT_ACL_ACTIVE||s->acl->hci->state==BT_HCI_FAULT)return -1;
    if(!s->stopping||s->pending||s->count||s->allocated||s->entered||s->acl->hci->security_ack_pending)return 0;
    for(unsigned i=0;i<s->acl->link_count;++i){const struct bt_conn *c=&s->connections[i];
        if(c->references)return 0;
        if(!c->attached)continue;
        const struct bt_acl_link *matched=NULL;
        for(unsigned j=0;j<s->acl->link_count;++j){const struct bt_acl_link *l=&s->acl->links[j];
            if(l->generation==c->acl_generation){if(matched)return -1;matched=l;}
        }
        if(!matched || !c->acl_generation || memcmp(matched->peer.address,c->br.dst.val,6))return -1;
        if(matched->state!=BT_ACL_CLOSED)return 0;
    }
    return 1;
}
int bt_security_step(struct bt_security *s,unsigned budget,uint64_t deadline)
{
    if(!live(s)||s->entered)return fault(s);
    if(bt_acl_step(s->acl,budget,deadline)!=1)return fault(s);
    return bt_security_service(s,deadline);
}
static struct bt_conn *verified(struct bt_security *s,uint64_t link)
{
    struct bt_conn *c=connection(s,link);
    const struct bt_acl_link *l=c?actual(s,c):NULL;
    if(!l||l->state!=BT_ACL_CONNECTED||c->refusal||!c->authenticated||!c->encrypt||!c->key_verified||
        !c->br.link_key||c->sec_level<c->required_sec_level)return NULL;
    return c;
}
int bt_security_authorized(struct bt_security *s,uint64_t link,uint64_t *generation,unsigned *sc)
{
    if(!live(s)||!generation||!sc||!storage_disjoint(s,generation,sizeof(*generation))||
        !storage_disjoint(s,sc,sizeof(*sc))||!bt_range_disjoint_empty(generation,sizeof(*generation),sc,sizeof(*sc)))return -1;
    const struct bt_conn *c=verified(s,link);
    if(!c)return 0;
    *generation=c->acl_generation;*sc=c->encrypt==2;return 1;
}
int bt_security_bond(struct bt_security *s,uint64_t link,struct ss_classic_bond *record,unsigned *restored)
{
    if(!live(s)||s->stopping||!record||!restored||!storage_disjoint(s,record,sizeof(*record))||
       !storage_disjoint(s,restored,sizeof(*restored))||
       !bt_acl_lower_disjoint(s->acl,record,sizeof(*record))||
       !bt_acl_lower_disjoint(s->acl,restored,sizeof(*restored))||
       !bt_range_disjoint_empty(record,sizeof(*record),restored,sizeof(*restored)))return -1;
    const struct bt_conn *c=verified(s,link);
    if(!c||(!c->key_generated&&!c->key_restored)||atomic_test_bit(c->flags,BT_CONN_BR_NOBOND))return 0;
    const struct bt_keys_link_key *key=c->br.link_key;
    if(key->flags&BT_LINK_KEY_DEBUG)return 0;
    memcpy(record->address,key->addr.val,sizeof(record->address));
    record->flags=(key->flags&BT_LINK_KEY_AUTHENTICATED ? SS_CLASSIC_BOND_AUTHENTICATED : 0) |
                  (key->flags&BT_LINK_KEY_SC ? SS_CLASSIC_BOND_SECURE_CONNECTIONS : 0);
    memcpy(record->key,key->val,sizeof(record->key));
    *restored=c->key_restored;
    return 1;
}
