#include "radio.h"
#include "radio-bench.h"
#include "sunstone_net_memory.h"
#include <string.h>
#include "a733_radio_profile.h"
#include "sunstone_deadline.h"
#define DATA_PORT 80u
/* The timeline's storage, null in an image without apps/os/radio_scan.c, which alone publishes the record. */
extern struct radio_timeline *board_radio_timeline(void) __attribute__((weak));
/* The local exchange's steps, which the client task and the owner both read. */
enum {LAN_OPEN_UDP=1,LAN_ASK,LAN_ANSWER,LAN_CLOSE_UDP,LAN_OPEN,LAN_CONNECT,LAN_GO,LAN_UP,LAN_DOWN,LAN_ACK,LAN_STREAM,LAN_CLOSE,
    LAN_DONE,LAN_STATION,LAN_REPORT,LAN_UP_END};
#include "core_load.h"
#ifdef SUNSTONE_RADIO_CEILING
#include "aic8800_ceiling.h"
/* The driver-level measurement (aic8800_ceiling.h), which replaces the local exchange's phases in this build. */
static struct aic8800_ceiling ceiling;
static uint32_t ceiling_answers; /* the station statistics answers already kept */
#endif
#ifdef SUNSTONE_RADIO_PROFILE
struct a733_radio_profile a733_radio_profile;
/* The profile of the upload phase, carried in the record's host timeout section in place of a timeout that did not
 * occur: the bytes "SSPROFL1" at offset 40, where the timeout keeps the transport's deadline, and each region as 5 bytes, its
 * ticks divided by 16 in the low 22 bits and its count in the high 18 (both saturating), from offset 0 and then 48. */
static void profile_report(struct a733_radio_report *report)
{
    if(report->has_host_timeout)return;
    uint8_t *b=(uint8_t *)&report->host_timeout;
    _Static_assert(sizeof(report->host_timeout)==80u,"profile layout");
    for(unsigned i=0;i<80u;++i)b[i]=0;
    for(unsigned i=0;i<8u;++i)b[40u+i]=(uint8_t)"SSPROFL1"[i];
    for(unsigned i=0;i<A733_PROFILE_REGIONS&&i<14u;++i){
        const uint64_t ticks=a733_radio_profile.ticks[i]/16u,count=a733_radio_profile.count[i];
        const uint64_t v=(ticks<(1u<<22)?ticks:(1u<<22)-1u)|(count<(1u<<18)?count:(1u<<18)-1u)<<22;
        uint8_t *at=b+(i<8u?i*5u:48u+(i-8u)*5u);
        for(unsigned j=0;j<5u;++j)at[j]=(uint8_t)(v>>(8u*j));
    }
    report->has_host_timeout=1;
}
#endif
/* The local exchange's phases (struct a733_radio_phases), timed by the owner from the client's lan_phase. */
static void phase_counts(const struct board_radio *r,uint64_t c[12])
{
    const struct aic8800_sdio_transport *t=&r->station.transport;
    const struct aic8800_netdev *n=&r->station.netdev;
    c[0]=aic8800_netdev_sent(n);c[1]=n->rx_frames;c[2]=n->tx_refused;
    c[3]=t->flow.holds_reserve;c[4]=t->flow.holds_cap;
    for(unsigned i=0;i<4u;++i)c[5+i]=r->profile[i];
    c[9]=0; /* unused (struct a733_radio_phase) */c[10]=r->station.net_us;c[11]=r->station.data.transfers;
}
/* Writes the phase being timed as it stands at now. */
static void phase_close(struct board_radio *r,uint64_t now)
{
    if(r->phase_seen-1u>=4u)return;
#define u32(v) ((v)>UINT32_MAX?UINT32_MAX:(uint32_t)(v))
    uint64_t c[12];phase_counts(r,c);
    struct a733_radio_phase *p=&r->phases.phase[r->phase_seen-1u];
    p->us_window=u32(now-r->phase_at);
    for(unsigned i=0;i<4u;++i)p->us_wait[i]=u32(r->phase_wait[i]);
    p->sent=u32(c[0]-r->phase_base[0]);p->received=u32(c[1]-r->phase_base[1]);p->refused=u32(c[2]-r->phase_base[2]);
    p->holds_reserve=u32(c[3]-r->phase_base[3]);p->holds_cap=u32(c[4]-r->phase_base[4]);
    p->passes=u32(c[5]-r->phase_base[5]);p->station_polls=u32(c[6]-r->phase_base[6]);
    p->us_poll=u32(c[7]-r->phase_base[7]);p->us_station=u32(c[8]-r->phase_base[8]);
    p->unused=0;p->us_net=u32(c[10]-r->phase_base[10]);
    p->transfers=u32(c[11]-r->phase_base[11]);
#undef u32
}
/* Core 0's load over the phase that ends, into the timeline's list (include/core_load.h), when the image keeps it: the
 * weak references are null in an image without apps/os/core_load.c. */
extern void core_load_take(struct core_load_cursor *, struct core_load_report *) __attribute__((weak));
static void load_follow(struct board_radio *r,unsigned ended)
{
    if(!core_load_take||!r->timeline||!r->timeline->started)return;
    static struct core_load_report load;
    static struct core_load_cursor cursor;
    core_load_take(&cursor,&load);
    struct radio_timeline *t=r->timeline;
    radio_timeline_list(t,RADIO_TL_LOAD_SPAN,ended,0,load.span_us);
    for(unsigned i=0;i<load.tasks;++i){
        const unsigned index=load.task[i].index;
        if(load.task[i].first)for(unsigned h=0;h<2u;++h){
            const char *n=load.task[i].name+6u*h;uint32_t word;memcpy(&word,n,4);
            radio_timeline_list(t,RADIO_TL_LOAD_NAME,index|h<<7,(unsigned)(uint8_t)n[4]|(unsigned)(uint8_t)n[5]<<8,word);
        }
        radio_timeline_list(t,RADIO_TL_LOAD_TASK,index,ended,load.task[i].us);
    }
    for(unsigned i=0;i<load.irqs;++i){
        const unsigned id=load.irq[i].id<65535u?load.irq[i].id:65535u;
        radio_timeline_list(t,RADIO_TL_LOAD_IRQ,ended,id,load.irq[i].us);
        radio_timeline_list(t,RADIO_TL_LOAD_IRQS,ended,id,load.irq[i].count);
    }
    const struct aic8800_netdev *d=&r->station.netdev;const struct reorder *o=&d->reorder;
    const struct aic8800_tcp_trace *tcp=&d->tcp;
    /* The exchange connection's pacing waits since it opened (struct stcp_info), 0 with no connection. */
    uint64_t pacing_waits=0;
    {struct stcp_conn *c=r->net_socket?net_sock_tcp(r->net_socket):NULL;if(c){struct stcp_info i;stcp_info(c,&i);pacing_waits=i.pacing_waits;}}
    /* The reordering counts, in this order (tools/radio_result.py reads them by index). */
    const uint64_t reorder_counts[]={o->held_frames,o->late_frames,o->duplicates,o->delivered_duplicates,o->skipped_gaps,
        o->expired_holds,o->flushes,o->filled_gaps,o->fill_wait_us,o->fill_wait_max_us,o->dropped_no_memory,d->rx_frames,
        d->rx_subframes,o->overflows};
    for(unsigned k=0;k<sizeof(reorder_counts)/sizeof(reorder_counts[0]);++k)
        radio_timeline_list(t,RADIO_TL_REORDER_COUNT,k,ended,reorder_counts[k]>UINT32_MAX?UINT32_MAX:(uint32_t)reorder_counts[k]);
    for(unsigned k=0;k<AIC8800_TCP_COUNTS;++k)radio_timeline_list(t,RADIO_TL_TCP_COUNT,k,ended,tcp->count[k]);
#ifdef SUNSTONE_RADIO_PROFILE
    /* The profile so far, each region's microseconds (a its index) and count (a its index plus 128). */
    for(unsigned k=0;k<A733_PROFILE_REGIONS;++k){
        const uint64_t us=a733_radio_profile.ticks[k]/24u;
        radio_timeline_list(t,RADIO_TL_PROFILE,k,ended,us>UINT32_MAX?UINT32_MAX:(uint32_t)us);
        radio_timeline_list(t,RADIO_TL_PROFILE,k|128u,ended,a733_radio_profile.count[k]);
    }
    /* Firmware advances on the station's microsecond clock. */
    const struct aic8800_firmware *f=&r->station.firmware;
    const uint64_t write_us=f->table_elapsed-f->verify_elapsed;
    radio_timeline_list(t,RADIO_TL_PROFILE,A733_PROFILE_TABLE_WRITE_US,ended,
        write_us>UINT32_MAX?UINT32_MAX:(uint32_t)write_us);
    radio_timeline_list(t,RADIO_TL_PROFILE,A733_PROFILE_TABLE_READBACK_US,ended,
        f->verify_elapsed>UINT32_MAX?UINT32_MAX:(uint32_t)f->verify_elapsed);
    radio_timeline_list(t,RADIO_TL_PROFILE,A733_PROFILE_TABLE_VERIFIED_WORDS,ended,f->table_verified);
#endif
    radio_timeline_list(t,RADIO_TL_TCP_COUNT,AIC8800_TCP_COUNTS,ended,pacing_waits>UINT32_MAX?UINT32_MAX:(uint32_t)pacing_waits);
    struct radio_timeline_passes *p=&t->passes[ended<5u?ended:0u];
    for(unsigned k=0;k<RADIO_PASS_KINDS;++k){
        radio_timeline_list(t,RADIO_TL_LOAD_PASS,ended,k,(uint32_t)p->us[k]);
        radio_timeline_list(t,RADIO_TL_LOAD_PASSES,ended,k,p->n[k]);
    }
    *p=(struct radio_timeline_passes){0};
    radio_timeline_irq_run_list(t,ended);
}
#ifdef SUNSTONE_NET_TCP_TRACE
/* A diagnostic build's record of the exchange connection's TCP at the end of each of the four phases, in the host
 * timeout section in place of a timeout that did not occur: the bytes "SSTCPTR1" at offset 40, and for the two upload
 * phases 16 bytes at offset 0 and 16, little-endian and saturating: cwnd and ssthresh in segments, smoothed and minimum round
 * trip in units of 100 us, retransmitted segments (16 bits), timeouts and loss probes (8 bits each), fast recoveries
 * and recoveries undone (16 bits), all counted since the connection opened. */
static void tcp_trace(struct board_radio *r,unsigned phase)
{
    struct stcp_conn *c=r->net_socket?net_sock_tcp(r->net_socket):NULL;
    if(!c||phase-1u>=4u)return;
    struct stcp_info i;stcp_info(c,&i);
    uint8_t *b=(uint8_t *)&r->report.host_timeout;
    if(!r->report.has_host_timeout){for(unsigned k=0;k<80u;++k)b[k]=0;for(unsigned k=0;k<8u;++k)b[40u+k]=(uint8_t)"SSTCPTR1"[k];}
    r->report.has_host_timeout=1;
    /* Receive reordering at the phase's end: gaps given up after the hold, since the connection opened, and the
     * longest a filled gap waited in the phase, in 100 us, as 16-bit values at offset 32, 36, 58 or 74; at 62, the
     * agreements ended by an unmarked frame. */
    struct reorder *ro=&r->station.netdev.reorder;
    static const uint8_t reorder_at[4]={32,36,58,74};
    const uint64_t ro_v[3]={ro->expired_holds,ro->fill_wait_max_us/100u,ro->flushes};
    for(unsigned k=0;k<3u;++k){
        uint8_t *o=k<2u?b+reorder_at[phase-1u]+2u*k:b+62u;const uint64_t x=ro_v[k]<0xffffu?ro_v[k]:0xffffu;
        o[0]=(uint8_t)x;o[1]=(uint8_t)(x>>8);
    }
    ro->fill_wait_max_us=0;
    if(phase>2u)return;
    uint8_t *at=b+(phase-1u)*16u;
    const uint64_t mss=i.mss?i.mss:1448u;
    const uint64_t v[9]={i.cwnd/mss,i.ssthresh/mss,i.srtt_us/100u,i.min_rtt_us/100u,i.retransmits,i.rto_events,
        i.tlp_probes,i.fast_recoveries,i.undone};
    static const uint8_t width[9]={2,2,2,2,2,1,1,2,2};
    for(unsigned k=0;k<9u;++k){
        const uint64_t top=width[k]==2u?0xffffu:0xffu,x=v[k]<top?v[k]:top;
        *at++=(uint8_t)x;if(width[k]==2u)*at++=(uint8_t)(x>>8);
    }
    /* The samples of the phase (tcp_sample): their count, and the mean and largest bytes in flight and bytes written by
     * the client but not yet sent, in KiB, as 16-bit values at offset 48 + 16 (phase - 1). */
    struct tcp_samples *m=&r->tcp_samples[phase-1u];
    const uint64_t w[5]={m->n,m->n?m->flight/m->n/1024u:0u,m->flight_max/1024u,m->n?m->unsent/m->n/1024u:0u,
        m->unsent_max/1024u};
    at=b+48u+(phase-1u)*16u;
    for(unsigned k=0;k<5u;++k){const uint64_t x=w[k]<0xffffu?w[k]:0xffffu;*at++=(uint8_t)x;*at++=(uint8_t)(x>>8);}
}
/* Each owner wait in an upload phase samples the exchange connection: bytes in flight, and bytes in the TX ring not yet
 * sent. */
void radio_bench_tcp_sample(struct board_radio *r)
{
    const unsigned phase=r->phase_seen;
    struct stcp_conn *c=r->net_socket?net_sock_tcp(r->net_socket):NULL;
    if(!c||phase-1u>=2u)return;
    struct stcp_info i;stcp_info(c,&i);
    const uint64_t used=stcp_tx_used(c),unsent=used>i.in_flight?used-i.in_flight:0u;
    struct tcp_samples *m=&r->tcp_samples[phase-1u];
    ++m->n;m->flight+=i.in_flight;m->unsent+=unsent;
    if(i.in_flight>m->flight_max)m->flight_max=i.in_flight;
    if(unsent>m->unsent_max)m->unsent_max=unsent;
}
#endif
#ifndef SUNSTONE_RADIO_CEILING
/* The download phase every 100 ms, into the timeline's list (RADIO_TL_SAMPLE), so a change in the rate can be set
 * beside the air, the acknowledgements and the round trip. Measures 0 to 15 are the TCP tracker's interval
 * (aic8800_tcp_trace.h enum aic8800_tcp_sample), then over the interval: 16 unicast data MPDUs, 17 their A-MPDUs,
 * 18 those resent (Retry bit), 19 the sum of their PHY rates in Mbit/s, 20 the sum of their RSSI in dBm (as int32),
 * 21 frames delivered to the stack, 22 MPDUs reordering held, 23 frames on the bus, 24 transfer confirmations,
 * 29 flow-control readings that held a frame at the frame cap, 30 at the reserve, 31 CMD53 reads, 32 their blocks,
 * 33 the owner's wait from the radio's interrupt to running (us), 34 the owner's wakes by the interrupt, 35 its waits
 * on the card (us), 36 its waits with nothing queued (us); from the transport's interval (aic8800_sdio_transport.h
 * sample): 37 flow-control readings, 38 their minimum, 39 their median, 40 their sum, 41 receive status reads,
 * 42 those that found records, 43 the blocks found, 44 the most found at once; 45 the most host frames in the chip
 * (on the bus, not confirmed) and 46 at the sample; 47 transfers written; transfer confirmations by status
 * (aic8800_data.h): 48 acknowledged, 49 not acknowledged after the chip's retries, 50 not sent, 51 sent as a singleton,
 * 52 their A-MPDU sizes summed; the firmware's statistics for the access point's station, asked every 100 ms
 * (station_poll): 53 the answers so far, and the last one's 54 transmit rate (hal_desc.h union rwnx_rate_ctrl_info)
 * and 55 failed transmissions; at the first sample (ms 0), the channel-access words by hardware queue (aic8800_wifi.h):
 * 56 to 59 as the access point advertised them (60 1 if it did) and 61 to 64 as the firmware reported them, and 65
 * the firmware's feature bits (MM_VERSION_CFM features, lmac_msg.h enum mm_features); and at
 * the sample: 25 the last MPDU's format and bandwidth byte,
 * 26 its MCS byte, 27 the body bytes received, 28 the interval in microseconds. */
static void sample_follow(struct board_radio *r,uint64_t now)
{
    if(!r->timeline||r->phase_seen!=3u){r->sample_at=0;return;}
    struct aic8800_netdev *n=&r->station.netdev;const struct aic8800_data *d=r->station.transport.data;
    if(!n->initialized||!d)return;
    struct aic8800_sdio_transport *tr=&r->station.transport;
    const uint64_t v[23]={d->rx_mpdus,d->rx_ampdus,d->rx_retries,d->rx_rate_sum,(uint64_t)d->rx_rssi_sum,n->rx_frames,
        n->reorder.held_frames,aic8800_netdev_sent(n),d->confirmations,tr->flow.holds_cap,tr->flow.holds_reserve,
        r->platform.host.counts.reads,r->platform.host.counts.read_blocks,r->waits.sched,r->waits.irq_wakes,
        r->waits.card,r->waits.idle,d->transfers,d->confirm_acked,d->confirm_unacked,d->confirm_unsent,
        d->confirm_singles,d->confirm_ampdu_sum};
    if(!r->sample_at||now-r->sample_at>=100000u){
        if(r->sample_at){
            struct radio_timeline *t=r->timeline;const unsigned ms=(unsigned)((now-r->sample_origin)/1000u);
            for(unsigned k=0;k<AIC8800_TCPS_COUNT;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,k,ms,n->tcp.sample[k]);
            for(unsigned k=0;k<9u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,16u+k,ms,(uint32_t)(v[k]-r->sample_last[k]));
            for(unsigned k=9;k<17u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,20u+k,ms,(uint32_t)(v[k]-r->sample_last[k]));
            for(unsigned k=17;k<23u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,30u+k,ms,(uint32_t)(v[k]-r->sample_last[k]));
            const struct aic8800_wifi *w=&r->station.wifi;
            radio_timeline_list(t,RADIO_TL_SAMPLE,53,ms,w->answers);
            if(w->answers){const unsigned at=(w->answers-1u)%AIC8800_WIFI_ANSWERS;
                radio_timeline_list(t,RADIO_TL_SAMPLE,54,ms,w->answer[at].rate);
                radio_timeline_list(t,RADIO_TL_SAMPLE,55,ms,w->answer[at].failed);}
            const struct aic8800_transport_sample *c=&tr->sample;
            unsigned median=0;
            for(uint32_t seen=0;median<128u;++median)if((seen+=c->credit_hist[median])*2u>c->credit_reads)break;
            const uint32_t transport[8]={c->credit_reads,c->credit_min,median,c->credit_sum,c->status_reads,c->status_found,
                c->status_blocks,c->status_blocks_max};
            for(unsigned k=0;k<8u;++k)radio_timeline_list(t,RADIO_TL_SAMPLE,37u+k,ms,transport[k]);
            const struct aic8800_data *dd=d;
            radio_timeline_list(t,RADIO_TL_SAMPLE,45,ms,n->in_chip_max);
            radio_timeline_list(t,RADIO_TL_SAMPLE,46,ms,(uint32_t)(dd->frames_sent-n->sent_base+dd->frames_expired-
                n->expired_base-n->confirmed_frames));
            radio_timeline_list(t,RADIO_TL_SAMPLE,25,ms,d->rx_vector);
            radio_timeline_list(t,RADIO_TL_SAMPLE,26,ms,d->rx_mcs);
            radio_timeline_list(t,RADIO_TL_SAMPLE,27,ms,(uint32_t)r->data.body_bytes);
            radio_timeline_list(t,RADIO_TL_SAMPLE,28,ms,(uint32_t)(now-r->sample_at));
        }else{
            r->sample_origin=now;const struct aic8800_wifi *w=&r->station.wifi;
            for(unsigned k=0;k<4u;++k){radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,56u+k,0,w->ap_edca[k]);
                radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,61u+k,0,w->reported_edca[k]);}
            radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,60,0,w->ap_edca_found);
            radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,65,0,w->version[5]);
        }
        r->sample_at=now;
        for(unsigned k=0;k<23u;++k)r->sample_last[k]=v[k];
        for(unsigned k=0;k<AIC8800_TCPS_COUNT;++k)n->tcp.sample[k]=0;
        memset(&tr->sample,0,sizeof(tr->sample));n->in_chip_max=0;
    }
}
#endif
#ifdef SUNSTONE_RADIO_CEILING
/* The driver-level measurement's receive phase every 100 ms, into the timeline's list (RADIO_TL_SAMPLE), with the
 * download's measure numbers where they mean the same: over the interval, 16 unicast data MPDUs, 17 their A-MPDUs,
 * 18 those resent (Retry bit), 20 the sum of their RSSI in dBm (as int32), 31 CMD53 reads and 32 their blocks, 66 the
 * peer's datagrams counted (aic8800_ceiling.h head.rx), 67 frames the board put on the bus; at the sample, 25 the last
 * MPDU's format and bandwidth byte, 26 its MCS byte and 28 the interval in microseconds. */
static void ceiling_sample(struct board_radio *r,uint64_t now)
{
    const struct aic8800_data *d=r->station.transport.data;
    if(!r->timeline||!d||atomic_load_explicit(&ceiling.mode,memory_order_acquire)!=CEILING_RX){r->sample_at=0;return;}
    const uint64_t v[10]={d->rx_mpdus,d->rx_ampdus,d->rx_retries,(uint64_t)d->rx_rssi_sum,r->platform.host.counts.reads,
        r->platform.host.counts.read_blocks,ceiling.head.rx,d->frames_sent,d->confirmations,d->confirm_acked};
    static const uint8_t measure[10]={16,17,18,20,31,32,66,67,24,48};
    if(r->sample_at&&now-r->sample_at<100000u)return;
    if(r->sample_at){
        const unsigned ms=(unsigned)((now-r->sample_origin)/1000u);
        for(unsigned k=0;k<10u;++k)radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,measure[k],ms,(uint32_t)(v[k]-r->sample_last[k]));
        radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,25,ms,d->rx_vector);
        radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,26,ms,d->rx_mcs);
        radio_timeline_list(r->timeline,RADIO_TL_SAMPLE,28,ms,(uint32_t)(now-r->sample_at));
    }else r->sample_origin=now;
    r->sample_at=now;
    for(unsigned k=0;k<10u;++k)r->sample_last[k]=v[k];
}
#endif
static void phase_follow(struct board_radio *r,uint64_t now)
{
    const unsigned phase=atomic_load_explicit(&r->lan_phase,memory_order_acquire);
    if(phase==r->phase_seen)return;
    load_follow(r,r->phase_seen-1u<4u?r->phase_seen:0u);
    radio_timeline_log(r->timeline,RADIO_TL_PHASE,phase,0);
    phase_close(r,now);
#ifdef SUNSTONE_NET_TCP_TRACE
    tcp_trace(r,r->phase_seen); /* the phase that ends */
#endif
    r->phase_seen=phase;
#ifdef SUNSTONE_RADIO_PROFILE
    a733_radio_profile.on=phase==2u||phase==3u; /* an upload or the download */
#endif
    if(phase-1u>=4u)return;
    r->has_phases=1;r->phase_at=now;phase_counts(r,r->phase_base);
    for(unsigned i=0;i<4u;++i)r->phase_wait[i]=0;
}
/* The data stage's time split opens when the owner first sees the client open its window (the HTTP exchange's start, or
 * the local exchange's download) and closes when it sees the window closed or the exchange ended. The owner measures it in
 * board_radio_owner_wait. */
static void timing_window(struct board_radio *r,int done)
{
#define saturate(v) ((v)>UINT32_MAX?UINT32_MAX:(uint32_t)(v))
    const uint64_t now=sunstone_deadline_now_us();
    if(!r->timing_state){r->timing_at=now;r->waits_at=r->waits;r->counts_at=r->platform.host.counts;r->timing_state=1;}
    if(!done||r->timing_state!=1)return;
    const struct sunxi_sdio_counts *c=&r->platform.host.counts,*c0=&r->counts_at;
    const struct board_radio_waits *w=&r->waits,*w0=&r->waits_at;
    r->timing=(struct a733_radio_timing){
        .us_window=saturate(now-r->timing_at),.us_copy=saturate(c->copy-c0->copy),.words=saturate(c->words-c0->words),
        .polls=saturate(c->polls-c0->polls),.cap_ends=saturate(c->cap_ends-c0->cap_ends),
        .empty_ends=saturate(c->empty_ends-c0->empty_ends),.reads=saturate(c->reads-c0->reads),
        .read_blocks=saturate(c->read_blocks-c0->read_blocks),.us_card=saturate(w->card-w0->card),
        .us_idle=saturate(w->idle-w0->idle),.us_sched=saturate(w->sched-w0->sched),.us_other=saturate(w->other-w0->other),
        .irq_wakes=saturate(w->irq_wakes-w0->irq_wakes),.other_wakes=saturate(w->other_wakes-w0->other_wakes),
        .budget_ends=saturate(w->budget_ends-w0->budget_ends)};
    r->timing_state=2;
#undef saturate
}
/* The local exchange's two uploads (config.lan): the first runs with the transport's reference flow control, the second
 * with its current one. After each, the client asks (station_wanted) and the owner sends MM_GET_STA_INFO_REQ through the
 * Wi-Fi worker; the answer goes to the client (station_done) and, after the first, the transport changes to its current
 * flow control with its stall probe ready to run again. A request refused while the worker is busy is tried at the next pass.
 *
 * From the first upload to the exchange's end the owner asks for the station's statistics every STATION_US, kept in the
 * Wi-Fi worker's answers. */
#define LAN_UPLOADS BOARD_RADIO_LAN_UPLOADS /* the local exchange's uploads: reference flow control, then current */
#define STATION_US 1000000u
/* Ask the firmware for the station's statistics through the Wi-Fi worker; 1 if sent. */
int radio_bench_station_ask(struct board_radio *r)
{
    struct aic8800_sdio_transport *t=&r->station.transport;struct aic8800_wifi *w=&r->station.wifi;
    /* The transport's clock, which the worker's deadlines use. */
    const uint64_t now=t->card?t->card->host->last_now:0u;uint64_t until=0;
    if(t->wifi!=w||!now||!a733_deadline_after(now,w->confirm_ticks,&until))return 0;
    if(until>t->deadline)until=t->deadline;
    return aic8800_wifi_probe(w,t,now,until);
}
static void station_poll(struct board_radio *r)
{
    struct aic8800_sdio_transport *t=&r->station.transport;struct aic8800_wifi *w=&r->station.wifi;
    if(!r->flow_set){r->flow_set=1;t->flow_reference=r->config.lan?1u:0u;}
    const int idle=w->state==AIC8800_WIFI_READY&&!w->probing;
    if(r->station_asking&&idle)r->station_asking=0;
    const unsigned wanted=atomic_load_explicit(&r->station_wanted,memory_order_acquire);
    if(wanted&&wanted<=LAN_UPLOADS&&atomic_load_explicit(&r->station_done,memory_order_relaxed)<wanted){
        const unsigned i=wanted-1u,k=r->station_index[i];
        if(k&&!r->station_asking){
            if(w->answers>=k&&w->answers-k<AIC8800_WIFI_ANSWERS){
                const unsigned at=(k-1u)%AIC8800_WIFI_ANSWERS;r->station_rate[i]=w->answer[at].rate;r->station_failed[i]=w->answer[at].failed;}
            if(wanted==1u){t->flow_reference=0;t->probe.stage=0;t->flow.hold_since=0;}
            atomic_store_explicit(&r->station_done,wanted,memory_order_release);
        }else if(!k&&!r->station_asking){
            const uint32_t next=w->answers+1u;
            if(radio_bench_station_ask(r)){r->station_asking=1;r->station_index[i]=(uint8_t)(next<255u?next:255u);}
            /* Busy with another command: the next pass asks again. Otherwise (no station link, say)
             * there is nothing to ask, and the exchange goes on with an empty report. */
            else if(!(w->initialized&&w->owner==t&&w->state!=AIC8800_WIFI_READY)){
                if(wanted==1u){t->flow_reference=0;t->probe.stage=0;t->flow.hold_since=0;}
                atomic_store_explicit(&r->station_done,wanted,memory_order_release);
            }
        }
    }
#ifndef SUNSTONE_RADIO_CEILING
    /* The download's 100 ms samples (sample_follow) list the station's statistics: ask for them as often. */
    if(r->timeline&&r->phase_seen==3u&&!r->station_asking&&!atomic_load_explicit(&r->data_done,memory_order_acquire)){
        const uint64_t us=sunstone_deadline_now_us();
        if(us-r->station_sampled>=100000u&&radio_bench_station_ask(r)){r->station_asking=2;r->station_sampled=us;}
    }
#endif
#ifdef SUNSTONE_RADIO_CEILING
    /* The measurement keeps every answer with its time, and samples from the resolve to the exchange's end. */
    for(;ceiling_answers<w->answers;++ceiling_answers)
        if(w->answers-ceiling_answers<=AIC8800_WIFI_ANSWERS){
            const unsigned at=ceiling_answers%AIC8800_WIFI_ANSWERS;
            aic8800_ceiling_station(&ceiling,w->answer[at].rate,w->answer[at].failed);
        }
#define SAMPLING 1
#define SAMPLE_US CEILING_STATION_US
#else
#define SAMPLING atomic_load_explicit(&r->sampling,memory_order_acquire)
#define SAMPLE_US STATION_US
#endif
    if(!SAMPLING||atomic_load_explicit(&r->data_done,memory_order_acquire)){
        r->sample_due=0;return;}
    const uint64_t us=sunstone_deadline_now_us();
    if(!r->sample_due)r->sample_due=us;
    if(us>=r->sample_due){
        if(!r->station_asking&&radio_bench_station_ask(r))r->station_asking=2;
        r->sample_due=us+SAMPLE_US;
    }
#undef SAMPLING
#undef SAMPLE_US
}
/* The client's exchanges, which need the network task. */
static uint32_t elapsed_us(uint64_t from,uint64_t to){return to<=from?0u:to-from>UINT32_MAX?UINT32_MAX:(uint32_t)(to-from);}
/* The data stage's exchange has ended: the peer's address is erased and the owner is woken. */
static void data_finish(struct board_radio *r)
{
    volatile uint8_t *peer=r->data_peer,*local=r->lan_peer;for(unsigned i=0;i<4;++i)peer[i]=local[i]=0;
    {volatile uint8_t *asked=r->net_q.address;for(unsigned i=0;i<4;++i)asked[i]=0;*(volatile uint32_t *)&r->net_addr=0;}
    r->data.step=6;atomic_store_explicit(&r->data_window,2,memory_order_release);
    atomic_store_explicit(&r->lan_phase,5,memory_order_release); /* the phases end */
    atomic_store_explicit(&r->data_done,1,memory_order_release);
    xTaskNotifyGive(r->events.owner); /* wakes the owner */
}
/* Response bytes: the header through its blank line, whose first line must be "HTTP/1.x 200", then the body, counted. */
static void data_received(struct board_radio *r,const uint8_t *p,unsigned n,uint64_t now)
{
    struct a733_radio_data *d=&r->data;
    if(!d->receives++){d->us_first=elapsed_us(r->data_at,now);r->data_first=now;r->data_sample_ms=0;}
    unsigned i=0;
    for(;i<n&&r->data_match<4;++i){
        if(d->header_bytes<sizeof(r->data_head))r->data_head[d->header_bytes]=p[i];
        ++d->header_bytes;
        r->data_match=p[i]=="\r\n\r\n"[r->data_match]?r->data_match+1u:p[i]=='\r'?1u:0u;
        if(r->data_match<4)continue;
        const uint8_t *h=r->data_head;
        if(d->header_bytes<sizeof(r->data_head)||memcmp(h,"HTTP/1.",7)||h[8]!=' '||h[9]<'0'||h[9]>'9'||h[10]<'0'||
           h[10]>'9'||h[11]<'0'||h[11]>'9'){d->flags|=A733_RADIO_DATA_MALFORMED;break;}
        d->status=(uint16_t)((h[9]-'0')*100+(h[10]-'0')*10+(h[11]-'0'));
        if(d->status!=200){d->flags|=A733_RADIO_DATA_STATUS;break;}
    }
    if(d->flags&(A733_RADIO_DATA_MALFORMED|A733_RADIO_DATA_STATUS)){r->data_step=5;return;}
    if(n-i>r->config.data_body_bytes-d->body_bytes){d->flags|=A733_RADIO_DATA_EXCESS;r->data_step=5;return;}
    d->body_bytes+=n-i;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    /* Once 64 KiB has arrived on the first transfer, trigger a self-caused firmware disconnect
     * so the board exercises link teardown, key removal, reassociation, fresh DHCP/DNS and a second transfer. */
    if(!r->reassoc_done&&r->data_match==4&&d->body_bytes>=65536u&&
        !atomic_load_explicit(&r->reassoc_trigger,memory_order_relaxed)){
        atomic_store_explicit(&r->reassoc_trigger,1u,memory_order_release);
        xTaskNotifyGive(r->events.owner);
    }
#endif
    /* The body received by each 100 ms from the first byte, for the rate after the sender's start. */
    const uint32_t ms=elapsed_us(r->data_first,now)/1000u;
    if(r->timeline&&ms>=r->data_sample_ms){
        radio_timeline_list(r->timeline,RADIO_TL_DATA_BYTES,0,ms,d->body_bytes);r->data_sample_ms=ms-ms%100u+100u;}
    if(r->data_match==4&&d->body_bytes==r->config.data_body_bytes){d->us_body=elapsed_us(r->data_first,now);r->data_step=5;
        if(r->timeline)radio_timeline_list(r->timeline,RADIO_TL_DATA_BYTES,1,ms,d->body_bytes);}
}
/* One reply of the exchange. A failed reply ends it, through the close when a socket is open. */
static void data_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now)
{
    struct a733_radio_data *d=&r->data;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    if(!r->reassoc_done&&atomic_load_explicit(&r->reassoc_trigger,memory_order_acquire)==2u&&
        reply->ticket==r->client_ticket&&reply->result==SUNSTONE_NET_LINK_LOST){
        r->reassoc_done=1;r->data_step=r->data_handle?5u:7u;return;
    }
    if(r->data_step==7){
        if(reply->ticket!=r->client_ticket||reply->result!=SUNSTONE_NET_OK){
            if(reply->result==SUNSTONE_NET_LINK_LOST)return; /* still recovering */
            if(!d->result){d->result=reply->ticket!=r->client_ticket?0xffu:(uint8_t)(reply->result+1u);d->stack_result=reply->stack_result;}
            r->data_step=6u;return;
        }
        memcpy(r->data_peer,reply->address,4);
        r->data_at=r->recover_started_us;r->data_step=1u;return;
    }
#endif
    if(reply->ticket!=r->client_ticket||reply->result!=SUNSTONE_NET_OK){
        if(!d->result){d->result=reply->ticket!=r->client_ticket?0xffu:(uint8_t)(reply->result+1u);d->stack_result=reply->stack_result;}
        if(r->data_step==5)r->data_handle=0; /* a failed close ends the exchange */
        r->data_step=r->data_handle?5u:6u;return;
    }
    switch(r->data_step){
    case 1:r->data_handle=reply->handle;r->data_step=2;break;
    case 2:d->us_connect=elapsed_us(r->data_at,now);r->data_step=3;break;
    case 3:{unsigned left=r->config.data_request_bytes-r->data_sent;
        r->data_sent+=reply->stack_result>0&&(unsigned)reply->stack_result<left?(unsigned)reply->stack_result:left;
        /* The response is the download phase (3), timed and loaded by the owner as the local exchange's is. */
        if(r->data_sent==r->config.data_request_bytes){r->data_step=4;atomic_store_explicit(&r->lan_phase,3,memory_order_release);}
        break;}
    case 4:data_received(r,reply->payload,reply->bytes<=SUNSTONE_NET_BYTES?reply->bytes:SUNSTONE_NET_BYTES,now);break;
    default:
        r->data_handle=0;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
        if(r->reassoc_done==1){
            r->reassoc_done=2;r->data_sent=0;r->data_match=0;d->header_bytes=0;d->body_bytes=0;d->receives=0;
            r->data_sample_ms=0;
            atomic_store_explicit(&r->lan_phase,0,memory_order_release);
            r->data_step=7u;break;
        }
#endif
        r->data_step=6;
        if(!d->result&&!(d->flags&(uint16_t)~(A733_RADIO_DATA_ASKED|A733_RADIO_DATA_HEARD))&&r->data_match==4&&
           d->body_bytes==r->config.data_body_bytes)d->flags|=A733_RADIO_DATA_COMPLETE;
        break;
    }
}
/* The next request of the exchange, each bounded by the client's end: the traffic's end (traffic_bound) less the
 * close's and the fence's bounds. A bound passed before a request closes the socket or ends the exchange. */
static void data_submit(struct board_radio *r)
{
    uint64_t end=traffic_bound(r)-DATA_CLOSE_BOUND_US-ADDRESS_FENCE_BOUND_US,now;
    if(!a733_counter_clock_now(&r->config.shared->counter,&now))now=end;
    if(r->data_step<5&&now>=end){r->data.flags|=A733_RADIO_DATA_DEADLINE;r->data_step=r->data_handle?5u:6u;}
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    if(r->data_step==7){
        if(now>=end){r->data.flags|=A733_RADIO_DATA_DEADLINE;r->data_step=6u;}
        else if(r->recover||!r->recover_count||!r->recover_restored_us){r->lan_until=now+50000u;return;}
        else{
            r->lan_until=0;
            const uint64_t tick_us=1000000u/configTICK_RATE_HZ;
            struct sunstone_net_request q={.operation=SUNSTONE_NET_RESOLVE,
                .timeout=(TickType_t)((end-now)/tick_us?(end-now)/tick_us:1u),
                .bytes=(uint16_t)r->config.resolve_bytes};
            memcpy(q.payload,r->config.resolve_name,r->config.resolve_bytes);
            uint64_t ticket;int submitted=task_submit(r,&q,&ticket);
            r->client_retry=!submitted;
            if(submitted){r->client_ticket=ticket;r->client_pending=1;}
            return;
        }
    }
#endif
    if(r->data_step>=6){data_finish(r);return;}
    const uint64_t tick_us=1000000u/configTICK_RATE_HZ;
    struct sunstone_net_request q={.handle=r->data_handle,.port=DATA_PORT,
        .timeout=(TickType_t)(r->data_step==5?DATA_CLOSE_BOUND_US/tick_us:(end-now)/tick_us?(end-now)/tick_us:1u)};
    switch(r->data_step){
    case 1:q.operation=SUNSTONE_NET_OPEN_TCP;q.port=0;break;
    case 2:q.operation=SUNSTONE_NET_CONNECT;memcpy(q.address,r->data_peer,4);break;
    case 3:q.operation=SUNSTONE_NET_SEND;q.bytes=(uint16_t)(r->config.data_request_bytes-r->data_sent);
        memcpy(q.payload,r->config.data_request+r->data_sent,q.bytes);break;
    case 4:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=SUNSTONE_NET_BYTES;break;
    default:q.operation=SUNSTONE_NET_CLOSE;break;
    }
    uint64_t ticket;int submitted=task_submit(r,&q,&ticket);
    volatile uint8_t *copy=q.address;for(unsigned i=0;i<4;++i)copy[i]=0;
    r->client_retry=!submitted;
    if(!submitted)return;
    r->client_ticket=ticket;r->client_pending=1;r->data.step=(uint8_t)r->data_step;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    if(!r->reassoc_done&&(r->data_step==2||(r->data_step==3&&!r->data_sent)))r->data_at=now;
#else
    if(r->data_step==2||(r->data_step==3&&!r->data_sent))r->data_at=now;
#endif
}
/* The data stage's measurement peer on the local network (tools/lan_peer.py keeps the same constants). The client asks
 * with a UDP broadcast to LAN_PORT and takes the source of the first exact answer as the peer; the address is erased when
 * the exchange ends and never recorded. With no answer after LAN_ATTEMPTS asks it runs the HTTP exchange instead. With an
 * answer it connects to the peer's LAN_PORT over TCP and runs four phases, which the peer times on its own clock:
 * 1. Idle: the client waits for the peer's go message while the peer measures the idle round trip. The message is
 *    LAN_GO_BYTES: 'G' and the upload's duration in milliseconds, little-endian.
 * 2. Upload: zero bytes, as fast as the stack takes them, for the duration the go message names, then one nonzero
 *    byte. A fixed 4 MiB lasted 0.15 to 1 s, too short for a congestion-controlled sender that lost a segment early to
 *    recover, so its rate depended on whether the first flight met a loss. The peer then sends another go message for
 *    the next upload (BOARD_RADIO_LAN_UPLOADS).
 * 3. Download: the peer sends zero bytes for as long as it chooses, then one nonzero byte; the client answers 'D' after
 *    that byte. A fixed 4 MiB lasted 0.2 to 1.4 s, inside the sender's slow start, so its rate depended on when the
 *    first loss fell (12 to 155 Mbit/s with one transport); a duration set by the peer reaches its steady state. The
 *    record's data section and time split cover this phase, so they compare with the HTTP exchange's.
 * 4. Frames: LAN_FRAMES slots at LAN_FRAME_RATE a second from the stream's origin, a camera's frames. Whenever the stack
 *    has taken the previous frame, the client sends the newest frame whose slot has come; a frame whose slot passed while
 *    another was sending is skipped, as a robot drops a stale image. Each frame is LAN_FRAME_BYTES long and begins with a
 *    16-byte header: "SSFR", its slot, the microseconds from the origin to its first send, and the frames skipped so far.
 * The client then closes the socket, and the peer reads the stream's end. */
#define LAN_PORT 41730u
/* Each ask waits this long for the answer. A peer in power save hears a broadcast only after its access point's next
 * DTIM beacon, 102.4 ms times the DTIM period (commonly 1 to 3), and answers at once. */
#define LAN_ANSWER_US 500000u
#define LAN_ATTEMPTS 4u
/* 'G' and the uploads' duration in milliseconds, 16 bits little-endian; the ceiling build's peer sends 'G' alone. */
#ifdef SUNSTONE_RADIO_CEILING
#define LAN_GO_BYTES 1u
#else
#define LAN_GO_BYTES 3u
#endif
/* 100 kB frames at 30 per second are 24 Mbit/s, a compressed camera stream; 150 slots are 5 s. */
#define LAN_FRAME_BYTES 100000u
#define LAN_FRAMES 150u
#define LAN_FRAME_RATE 30u
/* The ask and the answer each carry the run (config.lan_run, little-endian) after the text, so a board pairs only with
 * the peer started for its own run: two boards run at once, and a peer waits through other runs before its own. */
static const char lan_ask[]="sunstone-lan-peer?",lan_answer[]="sunstone-lan-peer!";
#define LAN_NAMED_BYTES (sizeof(lan_ask)-1u+8u)
/* A build may name the peer (SUNSTONE_LAN_PEER in cmake/sunstone-os-core.cmake) for an access point that drops
 * broadcasts between stations; every second ask then goes to that address. */
#ifdef SUNSTONE_LAN_PEER
static const uint8_t lan_named[4]={SUNSTONE_LAN_PEER};
#endif
#ifdef SUNSTONE_RADIO_CEILING
enum {LAN_CEILING_C=LAN_UP_END+1,LAN_CEILING_TX,LAN_CEILING_X,LAN_CEILING_E,LAN_CEILING_REPORT,LAN_CEILING_K};
/* The ceiling build (aic8800_ceiling.h) runs after the peer's 'G': the client sends 'C' and the owner runs the TX
 * measurement; the client then starts the RX measurement and sends 'X', after which the peer sends UDP until it sends 'E'.
 * The client then sends the report (aic8800_ceiling_report) and closes once the peer answers 'K', since a close discards
 * what the socket has not yet sent. */
#endif
/* After each upload: wait for the owner's station statistics (LAN_STATION), then send them to the peer as LAN_REPORT_BYTES:
 * "SSTA", the rate_info and the failed transmissions, little-endian (tools/lan_peer.py). */
#define LAN_REPORT_BYTES 12u
/* Discovery has ended without a peer: the HTTP exchange runs with the resolved address. */
static void lan_fallback(struct board_radio *r)
{
    r->lan_step=0;r->data_step=1;atomic_store_explicit(&r->data_window,1,memory_order_release);
}
static unsigned lan_taken(const struct sunstone_net_reply *reply,unsigned left)
{return reply->stack_result>0&&(unsigned)reply->stack_result<left?(unsigned)reply->stack_result:left;}
/* One reply of the local exchange. During discovery a failure falls back to the HTTP exchange; after it, a failure ends
 * the exchange through the close when a socket is open. */
static void lan_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now)
{
    struct a733_radio_data *d=&r->data;const unsigned step=r->lan_step;
    const int ok=reply->ticket==r->client_ticket&&reply->result==SUNSTONE_NET_OK;
    if(step<=LAN_CLOSE_UDP){
        const int found=r->lan_peer[0]|r->lan_peer[1]|r->lan_peer[2]|r->lan_peer[3];
        if(step==LAN_CLOSE_UDP){r->lan_handle=0;if(ok&&found){d->flags|=A733_RADIO_DATA_LOCAL;r->lan_step=LAN_OPEN;}
            else lan_fallback(r);return;}
        if(ok&&step==LAN_OPEN_UDP){r->lan_handle=reply->handle;r->lan_step=LAN_ASK;return;}
        if(ok&&step==LAN_ASK){++r->lan_attempts;d->flags|=A733_RADIO_DATA_ASKED;r->lan_step=LAN_ANSWER;return;}
        if(ok&&step==LAN_ANSWER)d->flags|=A733_RADIO_DATA_HEARD;
        if(ok&&step==LAN_ANSWER&&reply->bytes==LAN_NAMED_BYTES&&!memcmp(reply->payload,lan_answer,sizeof(lan_answer)-1u)&&
           !memcmp(reply->payload+sizeof(lan_answer)-1u,&r->config.lan_run,sizeof(r->config.lan_run))&&
           (reply->address[0]|reply->address[1]|reply->address[2]|reply->address[3])){
            memcpy(r->lan_peer,reply->address,4);r->lan_step=LAN_CLOSE_UDP;return;}
        /* No answer in time, or a datagram that is not the answer: ask again while asks remain. */
        if(step==LAN_ANSWER&&reply->ticket==r->client_ticket&&
           (reply->result==SUNSTONE_NET_TIMEOUT||reply->result==SUNSTONE_NET_OK)&&r->lan_attempts<LAN_ATTEMPTS){
            r->lan_step=LAN_ASK;return;}
        if(r->lan_handle)r->lan_step=LAN_CLOSE_UDP;else lan_fallback(r);
        return;
    }
    if(!ok){
        if(!d->result){d->result=reply->ticket!=r->client_ticket?0xffu:(uint8_t)(reply->result+1u);d->stack_result=reply->stack_result;}
        if(step==LAN_CLOSE)r->lan_handle=0; /* a failed close ends the exchange */
        r->lan_step=r->lan_handle?LAN_CLOSE:LAN_DONE;return;
    }
    switch(step){
    case LAN_OPEN:r->lan_handle=reply->handle;r->lan_step=LAN_CONNECT;break;
    case LAN_CONNECT:d->us_connect=elapsed_us(r->lan_at,now);r->lan_bytes=0;r->lan_step=LAN_GO;break;
    case LAN_GO:{
        /* The go message may arrive in parts. */
        const unsigned n=reply->bytes<LAN_GO_BYTES-r->lan_bytes?reply->bytes:LAN_GO_BYTES-r->lan_bytes;
        memcpy(r->lan_go+r->lan_bytes,reply->payload,n);r->lan_bytes+=n;
        if(r->lan_bytes<LAN_GO_BYTES)break;
        r->lan_bytes=0;
        if(r->lan_go[0]!='G'){d->flags|=A733_RADIO_DATA_MALFORMED;r->lan_step=LAN_CLOSE;break;}
#ifdef SUNSTONE_RADIO_CEILING
        r->lan_step=LAN_CEILING_C;break;}
    case LAN_CEILING_C:
        atomic_store_explicit(&r->lan_phase,1,memory_order_release);
        atomic_store_explicit(&ceiling.mode,CEILING_TX,memory_order_release);xTaskNotifyGive(r->events.owner);
        r->lan_step=LAN_CEILING_TX;break;
    case LAN_CEILING_X:r->lan_step=LAN_CEILING_E;break;
    case LAN_CEILING_E:
        if(reply->bytes!=1u||reply->payload[0]!='E'){d->flags|=A733_RADIO_DATA_MALFORMED;}
        atomic_store_explicit(&ceiling.mode,CEILING_STOP,memory_order_release);xTaskNotifyGive(r->events.owner);
        r->lan_bytes=0;r->lan_step=LAN_CEILING_REPORT;break;
    case LAN_CEILING_REPORT:
        r->lan_bytes+=lan_taken(reply,ceiling.head.bytes-r->lan_bytes);
        if(r->lan_bytes==ceiling.head.bytes)r->lan_step=LAN_CEILING_K;
        break;
    case LAN_CEILING_K:
        if(reply->bytes!=1u||reply->payload[0]!='K')d->flags|=A733_RADIO_DATA_MALFORMED;
        r->lan_step=LAN_CLOSE;break;
#else
        const unsigned ms=(unsigned)r->lan_go[1]|(unsigned)r->lan_go[2]<<8;
        if(!ms){d->flags|=A733_RADIO_DATA_MALFORMED;r->lan_step=LAN_CLOSE;break;}
        r->lan_up_until=now+(uint64_t)ms*1000u;
        r->lan_bytes=0;r->lan_step=LAN_UP;atomic_store_explicit(&r->sampling,1,memory_order_release);
        atomic_store_explicit(&r->lan_phase,r->lan_round<2u?r->lan_round+1u:2u,memory_order_release);break;}
#endif
    case LAN_UP:
        r->lan_bytes+=lan_taken(reply,UINT32_MAX-r->lan_bytes);
        if(now>=r->lan_up_until)r->lan_step=LAN_UP_END;
        break;
    case LAN_UP_END:
        if(reply->stack_result<1)break; /* the end byte again */
        r->lan_bytes=0;++r->lan_round;r->lan_step=LAN_STATION;
        atomic_store_explicit(&r->station_wanted,r->lan_round,memory_order_release);xTaskNotifyGive(r->events.owner);
        break;
    case LAN_REPORT:
        if(r->lan_round<LAN_UPLOADS){r->lan_step=LAN_GO;break;}
        r->data_at=now;r->lan_step=LAN_DOWN;atomic_store_explicit(&r->data_window,1,memory_order_release);break;
    case LAN_DOWN:{
        const unsigned n=reply->bytes<=SUNSTONE_NET_BYTES?reply->bytes:SUNSTONE_NET_BYTES;
        if(n>UINT32_MAX-r->lan_bytes){d->flags|=A733_RADIO_DATA_EXCESS;r->lan_step=LAN_CLOSE;break;}
        if(n&&!d->receives++){d->us_first=elapsed_us(r->data_at,now);r->data_first=now;
            atomic_store_explicit(&r->lan_phase,3,memory_order_release);}
        r->lan_bytes+=n;d->body_bytes=r->lan_bytes;
        if(n&&reply->payload[n-1u]){
            d->us_body=elapsed_us(r->data_first,now);r->lan_step=LAN_ACK;
            atomic_store_explicit(&r->data_window,2,memory_order_release);}
        break;}
    case LAN_ACK:atomic_store_explicit(&r->lan_phase,4,memory_order_release);r->lan_origin=now;
        if(r->timeline&&r->timeline->started)r->timeline->stream_origin_us=(uint32_t)(now-r->timeline->origin_us);r->lan_frame=0;r->lan_frame_bytes=LAN_FRAME_BYTES;r->lan_skipped=0;r->lan_step=LAN_STREAM;break;
    case LAN_STREAM:r->lan_frame_bytes+=lan_taken(reply,LAN_FRAME_BYTES-r->lan_frame_bytes);break;
    default: /* the close */
        atomic_store_explicit(&r->lan_phase,5,memory_order_release);
        r->lan_handle=0;r->lan_step=LAN_DONE;
        if(!d->result&&!(d->flags&(uint16_t)~(A733_RADIO_DATA_LOCAL|A733_RADIO_DATA_ASKED|A733_RADIO_DATA_HEARD)))
            d->flags|=A733_RADIO_DATA_COMPLETE;
        break;
    }
}
/* The frame stream's next frame, when the stack has taken the last one: the newest frame whose slot has come, after
 * counting those skipped, or a wait for the next slot. Returns 0 while waiting. */
static int lan_frame(struct board_radio *r,uint64_t now)
{
    if(r->lan_frame_bytes<LAN_FRAME_BYTES)return 1;
    const uint64_t slot=(now-r->lan_origin)*LAN_FRAME_RATE/1000000u;
    if(slot>=LAN_FRAMES){r->lan_skipped+=LAN_FRAMES-r->lan_frame;r->lan_frame=LAN_FRAMES;r->lan_until=0;r->lan_step=LAN_CLOSE;return 1;}
    if(slot<r->lan_frame){r->lan_until=r->lan_origin+((uint64_t)r->lan_frame*1000000u+LAN_FRAME_RATE-1u)/LAN_FRAME_RATE;return 0;}
    r->lan_skipped+=(unsigned)slot-r->lan_frame;r->lan_frame=(unsigned)slot+1u;r->lan_frame_bytes=0;r->lan_until=0;
    const uint32_t head[4]={0x52465353u,(uint32_t)slot,elapsed_us(r->lan_origin,now),r->lan_skipped}; /* "SSFR" */
    memcpy(r->lan_head,head,sizeof(r->lan_head));
    return 1;
}
/* The next request of the local exchange, bounded as the HTTP exchange's are. */
static void lan_submit(struct board_radio *r)
{
    uint64_t end=traffic_bound(r)-DATA_CLOSE_BOUND_US-ADDRESS_FENCE_BOUND_US,now;
    if(!a733_counter_clock_now(&r->config.shared->counter,&now))now=end;
    if(now>=end&&r->lan_step!=LAN_CLOSE_UDP&&(r->lan_step<LAN_CLOSE||r->lan_step>LAN_DONE)){
        if(r->lan_step<LAN_CLOSE_UDP){if(r->lan_handle)r->lan_step=LAN_CLOSE_UDP;else{lan_fallback(r);data_submit(r);return;}}
        else{r->data.flags|=A733_RADIO_DATA_DEADLINE;r->lan_until=0;r->lan_step=r->lan_handle?LAN_CLOSE:LAN_DONE;}
    }
    if(r->lan_step==LAN_STREAM&&!lan_frame(r,now))return;
    if(r->lan_step==LAN_DONE){data_finish(r);return;}
#ifdef SUNSTONE_RADIO_CEILING
    /* The owner ends the TX measurement and acknowledges the RX one's stop; look again each millisecond. */
    if(r->lan_step==LAN_CEILING_TX){
        if(!aic8800_ceiling_active(&ceiling,CEILING_TX_DONE)){r->lan_until=now+1000u;return;}
        r->lan_until=0;ceiling.head.rx_start_us=aic8800_ceiling_us(&ceiling);
        atomic_store_explicit(&r->lan_phase,3,memory_order_release);
        atomic_store_explicit(&ceiling.mode,CEILING_RX,memory_order_release);xTaskNotifyGive(r->events.owner);
        r->lan_step=LAN_CEILING_X;
    }
    if(r->lan_step==LAN_CEILING_REPORT&&!r->lan_bytes){
        if(!aic8800_ceiling_active(&ceiling,CEILING_STOPPED)){r->lan_until=now+1000u;return;}
        r->lan_until=0;atomic_store_explicit(&r->lan_phase,4,memory_order_release);
        if(!ceiling.head.bytes)(void)aic8800_ceiling_report_bytes(&ceiling);
    }
#endif
    if(r->lan_step==LAN_STATION){
        /* The owner answers within the Wi-Fi worker's confirmation bound; look again each millisecond. */
        if(atomic_load_explicit(&r->station_done,memory_order_acquire)<r->lan_round){r->lan_until=now+1000u;return;}
        r->lan_until=0;r->lan_step=LAN_REPORT;
    }
    const uint64_t tick_us=1000000u/configTICK_RATE_HZ,left=(end-now)/tick_us?(end-now)/tick_us:1u;
    const unsigned closing=r->lan_step==LAN_CLOSE_UDP||r->lan_step==LAN_CLOSE;
    struct sunstone_net_request q={.handle=r->lan_handle,.port=LAN_PORT,
        .timeout=(TickType_t)(closing?DATA_CLOSE_BOUND_US/tick_us:left)};
    uint8_t step=3; /* the record's step: 1 open, 2 connect, 3 send, 4 receive, 5 close */
    switch(r->lan_step){
    case LAN_OPEN_UDP:q.operation=SUNSTONE_NET_OPEN_UDP;q.port=0;step=1;break;
    case LAN_ASK:q.operation=SUNSTONE_NET_SEND;memset(q.address,0xff,4);q.bytes=LAN_NAMED_BYTES;
#ifdef SUNSTONE_LAN_PEER
        if(r->lan_attempts&1u)memcpy(q.address,lan_named,4);
#endif
        memcpy(q.payload,lan_ask,sizeof(lan_ask)-1u);
        memcpy(q.payload+sizeof(lan_ask)-1u,&r->config.lan_run,sizeof(r->config.lan_run));break;
    case LAN_ANSWER:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=SUNSTONE_NET_BYTES;step=4;
        if(left>LAN_ANSWER_US/tick_us)q.timeout=(TickType_t)(LAN_ANSWER_US/tick_us);
        break;
    case LAN_OPEN:q.operation=SUNSTONE_NET_OPEN_TCP;q.port=0;step=1;break;
    case LAN_CONNECT:q.operation=SUNSTONE_NET_CONNECT;memcpy(q.address,r->lan_peer,4);step=2;break;
    case LAN_GO:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=(uint16_t)(LAN_GO_BYTES-r->lan_bytes);step=4;break;
    case LAN_UP:q.operation=SUNSTONE_NET_SEND;q.bytes=SUNSTONE_NET_BYTES;break; /* zero bytes */
    case LAN_UP_END:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='E';break;
    case LAN_DOWN:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=SUNSTONE_NET_BYTES;step=4;break;
    case LAN_ACK:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='D';break;
#ifdef SUNSTONE_RADIO_CEILING
    case LAN_CEILING_C:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='C';break;
    case LAN_CEILING_X:q.operation=SUNSTONE_NET_SEND;q.bytes=1;q.payload[0]='X';break;
    case LAN_CEILING_E:case LAN_CEILING_K:q.operation=SUNSTONE_NET_RECEIVE;q.bytes=1;step=4;break;
    case LAN_CEILING_REPORT:{
        const uint32_t left_bytes=ceiling.head.bytes-r->lan_bytes;
        q.operation=SUNSTONE_NET_SEND;q.bytes=(uint16_t)(left_bytes<SUNSTONE_NET_BYTES?left_bytes:SUNSTONE_NET_BYTES);
        q.bytes=(uint16_t)aic8800_ceiling_report(&ceiling,r->lan_bytes,q.payload,q.bytes);break;}
#endif
    case LAN_REPORT:{
        const unsigned i=r->lan_round-1u<LAN_UPLOADS?r->lan_round-1u:LAN_UPLOADS-1u;
        const uint32_t words[3]={0x41545353u,r->station_rate[i],r->station_failed[i]}; /* "SSTA" */
        q.operation=SUNSTONE_NET_SEND;q.bytes=LAN_REPORT_BYTES;memcpy(q.payload,words,LAN_REPORT_BYTES);break;}
    case LAN_STREAM:{
        const unsigned at=r->lan_frame_bytes,left_bytes=LAN_FRAME_BYTES-at;
        q.operation=SUNSTONE_NET_SEND;q.bytes=(uint16_t)(left_bytes<SUNSTONE_NET_BYTES?left_bytes:SUNSTONE_NET_BYTES);
        /* The header's bytes not yet taken lead the payload; the frame's other bytes are zero. */
        if(at<sizeof(r->lan_head))memcpy(q.payload,r->lan_head+at,sizeof(r->lan_head)-at<q.bytes?sizeof(r->lan_head)-at:q.bytes);
        break;}
    default:q.operation=SUNSTONE_NET_CLOSE;step=5;break;
    }
    uint64_t ticket;int submitted=task_submit(r,&q,&ticket);
    volatile uint8_t *copy=q.address;for(unsigned i=0;i<4;++i)copy[i]=0;
    r->client_retry=!submitted;
    if(!submitted)return;
    r->client_ticket=ticket;r->client_pending=1;r->data.step=step;
    if(r->lan_step==LAN_CONNECT)r->lan_at=now;
}
/* The calls the station service makes (radio-bench.h). Each holds statements that apps/os/board-radio.c had in line. */
void radio_bench_wait(struct board_radio *r,uint64_t blocked)
{
    if(!r->timeline&&board_radio_timeline&&(r->timeline=board_radio_timeline())){
        radio_timeline_start(r->timeline,sunstone_deadline_now_us);
        load_follow(r,0); /* the load from here is the first phase's */
        r->station.transport.timeline=r->timeline;
    }
#ifdef SUNSTONE_RADIO_CEILING
    if(!r->station.netdev.ceiling){
        r->station.netdev.ceiling=&ceiling;
        if(r->station.transport.data)r->station.transport.data->ceiling=&ceiling;
    }
#endif
    phase_follow(r,blocked);
#ifndef SUNSTONE_RADIO_CEILING
    sample_follow(r,blocked);
#endif
#ifdef SUNSTONE_RADIO_CEILING
    ceiling_sample(r,blocked);
#endif
}
void radio_bench_record(struct board_radio *r)
{
    if(r->has_phases){
        const uint64_t now_us=sunstone_deadline_now_us();
        phase_follow(r,now_us);phase_close(r,now_us);
        a733_radio_report_phases(&r->report,&r->phases);
#ifdef SUNSTONE_RADIO_PROFILE
        profile_report(&r->report);
#endif
    }
}
void radio_bench_address_record(struct board_radio *r)
{
    /* The data section once the client has ended its exchange; the client stops before the stage's bound. */
    if(r->config.data&&atomic_load_explicit(&r->data_done,memory_order_acquire)){
        const uint64_t dropped=r->station.netdev.rx_dropped;
        if(r->recover_count&&r->recover_restored_us)r->data.flags|=A733_RADIO_DATA_REJOINED;
        r->data.rx_rate=r->station.data.rx_rate;r->data.flags|=A733_RADIO_DATA_RATE_MBIT;r->data.rx_dropped=(uint8_t)(dropped<255u?dropped:255u);
        a733_radio_report_data(&r->report,&r->data);
        if(r->timing_state==2)a733_radio_report_timing(&r->report,&r->timing);
    }
}
int radio_bench_data_done(struct board_radio *r)
{
    station_poll(r);
    const int done=atomic_load_explicit(&r->data_done,memory_order_acquire);
    const unsigned window=atomic_load_explicit(&r->data_window,memory_order_acquire);
    if(window||done)timing_window(r,window>=2||done);
    return done;
}
void radio_bench_start(struct board_radio *r,const uint8_t address[4])
{
    memcpy(r->data_peer,address,4);
    if(r->config.lan)r->lan_step=LAN_OPEN_UDP;else lan_fallback(r);
}
void radio_bench_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now)
{
    if(r->lan_step)lan_reply(r,reply,now);else data_reply(r,reply,now);
}
void radio_bench_submit(struct board_radio *r)
{
    if(r->lan_step)lan_submit(r);else data_submit(r);
}
unsigned radio_bench_trail(const struct board_radio *r)
{
    const unsigned taken=r->lan_step==LAN_STREAM?r->lan_frame_bytes:r->lan_bytes;
    return (r->lan_step<15u?r->lan_step:15u)<<5|(taken/131072u<31u?taken/131072u:31u);
}
#ifdef SUNSTONE_RADIO_CEILING
void radio_bench_authorized(struct board_radio *r)
{
    /* The measurement's origin is the handshake's end; the credit indications are kept from here. */
    aic8800_ceiling_start(&ceiling,sunstone_deadline_now_us);
    if(r->station.transport.data)r->station.transport.data->ceiling=&ceiling;
}
int radio_bench_hold(struct board_radio *r)
{
#if CEILING_HOLD_US
    /* The network's start waits CEILING_HOLD_US after the handshake (aic8800_ceiling.h). */
    if(aic8800_ceiling_us(&ceiling)<CEILING_HOLD_US){
        r->sample_due=ceiling.origin_us+CEILING_HOLD_US; /* the owner's wake at the hold's end */
        return 1;
    }
    r->sample_due=0;
#else
    (void)r;
#endif
    return 0;
}
void radio_bench_network(struct board_radio *r)
{
    (void)r;
    ceiling.head.network_us=aic8800_ceiling_us(&ceiling);
}
#endif
