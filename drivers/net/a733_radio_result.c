/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_stack_callbacks.h"
#include "a733_radio_result.h"
#include "aic8800_firmware.h"
#include "sunxi_sdio.h"
#include <string.h>
static unsigned platform_stage(const struct a733_radio_platform *p)
{
    unsigned stage=p->stop_requested&&p->stop_phase==3?p->stop_from:p->stage;
    if(stage>=RSTAGE_READY&&p->card.state==SDIO_CARD_READY)return A733_RADIO_STAGE_ENUMERATED;
    if(stage>=RSTAGE_SUPPLY_WAIT)return A733_RADIO_STAGE_POWERED;
    if(p->first_run_guard&&p->guard_done&&stage>=RSTAGE_PINS)return A733_RADIO_STAGE_GUARD_PASSED;
    if(stage>RSTAGE_RAILS||(stage==RSTAGE_RAILS&&p->rail_count&&p->rail_index==p->rail_count))
        return A733_RADIO_STAGE_RAILS_OBSERVED;
    return A733_RADIO_STAGE_NONE;
}
/* The stage numbers are stored in records and never change, so they do not order the stages: identified is stored
 * as 6 and firmware as 5, though the module is identified first. Order and succession come from these two. */
static unsigned rank(unsigned stage)
{
    switch(stage) {
    case A733_RADIO_STAGE_IDENTIFIED:return A733_RADIO_STAGE_ENUMERATED+1;
    case A733_RADIO_STAGE_FIRMWARE:return A733_RADIO_STAGE_ENUMERATED+2;
    case A733_RADIO_STAGE_SCANNED:case A733_RADIO_STAGE_ASSOCIATED:return stage+1;
    default:return stage;
    }
}
static unsigned next_stage(unsigned stage)
{
    switch(stage) {
    case A733_RADIO_STAGE_ENUMERATED:return A733_RADIO_STAGE_IDENTIFIED;
    case A733_RADIO_STAGE_IDENTIFIED:return A733_RADIO_STAGE_FIRMWARE;
    case A733_RADIO_STAGE_FIRMWARE:return A733_RADIO_STAGE_SCANNED;
    default:return stage+1;
    }
}
int a733_radio_report_init(struct a733_radio_report *r,const struct a733_radio_allocator *m)
{
    if(!r||!m||!m->allocate||!m->release)return 0;
    memset(r,0,sizeof(*r));r->memory=*m;
    r->head=(struct a733_radio_result_head){.magic=A733_RADIO_RESULT_MAGIC,.version=A733_RADIO_RESULT_VERSION,
        .head_bytes=sizeof(r->head),.ap_entry_bytes=sizeof(struct a733_radio_result_ap)};
    return 1;
}
void a733_radio_report_release(struct a733_radio_report *r)
{
    if(r->aps)SS_STACK_LOAD(a733_radio_allocator.release, r->memory.release)(r->memory.context,r->aps);
    r->aps=NULL;r->ap_count=r->ap_capacity=0;
}
void a733_radio_report_platform(struct a733_radio_report *r,const struct a733_radio_platform *p)
{
    struct a733_radio_result_head *h=&r->head;
    unsigned later=rank(h->stage)>rank(A733_RADIO_STAGE_ENUMERATED);
    unsigned stage=platform_stage(p);
    if(!later)h->stage=stage;
    h->failed=p->fault!=0;
    if(h->failed&&!h->failure_stage)h->failure_stage=next_stage(h->stage); /* The stage that did not complete. */
    h->flags=(p->first_run_guard?1u:0)|(p->guard_done?2u:0)|(p->power_on?4u:0)|(p->stage==RSTAGE_DOWN?8u:0)|(p->already_on?16u:0)|
        (p->abort_done?32u:0)|((p->abort_flags&16u)?64u:0)|(p->refused?128u:0)|(a733_radio_platform_clean(p)?256u:0);
    memcpy(h->pad_power,p->pad_power,sizeof(h->pad_power));
    h->platform_stage=p->stage;
    h->fail_site=p->fail_line?(p->fail_line<<16)|(p->fail_stage&0xffffu):0;
    if(p->host_timeout.at_us&&!r->has_host_timeout){
        const uint64_t transport=r->host_timeout.transport_deadline_us;r->host_timeout=p->host_timeout;
        r->host_timeout.transport_deadline_us=transport;
        r->has_host_timeout=1;}
    h->rail_count=0;
    for(unsigned i=0;i<p->rail_count&&i<A733_RADIO_RESULT_RAILS;++i) {
        /* A snapshot is meaningful once its request has been reaped. */
        if(p->stage<=RSTAGE_RAILS&&i>=p->rail_index)break;
        const struct a733_pmic_snapshot *s=&p->snapshots[i];
        h->rails[i]=(struct a733_radio_result_rail){(uint8_t)s->rail,s->enable,s->selector,
            (uint8_t)((s->enabled?1u:0)|(s->decoded?2u:0)),s->programmed_uv};
        h->rail_count=i+1;
    }
    const struct sdio_card *c=&p->card;
    if(c->state==SDIO_CARD_READY) {
        h->ocr=c->ocr;h->selected_ocr=c->selected_ocr;h->rca=c->rca;
        h->function_count=c->function_count|(uint32_t)p->tune_start[1]<<8|(uint32_t)p->tune_width[1]<<16|(uint32_t)p->tune_start[0]<<24;
        h->cccr_revision=c->cccr_revision|(uint32_t)p->tune_width[0]<<8|(uint32_t)(p->tried&15u)<<16|(uint32_t)(p->passed&15u)<<20|
            (uint32_t)(p->stage>=RSTAGE_READY?p->point&3u:0u)<<24|(uint32_t)(p->checks!=0)<<26;
        h->sdio_revision=c->sdio_revision|(uint32_t)p->fail_step<<8|(uint32_t)(p->fail_error&15u)<<12|(uint32_t)(p->fail_point&3u)<<16;
        h->sd_revision=c->sd_revision|(uint32_t)p->fail_interrupts<<8;
        h->capabilities=c->capabilities;h->wide=(p->host.wide!=0)|(p->bus_speed&255u)<<8|(p->uhs_support&255u)<<16|(p->drive_strength&255u)<<24;
        h->card_hz=p->settled_hz;
        for(unsigned i=0;i<A733_RADIO_RESULT_FUNCTIONS&&i<SDIO_CARD_FUNCTIONS;++i) {
            const struct sdio_function_identity *f=&c->functions[i];
            h->functions[i]=(struct a733_radio_result_function){f->manufacturer,f->device,f->class_code,
                (uint8_t)(f->has_manufacturer?1:0),{0,0}};
        }
    }
    a733_radio_report_sdio(r,&p->host);
}
void a733_radio_report_station_failure(struct a733_radio_report *r,unsigned line,unsigned stage)
{if(line&&!r->head.fail_site)r->head.fail_site=(line<<16)|0x100u|(stage&0xfeffu);}
void a733_radio_report_firmware_progress(struct a733_radio_report *r,const struct aic8800_firmware *f,uint64_t ticks_per_ms)
{
    if(f->state==AIC8800_FW_NEW)return;
    unsigned ms=ticks_per_ms?(unsigned)((f->last_confirm/ticks_per_ms)&0xffffu):0;
    r->head.firmware_flags=((unsigned)f->state&15u)|(((unsigned)f->error&15u)<<4)|((unsigned)f->phase<<8)|(ms<<16);
    r->head.firmware_progress=((unsigned)f->image_offset&0x7ffffu)|((f->pairs_done&0xfffu)<<19);
}
void a733_radio_report_firmware(struct a733_radio_report *r)
{if(rank(r->head.stage)<rank(A733_RADIO_STAGE_FIRMWARE))r->head.stage=A733_RADIO_STAGE_FIRMWARE;}
void a733_radio_report_identity(struct a733_radio_report *r,uint32_t chip,uint32_t sub)
{
    r->head.chip_word=chip;r->head.subrevision_word=sub;
    if(rank(r->head.stage)<rank(A733_RADIO_STAGE_IDENTIFIED))r->head.stage=A733_RADIO_STAGE_IDENTIFIED;
}
static unsigned channel(uint16_t mhz)
{
    if(mhz==2484)return 14;
    if(mhz>=2412&&mhz<=2472)return (mhz-2407)/5;
    if(mhz>=5000&&mhz<=5895)return (mhz-5000)/5;
    return 0;
}
static int grow(struct a733_radio_report *r)
{
    if(r->ap_count<r->ap_capacity)return 1;
    size_t capacity=r->ap_capacity?r->ap_capacity*2:16;
    if(capacity<r->ap_capacity||capacity>SIZE_MAX/sizeof(*r->aps))return 0;
    struct a733_radio_result_ap *aps=SS_STACK_LOAD(a733_radio_allocator.allocate, r->memory.allocate)(r->memory.context,capacity*sizeof(*aps));
    if(!aps)return 0;
    if(r->ap_count)memcpy(aps,r->aps,r->ap_count*sizeof(*aps));
    if(r->aps)SS_STACK_LOAD(a733_radio_allocator.release, r->memory.release)(r->memory.context,r->aps);
    r->aps=aps;r->ap_capacity=capacity;return 1;
}
void a733_radio_report_ap(struct a733_radio_report *r,const uint8_t bssid[6],uint16_t frequency,int8_t rssi_dbm)
{
    if(r->head.aps_reported!=UINT32_MAX)++r->head.aps_reported;
    if(r->scan.sightings!=UINT32_MAX)++r->scan.sightings;
    r->has_scan=1;
    if(!bssid){if(r->head.aps_dropped!=UINT32_MAX)++r->head.aps_dropped;return;}
    size_t slot=r->ap_count;
    for(size_t i=0;i<r->ap_count;++i)
        if(!memcmp(r->aps[i].bssid,bssid,6)){slot=i;break;} /* One entry per BSSID: the latest sighting. */
    if(slot<r->ap_count&&r->scan.merges!=UINT32_MAX)++r->scan.merges;
    if(slot==r->ap_count) {
        if(!grow(r)){if(r->head.aps_dropped!=UINT32_MAX)++r->head.aps_dropped;return;}
        ++r->ap_count;
    }
    struct a733_radio_result_ap *a=&r->aps[slot];
    memset(a,0,sizeof(*a));
    memcpy(a->bssid,bssid,6);
    a->rssi_dbm=rssi_dbm;a->frequency_mhz=frequency;a->channel=(uint8_t)channel(frequency);
}
void a733_radio_report_scan_done(struct a733_radio_report *r,unsigned reported)
{
    if(reported>r->head.aps_reported)r->head.aps_reported=reported;
    r->scan.firmware_reported=reported>UINT32_MAX?UINT32_MAX:(uint32_t)reported;r->has_scan=1;
    if(rank(r->head.stage)<rank(A733_RADIO_STAGE_SCANNED))r->head.stage=A733_RADIO_STAGE_SCANNED;
}
void a733_radio_report_set_aside(struct a733_radio_report *r,uint64_t set_aside)
{
    r->scan.set_aside=set_aside>UINT32_MAX?UINT32_MAX:(uint32_t)set_aside;
    if(set_aside)r->has_scan=1;
}
void a733_radio_report_scan_skips(struct a733_radio_report *r,const struct aic8800_wifi_scan_skips *s)
{
    uint64_t any=0;
    for(unsigned i=0;i<AIC8800_WIFI_SKIPS;++i)any+=s->by_reason[i];
    if(any){r->skips=*s;r->has_skips=1;}
}
void a733_radio_report_association(struct a733_radio_report *r,const struct a733_radio_assoc *a)
{r->assoc=*a;r->has_assoc=1;}
void a733_radio_report_rsn(struct a733_radio_report *r,const struct a733_radio_rsn *s)
{r->rsn=*s;r->has_rsn=1;}
void a733_radio_report_fault_site(struct a733_radio_report *r,const struct aic8800_fault_site *f,
    const struct aic8800_transport_trace *t)
{if(!r->has_fault){r->fault=*f;r->has_fault=1;if(t&&!r->has_trace){r->trace=*t;r->has_trace=1;}}}
void a733_radio_report_trace(struct a733_radio_report *r,const struct aic8800_transport_trace *t)
{if(!r->has_trace){r->trace=*t;r->has_trace=1;}}
void a733_radio_report_sdio(struct a733_radio_report *r,const struct sunxi_sdio *h)
{
    if(!h)return;
    struct a733_radio_sdio *s=&r->sdio;
    if(h->peak_level>s->peak_level)s->peak_level=h->peak_level;
    if(h->largest_read_blocks>s->largest_read_blocks)
        s->largest_read_blocks=(uint8_t)(h->largest_read_blocks>255u?255u:h->largest_read_blocks);
    if((s->code&15u)||h->state!=SUNXI_SDIO_FAULT)return;
    s->interrupts=h->result.interrupts;s->status=h->result.status;
    s->transferred=(uint16_t)(h->result.transferred>65535u?65535u:h->result.transferred);
    s->bytes=(uint16_t)(h->request.bytes>65535u?65535u:h->request.bytes);
    s->code=(uint8_t)(((unsigned)h->result.error&15u)|(h->response_seen?16u:0)|((h->request.argument&(1u<<31))?32u:0)|
        (h->request.command==53?64u:0));
}
void a733_radio_report_address(struct a733_radio_report *r,const struct aic8800_address_record *a)
{r->address=*a;r->has_address=1;}
void a733_radio_report_data(struct a733_radio_report *r,const struct a733_radio_data *d)
{r->data=*d;r->has_data=1;}
void a733_radio_report_timing(struct a733_radio_report *r,const struct a733_radio_timing *t)
{r->timing=*t;r->has_timing=1;}
void a733_radio_report_flow(struct a733_radio_report *r,const struct a733_radio_flow *f)
{r->flow=*f;r->has_flow=1;}
void a733_radio_report_station(struct a733_radio_report *r,const struct a733_radio_station *s)
{r->station=*s;r->has_station=1;}
void a733_radio_report_phases(struct a733_radio_report *r,const struct a733_radio_phases *p)
{r->phases=*p;r->has_phases=1;}
void a733_radio_report_timeline(struct a733_radio_report *r,const struct radio_timeline *t)
{if(t&&t->started){r->timeline=t;r->has_timeline=1;}}
static unsigned suite(const uint8_t *p,uint8_t *flags)
{
    if(p[0]==0x00&&p[1]==0x0f&&p[2]==0xac)return p[3];
    *flags|=2u;return 256u;
}
void a733_radio_rsn_summarize(struct a733_radio_rsn *s,const uint8_t *e,size_t n)
{
    memset(s,0,sizeof(*s));s->group=A733_RADIO_RSN_SUITE_ABSENT;
    if(!e){s->check=A733_RADIO_RSN_NO_ELEMENT;return;}
    s->flags=1u;
    if(n<4||e[0]!=48||(size_t)e[1]+2u!=n){s->flags|=4u;return;}
    const uint8_t *p=e+2,*end=e+n;
    s->version=(uint16_t)(p[0]|p[1]<<8);p+=2;
    /* The body's fields in order; each is optional from the end (IEEE 802.11-2020 9.4.2.24). */
    if(end-p>=4){s->group=p[0]==0x00&&p[1]==0x0f&&p[2]==0xac?p[3]:A733_RADIO_RSN_SUITE_OTHER;p+=4;}
    else if(end!=p){s->flags|=4u;return;}
    for(unsigned list=0;list<2;++list){
        if(end==p)return;
        if(end-p<2){s->flags|=4u;return;}
        size_t count=(size_t)(p[0]|p[1]<<8);p+=2;
        if(!count||count>(size_t)(end-p)/4u){s->flags|=4u;return;}
        s->flags|=list?16u:8u;
        for(size_t i=0;i<count;++i,p+=4){
            unsigned type=suite(p,&s->flags);
            if(type<32u){if(list)s->akm|=1u<<type;else s->pairwise|=1u<<type;}
        }
    }
    if(end==p)return;
    if(end-p<2){s->flags|=4u;return;}
    s->capabilities=(uint16_t)(p[0]|p[1]<<8);
}
enum a733_radio_rsn_check a733_radio_rsn_classify(const struct a733_radio_rsn *s)
{
    if(!(s->flags&1u))return A733_RADIO_RSN_NO_ELEMENT;
    if(s->flags&4u)return A733_RADIO_RSN_MALFORMED;
    if(s->group!=4u&&s->group!=A733_RADIO_RSN_SUITE_ABSENT)return A733_RADIO_RSN_GROUP_NOT_CCMP; /* 4: CCMP-128 */
    if((s->flags&8u)&&!(s->pairwise&(1u<<4)))return A733_RADIO_RSN_PAIRWISE_NO_CCMP;
    if(s->capabilities&(1u<<6))return A733_RADIO_RSN_MFP_REQUIRED;
    if(!(s->akm&(1u<<2)))return A733_RADIO_RSN_NO_PSK; /* 2: PSK; an absent list means 802.1X */
    return A733_RADIO_RSN_PASSED;
}
size_t a733_radio_report_bytes(const struct a733_radio_report *r)
{return sizeof(r->head)+r->ap_count*sizeof(struct a733_radio_result_ap)+(r->has_scan?sizeof(r->scan):0)+
    (r->has_assoc?sizeof(r->assoc):0)+(r->has_rsn?sizeof(r->rsn):0)+(r->has_fault?sizeof(r->fault):0)+(r->has_trace?sizeof(r->trace):0)+
    (r->has_address?sizeof(r->address):0)+(r->has_data?sizeof(r->data):0)+(r->has_timing?sizeof(r->timing):0)+
    (r->has_flow?sizeof(r->flow):0)+(r->has_station?sizeof(r->station):0)+(r->has_phases?sizeof(r->phases):0)+
    (r->has_timeline?radio_timeline_bytes(r->timeline):0)+
    (r->has_skips?sizeof(r->skips):0)+(r->has_host_timeout?sizeof(r->host_timeout):0);}
size_t a733_radio_report_encode(const struct a733_radio_report *r,void *out,size_t capacity)
{
    size_t bytes=a733_radio_report_bytes(r);
    if(!out||capacity<bytes)return 0;
    struct a733_radio_result_head head=r->head;
    head.bytes=(uint32_t)bytes;head.ap_count=(uint32_t)r->ap_count;
    if(r->has_assoc)head.flags|=512u;
    if(r->has_scan)head.flags|=1024u;
    if(r->has_rsn)head.flags|=2048u;
    if(r->has_fault)head.flags|=4096u;
    if(r->has_trace)head.flags|=8192u;
    if(r->has_address)head.flags|=16384u;
    if(r->has_data)head.flags|=32768u;
    if(r->has_timing)head.flags|=65536u;
    if(r->has_flow)head.flags|=131072u;
    if(r->has_station)head.flags|=262144u;
    if(r->has_phases)head.flags|=524288u;
    if(r->has_skips)head.flags|=1048576u;
    if(r->has_host_timeout)head.flags|=2097152u;
    if(r->has_timeline)head.flags|=8388608u;
    uint8_t *at=out;
    const uint8_t *sdio=(const uint8_t *)&r->sdio;
    for(unsigned i=0;i<A733_RADIO_RESULT_FUNCTIONS;++i)memcpy(head.functions[i].pad,sdio+2*i,2);
    memcpy(at,&head,sizeof(head));at+=sizeof(head);
    if(r->ap_count){memcpy(at,r->aps,r->ap_count*sizeof(*r->aps));at+=r->ap_count*sizeof(*r->aps);}
    if(r->has_scan){memcpy(at,&r->scan,sizeof(r->scan));at+=sizeof(r->scan);}
    if(r->has_assoc){memcpy(at,&r->assoc,sizeof(r->assoc));at+=sizeof(r->assoc);}
    if(r->has_rsn){memcpy(at,&r->rsn,sizeof(r->rsn));at+=sizeof(r->rsn);}
    if(r->has_fault){memcpy(at,&r->fault,sizeof(r->fault));at+=sizeof(r->fault);}
    if(r->has_trace){memcpy(at,&r->trace,sizeof(r->trace));at+=sizeof(r->trace);}
    if(r->has_address){memcpy(at,&r->address,sizeof(r->address));at+=sizeof(r->address);}
    if(r->has_data){memcpy(at,&r->data,sizeof(r->data));at+=sizeof(r->data);}
    if(r->has_timing){memcpy(at,&r->timing,sizeof(r->timing));at+=sizeof(r->timing);}
    if(r->has_flow){memcpy(at,&r->flow,sizeof(r->flow));at+=sizeof(r->flow);}
    if(r->has_station){memcpy(at,&r->station,sizeof(r->station));at+=sizeof(r->station);}
    if(r->has_phases){memcpy(at,&r->phases,sizeof(r->phases));at+=sizeof(r->phases);}
    if(r->has_timeline)at=radio_timeline_encode(r->timeline,at);
    if(r->has_skips){memcpy(at,&r->skips,sizeof(r->skips));at+=sizeof(r->skips);}
    if(r->has_host_timeout)memcpy(at,&r->host_timeout,sizeof(r->host_timeout));
    return bytes;
}
