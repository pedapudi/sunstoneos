/* Native packet worker; source ABI and supported receive profile are documented
 * in docs/radio-data.md. No allocation, Linux code, retry loop or key handling. */
#include "sunstone_stack_callbacks.h"
#include "aic8800_data.h"
#include "aic8800_wire.h"
#include "aic8800_security.h"
#ifdef SUNSTONE_RADIO_CEILING
#include "aic8800_ceiling.h"
#endif
#include <string.h>
#define le16 aic8800_le16
#define be16 aic8800_be16
#define le32 aic8800_le32
#define put16 aic8800_put16
#define put32 aic8800_put32
static int equal(const uint8_t *a,const uint8_t *b,unsigned n){return memcmp(a,b,n)==0;}
static int linked(const struct aic8800_data *d)
{
    const struct aic8800_wifi *w=d->wifi;
    /* A scan or a liveness request in flight leaves the link as it was: frames go and come while one runs. */
    return aic8800_wifi_associated(w)&&w->association_generation;
}
static int active(const struct aic8800_data *d)
{ return d->state==AIC8800_DATA_REQUEST||d->state==AIC8800_DATA_WAITING; }
static int port_open(const struct aic8800_data *d)
{ return linked(d)&&((d->wifi->link==AIC8800_WIFI_ASSOCIATED_OPEN&&d->open_authority&&
    d->open_generation==d->wifi->association_generation)||aic8800_security_open(d->security)); }
static int eapol(const uint8_t *p,size_t n)
{ return n>=4&&be16(p+2)<=n-4; }
int aic8800_data_init(struct aic8800_data *d)
{
    if(!d||d->initialized)return 0;
    memset(d,0,sizeof(*d));d->initialized=1;return 1;
}
int aic8800_data_claim(struct aic8800_data *d,const void *owner,const struct aic8800_wifi *w,uint64_t now)
{
    if(!d||!d->initialized||d->owner||!owner||!w||w->owner!=owner||d->state!=AIC8800_DATA_IDLE)return 0;
    d->owner=owner;d->wifi=w;d->last_now=now;return 1;
}
void aic8800_data_stop(struct aic8800_data *d,const void *owner,enum aic8800_data_error e)
{ if(d&&d->initialized&&d->owner==owner&&d->state!=AIC8800_DATA_FAULT){d->error=e;d->state=AIC8800_DATA_FAULT;} }
void aic8800_data_observe(struct aic8800_data *d,const void *owner,uint64_t now)
{
    if(!d||!d->initialized||d->owner!=owner||d->state==AIC8800_DATA_FAULT)return;
    /* An ordinary frame not yet sent is the owner's to drop at its deadline (aic8800_data_expire); a late one sent while
     * a transfer had borrowed it is no fault either. */
    const int droppable=d->state==AIC8800_DATA_REQUEST&&!d->result.eapol;
    if(now<d->last_now||(active(d)&&!droppable&&now>=d->deadline)||
        (d->completion_deadline&&now>=d->completion_deadline)) {
        aic8800_data_stop(d,owner,AIC8800_DATA_TIME_ERROR);return;
    }
    d->last_now=now;d->completion_deadline=0;
    if(!linked(d)||d->open_generation!=d->wifi->association_generation)d->open_authority=0;
    if(active(d)&&(!linked(d)||d->result.generation!=d->wifi->association_generation)) {
        /* Unsent or unconfirmed frames on a clean link loss are discarded so the transport stays alive for recovery.
         * An EAPOL frame's handshake has failed with the link (aic8800_supplicant_fail), which takes the idle worker as
         * the frame's end. Unresolved-link TX still faults. */
        if(d->wifi->link==AIC8800_WIFI_LINK_DOWN&&
            ((d->state==AIC8800_DATA_REQUEST&&!d->lent)||d->state==AIC8800_DATA_WAITING)) {
            d->frames_expired+=d->frames?d->frames:d->lent;
            d->frames=0;d->lent=0;d->result.expired=1;d->state=AIC8800_DATA_IDLE;
        } else {
            aic8800_data_stop(d,owner,AIC8800_DATA_LINK_ERROR);
        }
    }
}
static uint32_t start_of(const struct aic8800_data *d,unsigned i){return i?d->ends[i-1u]:0u;}
/* Removes the first lead packed frames, or with lead 0 those whose deadline has passed at now, and moves the rest, in
 * order, to the front of the request; the worker's deadline becomes the earliest kept. Returns the frames removed. */
static unsigned compact(struct aic8800_data *d,unsigned lead,uint64_t now)
{
    unsigned kept=0;uint32_t at=0;
    for(unsigned i=0;i<d->frames;++i){
        if(lead?i<lead:now>=d->deadlines[i])continue;
        const uint32_t from=start_of(d,i),bytes=d->ends[i]-from;
        if(from!=at)memmove(d->request+at,d->request+from,bytes);
        at+=bytes;d->ends[kept]=at;d->deadlines[kept]=d->deadlines[i];d->ahead[kept]=d->ahead[i];++kept;
    }
    const unsigned removed=d->frames-kept;d->frames=kept;
    for(unsigned i=0;i<kept;++i)if(!i||d->deadlines[i]<d->deadline)d->deadline=d->deadlines[i];
    return removed;
}
int aic8800_data_expire(struct aic8800_data *d,const void *owner,uint64_t now)
{
    if(!d||!d->initialized||d->owner!=owner||d->state!=AIC8800_DATA_REQUEST||d->result.eapol||d->lent||
        now<d->deadline)return 0;
    d->frames_expired+=compact(d,0,now);
    if(!d->frames){d->result.expired=1;d->state=AIC8800_DATA_DONE;}
    return 1;
}
/* Packs an ordinary frame after the packed ones, or ahead of all but the frames packed ahead before it, which keeps
 * those in their order. */
/* The host descriptor's access category and TID (struct hostdesc ac and tid): the vendor sets ac from the TID
 * (rwnx_tid2hwq) and the TID to 0xff for a peer without QoS. Each category sends under the lower of its two TIDs:
 * 1 for BK (0), 0 for BE (1), 4 for VI (2), 6 for VO (3). */
static void classify(const struct aic8800_data *d,uint8_t *q,unsigned ac)
{ q[26]=(uint8_t)ac;q[27]=d->wifi->peer_qos?(ac==3u?6u:ac==2u?4u:ac==0u?1u:0u):0xffu; }
/* The payload a frame of n bytes goes out with. The firmware gets no packet of length zero: a frame with nothing after its
 * Ethernet header carries Ethernet's least payload, 46 bytes (IEEE 802.3-2022 3.2.8), of zeros. With a zero length in the
 * descriptor the station received nothing more while its link stayed up (run 1797320526447249107-9f03aecb). */
static size_t payload_bytes(size_t n){return n>14?n-14:46;}
/* A frame's 4-byte SDIO header and 28-byte host descriptor at q, around the Ethernet header already at q+12 and the
 * payload at q+32: every descriptor byte but the header's is written, the host id zero. */
static void header(const struct aic8800_data *d,uint8_t *q,size_t payload,unsigned ac)
{
    memset(q,0,12);memset(q+26,0,6);put16(q,(uint16_t)(28+payload));q[2]=1;q[3]=aic8800_sdio_header_crc(q);
    put16(q+4,(uint16_t)payload);classify(d,q,ac);q[28]=d->wifi->vif;q[29]=d->wifi->ap_index;
}
static void pack(struct aic8800_data *d,const uint8_t *p,size_t n,uint64_t deadline,int ahead,unsigned ac)
{
    const size_t payload=payload_bytes(n),length=28+payload,record=(4+length+3)&~(size_t)3;
    unsigned i=d->frames;
    if(ahead){i=0;while(i<d->frames&&d->ahead[i])++i;}
    const uint32_t at=start_of(d,i),end=d->frames?d->ends[d->frames-1u]:0u;
    if(at<end){
        memmove(d->request+at+record,d->request+at,end-at);
        for(unsigned k=d->frames;k>i;--k){
            d->ends[k]=d->ends[k-1u]+(uint32_t)record;d->deadlines[k]=d->deadlines[k-1u];d->ahead[k]=d->ahead[k-1u];}
    }
    uint8_t *q=d->request+at;
    memcpy(q+12,p,14);memcpy(q+32,p+14,n-14);header(d,q,payload,ac);memset(q+32+(n-14),0,record-32-(n-14));
    d->ends[i]=at+(uint32_t)record;d->deadlines[i]=deadline;d->ahead[i]=(uint8_t)!!ahead;++d->frames;
    if(d->frames==1u||deadline<d->deadline)d->deadline=deadline;
}
int aic8800_data_authorize_open(struct aic8800_data *d,const void *owner,uint64_t record)
{
    if(!d||!d->initialized||d->owner!=owner||d->state!=AIC8800_DATA_IDLE||!record||
        !linked(d)||d->wifi->link!=AIC8800_WIFI_ASSOCIATED_OPEN)return 0;
    d->open_authority=record;d->open_generation=d->wifi->association_generation;return 1;
}
int aic8800_data_send(struct aic8800_data *d,const void *owner,const uint8_t *p,size_t n,uint64_t now,uint64_t deadline)
{ return aic8800_data_send_ahead(d,owner,p,n,now,deadline,0); }
int aic8800_data_send_ahead(struct aic8800_data *d,const void *owner,const uint8_t *p,size_t n,uint64_t now,
    uint64_t deadline,int ahead)
{ return aic8800_data_send_class(d,owner,p,n,now,deadline,ahead,1u); }
int aic8800_data_send_class(struct aic8800_data *d,const void *owner,const uint8_t *p,size_t n,uint64_t now,
    uint64_t deadline,int ahead,unsigned ac)
{
    if(!d||!d->initialized||d->owner!=owner||!p||n<14||
        n>AIC8800_DATA_ETHERNET_BYTES||now<d->last_now||deadline<=now||!linked(d)||!equal(p+6,d->wifi->mac,6))return 0;
    unsigned control=be16(p+12)==0x888e;
    /* An ordinary frame joins packed ordinary frames of the same association while none is lent to a transfer. */
    if(d->state==AIC8800_DATA_REQUEST&&!control&&!d->result.eapol&&!d->lent&&d->frames<AIC8800_DATA_AGGREGATE&&
        d->result.generation==d->wifi->association_generation&&port_open(d)&&be16(p+12)>=1536){
        pack(d,p,n,deadline,ahead,control?1u:ac);d->last_now=now;return 1;
    }
    if(d->state!=AIC8800_DATA_IDLE)return 0;
    const uint8_t pae[]={1,0x80,0xc2,0,0,3};
    if(control) {
        if(!eapol(p+14,n-14)||(!equal(p,d->wifi->target.bssid,6)&&!equal(p,pae,6))||
            d->next_sequence>=0x80000000u)return 0;
    }else if(!port_open(d)||be16(p+12)<1536)return 0;
    d->result=(struct aic8800_data_result){.generation=d->wifi->association_generation,.eapol=(uint8_t)control};
    if(control)d->result.sequence=d->next_sequence++;
    d->frames=0;d->lent=0;d->request_bytes=0;
    pack(d,p,n,deadline,ahead,control?1u:ac);
    if(control)put32(d->request+8,0x80000000u|d->result.sequence);
    d->last_now=now;d->completion_deadline=0;d->state=AIC8800_DATA_REQUEST;return 1;
}
/* The in-place pair (aic8800_data.h). An ordinary frame joins under the same conditions as in aic8800_data_send_class. */
static int joinable(const struct aic8800_data *d)
{
    if(!d||!d->initialized||d->lent||!port_open(d))return 0;
    return d->state==AIC8800_DATA_IDLE||(d->state==AIC8800_DATA_REQUEST&&!d->result.eapol&&
        d->frames<AIC8800_DATA_AGGREGATE&&d->result.generation==d->wifi->association_generation);
}
unsigned aic8800_data_room(const struct aic8800_data *d)
{ return joinable(d)?AIC8800_DATA_AGGREGATE-(d->state==AIC8800_DATA_IDLE?0u:d->frames):0u; }
uint8_t *aic8800_data_reserve(struct aic8800_data *d,const void *owner,size_t bytes)
{
    if(!joinable(d)||d->owner!=owner||bytes<14||bytes>AIC8800_DATA_ETHERNET_BYTES)return 0;
    /* The record, its 4-byte SDIO header and 28-byte descriptor before the payload, padded to 4 bytes, and
     * the transfer's 4-byte end mark (aic8800_data_lend) must fit the request. */
    const uint32_t at=d->state==AIC8800_DATA_IDLE||!d->frames?0u:d->ends[d->frames-1u];
    if(at+((payload_bytes(bytes)+32u+3u)&~(size_t)3)+4u>AIC8800_DATA_REQUEST_BYTES)return 0;
    return d->request+at+18;
}
int aic8800_data_commit(struct aic8800_data *d,const void *owner,size_t bytes,uint64_t now,uint64_t deadline,unsigned ac)
{
    uint8_t *f=aic8800_data_reserve(d,owner,bytes);
    if(!f||now<d->last_now||deadline<=now||!linked(d)||!equal(f+6,d->wifi->mac,6)||be16(f+12)<1536||
        be16(f+12)==0x888e)return 0;
    uint8_t *q=f-18;const size_t payload=payload_bytes(bytes),record=(payload+32u+3u)&~(size_t)3;
    memmove(q+12,f,14);header(d,q,payload,ac);memset(q+18+bytes,0,record-18-bytes);
    if(d->state==AIC8800_DATA_IDLE){
        d->result=(struct aic8800_data_result){.generation=d->wifi->association_generation};
        d->frames=0;d->lent=0;d->request_bytes=0;d->completion_deadline=0;d->state=AIC8800_DATA_REQUEST;
    }
    const unsigned i=d->frames;
    d->ends[i]=start_of(d,i)+(uint32_t)record;d->deadlines[i]=deadline;d->ahead[i]=0;++d->frames;
    if(!i||deadline<d->deadline)d->deadline=deadline;
    d->last_now=now;return 1;
}
unsigned aic8800_data_ahead(const struct aic8800_data *d)
{
    unsigned n=0;
    if(d&&d->state==AIC8800_DATA_REQUEST&&!d->result.eapol&&!d->lent)while(n<d->frames&&d->ahead[n])++n;
    return n;
}
unsigned aic8800_data_lend(struct aic8800_data *d,const void *owner,unsigned allowed)
{
    if(!d||!d->initialized||d->owner!=owner||d->state!=AIC8800_DATA_REQUEST||d->lent||!d->frames||!allowed)return 0;
    const unsigned count=allowed<d->frames?allowed:d->frames;
    /* The end mark: a zero-length header after the last frame lent, unless that frame ends a block. A transfer of
     * fewer frames than are packed saves the next frame's first bytes under the mark. The rest of the last block
     * is zero when no frame follows, and the following frame's bytes otherwise, which the chip reads past the mark
     * as it does the vendor's unused buffer. */
    const uint32_t end=d->ends[count-1u];size_t bytes=end;
    if(end%512u){
        if(count<d->frames)memcpy(d->mark_saved,d->request+end,4);
        memset(d->request+end,0,4);bytes+=4;
    }
    bytes=(bytes+511u)&~(size_t)511u;
    if(count==d->frames)memset(d->request+end,0,bytes-end);
    uint32_t hostid=0;
#ifdef SUNSTONE_RADIO_CEILING
    /* While the driver-level measurement transmits, its segment decides whether a transfer asks for a confirmation
     * (aic8800_ceiling.h) in place of confirm, so a segment without confirmations sends none. */
    if(aic8800_ceiling_active(d->ceiling,CEILING_TX))hostid=d->result.eapol?0u:aic8800_ceiling_hostid(d->ceiling);
    else
#endif
    if(!d->result.eapol&&d->confirm){
        if(d->confirm_next<AIC8800_DATA_CONFIRM_BASE||d->confirm_next>0x7fffffffu)d->confirm_next=AIC8800_DATA_CONFIRM_BASE;
        hostid=0x80000000u|d->confirm_next++;
    }
    if(hostid)put32(d->request+start_of(d,count-1u)+8,hostid);
    d->lent=count;d->request_bytes=bytes;return count;
}
int aic8800_data_sent(struct aic8800_data *d,const void *owner)
{
    if(!d||d->owner!=owner||d->state!=AIC8800_DATA_REQUEST||!d->lent)return 0;
    d->result.bus_transferred=1;++d->transfers;
    if(d->result.eapol){d->lent=0;d->frames=0;d->state=AIC8800_DATA_WAITING;return 1;}
    const unsigned count=d->lent;d->lent=0;d->frames_sent+=count;
    if(count<d->frames&&d->ends[count-1u]%512u)memcpy(d->request+d->ends[count-1u],d->mark_saved,4);
    compact(d,count,0);
    if(!d->frames){d->state=AIC8800_DATA_DONE;d->completion_deadline=d->deadline;}
    return 1;
}
/* The PHY data rate of a received record in Mbit/s, rounded down, from its header (the reference's struct hw_rxhdr,
 * aic8800_fdrv/rwnx_rx.h). Receive vector 1 starts at byte 12: the format in the low four bits (hal_desc.h FORMATMOD_*)
 * and the bandwidth code in the next three; the legacy rate code is the high four bits of byte 16, mapped as the
 * reference's legrates_lut (0 to 3 DSSS and CCK, 8 to 15 OFDM). The format's own vector follows at byte 18 (struct
 * rx_ht_vect, rx_vht_vect, rx_he_vect). An HT, VHT or HE rate is data subcarriers x coded bits per subcarrier x streams
 * / symbol time (IEEE 802.11-2020 tables 19-27, 21-30 and 27-64 onward). Returns 0 for a code the tables do not define. */
static uint32_t rx_rate(const uint8_t *p)
{
    static const uint8_t legacy[16]={1,2,5,11,0,0,0,0,48,24,12,6,54,36,18,9};
    static const uint8_t bits12[12]={6,12,18,24,36,48,54,60,72,80,90,100}; /* coded bits per subcarrier x 12 */
    static const uint16_t ht_carriers[4]={52,108,234,468},he_carriers[4]={234,468,980,1960};
    static const uint16_t ru_carriers[7]={24,48,102,234,468,980,1960};
    unsigned format=p[12]&15,bw=(p[12]>>4)&7,mcs,streams,carriers,symbol; /* symbol time in 0.1 us */
    if(format<2)return legacy[p[16]>>4];
    if(format<4){mcs=p[19]&0x7f;if(mcs>31||bw>3)return 0;streams=mcs/8+1;mcs%=8;carriers=ht_carriers[bw];symbol=(p[18]&4)?36:40;}
    else if(format==4){mcs=p[21]&15;streams=((p[21]>>4)&7)+1;if(mcs>9||bw>3)return 0;carriers=ht_carriers[bw];symbol=(p[18]&4)?36:40;}
    else if(format<=8) {
        unsigned gi=(p[18]>>2)&3,ru=p[23]>>5;mcs=p[24]&15;streams=((p[24]>>4)&7)+1;
        if(mcs>11||gi>2||(format==6||format==8?ru>6:bw>3))return 0;
        carriers=format==6||format==8?ru_carriers[ru]:he_carriers[bw];symbol=128+(8u<<gi);
        if(p[19]&4)carriers/=2; /* dual carrier modulation sends each bit twice */
    }else return 0;
    return (uint32_t)carriers*bits12[mcs]*streams*10u/(12u*symbol);
}
/* One A-MSDU subframe at MPDU offset at: DA, SA, big-endian MSDU length, then
 * an RFC 1042 SNAP MSDU with an ordinary EtherType. Every subframe except the
 * last is padded to four bytes, as in the reference receive path. Returns the
 * next subframe offset (end after the last), or 0 for a malformed subframe.
 * The DA must be local or a group address. This also rejects the forged
 * A-MSDU of CVE-2020-24588: when a plain MSDU's A-MSDU bit is set, its SNAP
 * header aa:aa:03:00:00:00 reads as a foreign unicast DA. Relaxing the DA
 * check would reopen that attack. */
static size_t subframe(const struct aic8800_data *d,const uint8_t *m,size_t at,size_t end)
{
    const uint8_t snap[]={0xaa,0xaa,3,0,0,0};
    if(end-at<22)return 0;
    size_t length=be16(m+at+12),used=14+length;
    if(length<8||length>end-at-14||length+6>AIC8800_DATA_ETHERNET_BYTES||!equal(m+at+14,snap,6)||
        be16(m+at+20)<1536||be16(m+at+20)==0x888e||(!(m[at]&1)&&!equal(m+at,d->wifi->mac,6)))return 0;
    if(used==end-at)return end;
    used=(used+3)&~(size_t)3;
    return used<=end-at?at+used:0;
}
enum rx_drop { RX_DROP_LENGTH, RX_DROP_UPLOAD, RX_DROP_MPDU, RX_DROP_INTERFACE, RX_DROP_HEADER, RX_DROP_SUBTYPE,
    RX_DROP_PAYLOAD };
_Static_assert(RX_DROP_PAYLOAD<AIC8800_DATA_RX_DROPS,"drop reasons");
#define DROP(reason) do{ ++d->rx_drop[reason]; return 0; }while(0)
/* Records this host refused until it matched the reference, counted where it now accepts them (aic8800_data rx_seen):
 * another station index; a receive error bit; a decryption status other than none or CCMP-128; a Protected bit that
 * disagrees with the decryption status; a transmitter other than the access point or a unicast receiver other than
 * this station; the port closed; unencrypted on a secured link; an EtherType below 1536. */
enum rx_seen { RX_SEEN_STATION, RX_SEEN_ERROR, RX_SEEN_DECRYPTION, RX_SEEN_PROTECTED, RX_SEEN_ADDRESS,
    RX_SEEN_PORT_CLOSED, RX_SEEN_UNENCRYPTED, RX_SEEN_ETHERTYPE };
_Static_assert(RX_SEEN_ETHERTYPE<AIC8800_DATA_RX_SEEN,"seen conditions");
#define SEEN(condition,reason) do{ if(condition)++d->rx_seen[reason]; }while(0)
int aic8800_data_tx_cfm(struct aic8800_data *d,const void *owner,const uint8_t *p,size_t record_bytes)
{
    if(!d||d->owner!=owner||d->state==AIC8800_DATA_FAULT||!p||record_bytes!=12)return 0;
    uint32_t status=le32(p+4),index=le32(p+8);
    /* Reference indexes modulo 256, which discards the hostid flag. Keep
     * all 31 sequence bits; bit31 may be retained or stripped by firmware. */
    if(d->state==AIC8800_DATA_WAITING&&(index&0x7fffffffu)==d->result.sequence&&status){
        d->result.raw_status=status;d->result.raw_index=index;d->result.firmware_status_valid=1;
        d->result.tx_done=(uint8_t)(status&1);d->result.retry_required=(uint8_t)((status>>1)&1);
        d->result.software_retry_required=(uint8_t)((status>>2)&1);d->result.acknowledged=(uint8_t)((status>>3)&1);
        d->state=AIC8800_DATA_DONE;d->completion_deadline=d->deadline;return 1;
    }
    if(d->confirm&&(index&0x7fffffffu)>=AIC8800_DATA_CONFIRM_BASE){
        ++d->confirmations;d->confirm_acked+=(status>>3)&1u;d->confirm_unacked+=(status>>1)&1u;
        d->confirm_unsent+=(status>>2)&1u;d->confirm_singles+=p[1]==1u;d->confirm_ampdu_sum+=p[1];
        return 1;
    }
#ifdef SUNSTONE_RADIO_CEILING
    if(aic8800_ceiling_confirmed(d->ceiling,index,status))return 1;
#endif
    return 0;
}
int aic8800_data_rx(struct aic8800_data *d,const void *owner,uint8_t *record,size_t record_bytes,
    aic8800_data_rx_fn cb,void *ctx)
{
    if(!d||d->owner!=owner||d->state==AIC8800_DATA_FAULT||!record||record_bytes<60||!linked(d))return 0;
    const size_t n=le16(record);
    if(n!=record_bytes-60||n<24)DROP(RX_DROP_LENGTH);
    const uint32_t flags=le32(record+48),status=le32(record+36);
    const unsigned decryption=(status>>2)&7;
    if(!(flags&0x40))DROP(RX_DROP_UPLOAD);
    if(flags&0x86)DROP(RX_DROP_MPDU);
    if(record[49]!=d->wifi->vif)DROP(RX_DROP_INTERFACE);
    SEEN(record[50]!=d->wifi->ap_index&&record[50]!=0xff,RX_SEEN_STATION);
    SEEN(status&0x3e0,RX_SEEN_ERROR);SEEN(decryption&&decryption!=3,RX_SEEN_DECRYPTION);
    uint8_t *m=record+60;const uint16_t fc=le16(m);
    if((fc&0x000f)!=8||(fc&0x0300)!=0x0200||(fc&0x0400)||(le16(m+22)&15))DROP(RX_DROP_HEADER);
    SEEN(!!(fc&0x4000)!=(decryption==3),RX_SEEN_PROTECTED);
    SEEN(!equal(m+10,d->wifi->target.bssid,6)||(!(m[4]&1)&&!equal(m+4,d->wifi->mac,6)),RX_SEEN_ADDRESS);
    if((fc&0x00f0)!=0&&(fc&0x00f0)!=0x0080)DROP(RX_DROP_SUBTYPE);
    size_t header=((fc&0x0080)?26:24)+((fc&0x8000)?4:0)+(decryption==1?4:decryption==2||decryption==3?8:0);
    const unsigned amsdu=(fc&0x0080)&&(m[24]&0x80);
    if(n<header+8)DROP(RX_DROP_LENGTH);
    const int unicast=!(m[4]&1),secured=d->wifi->target.security==AIC8800_WIFI_WPA2_PSK_CCMP;
    struct aic8800_data_frame frame={.generation=d->wifi->association_generation,
        .encrypted=(uint8_t)!!decryption,.vif=d->wifi->vif,.ap_index=d->wifi->ap_index,
        .sequence=le16(m+22),.tid=(fc&0x0080)?(uint8_t)(m[24]&15):0xffu,.amsdu=(uint8_t)!!amsdu,
        .reorder=(uint8_t)((flags>>5)&1u)};
    if(amsdu){
        SEEN(!port_open(d),RX_SEEN_PORT_CLOSED);SEEN(secured&&decryption!=3,RX_SEEN_UNENCRYPTED);
        for(size_t at=header;at<n;)if(!(at=subframe(d,m,at,n)))DROP(RX_DROP_PAYLOAD);
        for(size_t at=header;at<n;){
            const size_t length=be16(m+at+12),used=14+length,next=used==n-at?n:at+((used+3)&~(size_t)3);
            uint8_t hdr[12];memcpy(hdr,m+at,12);uint8_t *eth=m+at+8;memcpy(eth,hdr,12);
            frame.ethernet=eth;frame.bytes=(uint16_t)(length+6);
            if(cb&&SS_STACK_CALL(aic8800_data_rx.deliver, cb)(ctx,&frame,at!=header,next==n)<0)return -1;
            at=next;
        }
        goto stats;
    }
    const size_t bytes=n-header-8+14;
    if(bytes>AIC8800_DATA_ETHERNET_BYTES)DROP(RX_DROP_LENGTH);
    const unsigned type=be16(m+header+6),control=type==0x888e;
    if(control){if(!eapol(m+header+8,n-header-8))DROP(RX_DROP_PAYLOAD);}
    else{SEEN(!port_open(d),RX_SEEN_PORT_CLOSED);SEEN(secured&&decryption!=3,RX_SEEN_UNENCRYPTED);SEEN(type<1536,RX_SEEN_ETHERTYPE);}
    uint8_t da[6],sa[6],saved[12];memcpy(da,m+4,6);memcpy(sa,m+16,6);
    uint8_t *eth=m+header-6;
    if(control)memcpy(saved,eth,12);
    memcpy(eth,da,6);memcpy(eth+6,sa,6);
    frame.ethernet=eth;frame.bytes=(uint16_t)bytes;frame.eapol=(uint8_t)control;
    if(cb){
        int rc=SS_STACK_CALL(aic8800_data_rx.deliver, cb)(ctx,&frame,0,1);
        if(rc==0&&control){memcpy(eth,saved,12);return -2;}
        if(rc<0)return -1;
    }
stats:
    if(unicast){
        const uint32_t rate=rx_rate(record); /* unicast: group frames go at a basic rate */
        d->rx_rate=(uint8_t)(rate<255u?rate:255u);
        const unsigned format=record[12]&15,ampdu=record[3]>>6;
        if(!d->rx_mpdus||ampdu!=d->rx_ampdu_last)++d->rx_ampdus;
        d->rx_ampdu_last=(uint8_t)ampdu;++d->rx_mpdus;d->rx_rate_sum+=rate;d->rx_rssi_sum+=(int8_t)record[17];
        if(fc&0x0800)++d->rx_retries;
        d->rx_vector=record[12];d->rx_mcs=format<2?(uint8_t)(record[16]>>4):format<4?record[19]:format==4?record[21]:record[24];
    }
    return 1;
}
