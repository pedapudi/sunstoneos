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
 * Any task may log; the slot is claimed atomically. The IP task's and the client's events take no part in finding
 * silences, so the copying runs on the radio owner alone. A copy may catch an IP-task event half written; the
 * timeline is diagnostic and accepts that.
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
    RADIO_TL_KINDS
};
struct radio_timeline_event { uint32_t us; uint8_t kind, a; uint16_t b; };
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
struct radio_timeline_gap_head {
    uint32_t start_us, end_us; /* the last activity before the silence, and what ended it */
    uint8_t direction, phase;  /* 0 receive, 1 transmit; the phase it fell in */
    uint16_t events, cut, reserved; /* events kept; the index of the first event after the join, or NO_CUT */
};
struct radio_timeline_gap { struct radio_timeline_gap_head head; struct radio_timeline_event event[RADIO_TIMELINE_GAP_EVENTS]; };
/* The record section's trailer (a733_radio_result.h, flag bit 23): it ends the section, after the gaps (each its head
 * and events) and the tail events. */
struct radio_timeline_trailer {
    uint32_t bytes, logged, silences, stream_origin_us, tail_events;
    uint16_t gaps, silence_ms;
};
struct radio_timeline {
    uint64_t (*now_us)(void);
    uint64_t origin_us;
    /* The frame stream's origin (radio.c lan_origin) on this timeline, UINT32_MAX before it: the peer's clock exchange
     * names the same instant (tools/lan_peer.py). */
    uint32_t stream_origin_us;
    uint32_t head; /* events logged; atomic */
    uint32_t last_us[2], last_seq[2];
    uint32_t silences; /* silences found, kept or not */
    uint32_t capture_from, capture_until; /* events still to copy after the silence in gap capture */
    int8_t capture;
    uint8_t phase, started;
    struct radio_timeline_gap gap[RADIO_TIMELINE_GAPS];
    struct radio_timeline_event ring[RADIO_TIMELINE_EVENTS];
};
static inline void radio_timeline_start(struct radio_timeline *t,uint64_t (*now_us)(void))
{
    memset(t,0,sizeof(*t));t->now_us=now_us;t->origin_us=now_us();t->stream_origin_us=UINT32_MAX;t->capture=-1;
    t->started=1;
}
static inline uint32_t radio_timeline_us(const struct radio_timeline *t){return (uint32_t)(t->now_us()-t->origin_us);}
/* The oldest event the ring still holds whole. */
static inline uint32_t radio_timeline_oldest(uint32_t head)
{ return head>RADIO_TIMELINE_EVENTS-RADIO_TIMELINE_MARGIN?head-(RADIO_TIMELINE_EVENTS-RADIO_TIMELINE_MARGIN):0u; }
static inline uint16_t radio_timeline_copy(const struct radio_timeline *t,struct radio_timeline_gap *g,uint32_t from,
    uint32_t to)
{
    uint16_t n=g->head.events;
    for(uint32_t s=from;s<to&&n<RADIO_TIMELINE_GAP_EVENTS;++s)g->event[n++]=t->ring[s%RADIO_TIMELINE_EVENTS];
    g->head.events=n;return n;
}
/* Copies what is due of the events after a kept silence: all of them once logged, or as many as the ring holds. */
static inline void radio_timeline_settle(struct radio_timeline *t,uint32_t head,int finish)
{
    if(t->capture<0||(!finish&&head<t->capture_until))return;
    const uint32_t to=head<t->capture_until?head:t->capture_until,oldest=radio_timeline_oldest(head);
    radio_timeline_copy(t,&t->gap[t->capture],t->capture_from>oldest?t->capture_from:oldest,to);
    t->capture=-1;
}
static inline void radio_timeline_silence(struct radio_timeline *t,unsigned direction,uint32_t end_us,uint32_t end_seq)
{
    const uint32_t start_us=t->last_us[direction],start_seq=t->last_seq[direction],length=end_us-start_us;
    ++t->silences;
    radio_timeline_settle(t,end_seq,1);
    int slot=-1;
    for(unsigned i=0;i<RADIO_TIMELINE_GAPS;++i){
        const struct radio_timeline_gap_head *h=&t->gap[i].head;
        if(!h->events){slot=(int)i;break;}
        if(h->end_us-h->start_us<length&&(slot<0||
            h->end_us-h->start_us<t->gap[slot].head.end_us-t->gap[slot].head.start_us))slot=(int)i;
    }
    if(slot<0)return;
    struct radio_timeline_gap *g=&t->gap[slot];
    g->head=(struct radio_timeline_gap_head){.start_us=start_us,.end_us=end_us,.direction=(uint8_t)direction,
        .phase=t->phase,.cut=RADIO_TIMELINE_NO_CUT};
    const uint32_t oldest=radio_timeline_oldest(end_seq+1u);
    uint32_t from=start_seq>RADIO_TIMELINE_BEFORE?start_seq-RADIO_TIMELINE_BEFORE:0u;
    if(from<oldest)from=oldest;
    const uint32_t room=RADIO_TIMELINE_GAP_EVENTS-RADIO_TIMELINE_AFTER;
    if(end_seq+1u-from<=room)radio_timeline_copy(t,g,from,end_seq+1u);
    else{
        radio_timeline_copy(t,g,from,from+room/2u);g->head.cut=g->head.events;
        radio_timeline_copy(t,g,end_seq+1u-(room-room/2u),end_seq+1u);
    }
    t->capture=(int8_t)slot;t->capture_from=end_seq+1u;t->capture_until=end_seq+1u+RADIO_TIMELINE_AFTER;
}
static inline void radio_timeline_log(struct radio_timeline *t,unsigned kind,unsigned a,unsigned b)
{
    if(!t||!t->started)return;
    const uint32_t us=radio_timeline_us(t),seq=__atomic_fetch_add(&t->head,1u,__ATOMIC_RELAXED);
    struct radio_timeline_event *e=&t->ring[seq%RADIO_TIMELINE_EVENTS];
    e->us=us;e->kind=(uint8_t)kind;e->a=(uint8_t)(a<255u?a:255u);e->b=(uint16_t)(b<65535u?b:65535u);
    if(kind==RADIO_TL_ENQUEUE||kind==RADIO_TL_NET_SUBMIT)return; /* the IP task's and the client's */
    radio_timeline_settle(t,seq,0);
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
static inline size_t radio_timeline_bytes(const struct radio_timeline *t)
{
    size_t bytes=sizeof(struct radio_timeline_trailer)+radio_timeline_tail(t)*sizeof(struct radio_timeline_event);
    for(unsigned i=0;i<RADIO_TIMELINE_GAPS;++i)if(t->gap[i].head.events)
        bytes+=sizeof(struct radio_timeline_gap_head)+t->gap[i].head.events*sizeof(struct radio_timeline_event);
    return bytes;
}
/* Writes the section (radio_timeline_bytes of it) and returns its end. */
static inline uint8_t *radio_timeline_encode(const struct radio_timeline *t,uint8_t *at)
{
    struct radio_timeline_trailer tr={.bytes=(uint32_t)radio_timeline_bytes(t),.logged=__atomic_load_n(&t->head,__ATOMIC_RELAXED),
        .silences=t->silences,.stream_origin_us=t->stream_origin_us,.tail_events=radio_timeline_tail(t),
        .silence_ms=(uint16_t)(RADIO_TIMELINE_SILENCE_US/1000u)};
    for(unsigned i=0;i<RADIO_TIMELINE_GAPS;++i){
        const struct radio_timeline_gap *g=&t->gap[i];
        if(!g->head.events)continue;
        ++tr.gaps;memcpy(at,&g->head,sizeof(g->head));at+=sizeof(g->head);
        memcpy(at,g->event,g->head.events*sizeof(g->event[0]));at+=g->head.events*sizeof(g->event[0]);
    }
    for(uint32_t s=tr.logged-tr.tail_events;s<tr.logged;++s){
        memcpy(at,&t->ring[s%RADIO_TIMELINE_EVENTS],sizeof(t->ring[0]));at+=sizeof(t->ring[0]);}
    memcpy(at,&tr,sizeof(tr));return at+sizeof(tr);
}
#endif
