#ifndef SUNSTONE_RADIO_TIMELINE_H
#define SUNSTONE_RADIO_TIMELINE_H
#include <stdint.h>
#include <string.h>
/* The radio data path's event timeline, kept permanently so a long gap can be read from the events around it rather
 * than inferred from totals. Each event is 8 bytes: the microseconds since the timeline started, a kind and two
 * arguments. A ring holds the last RADIO_TIMELINE_EVENTS; at the 40,000 events a second of run
 * 1796852898883174941-90244930, where the owner woke every 50 us without work, that is about 400 ms, so it still holds
 * the start of a silence of 100 ms or more when the silence ends.
 *
 * A silence is RADIO_TIMELINE_SILENCE_US or more without a receive read (direction 0) or without a write ending
 * (direction 1), inside one of the local exchange's phases (radio.c phase_follow). When one ends, by activity or by
 * the phase ending, the events from shortly before its start to its end are copied out of the ring, with the next
 * RADIO_TIMELINE_AFTER events after it. When the span is too long, its first and last parts are kept and `cut` marks
 * the join. The longest RADIO_TIMELINE_GAPS silences are kept.
 *
 * An echo request to the board is followed from the owner's handing it to the IP task, through the IP task's taking
 * it and queueing the reply, to the owner's taking the reply and the end of the write that carries it. Inside the
 * current-flow uploads (RADIO_TIMELINE_ECHO_PHASE) every echo event is also kept in a list, so each echo the peer
 * timed (tools/lan_peer.py) can be split into its parts on the board, and the RADIO_TIMELINE_ECHO_WINDOWS echoes
 * longest on the board are kept with the events from shortly before the request to after the reply's write.
 *
 * Any task may log; the slot is claimed atomically. The IP task's and the client's events take no part in finding
 * silences or following echoes, so the copying runs on the radio owner alone. A copy may catch an IP-task event half
 * written; the timeline is diagnostic and accepts that.
 *
 * Every function here is inline, so the transport, network and record code log without linking another unit. */
enum radio_timeline_kind {
    RADIO_TL_NONE,
    RADIO_TL_TX_START, /* a: data frames (0: a command), b: bytes / 4 */
    RADIO_TL_TX_END,   /* a: data frames, b: 0 */
    RADIO_TL_RX_STATUS,/* a: function 1 register 4 as read, b: bit 0 a card interrupt was latched when the read began, bit 1
                        * the read followed a data write with none latched (aic8800_sdio_transport.h unlatched_read) */
    RADIO_TL_RX_READ,  /* a: 512-byte blocks, b: bytes / 4 */
    RADIO_TL_CREDIT,   /* a: function 1 register 3 (free buffers), b: 1 when read for data frames */
    RADIO_TL_SLEEP,    /* a: what the wait holds (radio.c board_radio_owner_wait: 0 nothing queued, 1 a frame held for
                        * buffers, 2 an SD request, 3 a frame queued), b: frames queued */
    RADIO_TL_WAKE,     /* a: bit 0 the radio's interrupt came during the wait, bits 3:1 why the network service's wait
                        * returned (sunstone_net.h wake_cause), b: why the owner's work check last answered (radio.c
                        * event_work, enum board_radio_wake) */
    RADIO_TL_ENQUEUE,  /* a: lane (0 urgent, 1 bulk) plus 2 when the queue refused it, b: frames then in that lane */
    RADIO_TL_DEQUEUE,  /* a: lane, b: frames left in that lane */
    RADIO_TL_PHASE,    /* a: the local exchange's phase (1 to 4; any other value ends the phases) */
    RADIO_TL_NET_SUBMIT, /* a client's request to the network service: a operation (sunstone_net.h), b bytes / 4 */
    RADIO_TL_NET_TAKE,   /* the service takes a request from its queue: a operation, b bytes / 4 */
    RADIO_TL_NET_SEND,   /* the service's FreeRTOS_send for a request: a 0 bytes taken, 1 none (retried), 2 stream
                          * full (retried), 3 an error; b bytes taken / 4 */
    RADIO_TL_IP_EVENT,   /* the IP task takes an event from its queue: a the event (eIPEvent_t; 255 none, the wait timed
                          * out), b events still queued */
    /* An echo's events carry the low byte of its ICMP sequence in a; the peer numbers its echoes 1, 2, ... */
    RADIO_TL_ECHO_RX,    /* the owner hands an echo request to the IP task: b events queued ahead of it */
    RADIO_TL_ECHO_TAKE,  /* the IP task takes it: b events still queued behind it */
    RADIO_TL_ECHO_REPLY, /* the IP task queues the reply: b frames then in the urgent lane */
    RADIO_TL_ECHO_WRITE, /* the owner takes the reply from the urgent lane: b frames then in the bulk lane */
    RADIO_TL_ECHO_SENT,  /* the write carrying the reply ended: b data frames in that write */
    RADIO_TL_ECHO_IP,    /* in the list after ECHO_TAKE when core 0's load is kept (include/core_load.h): a the
                          * sequence, b the request's time from hand-off to take in units of 10 us, and us not a time
                          * but the IP task's microseconds running in it */
    RADIO_TL_ECHO_IP_READY, /* as ECHO_IP: us the IP task's time ready but not running; b its time blocked, 10 us units */
    /* Core 0's load over the phase that has just ended (include/core_load.h), kept in the list only. In these events us
     * is not a time but the value named. Phase 0 is the time before the first phase or after the last. */
    RADIO_TL_LOAD_SPAN,  /* a the phase, us its length in microseconds */
    RADIO_TL_LOAD_NAME,  /* a task's name, once: a its index plus 128 for the second half, us its first 4 bytes, b
                          * the next 2 */
    RADIO_TL_LOAD_TASK,  /* a the task's index, b the phase, us its microseconds on core 0 less interrupts */
    RADIO_TL_LOAD_IRQ,   /* a the phase, b the interrupt number (65535 the rest), us microseconds in it */
    RADIO_TL_LOAD_IRQS,  /* a the phase, b the interrupt number, us how many were taken */
    RADIO_TL_LOAD_IP,    /* a the phase, b 0 ready but not running, 1 blocked, 2 running; us the IP task's
                          * microseconds so, on whichever core it runs */
    RADIO_TL_LOAD_PASS,  /* a the phase, b the kind of owner pass (enum radio_timeline_pass), us their microseconds */
    RADIO_TL_LOAD_PASSES,/* a the phase, b the kind of owner pass, us how many */
    /* The HTTP exchange's download, kept in the list only (apps/board/radio.c data_received): every 100 ms from the
     * first response byte, b the milliseconds since it and us not a time but the body bytes received by then. */
    RADIO_TL_DATA_BYTES,
    /* The network adapter's TCP counts when a phase ends (struct aic8800_tcp_trace in aic8800_network.h), kept in the
     * list only: a the count (enum aic8800_tcp_count), b the phase that ended, us its value since the network started. */
    RADIO_TL_TCP_COUNT,
    /* The network task's receive reordering when a phase ends (network/reorder.h, include/aic8800_netdev.h), kept in
     * the list only: a the count (apps/board/radio.c reorder_counts), b the phase that ended, us its value since the
     * network started. */
    RADIO_TL_REORDER_COUNT,
    /* The diagnostic profile build's regions so far when a phase ends (include/a733_radio_profile.h), kept in the list
     * only: a the region (plus 128 for its count), b the phase that ended, us its microseconds or count. */
    RADIO_TL_PROFILE,
    /* The network task's download sampled every 100 ms by the owner (apps/board/radio.c sample_follow), kept in the list
     * only: a the measure, b the milliseconds since the download phase began, us its value over the interval. */
    RADIO_TL_SAMPLE,
    RADIO_TL_KINDS
};
struct radio_timeline_event { uint32_t us; uint8_t kind, a; uint16_t b; };
/* The owner's passes, from a wake to the next sleep, by what they did, and its waits from a sleep to the next wake. A
 * pass moves data when it logs a write, a receive read, a dequeue, a network request or an echo; it only reads
 * registers when it logs nothing but receive status and credit readings; otherwise it is empty. */
enum radio_timeline_pass { RADIO_PASS_DATA, RADIO_PASS_REGISTERS, RADIO_PASS_EMPTY, RADIO_PASS_WAIT, RADIO_PASS_KINDS };
struct radio_timeline_passes { uint64_t us[RADIO_PASS_KINDS]; uint32_t n[RADIO_PASS_KINDS]; };
#define RADIO_TIMELINE_EVENTS 16384u
#define RADIO_TIMELINE_SILENCE_US 100000u
#define RADIO_TIMELINE_GAPS 4u
#define RADIO_TIMELINE_GAP_EVENTS 1024u
#define RADIO_TIMELINE_BEFORE 64u  /* events kept before a silence's start */
#define RADIO_TIMELINE_AFTER 128u  /* events kept after its end */
#define RADIO_TIMELINE_TAIL 1024u  /* the ring's last events, in the record */
/* Ring slots not trusted when copying, for a writer that claimed one but has not finished writing it. */
#define RADIO_TIMELINE_MARGIN 64u
#define RADIO_TIMELINE_NO_CUT 0xffffu
/* Echoes. The phase whose echoes are followed: the current-flow uploads (apps/board/radio.c, the phase of every upload
 * after the reference one). An echo window spans the echo's time on the board, 100 to 200 ms in run
 * 1796853912497247831-22d6c99a, at about 35,000 events a second: up to 7,000 events. The list holds 6 events per echo
 * (RX, TAKE, REPLY, WRITE, SENT, and room for one repeat) at the peer's 100 echoes a second (tools/lan_peer.py
 * PING_S) for 6.8 s of uploads, ten times the 0.6 s of two current-flow uploads at 67 Mbit/s. Echoes the owner follows
 * at once: up to 20 are on the board within 200 ms at that rate. */
#define RADIO_TIMELINE_ECHO_PHASE 2u
#define RADIO_TIMELINE_ECHO_WINDOWS 3u
#define RADIO_TIMELINE_ECHO_WINDOW_EVENTS 8192u
#define RADIO_TIMELINE_ECHO_EVENTS 4096u
#define RADIO_TIMELINE_ECHOES_OPEN 32u
/* The direction of an echo window's head, and of the head that carries the echo list. */
#define RADIO_TIMELINE_ECHO 2u
#define RADIO_TIMELINE_ECHO_LIST 3u
struct radio_timeline_gap_head {
    uint32_t start_us, end_us; /* the last activity before the silence, and what ended it */
    uint8_t direction, phase;  /* 0 receive, 1 transmit; the phase it fell in */
    uint16_t events, cut, reserved; /* events kept; the index of the first event after the join, or NO_CUT */
};
struct radio_timeline_gap { struct radio_timeline_gap_head head; struct radio_timeline_event event[RADIO_TIMELINE_GAP_EVENTS]; };
struct radio_timeline_echo_window {
    struct radio_timeline_gap_head head; struct radio_timeline_event event[RADIO_TIMELINE_ECHO_WINDOW_EVENTS]; };
/* An echo request the owner has handed to the IP task: state 1 at the IP task, 2 its reply taken for the radio, 3 the
 * reply in a write that has started; 0 a free entry. */
struct radio_timeline_echo { uint32_t rx_us, rx_seq, ip_us[3]; uint8_t sequence, state, followed; };
/* The record section's trailer (a733_radio_result.h, flag bit 23): it ends the section, after the gaps (each its head
 * and events: the silences, the echo windows and the echo list) and the tail events. */
struct radio_timeline_trailer {
    uint32_t bytes, logged, silences, stream_origin_us, tail_events;
    uint16_t gaps, silence_ms;
};
struct radio_timeline {
    uint64_t (*now_us)(void);
    /* The IP task's time running, ready and blocked on core 0 (core_load_ip), when the image keeps core 0's load. */
    void (*ip_times)(uint32_t us[3]);
    uint64_t origin_us;
    /* The frame stream's origin (radio.c lan_origin) on this timeline, UINT32_MAX before it: the peer's clock exchange
     * names the same instant (tools/lan_peer.py). */
    uint32_t stream_origin_us;
    uint32_t head; /* events logged; atomic */
    uint32_t last_us[2], last_seq[2];
    uint32_t silences; /* silences found, kept or not */
    /* The window still taking the events after it: its head and events, NULL when none, and the ring's events still
     * to copy into it. */
    struct radio_timeline_gap_head *capture;
    struct radio_timeline_event *capture_event;
    uint32_t capture_capacity, capture_from, capture_until;
    uint8_t phase, started;
    uint32_t wake_us, sleep_us, pass_data, pass_registers; /* the owner's current pass or wait */
    struct radio_timeline_passes passes[5]; /* per phase, 0 outside the phases */
    uint32_t echo_logged; /* echo events offered to the list; atomic */
    struct radio_timeline_echo open[RADIO_TIMELINE_ECHOES_OPEN];
    struct radio_timeline_gap gap[RADIO_TIMELINE_GAPS];
    struct radio_timeline_echo_window echo_window[RADIO_TIMELINE_ECHO_WINDOWS];
    struct radio_timeline_event echo[RADIO_TIMELINE_ECHO_EVENTS];
    struct radio_timeline_event ring[RADIO_TIMELINE_EVENTS];
};
static inline void radio_timeline_start(struct radio_timeline *t,uint64_t (*now_us)(void),void (*ip_times)(uint32_t us[3]))
{
    memset(t,0,sizeof(*t));t->now_us=now_us;t->ip_times=ip_times;t->origin_us=now_us();t->stream_origin_us=UINT32_MAX;t->started=1;
}
static inline uint32_t radio_timeline_us(const struct radio_timeline *t){return (uint32_t)(t->now_us()-t->origin_us);}
/* The oldest event the ring still holds whole. */
static inline uint32_t radio_timeline_oldest(uint32_t head)
{ return head>RADIO_TIMELINE_EVENTS-RADIO_TIMELINE_MARGIN?head-(RADIO_TIMELINE_EVENTS-RADIO_TIMELINE_MARGIN):0u; }
static inline uint16_t radio_timeline_copy(const struct radio_timeline *t,struct radio_timeline_gap_head *h,
    struct radio_timeline_event *event,uint32_t capacity,uint32_t from,uint32_t to)
{
    uint16_t n=h->events;
    for(uint32_t s=from;s<to&&n<capacity;++s)event[n++]=t->ring[s%RADIO_TIMELINE_EVENTS];
    h->events=n;return n;
}
/* Copies what is due of the events after a kept window: all of them once logged, or as many as the ring holds. */
static inline void radio_timeline_settle(struct radio_timeline *t,uint32_t head,int finish)
{
    if(!t->capture||(!finish&&head<t->capture_until))return;
    const uint32_t to=head<t->capture_until?head:t->capture_until,oldest=radio_timeline_oldest(head);
    radio_timeline_copy(t,t->capture,t->capture_event,t->capture_capacity,t->capture_from>oldest?t->capture_from:oldest,to);
    t->capture=NULL;
}
/* The slot for a window `length` long among `count` heads `stride` bytes apart: a free one, else the shortest kept if
 * shorter; -1 when every kept window is at least as long. */
static inline int radio_timeline_slot(const void *first,size_t stride,unsigned count,uint32_t length)
{
    int slot=-1;uint32_t shortest=length;
    for(unsigned i=0;i<count;++i){
        const struct radio_timeline_gap_head *h=(const void *)((const uint8_t *)first+i*stride);
        if(!h->events)return (int)i;
        if(h->end_us-h->start_us<shortest){slot=(int)i;shortest=h->end_us-h->start_us;}
    }
    return slot;
}
/* Keeps the events from RADIO_TIMELINE_BEFORE before start_seq to end_seq in a window of `capacity` events, and the
 * RADIO_TIMELINE_AFTER after it as they come. A span too long keeps its first and last parts; cut marks the join. */
static inline void radio_timeline_keep(struct radio_timeline *t,struct radio_timeline_gap_head *h,
    struct radio_timeline_event *event,uint32_t capacity,uint32_t start_seq,uint32_t end_seq)
{
    const uint32_t oldest=radio_timeline_oldest(end_seq+1u);
    uint32_t from=start_seq>RADIO_TIMELINE_BEFORE?start_seq-RADIO_TIMELINE_BEFORE:0u;
    if(from<oldest)from=oldest;
    const uint32_t room=capacity-RADIO_TIMELINE_AFTER;
    if(end_seq+1u-from<=room)radio_timeline_copy(t,h,event,capacity,from,end_seq+1u);
    else{
        radio_timeline_copy(t,h,event,capacity,from,from+room/2u);h->cut=h->events;
        radio_timeline_copy(t,h,event,capacity,end_seq+1u-(room-room/2u),end_seq+1u);
    }
    t->capture=h;t->capture_event=event;t->capture_capacity=capacity;
    t->capture_from=end_seq+1u;t->capture_until=end_seq+1u+RADIO_TIMELINE_AFTER;
}
static inline void radio_timeline_silence(struct radio_timeline *t,unsigned direction,uint32_t end_us,uint32_t end_seq)
{
    const uint32_t start_us=t->last_us[direction],start_seq=t->last_seq[direction];
    ++t->silences;
    radio_timeline_settle(t,end_seq,1);
    const int slot=radio_timeline_slot(&t->gap[0].head,sizeof(t->gap[0]),RADIO_TIMELINE_GAPS,end_us-start_us);
    if(slot<0)return;
    struct radio_timeline_gap *g=&t->gap[slot];
    g->head=(struct radio_timeline_gap_head){.start_us=start_us,.end_us=end_us,.direction=(uint8_t)direction,
        .phase=t->phase,.cut=RADIO_TIMELINE_NO_CUT};
    radio_timeline_keep(t,&g->head,g->event,RADIO_TIMELINE_GAP_EVENTS,start_seq,end_seq);
}
/* Claims the next ring slot and writes the event; returns its index. */
static inline uint32_t radio_timeline_put(struct radio_timeline *t,unsigned kind,unsigned a,unsigned b,uint32_t us)
{
    const uint32_t seq=__atomic_fetch_add(&t->head,1u,__ATOMIC_RELAXED);
    struct radio_timeline_event *e=&t->ring[seq%RADIO_TIMELINE_EVENTS];
    e->us=us;e->kind=(uint8_t)kind;e->a=(uint8_t)(a<255u?a:255u);e->b=(uint16_t)(b<65535u?b:65535u);
    return seq;
}
static inline void radio_timeline_list(struct radio_timeline *t,unsigned kind,unsigned a,unsigned b,uint32_t us)
{
    const uint32_t i=__atomic_fetch_add(&t->echo_logged,1u,__ATOMIC_RELAXED);
    if(i<RADIO_TIMELINE_ECHO_EVENTS)
        t->echo[i]=(struct radio_timeline_event){.us=us,.kind=(uint8_t)kind,.a=(uint8_t)a,.b=(uint16_t)(b<65535u?b:65535u)};
}
/* The owner's part of following echoes: a request handed on, its reply taken, and the writes that carry replies. */
static inline void radio_timeline_echo(struct radio_timeline *t,unsigned kind,unsigned a,uint32_t us,uint32_t seq)
{
    struct radio_timeline_echo *o=t->open;
    if(kind==RADIO_TL_ECHO_RX){
        unsigned k=0;
        for(unsigned i=0;i<RADIO_TIMELINE_ECHOES_OPEN;++i){
            if(!o[i].state){k=i;break;}
            if(o[i].rx_us-o[k].rx_us>(uint32_t)INT32_MAX)k=i; /* the oldest, overwritten when none is free */
        }
        o[k]=(struct radio_timeline_echo){.rx_us=us,.rx_seq=seq,.sequence=(uint8_t)a,.state=1,
            .followed=t->phase==RADIO_TIMELINE_ECHO_PHASE};
        if(t->ip_times)t->ip_times(o[k].ip_us);
    }else if(kind==RADIO_TL_ECHO_WRITE){
        int k=-1;
        for(unsigned i=0;i<RADIO_TIMELINE_ECHOES_OPEN;++i)
            if(o[i].state==1&&o[i].sequence==(uint8_t)a&&(k<0||o[k].rx_us-o[i].rx_us<(uint32_t)INT32_MAX))k=(int)i;
        if(k>=0)o[k].state=2;
    }else if(kind==RADIO_TL_TX_START&&a){
        for(unsigned i=0;i<RADIO_TIMELINE_ECHOES_OPEN;++i)if(o[i].state==2)o[i].state=3;
    }else if(kind==RADIO_TL_TX_END&&a){
        for(unsigned i=0;i<RADIO_TIMELINE_ECHOES_OPEN;++i){
            if(o[i].state!=3)continue;
            o[i].state=0;
            const uint32_t end_seq=radio_timeline_put(t,RADIO_TL_ECHO_SENT,o[i].sequence,a,us);
            if(!o[i].followed)continue;
            radio_timeline_list(t,RADIO_TL_ECHO_SENT,o[i].sequence,a,us);
            radio_timeline_settle(t,end_seq,1);
            const int slot=radio_timeline_slot(&t->echo_window[0].head,sizeof(t->echo_window[0]),RADIO_TIMELINE_ECHO_WINDOWS,
                us-o[i].rx_us);
            if(slot<0)continue;
            struct radio_timeline_echo_window *w=&t->echo_window[slot];
            w->head=(struct radio_timeline_gap_head){.start_us=o[i].rx_us,.end_us=us,.direction=RADIO_TIMELINE_ECHO,
                .phase=t->phase,.cut=RADIO_TIMELINE_NO_CUT};
            radio_timeline_keep(t,&w->head,w->event,RADIO_TIMELINE_ECHO_WINDOW_EVENTS,o[i].rx_seq,end_seq);
        }
    }
}
/* The IP task takes an echo request: its time running, ready and blocked since the owner handed the request on. The
 * owner's entry is read from the IP task; the hand-off through the IP task's queue orders the entry's writing first. */
static inline void radio_timeline_echo_take(struct radio_timeline *t,unsigned a,uint32_t us)
{
    const struct radio_timeline_echo *o=NULL;
    for(unsigned i=0;i<RADIO_TIMELINE_ECHOES_OPEN;++i){
        const struct radio_timeline_echo *e=&t->open[i];
        if(e->state==1&&e->sequence==(uint8_t)a&&(!o||o->rx_us-e->rx_us<(uint32_t)INT32_MAX))o=e;
    }
    if(!o)return;
    uint32_t now[3];t->ip_times(now);
    const uint32_t run=now[0]-o->ip_us[0],ready=now[1]-o->ip_us[1],blocked=now[2]-o->ip_us[2];
    if(t->phase==RADIO_TIMELINE_ECHO_PHASE){ /* the list alone: us is not a time */
        radio_timeline_list(t,RADIO_TL_ECHO_IP,a,(us-o->rx_us)/10u,run);
        radio_timeline_list(t,RADIO_TL_ECHO_IP_READY,a,blocked/10u,ready);
    }
}
static inline void radio_timeline_log(struct radio_timeline *t,unsigned kind,unsigned a,unsigned b)
{
    if(!t||!t->started)return;
    const uint32_t us=radio_timeline_us(t),seq=radio_timeline_put(t,kind,a,b,us);
    const int echo=kind>=RADIO_TL_ECHO_RX&&kind<=RADIO_TL_ECHO_SENT;
    if(echo&&t->phase==RADIO_TIMELINE_ECHO_PHASE)radio_timeline_list(t,kind,a,b,us);
    if(kind==RADIO_TL_ECHO_TAKE&&t->ip_times)radio_timeline_echo_take(t,a,us);
    /* the IP task's and the client's */
    if(kind==RADIO_TL_ENQUEUE||kind==RADIO_TL_NET_SUBMIT||kind==RADIO_TL_IP_EVENT||kind==RADIO_TL_ECHO_TAKE||
       kind==RADIO_TL_ECHO_REPLY)return;
    radio_timeline_settle(t,seq,0);
    struct radio_timeline_passes *p=&t->passes[t->phase<5u?t->phase:0u];
    if(kind==RADIO_TL_WAKE){
        if(t->sleep_us){p->us[RADIO_PASS_WAIT]+=us-t->sleep_us;++p->n[RADIO_PASS_WAIT];}
        t->wake_us=us;t->sleep_us=0;t->pass_data=t->pass_registers=0;
    }else if(kind==RADIO_TL_SLEEP){
        if(t->wake_us){
            const unsigned c=t->pass_data?RADIO_PASS_DATA:t->pass_registers?RADIO_PASS_REGISTERS:RADIO_PASS_EMPTY;
            p->us[c]+=us-t->wake_us;++p->n[c];
        }
        t->sleep_us=us;t->wake_us=0;
    }else if(kind==RADIO_TL_RX_STATUS||kind==RADIO_TL_CREDIT)++t->pass_registers;
    else if(kind!=RADIO_TL_PHASE)++t->pass_data;
    if(kind==RADIO_TL_RX_READ||kind==RADIO_TL_TX_END){
        const unsigned d=kind==RADIO_TL_TX_END;
        if(t->phase&&us-t->last_us[d]>=RADIO_TIMELINE_SILENCE_US)radio_timeline_silence(t,d,us,seq);
        t->last_us[d]=us;t->last_seq[d]=seq;
    }else if(kind==RADIO_TL_PHASE){
        for(unsigned d=0;d<2u;++d){
            if(t->phase&&us-t->last_us[d]>=RADIO_TIMELINE_SILENCE_US)radio_timeline_silence(t,d,us,seq);
            t->last_us[d]=us;t->last_seq[d]=seq;
        }
        t->phase=(uint8_t)(a-1u<4u?a:0u);
    }
    radio_timeline_echo(t,kind,a,us,seq);
}
/* Ends the timeline for the record: the silence still open in the current phase, and the copy after the last. */
static inline void radio_timeline_finish(struct radio_timeline *t)
{
    if(!t||!t->started)return;
    if(t->phase)radio_timeline_log(t,RADIO_TL_PHASE,0,0);
    radio_timeline_settle(t,__atomic_load_n(&t->head,__ATOMIC_RELAXED),1);
}
static inline uint32_t radio_timeline_tail(const struct radio_timeline *t)
{
    const uint32_t head=__atomic_load_n(&t->head,__ATOMIC_RELAXED),oldest=radio_timeline_oldest(head);
    const uint32_t n=head-oldest;return n<RADIO_TIMELINE_TAIL?n:RADIO_TIMELINE_TAIL;
}
static inline uint32_t radio_timeline_echo_events(const struct radio_timeline *t)
{
    const uint32_t n=__atomic_load_n(&t->echo_logged,__ATOMIC_RELAXED);
    return n<RADIO_TIMELINE_ECHO_EVENTS?n:RADIO_TIMELINE_ECHO_EVENTS;
}
static inline size_t radio_timeline_bytes(const struct radio_timeline *t)
{
    size_t bytes=sizeof(struct radio_timeline_trailer)+radio_timeline_tail(t)*sizeof(struct radio_timeline_event);
    for(unsigned i=0;i<RADIO_TIMELINE_GAPS;++i)if(t->gap[i].head.events)
        bytes+=sizeof(struct radio_timeline_gap_head)+t->gap[i].head.events*sizeof(struct radio_timeline_event);
    for(unsigned i=0;i<RADIO_TIMELINE_ECHO_WINDOWS;++i)if(t->echo_window[i].head.events)
        bytes+=sizeof(struct radio_timeline_gap_head)+t->echo_window[i].head.events*sizeof(struct radio_timeline_event);
    if(radio_timeline_echo_events(t))
        bytes+=sizeof(struct radio_timeline_gap_head)+radio_timeline_echo_events(t)*sizeof(struct radio_timeline_event);
    return bytes;
}
static inline uint8_t *radio_timeline_put_window(uint8_t *at,const struct radio_timeline_gap_head *h,
    const struct radio_timeline_event *event)
{
    memcpy(at,h,sizeof(*h));at+=sizeof(*h);
    memcpy(at,event,h->events*sizeof(*event));return at+h->events*sizeof(*event);
}
/* Writes the section (radio_timeline_bytes of it) and returns its end. */
static inline uint8_t *radio_timeline_encode(const struct radio_timeline *t,uint8_t *at)
{
    struct radio_timeline_trailer tr={.bytes=(uint32_t)radio_timeline_bytes(t),.logged=__atomic_load_n(&t->head,__ATOMIC_RELAXED),
        .silences=t->silences,.stream_origin_us=t->stream_origin_us,.tail_events=radio_timeline_tail(t),
        .silence_ms=(uint16_t)(RADIO_TIMELINE_SILENCE_US/1000u)};
    for(unsigned i=0;i<RADIO_TIMELINE_GAPS;++i)if(t->gap[i].head.events){
        ++tr.gaps;at=radio_timeline_put_window(at,&t->gap[i].head,t->gap[i].event);}
    for(unsigned i=0;i<RADIO_TIMELINE_ECHO_WINDOWS;++i)if(t->echo_window[i].head.events){
        ++tr.gaps;at=radio_timeline_put_window(at,&t->echo_window[i].head,t->echo_window[i].event);}
    const uint32_t echoes=radio_timeline_echo_events(t);
    if(echoes){
        const struct radio_timeline_gap_head h={.start_us=t->echo[0].us,.end_us=t->echo[echoes-1u].us,
            .direction=RADIO_TIMELINE_ECHO_LIST,.phase=RADIO_TIMELINE_ECHO_PHASE,.events=(uint16_t)echoes,.cut=RADIO_TIMELINE_NO_CUT};
        ++tr.gaps;at=radio_timeline_put_window(at,&h,t->echo);
    }
    for(uint32_t s=tr.logged-tr.tail_events;s<tr.logged;++s){
        memcpy(at,&t->ring[s%RADIO_TIMELINE_EVENTS],sizeof(t->ring[0]));at+=sizeof(t->ring[0]);}
    memcpy(at,&tr,sizeof(tr));return at+sizeof(tr);
}
#endif
