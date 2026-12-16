/* SPDX-License-Identifier: GPL-2.0-or-later */
/* FUSB302 register operations follow the published controller data sheet and
 * Linux driver. Copyright 2016-2017 Google, Inc. */
#include "a733_typec.h"
#include "sunstone_stack_callbacks.h"
#include "a733_range.h"
#include <stddef.h>
#define ADDRESS 0x22u
#define COMP 0x20u
#define VBUSOK 0x80u
#define TRANSACTION_US UINT64_C(5000)
#define DEBOUNCE_US UINT64_C(120000)
#define RISE_US UINT64_C(275000)
#define FALL_US UINT64_C(650000)
/* A poll that found a lock, ledger or publication busy for one nonblocking call of another owner, which publishes no
 * release, polls again after a small multiple of such a call. */
#define RETRY_US UINT64_C(50)
/* Setup waits on clock, rail and PMIC requests that publish no completion to this task; it polls again at the former
 * one-tick cadence. Supply settling (5,160 us) and verification bound this phase. */
#define PREPARE_RETRY_US UINT64_C(1000)
/* After SW_RES. The FUSB302 data sheet (rev. 2) gives no software-reset time; 2 ms is a guess (Neon's), well past the
 * microseconds within which the old read-back failed on 3-3 (b468a883). The I2C engine also restarts a transfer whose
 * address is NACKed, until its deadline. */
#define SW_RES_US UINT64_C(2000)
static int intact(struct a733_typec *s)
{return s&&s->self==s;}
__attribute__((noinline)) void a733_typec_revoke(struct a733_typec *s)
{
    if(!s||s->self!=s)return;
    if(!s->revoked_by)s->revoked_by=(uintptr_t)__builtin_return_address(0);
    /* The first revoke wakes the owners, so one from another task does not wait out the provider's chosen sleep. */
    if(!atomic_exchange_explicit(&s->revoked,1,memory_order_acq_rel)&&s->config.ops.revoked)
        SS_STACK_CALL(a733_typec_ops.revoked, s->config.ops.revoked)(s->config.context);
}
static int clock_read(struct a733_typec *s)
{uint64_t n;if(SS_STACK_CALL(a733_typec_ops.now, s->config.ops.now)(s->config.context,&n)!=1||n<s->now)return 0;s->now=n;return 1;}
static void fault(struct a733_typec *s)
{
    /* Before LOOK no STATUS0 or measurement has been read: a failed transfer there reports the I2C engine's last
     * status, the byte it had reached and its address-NACK restarts in those fields instead. */
    const struct a733_twi *b=s->config.bus;
    const int early=s->state<A733_TYPEC_LOOK&&s->bus_failed&&b;
    if(!s->fault_record)s->fault_record=UINT32_C(1)<<31|((unsigned)s->state&31u)|(s->step&15u)<<5|(s->measure_result&1u)<<9|
        (uint32_t)(early?b->last_status&255u:s->status)<<10|(uint32_t)((early?b->index:s->measure_word)&127u)<<18|
        (uint32_t)((early?(b->nacks>63?63u:b->nacks):s->measure_switch>>2)&63u)<<25;
    a733_typec_revoke(s);
    s->wait_until=0;s->wait_irq=0;
    if(!s->shutdown_attempted){
        s->shutdown_attempted=1;s->state=A733_TYPEC_SHUTDOWN;s->transaction=0;s->step=0;
        if(!a733_deadline_after(s->now,FALL_US,&s->shutdown_deadline))s->shutdown_deadline=UINT64_MAX;
        if(s->stop_deadline&&s->shutdown_deadline>s->stop_deadline)s->shutdown_deadline=s->stop_deadline;
        if(s->config.bus->held||(s->config.bus->state>A733_TWI_READY&&s->config.bus->state<A733_TWI_COMPLETE)){
            (void)a733_twi_retain(s->config.bus);s->bus_failed=1;
        }
        if(s->config.bus->state==A733_TWI_FAULT)s->bus_failed=1;
    }
}
int a733_typec_init(struct a733_typec *s,const struct a733_typec_config *c)
{
    if(!s||s->self||!c||!c->context||!c->bus||!c->owner||!c->generation||
       c->source_min_mv<4750||c->source_max_mv>5500||
       c->source_min_mv>c->source_max_mv||c->displayport>1||
       (c->displayport&&c->source_max_mv>5250)||c->source_ma<500||!c->zero_threshold_max_mv||
       c->zero_threshold_max_mv>800||(c->device_id&&(c->device_id<0x80||c->device_id>0x82))||
       !c->ops.outside||!c->ops.now||!c->ops.servicing||!c->ops.prepare||!c->ops.live||
       !c->ops.vbus||!c->ops.irq||!a733_ranges_disjoint(s,sizeof(*s),c,sizeof(*c))||
       !a733_ranges_disjoint(s,sizeof(*s),c->bus,sizeof(*c->bus)))return 0;
    s->self=s;s->config=*c;
    atomic_init(&s->entered,0);atomic_init(&s->publishing,0);atomic_init(&s->revoked,0);
    atomic_init(&s->progress_until,0);atomic_init(&s->power_until,0);return 1;
}
int a733_typec_begin(struct a733_typec *s)
{
    if(!intact(s)||s->state!=A733_TYPEC_NEW||SS_STACK_CALL(a733_typec_ops.servicing, s->config.ops.servicing)(s->config.context)!=1||
       !clock_read(s))return -1;
    s->state=A733_TYPEC_PREPARE;return 0;
}
/* Repeated polls advance this one actual shared-engine transaction. */
static int io(struct a733_typec *s,unsigned reg,unsigned reading,unsigned value)
{
    struct a733_twi *b=s->config.bus;int r;
    if(s->bus_failed)return -1;
    if(!s->transaction){
        uint64_t d;if(!a733_deadline_after(s->now,TRANSACTION_US,&d))return -1;
        if(s->shutdown_attempted&&d>s->shutdown_deadline)d=s->shutdown_deadline;
        if(a733_twi_request(b,ADDRESS,(uint16_t)reg,reading,(uint8_t)value,d)!=0)return -1;
        s->transaction=1;s->transaction_deadline=d;return 0;
    }
    r=a733_twi_poll(b);
    if(r<0){s->bus_failed=1;return -1;}
    if(!r)return 0;
    r=a733_twi_take(b,reading?&s->value:NULL);
    if(r!=1){s->bus_failed=1;return -1;}
    s->transaction=0;return 1;
}
/* Read STATUS0 and STATUS1 in one transfer: the FUSB302 advances the register address after each byte except in the
 * FIFO (data sheet Rev. 2, table 18 note 11). */
static int status_pair(struct a733_typec *s,uint8_t out[2])
{
    struct a733_twi *b=s->config.bus;int r;
    if(s->bus_failed)return -1;
    if(!s->transaction){
        uint64_t d;if(!a733_deadline_after(s->now,TRANSACTION_US,&d))return -1;
        if(s->shutdown_attempted&&d>s->shutdown_deadline)d=s->shutdown_deadline;
        if(a733_twi_request_block(b,ADDRESS,0x40,1,NULL,2,d)!=0)return -1;
        s->transaction=1;s->transaction_deadline=d;return 0;
    }
    r=a733_twi_poll(b);
    if(r<0){s->bus_failed=1;return -1;}
    if(!r)return 0;
    if(a733_twi_take_block(b,out,2)!=1){s->bus_failed=1;return -1;}
    s->transaction=0;return 1;
}
static int setting(struct a733_typec *s,unsigned reg,unsigned value,unsigned mask)
{
    int r=io(s,reg,s->substep!=0,value);if(r!=1)return r;
    if(!s->substep){s->substep=1;return 0;}
    s->substep=0;return (s->value&mask)==(value&mask)?1:-1;
}
/* Both CC pull-ups stay present during unattached classification. VBUS measure
 * explicitly disables both CC measurement selectors as the data sheet requires. */
static void drop(struct a733_typec *s,unsigned why)
{if(s->dropped[why]<255)++s->dropped[why];s->state=A733_TYPEC_LOOK;s->step=0;}
/* VBUS did not come up (5), or the sink left (6): the port turns off, waits until VBUS is down and looks again. */
static void reoff(struct a733_typec *s,unsigned why)
{drop(s,why);s->state=A733_TYPEC_REOFF;s->substep=0;s->candidate_since=s->now;}
static void measure(struct a733_typec *s,unsigned sw,unsigned word,enum a733_typec_state next)
{s->measure_switch=(uint8_t)sw;s->measure_word=(uint8_t)word;s->measuring=0;s->substep=0;s->after_measure=next;s->state=A733_TYPEC_MEASURE;}
static int measured(struct a733_typec *s)
{
    int r;
    switch(s->measuring){
    case 0:r=setting(s,2,s->measure_switch,255);if(r==1)++s->measuring;return r<0?-1:0;
    case 1:r=setting(s,4,s->measure_word,127);if(r==1){if(!a733_deadline_after(s->now,100,&s->until))return -1;++s->measuring;}return r<0?-1:0;
    case 2:if(s->now>=s->until)++s->measuring;else s->wait_until=s->until;return 0;
    case 3:r=io(s,0x40,1,0);if(r==1){s->status=s->value;s->measure_result=!!(s->value&COMP);s->state=s->after_measure;}return r<0?-1:0;
    default:return -1;
    }
}
static int publish(struct a733_typec *s)
{
    uint64_t d;if(!a733_deadline_after(s->cycle_start,A733_TYPEC_FRESH_US,&d)||s->now>=d)return -1;
    unsigned zero=0;if(!atomic_compare_exchange_strong_explicit(&s->publishing,&zero,1,memory_order_acquire,memory_order_relaxed))return 0;
    int ok=!atomic_load_explicit(&s->revoked,memory_order_acquire);
    if(ok){
        s->published=(struct a733_typec_token){(uintptr_t)s,s->config.owner,s->config.generation,s->cycle_start,s->polarity};
        if(s->pd.ready)s->dp_published=(struct a733_typec_dp_token){(uintptr_t)s,
            s->config.owner,s->config.generation,s->cycle_start,s->pd.hpd_irq,
            s->polarity,s->pd.pin_assignment,s->pd.hpd};
    }
    atomic_store_explicit(&s->publishing,0,memory_order_release);
    if(ok)atomic_store_explicit(&s->power_until,d,memory_order_release);
    return ok?1:-1;
}
/* The attachment ended: no consumer starts on it any more. */
static int withdraw(struct a733_typec *s)
{
    unsigned zero=0;if(!atomic_compare_exchange_strong_explicit(&s->publishing,&zero,1,memory_order_acquire,memory_order_relaxed))return 0;
    s->published=(struct a733_typec_token){0};s->dp_published=(struct a733_typec_dp_token){0};
    atomic_store_explicit(&s->publishing,0,memory_order_release);
    s->pd=(struct a733_typec_pd){0};s->pd_turn=0;s->status_at=0;return 1;
}
static int output(struct a733_typec *s,unsigned on)
{
    uint64_t d;if(!a733_deadline_after(s->now,TRANSACTION_US,&d))return -1;
    if(s->stop_deadline&&d>s->stop_deadline)d=s->stop_deadline;
    int r=SS_STACK_CALL(a733_typec_ops.vbus, s->config.ops.vbus)(s->config.context,on,d);
    if(r==1)s->enabled=on;
    /* The power task notifies this task when it answers; d bounds the wait if it does not. */
    else if(!r)s->wait_until=d;
    return r;
}
static int active(struct a733_typec *s)
{
    int r;
    switch(s->step){
    case 0:{
        uint64_t d;if(!a733_deadline_after(s->now,1000,&d))return -1;
        r=SS_STACK_CALL(a733_typec_ops.irq, s->config.ops.irq)(s->config.context,&s->irq_level,d);
        if(!r)s->wait_until=s->now+RETRY_US;
        if(r!=1)return r<0?-1:0;
        /* RISE cleared the interrupt registers and unmasked only VBUSOK,
         * comparator and OCP/temperature changes. Status reads do not clear
         * them, so INT_N stays low after any such change. While it is high,
         * the last status read still holds: publish from this sample, and
         * read both status registers again once per STATUS_US. */
        if(s->irq_level && s->status_at && s->now-s->status_at<A733_TYPEC_STATUS_US){
            s->cycle_start=s->now;s->step=3;return 2;
        }
        ++s->step;}
        /* fall through: each completed stage starts the next in this poll. */
    case 1:{
        uint8_t v[2];
        if(!s->transaction)s->cycle_start=s->now;
        r=status_pair(s,v);
        if(r!=1)return r<0?-1:0;
        if(v[1]&3)return -1; /* Overtemperature or overcurrent in the chip. */
        /* The sink left, or VBUS fell. A change that INT_N latched and that is over by now counts too: the sink may
         * have lost power meanwhile. */
        if(!s->irq_level||(v[0]&(VBUSOK|COMP))!=VBUSOK){reoff(s,6);return 0;}
        s->status=v[0];s->status_at=s->cycle_start;s->step=3;}
        /* fall through */
    case 3:
        return 2; /* Publish only after final authority and time checks in poll. */
    default:return -1;
    }
}
static int step(struct a733_typec *s)
{
    /* All interrupt sources stay masked except I_TOGDONE, which LOOK waits on; the last row clears the global
     * INT_MASK once the masks hold, as the Linux driver's fusb302_init_interrupt and set_toggling do. */
    static const uint8_t setup[][3]={{0x0b,0x0f,0x0f},{2,0,255},{3,0xb0,0xf7},
        {6,0x24,0x2f},{7,0,0x73},{8,6,0xef},{9,0,0x5f},{0xa,255,255},{0xe,0xbf,255},{0xf,1,1},{6,4,0x2f}};
    int r;
    switch(s->state){
    case A733_TYPEC_PREPARE:
        r=SS_STACK_CALL(a733_typec_ops.prepare, s->config.ops.prepare)(s->config.context,A733_TYPEC_NO_DEADLINE);
        if(r==1){s->prepared=1;s->state=A733_TYPEC_OFF;}else if(!r)s->wait_until=s->now+PREPARE_RETRY_US;
        return r<0?-1:0;
    case A733_TYPEC_OFF:
        r=output(s,0);if(r==1)s->state=A733_TYPEC_ID;return r<0?-1:0;
    case A733_TYPEC_ID:
        /* An image that pins no identity admits the version-A identities the data sheet's register map covers. */
        r=io(s,1,1,0);if(r==1){if(s->config.device_id?s->value!=s->config.device_id:s->value<0x80||s->value>0x82)return -1;
            s->device_id=s->value;s->state=A733_TYPEC_RESET;}return r<0?-1:0;
    case A733_TYPEC_RESET:
        /* SW_RES (0x0C bit 0) resets the chip with its I2C registers. 0x0C is write/clear and the data sheet defines no
         * poll of it and no recovery time, so it is not read back. The next transfer waits SW_RES_US, then reads
         * DEVICE_ID again before SETUP, as Linux fusb302.c tcpm_init ends with it. */
        if(!s->step){
            r=io(s,0xc,0,1);
            if(r==1){if(!a733_deadline_after(s->now,SW_RES_US,&s->until))return -1;s->step=1;s->wait_until=s->until;}
            return r<0?-1:0;
        }
        if(s->now<s->until){s->wait_until=s->until;return 0;}
        r=io(s,1,1,0);
        if(r==1){if(s->value!=s->device_id)return -1;s->state=A733_TYPEC_SETUP;s->step=0;}
        return r<0?-1:0;
    case A733_TYPEC_SETUP:
        if(s->step<sizeof(setup)/sizeof(*setup)){
            r=setting(s,setup[s->step][0],setup[s->step][1],setup[s->step][2]);
            if(r==1)++s->step;
            return r<0?-1:0;
        }
        s->step=0;s->state=A733_TYPEC_LOOK;return 0;
    case A733_TYPEC_LOOK:
        /* Toggling raises I_TOGDONE when it stops on a result, the one interrupt SETUP leaves unmasked, so INT_N
         * wakes the provider. Read INTERRUPTA, which clears it, then the toggle result in STATUS1A. */
        if(s->step==0){r=setting(s,8,0x27,0xef);if(r==1)++s->step;return r<0?-1:0;}
        if(s->step==1){r=io(s,0x3e,1,0);if(r==1)++s->step;return r<0?-1:0;}
        if(s->step==2){
            r=io(s,0x3d,1,0);
            if(r==1){
                unsigned result=(s->value>>3)&7;
                if(result==1||result==2)++s->step;
                else if(result)return -1;
                else{s->step=1;s->wait_until=UINT64_MAX;s->wait_irq=1;}
            }
            return r<0?-1:0;
        }
        if(s->step==3){r=setting(s,8,6,0xef);if(r==1)++s->step;return r<0?-1:0;}
        /* With toggling off, clear an I_TOGDONE latched after the first read, so INT_N is high when the power task
         * starts watching it. */
        r=io(s,0x3e,1,0);
        if(r==1){s->step=0;s->classification_step=0;measure(s,0xc4,38,A733_TYPEC_CLASSIFY);}
        return r<0?-1:0;
    case A733_TYPEC_MEASURE:return measured(s);
    case A733_TYPEC_CLASSIFY:{
        unsigned pin=s->classification_step/2;
        if(!(s->classification_step&1)){
            s->cc[pin]=s->measure_result?0:1;
            ++s->classification_step;measure(s,pin?0xc8:0xc4,4,A733_TYPEC_CLASSIFY);return 0;
        }
        if(s->cc[pin]&&!s->measure_result)s->cc[pin]=2; /* Ra. */
        if(pin==0){++s->classification_step;measure(s,0xc8,38,A733_TYPEC_CLASSIFY);return 0;}
        /* One Rd with the other line open is a sink on that line. Rd on both lines is the Type-C debug accessory: a
         * source supplies it VBUS at default current (DebugAccessory.SRC), and its USB 2.0 pair needs no orientation, so
         * this provider takes CC1 and monitors the attachment there. A plug that wires both CC pins to Rd shows this:
         * the ESP32-S3 on 3-3 classified CC1 Rd, CC2 Rd (entry 1796800993333150057-efa66e80). Ra, cables requiring
         * VCONN and audio accessories remain unsupported. */
        const unsigned both=s->cc[0]==1&&s->cc[1]==1;
        unsigned candidate=s->cc[0]==1&&s->cc[1]==0?1:s->cc[1]==1&&s->cc[0]==0?2:both?1:0;
        s->debug_accessory=both;
        s->candidate=candidate;s->step=0;
        if(!candidate)drop(s,0);
        else measure(s,candidate==1?0xc4:0xc8,38,A733_TYPEC_DEBOUNCE);
        return 0;}
    case A733_TYPEC_DEBOUNCE:
        if(s->step==0){
            if(s->measure_result){drop(s,1);return 0;}
            r=io(s,0x42,1,0); /* Discard only the preceding mux/threshold changes. */
            if(r==1){s->candidate_since=s->now;s->step=1;}return r<0?-1:0;
        }
        if(s->step==1){
            /* I_COMP_CHNG latches a detach at any time in the window, so one check at its end finds it. */
            if(s->now-s->candidate_since<DEBOUNCE_US){s->wait_until=s->candidate_since+DEBOUNCE_US;return 0;}
            r=io(s,0x40,1,0);
            if(r==1){if(s->value&COMP)drop(s,1);else s->step=2;}
            return r<0?-1:0;
        }
        if(s->step==2){
            r=io(s,0x42,1,0);
            if(r==1){
                /* I_COMP_CHNG is latched even while the interrupt pin is masked. */
                if(s->value&COMP)drop(s,2);
                else if(s->now-s->candidate_since>=DEBOUNCE_US){
                    s->step=3;measure(s,s->candidate==1?0xc8:0xc4,38,A733_TYPEC_DEBOUNCE);
                }else s->step=1;
            }return r<0?-1:0;
        }
        if(s->step!=3)return -1;
        s->step=0;
        /* The other line must still read as classified: open for a sink, Rd for a debug accessory. */
        if(!s->measure_result!=!!s->debug_accessory){drop(s,3);return 0;}
        s->polarity=s->candidate;measure(s,0xc0,0x40,A733_TYPEC_SAFE0);return 0;
    case A733_TYPEC_SAFE0:
        /* VBUS above vSafe0V before this port sources it is a fault: the partner or a short drives it. */
        if(s->status&VBUSOK)return -1;
        if(!s->step){
            if(s->measure_result)return -1;
            /* Restore attached CC monitoring before enabling VBUS: the attached line's pull-up alone for a sink; both
             * for a debug accessory, as DebugAccessory.SRC keeps Rp on both lines. */
            s->step=1;measure(s,s->debug_accessory?0xc4:s->polarity==1?0x44:0x88,38,A733_TYPEC_SAFE0);return 0;
        }
        /* The attached line reads open before VBUS is on: the sink left, or a dual-role partner presents Rp (Try.SRC).
         * Nothing is powered, so the port is unattached again (Type-C AttachWait.SRC to Unattached.SRC), not failed. */
        if(s->measure_result){drop(s,4);return 0;}
        s->step=0;s->state=A733_TYPEC_ENABLE;return 0;
    case A733_TYPEC_ENABLE:
        /* Publish the watchdog limit before the separate task can raise PL8. */
        if(!s->step){
            uint64_t progress,power;
            if(!a733_deadline_after(s->now,RISE_US,&s->until)||!a733_deadline_after(s->now,A733_TYPEC_FRESH_US,&progress)||
               !a733_deadline_after(s->until,A733_TYPEC_FRESH_US,&power))return -1;
            /* The power task's lease outlasts the rise limit by one lease: this task turns a port that did not come up
             * off at the limit, and the power task does so, for good, when this task does not. */
            atomic_store_explicit(&s->power_until,power,memory_order_release);
            atomic_store_explicit(&s->progress_until,progress,memory_order_release);s->step=1;
        }
        r=output(s,1);
        if(r==1){s->state=A733_TYPEC_RISE;s->step=0;}
        return r<0?-1:0;
    case A733_TYPEC_RISE:
        if(s->now>=s->until&&!s->transaction){reoff(s,5);return 0;}
        if(s->step==0){
            /* Each read renews progress_until, so the reads come at REFRESH_US, inside the power task's FRESH_US
             * lease, until VBUSOK or the rise limit. */
            r=io(s,0x40,1,0);
            if(r==1){
                if(s->value&COMP){reoff(s,5);return 0;}
                if(s->value&VBUSOK)++s->step;
                else s->wait_until=s->now+A733_TYPEC_REFRESH_US<s->until?s->now+A733_TYPEC_REFRESH_US:s->until;
            }
            return r<0?-1:0;
        }
        /* Clear observations caused by our own threshold/mux changes, then
         * enable only VBUS/CC and overtemperature/OCP interrupt sources. */
        if(s->step<=3){r=io(s,s->step==1?0x42:s->step==2?0x3e:0x3f,1,0);if(r==1)++s->step;return r<0?-1:0;}
        if(s->step==4){r=setting(s,0xa,0x5f,255);if(r==1)++s->step;return r<0?-1:0;}
        if(s->step==5){r=setting(s,0xe,0x7f,255);if(r==1)++s->step;return r<0?-1:0;}
        if(s->step==6){r=setting(s,6,4,0x2f);if(r==1)++s->step;return r<0?-1:0;}
        s->state=A733_TYPEC_MONITOR;s->step=0;return 0;
    case A733_TYPEC_MONITOR:
        if(s->config.displayport&&s->pd_turn){
            r=a733_typec_pd_service(s);if(r==1)s->pd_turn=0;
            return r<0?-1:0;
        }
        return active(s);
    case A733_TYPEC_SHUTDOWN:
        if(!s->prepared){s->state=A733_TYPEC_UNCERTAIN;return -1;}
        r=output(s,0);
        if(r<0){s->state=A733_TYPEC_UNCERTAIN;return -1;}
        if(r==1){
            if(s->bus_failed||s->config.bus->state!=A733_TWI_READY){s->state=A733_TYPEC_UNCERTAIN;return -1;}
            s->step=0;measure(s,0,0x40,A733_TYPEC_DISCHARGE);
        }return 0;
    case A733_TYPEC_DISCHARGE:
        if(!s->measure_result&&!(s->status&VBUSOK)){s->state=A733_TYPEC_OFF_RETAINED;return 0;}
        if(s->now>=s->shutdown_deadline){s->state=A733_TYPEC_UNCERTAIN;return -1;}
        measure(s,0,0x40,A733_TYPEC_DISCHARGE);return 0;
    case A733_TYPEC_REOFF:
        if(!s->step){
            if(!withdraw(s)){s->wait_until=s->now+RETRY_US;return 0;}
            r=output(s,0);if(r==1){s->step=1;measure(s,0,0x40,A733_TYPEC_REOFF);}
            return r<0?-1:0;
        }
        /* The chip's software reset and SETUP undo whatever RISE had programmed. */
        if(!s->measure_result&&!(s->status&VBUSOK)){s->step=0;s->state=A733_TYPEC_RESET;return 0;}
        if(s->now-s->candidate_since>=FALL_US)return -1;
        measure(s,0,0x40,A733_TYPEC_REOFF);s->wait_until=s->now+A733_TYPEC_REFRESH_US;return 0;
    case A733_TYPEC_OFF_RETAINED:case A733_TYPEC_UNCERTAIN:s->wait_until=UINT64_MAX;return 0;
    default:return -1;
    }
}
/* Ends the I2C transfer under way, so that turning the port off finds the bus idle: cut off between bytes, the bus could
 * not be used again, neither to switch the chip off nor by a later attachment. Includes the PD block transfer. Keeps the
 * transfer's original, earlier deadline and consumes its result without advancing negotiation. 1 with the bus idle, 0
 * while the transfer lasts, -1 when it failed. VBUS does not wait for it: the power task switches it alone. */
static int drain(struct a733_typec *s)
{
    struct a733_twi *b=s->config.bus;
    if(b->state<A733_TWI_BEGIN||b->state>A733_TWI_COMPLETE)return 1;
    const int r=b->state==A733_TWI_COMPLETE?1:a733_twi_poll(b);
    if(r!=1)return r;
    uint8_t discarded[sizeof(b->block)];
    if(a733_twi_take_block(b,b->reading?discarded:NULL,b->length)!=1)return -1;
    s->transaction=0;s->pd.transaction=0;return 0;
}
int a733_typec_poll(struct a733_typec *s)
{
    if(!intact(s)){a733_typec_revoke(s);return -1;}
    if(SS_STACK_CALL(a733_typec_ops.servicing, s->config.ops.servicing)(s->config.context)!=1)return -1;
    unsigned zero=0;if(!atomic_compare_exchange_strong_explicit(&s->entered,&zero,1,memory_order_acquire,memory_order_relaxed)){a733_typec_revoke(s);return -1;}
    int r=0;unsigned oldstep=s->step,oldstage=s->state;enum a733_twi_state oldbus=s->config.bus->state;
    s->wait_until=0;s->wait_irq=0;
    if(!clock_read(s)){fault(s);s->state=A733_TYPEC_UNCERTAIN;goto done;}
    /* No service-gap limit: a late poll only lengthens a hold that is a minimum (settle, debounce) or checks a limit
     * at the poll (rise, discharge). While VBUS is on, the power task drops it when progress_until or
     * power_until lapses, whatever this task does. */
    if(!s->shutdown_attempted&&atomic_load_explicit(&s->revoked,memory_order_acquire)){
        const int drained=drain(s);
        if(!drained)goto done;
        fault(s);
        if(drained<0){s->state=A733_TYPEC_UNCERTAIN;goto done;}
    }
    if(s->prepared&&!s->shutdown_attempted){
        r=SS_STACK_CALL(a733_typec_ops.live, s->config.ops.live)(s->config.context);
        if(r<0)fault(s);else if(!r){s->wait_until=s->now+RETRY_US;goto done;}
    }
    r=step(s);
    if(!clock_read(s)||r<0){if(!s->shutdown_attempted)fault(s);else if(s->state!=A733_TYPEC_UNCERTAIN)s->state=A733_TYPEC_UNCERTAIN;}
    if(oldstep!=s->step||oldstage!=(unsigned)s->state||oldbus!=s->config.bus->state){
        uint64_t d;if(a733_deadline_after(s->now,A733_TYPEC_FRESH_US,&d))atomic_store_explicit(&s->progress_until,d,memory_order_release);else fault(s);
    }
    if(r==2&&!s->shutdown_attempted){
        int health=SS_STACK_CALL(a733_typec_ops.live, s->config.ops.live)(s->config.context);
        if(health<0||!clock_read(s))fault(s);
        else if(health==1){
            r=publish(s);
            if(r==1){
                s->step=0;s->pd_turn=s->config.displayport;
                /* Monitoring sleeps until the next status refresh, or until INT_N reports a change. */
                if(!s->pd_turn){s->wait_until=s->cycle_start+A733_TYPEC_REFRESH_US;s->wait_irq=1;}
            }else if(r<0)fault(s);
            else s->wait_until=s->now+RETRY_US;
        }
        else{r=0;s->wait_until=s->now+RETRY_US;}
    }
done:
    /* An I2C transfer in flight is polled again at once, also when the platform was busy: the task yields and never
     * sleeps inside a transfer, so a stop does not find it between bytes. */
    if(s->config.bus->state>=A733_TWI_BEGIN&&s->config.bus->state<=A733_TWI_COMPLETE){s->wait_until=0;s->wait_irq=0;}
    atomic_store_explicit(&s->entered,0,memory_order_release);
    return atomic_load_explicit(&s->revoked,memory_order_acquire)?-1:r==1?1:0;
}
int a733_typec_stop_poll(struct a733_typec *s,uint64_t deadline)
{
    if(!intact(s)||SS_STACK_CALL(a733_typec_ops.servicing, s->config.ops.servicing)(s->config.context)!=1||!deadline)return -1;
    if(s->stop_deadline&&s->stop_deadline!=deadline)return -1;
    s->stop_deadline=deadline;
    if(s->state==A733_TYPEC_OFF_RETAINED)return 1;
    if(s->state==A733_TYPEC_UNCERTAIN)return -1;
    if(!clock_read(s)||s->now>=deadline){fault(s);s->state=A733_TYPEC_UNCERTAIN;return -1;}
    if(!s->shutdown_attempted){
        struct a733_twi *b=s->config.bus;
        const int drained=drain(s);
        if(drained<0){fault(s);s->state=A733_TYPEC_UNCERTAIN;return -1;}
        if(!drained)return 0;
        if(!s->prepared||b->state!=A733_TWI_READY||b->held||s->bus_failed){
            fault(s);s->state=A733_TYPEC_UNCERTAIN;return -1;
        }
        fault(s); /* The bus is idle, so revoke cannot retain a transaction. */
        return 0;
    }
    if(s->shutdown_deadline>deadline)s->shutdown_deadline=deadline;
    (void)a733_typec_poll(s);
    return s->state==A733_TYPEC_OFF_RETAINED?1:s->state==A733_TYPEC_UNCERTAIN?-1:0;
}
/* The OS diagnostic build supplies where the provider task was and the owners' scheduler states (bits 27:18). */
__attribute__((weak)) uint32_t a733_typec_diagnostic(void){return 0;}
static void observation_revoke(struct a733_typec *s,unsigned reason,uint64_t age,uint64_t idle)
{
    if(s->observation_revoke||atomic_load_explicit(&s->revoked,memory_order_acquire))return;
    (void)age;idle/=1000;
    const uint64_t wait=s->wait_until<s->now?0:(s->wait_until-s->now)/100;
    (void)wait;
    s->observation_revoke=0xc0000000u|reason<<28|(a733_typec_diagnostic()&0x0ffc7f00u)|!!s->transaction<<17|
        (uint32_t)(idle>255?255:idle);
}
static int observation(struct a733_typec *s,struct a733_typec_token *out,uint64_t deadline)
{
    if(!intact(s)||atomic_load_explicit(&s->revoked,memory_order_acquire))return -1;
    unsigned zero=0;if(!atomic_compare_exchange_strong_explicit(&s->publishing,&zero,1,memory_order_acquire,memory_order_relaxed))return 0;
    struct a733_typec_token t=s->published;
    atomic_store_explicit(&s->publishing,0,memory_order_release);
    uint64_t now;if(SS_STACK_CALL(a733_typec_ops.now, s->config.ops.now)(s->config.context,&now)!=1||now>=deadline){observation_revoke(s,1,0,0);a733_typec_revoke(s);return -1;}
    if(!t.provider)return 0;
    if(now<t.observed_us||now-t.observed_us>=A733_TYPEC_FRESH_US||atomic_load_explicit(&s->revoked,memory_order_acquire)){
        observation_revoke(s,now<t.observed_us?3:2,now-t.observed_us,now-s->now);a733_typec_revoke(s);return -1;
    }
    *out=t;return 1;
}
int a733_typec_snapshot(struct a733_typec *s,struct a733_typec_token *out,uint64_t deadline)
{
    if(!intact(s)||!out||!a733_ranges_disjoint(s,sizeof(*s),out,sizeof(*out))||
       !SS_STACK_CALL(a733_typec_ops.outside, s->config.ops.outside)(s->config.context,out,sizeof(*out)))return -1;
    struct a733_typec_token t;int r=observation(s,&t,deadline);if(r==1)*out=t;return r;
}
int a733_typec_validate(struct a733_typec *s,const struct a733_typec_token *token,uint64_t deadline)
{
    if(!intact(s)||!token||!a733_ranges_disjoint(s,sizeof(*s),token,sizeof(*token))||
       !SS_STACK_CALL(a733_typec_ops.outside, s->config.ops.outside)(s->config.context,token,sizeof(*token)))return -1;
    struct a733_typec_token t;int r=observation(s,&t,deadline);if(r!=1)return r;
    uint64_t now;if(SS_STACK_CALL(a733_typec_ops.now, s->config.ops.now)(s->config.context,&now)!=1||now>=deadline||
       token->provider!=t.provider||token->owner!=t.owner||token->generation!=t.generation||
       token->polarity!=t.polarity||token->observed_us>t.observed_us||now<token->observed_us||
       now-token->observed_us>=A733_TYPEC_FRESH_US){a733_typec_revoke(s);return -1;}
    return atomic_load_explicit(&s->revoked,memory_order_acquire)?-1:1;
}

int a733_typec_live(const struct a733_typec *s)
{return s&&s->self==s&&!atomic_load_explicit(&s->revoked,memory_order_acquire)?1:-1;}
int a733_typec_dp_snapshot(struct a733_typec *s,struct a733_typec_dp_token *out,uint64_t deadline)
{
    if(!intact(s)||!out||!a733_ranges_disjoint(s,sizeof(*s),out,sizeof(*out))||
       !SS_STACK_CALL(a733_typec_ops.outside, s->config.ops.outside)(s->config.context,out,sizeof(*out)))return -1;
    struct a733_typec_token cc;int r=observation(s,&cc,deadline);if(r!=1)return r;
    unsigned zero=0;if(!atomic_compare_exchange_strong_explicit(&s->publishing,&zero,1,memory_order_acquire,memory_order_relaxed))return 0;
    struct a733_typec_dp_token t=s->dp_published;
    atomic_store_explicit(&s->publishing,0,memory_order_release);
    if(!t.provider)return 0;
    uint64_t now;
    if(SS_STACK_CALL(a733_typec_ops.now, s->config.ops.now)(s->config.context,&now)!=1||now>=deadline||now<t.observed_us||
       now-t.observed_us>=A733_TYPEC_FRESH_US||atomic_load_explicit(&s->revoked,memory_order_acquire)){
        a733_typec_revoke(s);return -1;
    }
    *out=t;return 1;
}
int a733_typec_dp_validate(struct a733_typec *s,const struct a733_typec_dp_token *t,uint64_t deadline)
{
    if(!intact(s)||!t||!a733_ranges_disjoint(s,sizeof(*s),t,sizeof(*t))||
       !SS_STACK_CALL(a733_typec_ops.outside, s->config.ops.outside)(s->config.context,t,sizeof(*t)))return -1;
    struct a733_typec_dp_token current;int r=a733_typec_dp_snapshot(s,&current,deadline);if(r!=1)return r;
    uint64_t now;
    if(SS_STACK_CALL(a733_typec_ops.now, s->config.ops.now)(s->config.context,&now)!=1||now>=deadline||
       t->provider!=current.provider||t->owner!=current.owner||t->generation!=current.generation||
       t->polarity!=current.polarity||t->pin_assignment!=current.pin_assignment||
       t->observed_us>current.observed_us||
       now<t->observed_us||now<current.observed_us||
       now-current.observed_us>=A733_TYPEC_FRESH_US){a733_typec_revoke(s);return -1;}
    /* An ordinary HPD event invalidates the consumer snapshot, not CC power. */
    if(t->hpd!=current.hpd||t->hpd_irq!=current.hpd_irq)return -1;
    return atomic_load_explicit(&s->revoked,memory_order_acquire)?-1:1;
}
