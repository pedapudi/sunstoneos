#ifndef SUNSTONE_AIC8800_CEILING_H
#define SUNSTONE_AIC8800_CEILING_H
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
/* A driver-level measurement of what the AIC8800 firmware itself can move, with no IP stack on the data path
 * (SUNSTONE_RADIO_CEILING builds only; apps/board/radio.c runs it in place of the local exchange's phases, and
 * tools/lan_peer.py --ceiling is its peer).
 *
 * 1. TX: the radio owner packs prebuilt 1,500-byte IPv4 UDP datagrams to the peer, as many as the data worker takes (up
 *    to AIC8800_DATA_AGGREGATE), and the transport sends them under the vendor's flow control (each transfer carries
 *    what the free-buffer count less the reserve allows) and the segment's cap on the chip's buffers in use, if any
 *    (ceiling_segments). In segments with vo set, a small datagram in access category VO (TID 6) goes every
 *    CEILING_VO_US, ahead of the packed BE frames. In the segment with confirm set, the last frame of every transfer
 *    asks the firmware for a confirmation (host identifier bit 31, as the vendor does for EAPOL).
 * 2. RX: the peer sends UDP to the board as fast as it can; the network adapter counts each datagram and discards it.
 *
 * Every event is timed in microseconds on now_us from the ceiling's origin. Each datagram the board sends carries its id
 * and the time it was packed, so the peer can place the board's clock on its own. Each array keeps its first entries
 * when it fills; its count keeps counting.
 *
 * All functions are inline: the transport, the data worker and the adapter call them without linking another unit. */
#define CEILING_PORT 41730u            /* the local exchange's port (radio.c LAN_PORT), which the peer's host admits */
#define CEILING_MAGIC_TX 0x45435353u   /* "SSCE": a datagram the board sends */
#define CEILING_MAGIC_RX 0x58525353u   /* "SSRX": a datagram the peer sends */
/* The TX segments: length, the cap on the chip's buffers in use (0: none, the vendor's flow control alone; 16: the
 * transport's AIC8800_FRAME_CAP; 64: one full aggregate), VO frames, confirmations. Run 1796858714874382612-42528839
 * sent 530 frames a second with no cap while 125 of the chip's 127 buffers were in use. In run
 * 1796859109526203886-0eb940be every segment with VO frames sent about 410 BE frames a second whatever the cap, and the
 * last segment, at the cap of 16 with confirmations and no VO frame, 16,900; these segments separate the two. */
#define CEILING_SEGMENTS 6u
static const struct { uint32_t us; uint8_t cap, vo, confirm; } ceiling_segments[CEILING_SEGMENTS] = {
    {1000000u, 16u, 0u, 0u}, {1000000u, 16u, 1u, 0u}, {1000000u, 16u, 0u, 0u}, {1000000u, 16u, 0u, 1u},
    {1000000u, 0u, 0u, 0u}, {1000000u, 64u, 0u, 0u}};
#define CEILING_VO_US 10000u
#define CEILING_BE_IP_BYTES 1500u
#define CEILING_VO_IP_BYTES 100u
#define CEILING_HOSTID_BASE 0x1000u    /* above any EAPOL sequence number (aic8800_data.c next_sequence) */
#define CEILING_CREDITS 32768u
#define CEILING_TRANSFERS 16384u
#define CEILING_CONFIRMS 16384u
#define CEILING_READS 32768u
#define CEILING_RX_FRAMES 131072u
#define CEILING_VO 512u
enum aic8800_ceiling_mode { CEILING_OFF, CEILING_TX, CEILING_TX_DONE, CEILING_RX, CEILING_STOP, CEILING_STOPPED };
/* A free-buffer reading made for data: the count read, the frames the transfer after it carried (0: held), and the
 * hold's reason (1 at the reserve). */
struct aic8800_ceiling_credit { uint32_t us; uint8_t value, lent, reserve, pad; };
/* A data transfer's end: the ids of the first and last ceiling BE frames it carried (UINT32_MAX for none), its frames
 * and VO frames, and the host identifier asking for a confirmation (0 for none). */
struct aic8800_ceiling_transfer { uint32_t us, first, last, hostid; uint8_t frames, vo, pad[2]; };
struct aic8800_ceiling_confirm { uint32_t us, index, status; };
/* A receive read: its bytes. */
struct aic8800_ceiling_read { uint32_t us, bytes; };
/* A received peer datagram: the 802.11 sequence control (sequence number << 4 | fragment), the QoS TID (0xff for a
 * non-QoS frame), the read that carried it (its index, low 16 bits) and the peer's own sequence number. */
struct aic8800_ceiling_rx { uint16_t sequence, read; uint8_t tid, pad[3]; uint32_t peer; };
struct aic8800_ceiling_vo { uint32_t id, packed_us, cmd53_us; };
/* What the board sends the peer first: then each array's entries in this order, as many as it holds. */
struct aic8800_ceiling_head {
    uint32_t magic, bytes, version;
    uint32_t credits, transfers, confirms, reads, rx, vo;          /* counted */
    uint32_t tx_start_us, segment_us[CEILING_SEGMENTS], tx_end_us, rx_start_us, rx_end_us;
    uint32_t be_packed, vo_packed, hostids, rx_other, rx_amsdu, credit_pool, reserve, rx_dropped;
};
#define CEILING_HEAD_MAGIC 0x4c435353u /* "SSCL" */
#define CEILING_VERSION 1u
struct aic8800_ceiling {
    uint64_t (*now_us)(void);
    uint64_t origin_us;
    atomic_uint mode;
    uint8_t started, confirm, have_template, cap, vo_on, segment;
    uint32_t next_id, vo_next_us, hostid_next;
    /* The peer's Ethernet header and IPv4 addresses, from the board's own TCP frames to it; erased with the ceiling. */
    uint8_t ethernet[14], source[4], destination[4];
    uint8_t scratch[14u+CEILING_BE_IP_BYTES]; /* the datagram being packed */
    struct aic8800_ceiling_head head;
    struct aic8800_ceiling_credit credit[CEILING_CREDITS];
    struct aic8800_ceiling_transfer transfer[CEILING_TRANSFERS];
    struct aic8800_ceiling_confirm confirmation[CEILING_CONFIRMS];
    struct aic8800_ceiling_read read[CEILING_READS];
    struct aic8800_ceiling_rx rx[CEILING_RX_FRAMES];
    struct aic8800_ceiling_vo vo[CEILING_VO];
};
static inline uint32_t aic8800_ceiling_us(const struct aic8800_ceiling *c){return (uint32_t)(c->now_us()-c->origin_us);}
static inline void aic8800_ceiling_start(struct aic8800_ceiling *c,uint64_t (*now_us)(void))
{
    memset(c,0,sizeof(*c));c->now_us=now_us;c->origin_us=now_us();c->hostid_next=CEILING_HOSTID_BASE;
    c->head.magic=CEILING_HEAD_MAGIC;c->head.version=CEILING_VERSION;
}
static inline int aic8800_ceiling_active(const struct aic8800_ceiling *c,unsigned mode)
{return c&&atomic_load_explicit(&c->mode,memory_order_acquire)==mode;}
static inline void aic8800_ceiling_credit_read(struct aic8800_ceiling *c,unsigned value,unsigned lent,int reserve)
{
    if(!c||!aic8800_ceiling_active(c,CEILING_TX))return;
    const uint32_t i=c->head.credits++;
    if(i<CEILING_CREDITS)c->credit[i]=(struct aic8800_ceiling_credit){aic8800_ceiling_us(c),(uint8_t)value,
        (uint8_t)(lent<255u?lent:255u),(uint8_t)!!reserve,0};
}
static inline uint32_t aic8800_ceiling_word(const uint8_t *p){return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
/* The ceiling datagram's id and kind in a packed frame's record (aic8800_data.c pack: its 4-byte SDIO header and
 * 28-byte host descriptor, then the IPv4 header at byte 32): 0 when the frame is not one. */
static inline int aic8800_ceiling_frame(const uint8_t *record,uint32_t *id,uint8_t *vo)
{
    const uint8_t *ip=record+32;
    if(record[24]!=8||record[25]!=0||ip[0]!=0x45||ip[9]!=17||aic8800_ceiling_word(ip+28)!=CEILING_MAGIC_TX)return 0;
    *id=aic8800_ceiling_word(ip+32);*vo=ip[40];return 1;
}
/* A data transfer has ended: request holds its lent frames, ends[i] the end of the i-th frame's record. */
static inline void aic8800_ceiling_sent(struct aic8800_ceiling *c,const uint8_t *request,const uint32_t *ends,unsigned lent)
{
    if(!c||!aic8800_ceiling_active(c,CEILING_TX)||!lent)return;
    const uint32_t us=aic8800_ceiling_us(c);
    struct aic8800_ceiling_transfer x={us,UINT32_MAX,UINT32_MAX,0,(uint8_t)lent,0,{0,0}};
    for(unsigned i=0;i<lent;++i){
        const uint8_t *q=request+(i?ends[i-1u]:0u);uint32_t id;uint8_t vo;
        if(!aic8800_ceiling_frame(q,&id,&vo))continue;
        if(vo){++x.vo;if(id<CEILING_VO)c->vo[id].cmd53_us=us;continue;}
        if(x.first==UINT32_MAX)x.first=id;
        x.last=id;
    }
    const uint32_t hostid=aic8800_ceiling_word(request+(lent>1u?ends[lent-2u]:0u)+8);
    if(hostid&0x80000000u)x.hostid=hostid;
    const uint32_t i=c->head.transfers++;
    if(i<CEILING_TRANSFERS)c->transfer[i]=x;
}
/* The host identifier for the last frame of a transfer being lent, or 0 for none. */
static inline uint32_t aic8800_ceiling_hostid(struct aic8800_ceiling *c)
{
    if(!c||!c->confirm||!aic8800_ceiling_active(c,CEILING_TX))return 0;
    ++c->head.hostids;return 0x80000000u|c->hostid_next++;
}
static inline int aic8800_ceiling_confirmed(struct aic8800_ceiling *c,uint32_t index,uint32_t status)
{
    if(!c||c->hostid_next==CEILING_HOSTID_BASE)return 0;
    const uint32_t i=c->head.confirms++;
    if(i<CEILING_CONFIRMS)c->confirmation[i]=(struct aic8800_ceiling_confirm){aic8800_ceiling_us(c),index,status};
    return 1;
}
static inline void aic8800_ceiling_read_started(struct aic8800_ceiling *c,uint32_t bytes)
{
    if(!c||!aic8800_ceiling_active(c,CEILING_RX))return;
    const uint32_t i=c->head.reads++;
    if(i<CEILING_READS)c->read[i]=(struct aic8800_ceiling_read){aic8800_ceiling_us(c),bytes};
}
/* A received Ethernet frame while the RX measurement runs: counted and taken (1) when it is the peer's datagram. */
static inline int aic8800_ceiling_received(struct aic8800_ceiling *c,const uint8_t *p,unsigned bytes,uint16_t sequence,
    uint8_t tid,int amsdu)
{
    if(!c||!aic8800_ceiling_active(c,CEILING_RX))return 0;
    if(bytes<14u+20u+8u+8u||p[12]!=8||p[13]!=0||p[14]!=0x45||p[23]!=17||
       ((unsigned)p[36]<<8|p[37])!=CEILING_PORT||aic8800_ceiling_word(p+42)!=CEILING_MAGIC_RX){++c->head.rx_other;return 0;}
    const uint32_t i=c->head.rx++;
    if(amsdu)++c->head.rx_amsdu;
    if(i<CEILING_RX_FRAMES)c->rx[i]=(struct aic8800_ceiling_rx){sequence,(uint16_t)(c->head.reads?c->head.reads-1u:0u),tid,
        {0,0,0},aic8800_ceiling_word(p+46)};
    return 1;
}
/* The report's length, and its bytes from offset at: the head, then each array's kept entries. */
static inline uint32_t aic8800_ceiling_kept(uint32_t counted,uint32_t capacity){return counted<capacity?counted:capacity;}
static inline uint32_t aic8800_ceiling_report_bytes(struct aic8800_ceiling *c)
{
    const struct aic8800_ceiling_head *h=&c->head;
    c->head.bytes=(uint32_t)(sizeof(*h)+aic8800_ceiling_kept(h->credits,CEILING_CREDITS)*sizeof(c->credit[0])+
        aic8800_ceiling_kept(h->transfers,CEILING_TRANSFERS)*sizeof(c->transfer[0])+
        aic8800_ceiling_kept(h->confirms,CEILING_CONFIRMS)*sizeof(c->confirmation[0])+
        aic8800_ceiling_kept(h->reads,CEILING_READS)*sizeof(c->read[0])+
        aic8800_ceiling_kept(h->rx,CEILING_RX_FRAMES)*sizeof(c->rx[0])+aic8800_ceiling_kept(h->vo,CEILING_VO)*sizeof(c->vo[0]));
    return c->head.bytes;
}
static inline unsigned aic8800_ceiling_report(const struct aic8800_ceiling *c,uint32_t at,uint8_t *out,unsigned n)
{
    const struct aic8800_ceiling_head *h=&c->head;
    const struct {const void *p;uint32_t bytes;} part[]={{h,sizeof(*h)},
        {c->credit,aic8800_ceiling_kept(h->credits,CEILING_CREDITS)*(uint32_t)sizeof(c->credit[0])},
        {c->transfer,aic8800_ceiling_kept(h->transfers,CEILING_TRANSFERS)*(uint32_t)sizeof(c->transfer[0])},
        {c->confirmation,aic8800_ceiling_kept(h->confirms,CEILING_CONFIRMS)*(uint32_t)sizeof(c->confirmation[0])},
        {c->read,aic8800_ceiling_kept(h->reads,CEILING_READS)*(uint32_t)sizeof(c->read[0])},
        {c->rx,aic8800_ceiling_kept(h->rx,CEILING_RX_FRAMES)*(uint32_t)sizeof(c->rx[0])},
        {c->vo,aic8800_ceiling_kept(h->vo,CEILING_VO)*(uint32_t)sizeof(c->vo[0])}};
    unsigned done=0;
    for(unsigned k=0;k<sizeof(part)/sizeof(part[0])&&done<n;++k){
        if(at>=part[k].bytes){at-=part[k].bytes;continue;}
        const uint32_t take=part[k].bytes-at<n-done?part[k].bytes-at:n-done;
        memcpy(out+done,(const uint8_t *)part[k].p+at,take);done+=take;at=0;
    }
    return done;
}
#endif
