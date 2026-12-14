#include "sunstone_stack_callbacks.h"
#include "a733_radio_session.h"
#include "a733_radio_profile.h"
#include "a733_range.h"
#include <string.h>
#ifndef SUNSTONE_AIC8800_RSN
#error "Native radio session requires the actual RSN integration"
#endif
enum { PLATFORM,ADOPT,SETUP,IDENTITY,FIRMWARE,START_RUNTIME,DISPATCH,WIFI,DATA,MANAGEMENT,NETWORK,BOOTSTRAP,ENUMERATED };
static int platform_outside(struct a733_radio_platform *b,const void *p,size_t n)
{
    return a733_ranges_disjoint(b,sizeof(*b),p,n)&&a733_clock_storage_disjoint(b->clocks,p,n)&&
        a733_ranges_disjoint(b->pins,sizeof(*b->pins),p,n)&&a733_rail_storage_disjoint(b->rails,p,n)&&
        a733_ranges_disjoint(b->pmic,sizeof(*b->pmic),p,n)&&
        a733_ranges_disjoint(b->rails->binding.gpu,sizeof(*b->rails->binding.gpu),p,n)&&
        a733_pmic_outside(b->pmic,p,n)==1;
}
static int outside(struct a733_radio_session *s,const void *p,size_t n)
{
    if(!a733_ranges_disjoint(s,sizeof(*s),p,n)||!platform_outside(s->platform,p,n))return 0;
    for(unsigned i=0;i<AIC8800_FIRMWARE_BLOBS;++i)
        if(!a733_ranges_disjoint(s->config.firmware.blobs[i].data,s->config.firmware.blobs[i].bytes,p,n))return 0;
    return 1;
}
static int owner(struct a733_radio_session *s)
{return s && s->self==s && xTaskGetCurrentTaskHandle()==s->config.owner_task && SS_STACK_LOAD(a733_radio_platform_ops.current, s->platform->ops.current)(s->platform->cookie)==1;}
static int enter(struct a733_radio_session *s)
{
    if(!owner(s))return 0;unsigned expected=0;
    return atomic_compare_exchange_strong_explicit(&s->busy,&expected,1,memory_order_acquire,memory_order_relaxed);
}
static enum a733_radio_session_result leave(struct a733_radio_session *s,enum a733_radio_session_result r)
{atomic_store_explicit(&s->busy,0,memory_order_release);return r;}
static enum a733_radio_session_result fail_at(struct a733_radio_session *s,unsigned line)
{
    if(line&&!s->fail_line){s->fail_line=line;s->fail_stage=s->stage|(s->fail_detail<<9);}
    s->fault=1;
    sunxi_sdio_stop(&s->platform->host,SUNXI_SDIO_CARD_ERROR);
    /* At runtime the receive loop stops as a message fault; before it, a poll finds the stopped host and records the
     * host error, so a failed bootstrap names its own cause. */
    if(!s->stop_requested&&s->transport.initialized){
        if(!s->dispatcher.initialized)aic8800_transport_poll(&s->transport);
        else if(s->transport.state==AIC8800_TRANSPORT_RUNTIME)aic8800_transport_fault(&s->transport);
    }
    (void)a733_radio_platform_retain(s->platform);
    s->netdev.failed=1;
    return A733_SESSION_RETAINED;
}
#define fail(s) fail_at((s),(unsigned)__LINE__)
static int now(struct a733_radio_session *s,uint64_t *out)
{
    return SS_STACK_LOAD(a733_radio_platform_ops.now_us, s->platform->ops.now_us)(s->platform->cookie,out)==1&&
        a733_deadline_admit(*out,&s->last_now,s->platform->config.lifetime_deadline_us);
}
enum a733_radio_session_result a733_radio_session_retain(struct a733_radio_session *s)
{
    if(!enter(s))return A733_SESSION_INVALID;
    return leave(s,fail_at(s,0)); /* An outside retain is not a session failure site. */
}
static uint64_t profile_now(const struct a733_radio_session *s)
{uint64_t t=0;if(s->platform->ops.now_us)(void)SS_STACK_LOAD(a733_radio_platform_ops.now_us, s->platform->ops.now_us)(s->platform->cookie,&t);return t;}
static enum a733_radio_session_result live(struct a733_radio_session *s)
{
    const uint64_t began=profile_now(s);
    enum a733_radio_platform_result r=a733_radio_platform_live(s->platform,&s->borrow,s->deadline);
    ++s->live_calls;s->live_us+=profile_now(s)-began;
    if(r==A733_RADIO_BUSY)return A733_SESSION_BUSY;
    return r==A733_RADIO_READY?A733_SESSION_PENDING:fail(s);
}
static int next_lease(struct a733_radio_session *s,uint64_t current,uint64_t *deadline)
{
    uint64_t end=s->platform->config.lifetime_deadline_us;
    *deadline=s->config.runtime_lease_us>end-current?end:current+s->config.runtime_lease_us;
    return *deadline>current;
}
static enum a733_radio_session_result renew(struct a733_radio_session *s,uint64_t current)
{
    uint64_t next;
    if(!next_lease(s,current,&next))return fail(s);
    if(next<=s->deadline)return A733_SESSION_PENDING;
    /* The transport validates its old deadline and actual drained boundary.
     * After its extension succeeds, no protocol poll occurs until the real
     * platform accepts the same bound. A BUSY guard preserves this transition. */
    if(aic8800_transport_renew_runtime(&s->transport,next)){
        s->deadline=next;s->renew_pending=1;
        enum a733_radio_session_result r=live(s);
        if(r==A733_SESSION_PENDING)s->renew_pending=0;
        return r;
    }
    return s->transport.state==AIC8800_TRANSPORT_FAULT?fail(s):A733_SESSION_PENDING;
}
static int session_runtime_ready(const struct a733_radio_session *s)
{
    return s->firmware.state==AIC8800_FW_START_CONFIRMED&&s->firmware.bt_patch_applied&&
        s->runtime.state==AIC8800_RUNTIME_RECEIVING&&s->transport.state==AIC8800_TRANSPORT_RUNTIME&&
        s->transport.card==&s->platform->card&&s->transport.firmware==&s->firmware&&
        s->firmware.owner==&s->transport&&s->transport.runtime==&s->runtime&&s->runtime.owner==&s->transport&&
        s->transport.dispatcher==&s->dispatcher&&s->dispatcher.initialized&&!s->dispatcher.faulted&&
        s->dispatcher.transport==&s->transport&&(!s->firmware.binding_required||s->runtime.binding_confirmed);
}
static int initialize(struct a733_radio_session *s,struct a733_radio_platform *p,
    const struct a733_radio_session_config *c,unsigned bootstrap)
{
    if(!s||s->self||!p||!p->initialized||p->fault||p->clock.id||p->borrower.generation||!c||
        !c->owner_task||!c->owner||c->bootstrap_deadline<p->config.deadline_us||
        c->bootstrap_deadline>p->config.lifetime_deadline_us||!c->runtime_lease_us||
        !c->renew_margin_us||c->renew_margin_us>=c->runtime_lease_us||c->transport.ticks_per_ms!=1000||
        !platform_outside(p,s,sizeof(*s))||!platform_outside(p,c,sizeof(*c))||
        !a733_ranges_disjoint(s,sizeof(*s),c,sizeof(*c)))return 0;
    for(unsigned i=0;i<AIC8800_FIRMWARE_BLOBS;++i){
        const struct aic8800_firmware_blob *b=&c->firmware.blobs[i];
        if(!a733_ranges_disjoint(s,sizeof(*s),b->data,b->bytes)||!a733_ranges_disjoint(c,sizeof(*c),b->data,b->bytes)||
            !platform_outside(p,b->data,b->bytes))return 0;
    }
    /* Constructors consume this private lifetime even if a later profile fails.
     * Failed construction cannot be retried over partially initialized workers. */
    s->platform=p;s->config=*c;s->self=s;s->fault=1;s->bootstrap_only=bootstrap;atomic_init(&s->busy,0);
    if(!aic8800_firmware_init(&s->firmware,&c->firmware)||
        !aic8800_runtime_init(&s->runtime,&c->runtime)||(!bootstrap&&(!aic8800_wifi_init(&s->wifi,&c->wifi)||
        !aic8800_data_init(&s->data)||!aic8800_security_init(&s->security))))return 0;
    s->deadline=c->bootstrap_deadline;s->fault=0;return 1;
}
int a733_radio_session_init(struct a733_radio_session *s,struct a733_radio_platform *p,const struct a733_radio_session_config *c)
{return initialize(s,p,c,0);}
int a733_radio_session_init_bootstrap(struct a733_radio_session *s,struct a733_radio_platform *p,const struct a733_radio_session_config *c)
{return initialize(s,p,c,1);}
int a733_radio_session_stop(struct a733_radio_session *s,uint64_t deadline)
{
    if(!enter(s))return 0;
    if(!deadline||deadline>s->platform->config.lifetime_deadline_us){(void)leave(s,A733_SESSION_PENDING);return 0;}
    s->stop_requested=1;s->netdev.failed=1;
    int ok=a733_radio_platform_stop(s->platform,&s->borrow,deadline);
    if(!ok)(void)fail(s);
    (void)leave(s,A733_SESSION_PENDING);return ok;
}
int a733_radio_session_peer_stopped(struct a733_radio_session *s)
{
    return owner(s)&&s->stop_requested&&s->platform->peer_stopped&&
        s->platform->bluetooth_stop_lease.id&&!s->platform->pins->failed;
}
int a733_radio_session_stop_release(struct a733_radio_session *s)
{
    if(!enter(s))return 0;
    int ok=s->stop_requested&&!s->fault&&a733_radio_platform_stop_release(s->platform,&s->borrow);
    (void)leave(s,A733_SESSION_PENDING);return ok;
}
int a733_radio_session_stop_held(struct a733_radio_session *s)
{
    if(!enter(s))return -1;
    if(!s->stop_requested||s->fault||s->platform->stop_released||!session_runtime_ready(s)){
        (void)leave(s,A733_SESSION_PENDING);return -1;
    }
    enum a733_radio_platform_result r=a733_radio_platform_stop_held(s->platform,&s->borrow);
    if(r==A733_RADIO_RETAINED)(void)fail(s);
    (void)leave(s,A733_SESSION_PENDING);return r==A733_RADIO_READY?1:r==A733_RADIO_BUSY?0:-1;
}
enum a733_radio_session_result a733_radio_session_poll(struct a733_radio_session *s)
{
    if(!enter(s))return A733_SESSION_INVALID;
    if(s->fault)return leave(s,fail(s));
    if(s->stop_requested){
        enum a733_radio_platform_result r=a733_radio_platform_poll(s->platform);
        if(r==A733_RADIO_RETAINED||r==A733_RADIO_INVALID)return leave(s,fail(s));
        return leave(s,r==A733_RADIO_DOWN?A733_SESSION_DOWN:
            r==A733_RADIO_BUSY?A733_SESSION_BUSY:A733_SESSION_PENDING);
    }
    if(s->stage==PLATFORM){
        enum a733_radio_platform_result r=a733_radio_platform_poll(s->platform);
        if(r==A733_RADIO_RETAINED||r==A733_RADIO_INVALID)return leave(s,fail(s));
        if(r==A733_RADIO_READY){
            /* Firmware owners require the requested four-bit path at 25 MHz
             * or faster (the bus point the platform settled on); a low-speed
             * card cannot meet their bootstrap budget. Refuse before
             * borrowing the card or issuing transport commands. */
            if(s->platform->four_bit&&(!s->platform->host.wide||s->platform->host.card_hz<25000000u))
                return leave(s,fail(s));
            struct sdio_card *card;
            if(!a733_radio_platform_borrow(s->platform,s->config.owner,&s->borrow,&card)||
                card!=&s->platform->card)return leave(s,fail(s));
            s->stage=(s->config.enumeration_only&&!s->config.identity_only&&!s->config.firmware_only)?ENUMERATED:ADOPT;
            if(s->stage==ENUMERATED)return leave(s,A733_SESSION_ENUMERATED);
        }
        return leave(s,r==A733_RADIO_BUSY?A733_SESSION_BUSY:A733_SESSION_PENDING);
    }
    if(s->stage==ENUMERATED){
        /* Nothing runs on the card: only the platform's own health is observed. */
        enum a733_radio_session_result held=live(s);
        return leave(s,held==A733_SESSION_PENDING?A733_SESSION_ENUMERATED:held);
    }
    /* The platform proof (live) checks the clock, supply, pin and lock leases against the session's deadline. A lease
     * ends only at that deadline, which renew() moves a renewal margin ahead and proves again, or by a provider failure
     * that its own owner also reports. A passing proof therefore stands for config.proof_us, which the radio owner
     * sets to its pass budget (500 us; the radio profiles renew 5 to 7 s ahead), so a provider failure goes unseen here for at most that
     * long. Proving on every poll cost 14 of each poll's 24 us (run 4ca6244c), about 40 polls per data frame. */
    uint64_t current=0;
    int have_now=0,proven=0;
    /* A renewed bound that the platform has not yet accepted (renew_pending) is always proved. */
    if(s->config.proof_us&&s->proven_at&&!s->renew_pending){
        if(!now(s,&current))return leave(s,fail(s));
        have_now=1;
        proven=current-s->proven_at<s->config.proof_us;
    }
    enum a733_radio_session_result health=A733_SESSION_PENDING;
    if(!proven){
        health=live(s);
        if(health!=A733_SESSION_PENDING){s->proven_at=0;return leave(s,health);}
        if(s->config.proof_us||s->stage>=DISPATCH){
            if(!now(s,&current))return leave(s,fail(s));
            have_now=1;
            if(s->config.proof_us)s->proven_at=current;
        }
    }
    if(s->stage>=DISPATCH){
        if(!have_now){if(!now(s,&current))return leave(s,fail(s));have_now=1;}
        if(current>=s->deadline)return leave(s,fail(s));
        /* poll has already authenticated this exact newly adopted bound. */
        if(s->renew_pending)s->renew_pending=0;
        else if(s->deadline-current<=s->config.renew_margin_us){
            health=renew(s,current);if(health!=A733_SESSION_PENDING)return leave(s,health);
        }
    }
    struct aic8800_sdio_transport *t=&s->transport;
    switch(s->stage){
    case ADOPT:
        /* A refusal names its group (aic8800_transport_init_refusals) in the failure site; a refused setup names none. */
        s->fail_detail=aic8800_transport_init_refusals(t,&s->platform->card,&s->config.transport);
        if(s->fail_detail||!aic8800_transport_init(t,&s->platform->card,&s->config.transport)||
            !aic8800_transport_setup(t,s->deadline))return leave(s,fail(s));
        s->stage=SETUP;break;
    case SETUP:
        aic8800_transport_poll(t);
        if(t->state==AIC8800_TRANSPORT_READY){
            if(!aic8800_transport_read_identity(t,&s->config.bootstrap,s->deadline))return leave(s,fail(s));
            s->stage=IDENTITY;
        }
        break;
    case IDENTITY:
        aic8800_transport_poll(t);
        if(t->state==AIC8800_TRANSPORT_COMPLETE){
            if(s->config.identity_only&&!s->config.firmware_only){s->stage=ENUMERATED;return leave(s,A733_SESSION_ENUMERATED);}
            if(!aic8800_transport_load_firmware(t,&s->firmware,s->deadline))return leave(s,fail(s));
            s->stage=FIRMWARE;
        }
        break;
    case FIRMWARE:
        aic8800_transport_poll(t);
        if(t->state==AIC8800_TRANSPORT_START_CONFIRMED){
            if(s->config.firmware_only) {
                /* The firmware upload has ended. Its UART client holds the
                 * platform for the remainder of the admitted session. */
                s->deadline=s->platform->config.lifetime_deadline_us;
                s->stage=ENUMERATED;
                break;
            }
            uint64_t current;if(!now(s,&current)||!next_lease(s,current,&s->deadline))return leave(s,fail(s));
            s->stage=START_RUNTIME;
        }
        break;
    case START_RUNTIME:
        if(!aic8800_transport_start_runtime(t,&s->runtime,s->deadline))return leave(s,fail(s));
        s->stage=DISPATCH;break;
    case DISPATCH:
        if(!aic8800_dispatch_init(&s->dispatcher,t))return leave(s,fail(s));
        s->stage=s->bootstrap_only?BOOTSTRAP:WIFI;break;
    case WIFI:
        if(!t->wifi && aic8800_transport_start_wifi(t,&s->wifi,s->deadline))s->stage=DATA;
        else aic8800_transport_poll_at(t,current);
        break;
    case DATA:
        if(aic8800_transport_start_data(t,&s->data))s->stage=MANAGEMENT;
        else aic8800_transport_poll_at(t,current);
        break;
    case MANAGEMENT:case BOOTSTRAP:
        /* Ordinary data frames arriving before start_network are counted and discarded in the transport. */
        aic8800_transport_poll_at(t,current);
        s->discarded_data=t->discarded_data;
        break;
    case NETWORK:{
        const uint64_t began=have_now?current:profile_now(s);
#ifdef SUNSTONE_A733_RADIO_IRQ
        A733_PROFILE_BEGIN(device);
        const int polled=aic8800_netdev_poll_at(&s->netdev,current);
        A733_PROFILE_END(A733_PROFILE_NETDEV,device);
#else
        const int polled=0; /* start_network refuses without the event-driven owner */
#endif
        ++s->net_calls;s->net_us+=profile_now(s)-began;
        if(!polled)return leave(s,fail(s));
        break;}
    default:return leave(s,fail(s));
    }
    if(t->state==AIC8800_TRANSPORT_FAULT||s->dispatcher.faulted){
        /* The detail names the fault: bits 3:0 the transport error (0 while the transport is live, so a faulted
         * dispatcher or network decided), bits 6:4 the Wi-Fi error. Refusal groups use the detail only in ADOPT. */
        if(!s->fail_detail)s->fail_detail=(t->state==AIC8800_TRANSPORT_FAULT?(unsigned)t->error&15u:0u)|
            ((unsigned)s->wifi.error&7u)<<4;
        return leave(s,fail(s));
    }
    return leave(s,s->stage==NETWORK?A733_SESSION_NETWORK:s->stage==MANAGEMENT?A733_SESSION_MANAGEMENT:A733_SESSION_PENDING);
}
static int admission(struct a733_radio_session *s,uint64_t deadline)
{
    return !s->stop_requested&&!s->bootstrap_only&&!s->fault&&!s->renew_pending&&(s->stage==MANAGEMENT||s->stage==NETWORK)&&deadline&&deadline<=s->deadline&&
        live(s)==A733_SESSION_PENDING;
}
int a733_radio_session_bootstrap(struct a733_radio_session *s,uint64_t *generation)
{
    if(!enter(s))return -1;
    if(!outside(s,generation,sizeof(*generation))||s->fault||s->stop_requested){(void)leave(s,A733_SESSION_PENDING);return -1;}
    if(s->transport.state==AIC8800_TRANSPORT_FAULT||s->dispatcher.faulted||s->runtime.state==AIC8800_RUNTIME_FAULT){
        (void)leave(s,fail(s));return -1;
    }
    int result=0;
    /* Wi-Fi association, loss and recovery leave the firmware and runtime
     * that a Bluetooth client of the same module uses unchanged. */
    if(s->stage==BOOTSTRAP||s->stage==MANAGEMENT||s->stage==NETWORK){
        enum a733_radio_session_result health=live(s);
        if(health==A733_SESSION_RETAINED)result=-1;
        else if(health!=A733_SESSION_BUSY&&!s->renew_pending&&session_runtime_ready(s)){
            *generation=s->borrow.generation;result=1;
        }
    }
    (void)leave(s,A733_SESSION_PENDING);return result;
}
static int done(struct a733_radio_session *s,int ok)
{
    if(s->transport.state==AIC8800_TRANSPORT_FAULT)(void)fail(s);
    (void)leave(s,A733_SESSION_PENDING);return ok&&!s->fault;
}
int a733_radio_session_scan(struct a733_radio_session *s,uint64_t deadline)
{if(!enter(s))return 0;return done(s,admission(s,deadline)&&aic8800_transport_scan(&s->transport,deadline));}
int a733_radio_session_connect(struct a733_radio_session *s,const struct aic8800_wifi_target *target,uint64_t deadline)
{if(!enter(s))return 0;return done(s,outside(s,target,sizeof(*target))&&admission(s,deadline)&&aic8800_transport_connect(&s->transport,target,deadline));}
int a733_radio_session_disconnect(struct a733_radio_session *s,uint16_t reason,uint64_t deadline)
{if(!enter(s))return 0;return done(s,admission(s,deadline)&&aic8800_transport_disconnect(&s->transport,reason,deadline));}
int a733_radio_session_authorize_open(struct a733_radio_session *s,uint64_t record)
{if(!enter(s))return 0;return done(s,record&&admission(s,s->deadline)&&aic8800_transport_authorize_open_data(&s->transport,record));}
int a733_radio_session_start_security(struct a733_radio_session *s,const struct aic8800_supplicant_config *config,uint64_t deadline)
{
    if(!enter(s))return 0;
    int ok=outside(s,config,sizeof(*config))&&admission(s,deadline)&&
        aic8800_transport_attachment_ready(&s->transport)&&
        aic8800_supplicant_init(&s->supplicant,config)&&
        aic8800_transport_start_security(&s->transport,&s->security,&s->supplicant,deadline);
    /* Once initialized, failed attachment cannot be retried with changed keys. */
    if(!ok&&s->supplicant.initialized)(void)fail(s);
    return done(s,ok);
}
int a733_radio_session_retire_security(struct a733_radio_session *s,uint64_t deadline)
{
    if(!enter(s))return 0;
#ifdef SUNSTONE_AIC8800_RSN
    int ok=s->stage==MANAGEMENT&&admission(s,deadline)&&
        aic8800_transport_retire_security(&s->transport,deadline);
#else
    (void)deadline;const int ok=0;
#endif
    return done(s,ok);
}
int a733_radio_session_finish_security(struct a733_radio_session *s)
{
    if(!enter(s))return 0;
#ifdef SUNSTONE_AIC8800_RSN
    int ok=s->stage==MANAGEMENT&&admission(s,s->deadline)&&
        aic8800_transport_finish_security(&s->transport);
#else
    const int ok=0;
#endif
    return done(s,ok);
}
int a733_radio_session_rearm_security(struct a733_radio_session *s,const struct aic8800_supplicant_config *config,uint64_t deadline)
{
    if(!enter(s))return 0;
#ifdef SUNSTONE_AIC8800_RSN
    int ok=outside(s,config,sizeof(*config))&&s->stage==MANAGEMENT&&admission(s,deadline)&&
        aic8800_transport_attachment_ready(&s->transport)&&
        aic8800_supplicant_rearm(&s->supplicant,&s->security,&s->transport,config)&&
        aic8800_transport_start_security(&s->transport,&s->security,&s->supplicant,deadline);
    if(!ok&&s->supplicant.initialized&&s->supplicant.state!=AIC8800_SUPPLICANT_RETIRED)(void)fail(s);
#else
    (void)config;(void)deadline;const int ok=0;
#endif
    return done(s,ok);
}
int a733_radio_session_start_network(struct a733_radio_session *s,const struct sunstone_net_config *config)
{
    if(!enter(s))return 0;
#ifdef SUNSTONE_A733_RADIO_IRQ
    /* The network task runs in this owner's event-driven polls; the client task is woken for its sockets. */
    int ok=outside(s,config,sizeof(*config))&&s->stage==MANAGEMENT&&admission(s,s->deadline)&&
        aic8800_transport_attachment_ready(&s->transport)&&
        config->bootstrap==s->config.owner_task&&config->network.transport==&s->transport&&
        config->network.dispatcher==&s->dispatcher&&
        aic8800_netdev_activate(&s->netdev,&config->network,s->config.owner_task,config->clients[0]);
    if(ok)s->stage=NETWORK;
#else
    (void)config;const int ok=0;
#endif
    return done(s,ok);
}
int a733_radio_session_park_network(struct a733_radio_session *s)
{
    if(!enter(s))return 0;
#ifdef SUNSTONE_A733_RADIO_IRQ
    int ok=!s->stop_requested&&!s->fault&&s->stage==NETWORK&&aic8800_netdev_park(&s->netdev);
    if(ok)aic8800_transport_set_rx(&s->transport,NULL,NULL);
#else
    int ok=0;
#endif
    if(ok)s->stage=MANAGEMENT;
    (void)leave(s,A733_SESSION_PENDING);return ok;
}
int a733_radio_session_link_down(struct a733_radio_session *s)
{
    if(!enter(s))return 0;
#ifdef SUNSTONE_A733_RADIO_IRQ
    uint64_t current=0;
    int ok=!s->stop_requested&&!s->fault&&s->stage==NETWORK&&now(s,&current)&&
        aic8800_netdev_link_down(&s->netdev,current);
#else
    int ok=0;
#endif
    (void)leave(s,A733_SESSION_PENDING);return ok;
}
int a733_radio_session_resume_network(struct a733_radio_session *s)
{
    if(!enter(s))return 0;
#ifdef SUNSTONE_A733_RADIO_IRQ
    uint64_t current=0;
    int ok=s->stage==MANAGEMENT&&admission(s,s->deadline)&&now(s,&current)&&
        aic8800_netdev_resume(&s->netdev,current);
    if(ok)s->stage=NETWORK;
#else
    const int ok=0;
#endif
    return done(s,ok);
}
int a733_radio_session_take_event(struct a733_radio_session *s,struct aic8800_dispatch_event *out)
{if(!enter(s))return 0;int ok=!s->stop_requested&&outside(s,out,sizeof(*out))&&aic8800_dispatch_take_event(&s->dispatcher,out);(void)leave(s,A733_SESSION_PENDING);return ok;}
int a733_radio_session_take_record(struct a733_radio_session *s,struct aic8800_dispatch_record *out)
{if(!enter(s))return 0;int ok=!s->stop_requested&&outside(s,out,sizeof(*out))&&aic8800_dispatch_take_record(&s->dispatcher,out);(void)leave(s,A733_SESSION_PENDING);return ok;}
int a733_radio_session_take_scan(struct a733_radio_session *s,struct aic8800_wifi_scan_summary *out)
{if(!enter(s))return 0;return done(s,outside(s,out,sizeof(*out))&&admission(s,s->deadline)&&aic8800_transport_take_scan(&s->transport,out));}

/* An admitted access point of the current network (ESS): the same SSID and
 * security as the current association, any BSSID and admitted channel, with
 * its own beacon evidence and credentials. Each access point's RSN element
 * comes from its beacon, so WPA2 supplies a configuration for that access
 * point. The worker checks the BSSID and channel again in the association. */
