/* Native normal-mode D80 management and passive scan. Published ABI/sequence
 * references and explicit RF/channel admission are in docs/radio-wifi.md. */
#include "aic8800_wifi.h"
#include "aic8800_wire.h"
#include "a733_range.h"
#include <string.h>
/* Startup runs in the vendor's order for the D80 (rwnx_cfg80211_init, then ndo_open, in rwnx_main.c): stack start and
 * firmware version, the RF setup, MAC, reset, version, ME configuration, channels, start, coexistence (station), then
 * the interface. The vendor's IP-camera build (CONFIG_FOR_IPCAM, which the Allwinner build enables) also sends a
 * channel-access request after the channels (aic_ipc_setting); this driver does not, so the station contends with the
 * access point's advertised EDCA parameters, as IEEE 802.11 requires. docs/radio-wifi.md lists each message. */
enum { STACK_START, FW_VERSION, POWER, CALIBRATE, MAC, RESET, VERSION, ME_CONFIG, CHANNELS, START,
    COEX, ADD_IF, SCAN, CONNECT, DISCONNECT, PROBE };
/* PROBE is MM_GET_STA_INFO_REQ (0x75, sta_idx; rwnx_msg_tx.c rwnx_send_get_sta_info_req): an answer shows the firmware
 * alive and carries the station's transmit rate and failed transmissions (lmac_msg.h struct mm_get_sta_info_cfm). */
static const uint16_t ids[]={0x7b,0x80,0x77,0x69,0x73,0,4,0x1400,0x1402,2,0x65,6,0x1000,0x1800,0x1803,0x75};
static const uint16_t sizes[]={4,1,69,24,4,0,0,112,254,72,16,10,376,320,4,1};
#define le16 aic8800_le16
#define le32 aic8800_le32
#define put16 aic8800_put16
#define put32 aic8800_put32
void aic8800_wifi_stop(struct aic8800_wifi *w,const void *owner,enum aic8800_wifi_error e)
{
    if(!w||!w->initialized||w->owner!=owner||w->state==AIC8800_WIFI_FAULT)return;
    w->error=e;w->state=AIC8800_WIFI_FAULT;
}
void aic8800_wifi_observe(struct aic8800_wifi *w,const void *owner,uint64_t now)
{
    if(!w||!w->initialized||w->owner!=owner||w->state==AIC8800_WIFI_FAULT)return;
    int active=w->state==AIC8800_WIFI_PREPARING||w->state==AIC8800_WIFI_REQUEST||w->state==AIC8800_WIFI_WAITING;
    uint64_t limit=active?w->deadline:0;
    if(active&&w->command_deadline&&w->command_deadline<limit)limit=w->command_deadline;
    if(w->completion_deadline&&(!limit||w->completion_deadline<limit))limit=w->completion_deadline;
    if(now<w->last_now||(limit&&now>=limit))aic8800_wifi_stop(w,owner,AIC8800_WIFI_TIME_ERROR);
    else {w->last_now=now;w->completion_deadline=0;}
}
int aic8800_wifi_init(struct aic8800_wifi *w,const struct aic8800_wifi_config *c)
{
    if(!a733_span_excl(w,sizeof(*w))||!a733_span_excl(c,sizeof(*c))||
        a733_extents_overlap_prechecked((uintptr_t)w,sizeof(*w),(uintptr_t)c,sizeof(*c))||w->initialized||
        c->profile!=1||!c->rf_profile_record||!c->channel_policy_record||
        !c->channel_count||c->channel_count>AIC8800_WIFI_CHANNELS||c->power_save>AIC8800_WIFI_POWER_DYNAMIC||
        c->he>1u||c->reserved[0]||c->reserved[1])return 0;
    unsigned bands[2]={0};
    for(unsigned i=0;i<c->channel_count;++i) {
        const struct aic8800_wifi_channel *v=&c->channels[i];
        if(v->band>1||(v->flags!=1&&v->flags!=5)||
            (!v->band&&!((v->frequency>=2412&&v->frequency<=2472&&(v->frequency-2412)%5==0)||v->frequency==2484))||
            (v->band&&(v->frequency<5000||v->frequency>5900||v->frequency%5)))return 0;
        if(++bands[v->band]>(v->band?28u:14u))return 0;
        for(unsigned j=0;j<i;++j)if(c->channels[j].frequency==v->frequency)return 0;
    }
    memset(w,0,sizeof(*w));w->config=*c;w->initialized=1;return 1;
}
int aic8800_wifi_claim(struct aic8800_wifi *w,const void *owner,uint64_t now,uint64_t deadline,uint64_t ticks_per_ms)
{
    if(!w||!w->initialized||w->owner||!owner||w->state!=AIC8800_WIFI_NEW||deadline<=now||!ticks_per_ms||
        ticks_per_ms>UINT64_MAX/AIC8800_WIFI_CONFIRM_MS)return 0;
    w->owner=owner;w->last_now=now;w->deadline=deadline;w->confirm_ticks=AIC8800_WIFI_CONFIRM_MS*ticks_per_ms;
    w->state=AIC8800_WIFI_PREPARING;return 1;
}
int aic8800_wifi_waiting_for_confirmation(const struct aic8800_wifi *w)
{
    return w->state==AIC8800_WIFI_WAITING &&
        !(w->phase==SCAN && w->associated_scan && w->summary.accepted);
}
static int station_up(const struct aic8800_wifi *w)
{
    return w->link==AIC8800_WIFI_ASSOCIATED_OPEN||w->link==AIC8800_WIFI_SECURITY_PENDING||
        w->link==AIC8800_WIFI_SECURED;
}
int aic8800_wifi_associated(const struct aic8800_wifi *w)
{ return w&&w->state!=AIC8800_WIFI_FAULT&&station_up(w); }
int aic8800_wifi_command_pending(const struct aic8800_wifi *w)
{
    return w->state==AIC8800_WIFI_PREPARING||w->state==AIC8800_WIFI_REQUEST||aic8800_wifi_waiting_for_confirmation(w);
}
int aic8800_wifi_permit_initiation(struct aic8800_wifi *w,const void *owner,unsigned channel_index)
{
    if(!w||!w->initialized||w->owner!=owner||w->state!=AIC8800_WIFI_READY||channel_index>=w->config.channel_count)return 0;
    struct aic8800_wifi_channel *c=&w->config.channels[channel_index];
    if(c->flags&4u)return 0;
    c->flags&=(uint8_t)~1u;w->probe_wildcard=1;return 1;
}
int aic8800_wifi_scan_channels(struct aic8800_wifi *w,const void *owner,uint64_t now,uint64_t deadline,uint64_t mask)
{
    _Static_assert(AIC8800_WIFI_CHANNELS<=64u,"a scan's channel mask is 64 bits");
    if(!w||!w->initialized||!mask||(w->config.channel_count<64u&&mask>>w->config.channel_count))return 0;
    const int ok=aic8800_wifi_scan(w,owner,now,deadline);
    if(ok)w->scan_mask=mask;
    return ok;
}
int aic8800_wifi_scan(struct aic8800_wifi *w,const void *owner,uint64_t now,uint64_t deadline)
{
    if(!w||!w->initialized||w->owner!=owner||w->state!=AIC8800_WIFI_READY||
        (w->link!=AIC8800_WIFI_LINK_DOWN&&w->link!=AIC8800_WIFI_SECURED&&w->link!=AIC8800_WIFI_ASSOCIATED_OPEN)||
        now<w->last_now||deadline<=now)return 0;
    w->associated_scan=(uint8_t)station_up(w);
    w->last_now=now;w->deadline=deadline;w->command_deadline=0;w->phase=SCAN;w->scan_done=0;w->scan_mask=0;
    w->summary=(struct aic8800_wifi_scan_summary){.vif=w->vif};w->state=AIC8800_WIFI_PREPARING;return 1;
}
int aic8800_wifi_connect(struct aic8800_wifi *w,const void *owner,const struct aic8800_wifi_target *target,
    uint64_t now,uint64_t deadline)
{
    if(!w||!w->initialized||w->owner!=owner||w->state!=AIC8800_WIFI_READY||
        w->link!=AIC8800_WIFI_LINK_DOWN||w->association_generation==UINT64_MAX||!a733_span_excl(target,sizeof(*target))||
        a733_extents_overlap_prechecked((uintptr_t)w,sizeof(*w),(uintptr_t)target,sizeof(*target))||!target->connection_authority||!target->beacon_evidence||
        target->channel_index>=w->config.channel_count||!target->ssid_bytes||target->ssid_bytes>32||
        (target->security!=AIC8800_WIFI_OPEN&&target->security!=AIC8800_WIFI_WPA2_PSK_CCMP)||
        (target->bssid[0]&1)||now<w->last_now||deadline<=now)return 0;
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=target->bssid[i];if(!any)return 0;
    ++w->association_generation;w->target=*target;w->last_now=now;w->deadline=deadline;w->command_deadline=0;
    w->station_accepted=w->station_indicated=0;w->pktloss_detected=0;w->off_channel=w->associated_scan=0;w->phase=CONNECT;w->link=AIC8800_WIFI_CONNECTING;
    w->state=AIC8800_WIFI_PREPARING;return 1;
}
int aic8800_wifi_disconnect(struct aic8800_wifi *w,const void *owner,uint16_t reason,uint64_t now,uint64_t deadline)
{
    if(!w||!w->initialized||w->owner!=owner||w->state!=AIC8800_WIFI_READY||
        (w->link!=AIC8800_WIFI_ASSOCIATED_OPEN&&w->link!=AIC8800_WIFI_SECURITY_PENDING&&w->link!=AIC8800_WIFI_SECURED)||
        !reason||now<w->last_now||deadline<=now)return 0;
    w->disconnect_reason=reason;w->last_now=now;w->deadline=deadline;w->command_deadline=0;
    w->station_accepted=w->station_indicated=0;w->phase=DISCONNECT;w->link=AIC8800_WIFI_DISCONNECTING;
    w->state=AIC8800_WIFI_PREPARING;return 1;
}
int aic8800_wifi_probe(struct aic8800_wifi *w,const void *owner,uint64_t now,uint64_t deadline)
{
    if(!w||!w->initialized||w->owner!=owner||w->state!=AIC8800_WIFI_READY||
        (w->link!=AIC8800_WIFI_ASSOCIATED_OPEN&&w->link!=AIC8800_WIFI_SECURED)||now<w->last_now||deadline<=now)return 0;
    w->last_now=now;w->deadline=deadline;w->command_deadline=0;w->probe_answered=0;w->probing=1;w->phase=PROBE;
    w->state=AIC8800_WIFI_PREPARING;return 1;
}
/* The width both sides support: the access point's operating width (HT operation, element 61: a secondary channel
 * offset with any width allowed gives 40 MHz; VHT operation, element 192: channel width 1 or more gives 80 MHz or
 * wider), limited to the widths ME_CONFIG offers, 40 MHz on 2.4 GHz and 80 MHz on 5 GHz. The highest MCS the access
 * point and the station both support: HE capabilities (extension element 35) 11, VHT capabilities (191) 9, HT
 * capabilities (45) 7. The MCS the RSSI supports is the highest whose minimum input sensitivity in IEEE 802.11-2020 (Table 27-51 for
 * HE; the VHT and HT tables agree for the MCS they share) the RSSI meets: -82 dBm for MCS 0 to -52 dBm for MCS 11 at
 * 20 MHz, 3 dB more for each doubling of the width. Rate uses one spatial stream and the selected mode's data-tone
 * count and symbol duration. HE assumes the 0.8 us guard interval. HT and VHT use short GI if the AP advertises it.
 * A network heard below MCS 0 counts its legacy floor, 1 Mbit/s, so it still ranks by RSSI. */
uint32_t aic8800_wifi_expected_kbit(uint8_t band,int he_enabled,int rssi_dbm,const uint8_t *ies,size_t bytes,unsigned *width_mhz)
{
    static const int8_t sensitivity[12]={-82,-79,-77,-74,-70,-66,-65,-64,-59,-57,-54,-52};
    static const uint32_t kbit20[12]={8600,17200,25800,34400,51600,68800,77400,86000,103200,114700,129000,143400};
    unsigned width=20,ap_width=20,top=0,ht_sgi=0,vht_sgi=0;
    int ht40=0,vht80=0,has_ht=0,has_vht=0,has_he=0;
    for(size_t at=0;ies&&at+2<=bytes&&ies[at+1]<=bytes-at-2;at+=2u+ies[at+1]){
        const uint8_t id=ies[at],n=ies[at+1];const uint8_t *v=ies+at+2;
        if(id==45){has_ht=1;if(n)ht_sgi=(v[0]>>5)&3u;}
        else if(id==191){has_vht=band!=0;if(n)vht_sgi=(v[0]>>5)&1u;}
        else if(id==255&&n>=1&&v[0]==35)has_he=he_enabled!=0;
        else if(id==61&&n>=2&&(v[1]&3u)&&(v[1]&4u))ht40=1;
        else if(id==192&&n>=1&&v[0]>=1)vht80=1;
    }
    if(ht40)ap_width=40;
    if(vht80&&band&&(has_vht||has_he))ap_width=80;
    width=ap_width<(band?80u:40u)?ap_width:(band?80u:40u);
    top=has_he?11u:has_vht?(width==20?8u:9u):has_ht?7u:0u;
    const int step=width==80?6:width==40?3:0;
    int mcs=-1;
    for(int i=0;i<=(int)top;++i)if(rssi_dbm>=sensitivity[i]+step)mcs=i;
    if(width_mhz)*width_mhz=width;
    if(mcs<0||(!has_ht&&!has_he&&!has_vht))return mcs<0?1000u:54000u;
    if(!has_he){
        static const uint8_t bits12[10]={6,12,18,24,36,48,54,60,72,80};
        const unsigned tones=width==80?234u:width==40?108u:52u;
        const unsigned short_gi=width==80?vht_sgi:width==40?(ht_sgi>>1):(ht_sgi&1u);
        return tones*bits12[mcs]*10000u/(12u*(short_gi?36u:40u));
    }
    const uint32_t tones=width==80?980u:width==40?468u:234u;
    return (uint32_t)((uint64_t)kbit20[mcs]*tones/234u);
}
uint32_t aic8800_wifi_rate_kbit(uint32_t info)
{
    static const uint16_t legacy[16]={1000,2000,5500,11000,0,0,0,0,48000,24000,12000,6000,54000,36000,18000,9000};
    static const uint8_t bits12[12]={6,12,18,24,36,48,54,60,72,80,90,100}; /* coded bits per subcarrier x 12 */
    static const uint16_t ht_carriers[4]={52,108,234,468},he_carriers[4]={234,468,980,1960};
    const unsigned mcs=info&0x7f,bw=(info>>7)&3u,gi=(info>>9)&3u,format=(info>>11)&7u;
    unsigned streams,index,carriers,symbol; /* symbol time in 0.1 us */
    if(format==0)return legacy[mcs&15u];
    if(format==2||format==3){
        if(mcs>31||bw>1)return 0;
        streams=mcs/8+1;index=mcs%8;carriers=ht_carriers[bw];symbol=(gi&1u)?36u:40u;
    }else if(format==4){
        streams=((mcs>>4)&7u)+1;index=mcs&15u;carriers=ht_carriers[bw];symbol=(gi&1u)?36u:40u;
        if(index>9)return 0;
    }else if(format==5||format==6){
        streams=((mcs>>4)&7u)+1;index=mcs&15u;carriers=he_carriers[bw];symbol=128u+(8u<<gi);
        if(index>11||gi>2)return 0;
    }else return 0;
    return carriers*bits12[index]*streams*10000u/(12u*symbol);
}
static void channel(uint8_t *p,const struct aic8800_wifi_channel *c)
{put16(p,c->frequency);p[2]=c->band;p[3]=c->flags;p[4]=(uint8_t)c->max_power_dbm;}
void aic8800_wifi_step(struct aic8800_wifi *w,const void *owner,uint64_t now)
{
    if(!w||!w->initialized||w->owner!=owner)return;
    aic8800_wifi_observe(w,owner,now);if(w->state!=AIC8800_WIFI_PREPARING)return;
    if(w->phase>PROBE||w->confirm_ticks>UINT64_MAX-now){aic8800_wifi_stop(w,owner,AIC8800_WIFI_TIME_ERROR);return;}
    for(unsigned i=0;i<512;++i)w->request[i]=0;
    uint16_t id=ids[w->phase],size=sizes[w->phase];uint8_t *p=w->request+16;
    aic8800_sdio_command_header(w->request,id,size);
    switch(w->phase) {
    /* is_stack_start, then set_vendor_info bit 5, as rwnx_cfg80211_init sends it for the D80; no firmware log. */
    case STACK_START:p[0]=1;p[2]=1u<<5;break;
    case POWER: {
        /* The levels the vendor sends: its D80 user configuration (aic_userconfig_8800d80.txt) parsed over the built-in
         * defaults, then the 2.4 GHz part copied into the sent table (rwnx_plat_userconfig_parsing). Up to 18 dBm. */
        static const uint8_t power[69]={1,
            18,18,18,18,18,18,18,18,16,16,15,15,
            18,18,18,18,16,16,15,15,14,14,
            18,18,18,18,16,16,15,15,14,14,13,13,
            128,128,128,128,18,18,18,18,16,16,15,15,
            18,18,18,18,16,16,15,15,14,14,
            18,18,18,18,16,16,14,14,13,13,12,12};
        for(unsigned i=0;i<69;++i)p[i]=power[i];
        break;
    }
    case CALIBRATE:put32(p,0x0f8f);put32(p+4,0x0f0f);put32(p+8,0x0c34c008);put32(p+16,0x264203);break;
    case MAC:put32(p,1);break;
    case ME_CONFIG: {
        /* The capabilities the source sends for the D80 (rwnx_send_me_config_req from the band capabilities that
         * rwnx_handle_dynparams sets in rwnx_mod_params.c, with its default module parameters: one stream, LDPC, RX STBC,
         * short GI, 20/40 MHz and, for the D80, 80 MHz and short GI 80, A-MSDU size 2, beamformee). The firmware builds
         * the association request's HT, VHT and HE elements from these fields. Derivation in docs/radio-wifi.md. */
        static const uint8_t ht[19]={0x63,0x09,0x1f, 0xff,0,0,0,0x01,0,0,0,0,0,150,0,0x01,0,0,0};
        static const uint8_t he[55]={0,0,0x02,0,0,0, 0x06,0xe0,0x2b,0x58,0x0d,0xc0,0xcf,0x04,0x02,0x30,0,0,
            0xfe,0xff,0xfe,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff, 0x38,0x1c,0xc7,0x07};
        for(unsigned i=0;i<sizeof(ht);++i)p[i]=ht[i];
        /* VHT capabilities: the source's word 0x03987132 less MU beamformer (bit 19). A station is never an MU
         * beamformer; the source claims one only because the firmware-feature check that would clear it is compiled
         * out. */
        put32(p+32,0x03907132);put16(p+36,0xfffe);put16(p+38,390);put16(p+40,0xfffe);put16(p+42,390);
        for(unsigned i=0;i<sizeof(he);++i)p[44+i]=he[i];
        /* The vendor's 1,000 ms frame lifetime (RWNX_TX_LIFETIME_MS), phy_bw_max 80 MHz, then HT, VHT and HE
         * supported. ps_on and dpsm follow the admitted power mode, which VERSION cleared without the PS feature;
         * antenna diversity is on when the firmware offers it (MM_FEAT_ANT_DIV_BIT, 18), as the vendor's default. */
        /* he_supp follows the configuration (include/aic8800_wifi.h he); the vendor sends 1. */
        put16(p+100,1000);p[102]=2;p[103]=p[104]=1;p[105]=w->config.he;
        p[107]=w->power_mode!=AIC8800_WIFI_POWER_OFF;p[108]=(uint8_t)(w->version[5]>>18&1u);
        p[109]=w->power_mode==AIC8800_WIFI_POWER_DYNAMIC;break;
    }
    case CHANNELS: {
        unsigned counts[2]={0};
        for(unsigned i=0;i<w->config.channel_count;++i) {
            const struct aic8800_wifi_channel *c=&w->config.channels[i];
            channel(p+(c->band?84:0)+6*counts[c->band]++,c);
        }
        p[252]=(uint8_t)counts[0];p[253]=(uint8_t)counts[1];break;
    }
    /* U-APSD timeout 300 ms only when the firmware offers U-APSD (MM_FEAT_UAPSD_BIT, 3), as rwnx_handle_dynparams. */
    case START:put32(p+64,(w->version[5]>>3&1u)?300u:0u);put16(p+68,20);break;
    /* Bluetooth on and null-CTS protection, as ndo_open sends it for a station (rwnx_send_coex_req(hw,0,1)). */
    case COEX:p[0]=1;p[2]=1;break;
    case ADD_IF:for(unsigned i=0;i<6;++i)p[2+i]=w->mac[i];break;
    case SCAN:
        if(w->scan_mask){
            unsigned n=0;
            for(unsigned i=0;i<w->config.channel_count;++i)if(w->scan_mask>>i&1u)channel(p+6*n++,&w->config.channels[i]);
            p[367]=(uint8_t)n;
        }
        else{for(unsigned i=0;i<w->config.channel_count;++i)channel(p+i*6,&w->config.channels[i]);p[367]=(uint8_t)w->config.channel_count;}
        p[368]=w->probe_wildcard; /* slot 0 stays zero: length 0, the wildcard */
        for(unsigned i=0;i<6;++i)p[352+i]=255;
        p[366]=w->vif;
        /* NO_IR is mandatory on every channel. Zero SSIDs/IEs are additional
         * source passive-profile conditions, not a substitute for that flag. */
        break;
    case CONNECT: {
        p[0]=w->target.ssid_bytes;
        for(unsigned i=0;i<w->target.ssid_bytes;++i)p[1+i]=w->target.ssid[i];
        for(unsigned i=0;i<6;++i)p[34+i]=w->target.bssid[i];
        channel(p+40,&w->config.channels[w->target.channel_index]);p[61]=w->vif;
        /* Host-controlled port with unencrypted control-port frames, and U-APSD for voice only, the vendor's
         * uapsd_queues default (rwnx_mod_params.c). DISABLE_HT (bit 2) stays
         * clear: the source sets it only for WEP or TKIP pairwise ciphers (rwnx_send_sm_connect_req), and with it the
         * firmware associates without HT whatever ME_CONFIG claims. Source control-port ethertype is network-endian,
         * unlike ABI integers. */
        put32(p+48,3);p[52]=0x88;p[53]=0x8e;p[60]=1;
        if(w->target.security==AIC8800_WIFI_WPA2_PSK_CCMP) {
            static const uint8_t rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
            put32(p+48,11);put16(p+54,sizeof(rsn));
            for(unsigned i=0;i<sizeof(rsn);++i)p[64+i]=rsn[i];
        }
        break;
    }
    case DISCONNECT:put16(p,w->disconnect_reason);p[2]=w->vif;break;
    case PROBE:p[0]=w->ap_index;break;
    default:break;
    }
    w->expected_cfm=w->phase==SCAN?0x1009:(uint16_t)(id+1);
    w->command_deadline=now+w->confirm_ticks;
    if(w->command_deadline>w->deadline)w->command_deadline=w->deadline;
    w->state=AIC8800_WIFI_REQUEST;
}
int aic8800_wifi_sent(struct aic8800_wifi *w,const void *owner)
{
    if(!w||!w->initialized||w->owner!=owner||w->state!=AIC8800_WIFI_REQUEST)return 0;
    w->state=AIC8800_WIFI_WAITING;return 1;
}
/* A scan result is whatever a nearby station transmitted, relayed by the firmware, so a result this worker cannot use
 * is skipped and counted by reason, as the reference passes it to cfg80211, which drops it; it never stops the worker.
 * The last skipped result's frequency, band and message length are kept for the record; nothing identifying is. */
static int skip_result(struct aic8800_wifi *w,enum aic8800_wifi_skip reason,const uint8_t *p,size_t n)
{
    struct aic8800_wifi_scan_skips *s=&w->skips;
    if(s->by_reason[reason]<UINT32_MAX)++s->by_reason[reason];
    if(w->summary.skipped<UINT32_MAX)++w->summary.skipped;
    s->last_reason=(uint8_t)reason;s->last_bytes=n>UINT16_MAX?UINT16_MAX:(uint16_t)n;
    s->last_frequency=n>=6?le16(p+4):0;s->last_band=n>=7?p[6]:0xff;
    return 0;
}
static int scan_result(struct aic8800_wifi *w,const struct aic8800_sdio_response *r)
{
    const uint8_t *p=r->parameters;size_t n=r->parameter_bytes;
    if(n<12)return skip_result(w,AIC8800_WIFI_SKIP_SHORT,p,n);
    uint16_t length=le16(p),freq=le16(p+4);int found=0;
    for(unsigned i=0;i<w->config.channel_count;++i)
        if(w->config.channels[i].frequency==freq&&w->config.channels[i].band==p[6])found=1;
    if(!found)return skip_result(w,AIC8800_WIFI_SKIP_CHANNEL,p,n);
    if(length<36||length>n-12)return skip_result(w,AIC8800_WIFI_SKIP_SHORT,p,n);
    const uint8_t *frame=p+12;uint16_t fc=le16(frame);
    if(length>AIC8800_WIFI_FRAME_BYTES||((fc&0x00fc)!=0x0080&&(fc&0x00fc)!=0x0050))
        return skip_result(w,AIC8800_WIFI_SKIP_OTHER,p,n);
    struct aic8800_wifi_scan_result result={.frequency=freq,.frame_control=le16(p+2),.frame_bytes=length,
        .rssi_dbm=(int8_t)p[9],.band=p[6],.vif=p[8],.frame=w->frame};
    for(unsigned i=0;i<6;++i)result.bssid[i]=frame[16+i];
    size_t at=36;
    while(at<length) {
        if(length-at<2||frame[at+1]>length-at-2)return skip_result(w,AIC8800_WIFI_SKIP_ELEMENTS,p,n);
        if(frame[at]==0) {
            if(result.has_ssid||frame[at+1]>32)return skip_result(w,AIC8800_WIFI_SKIP_ELEMENTS,p,n);
            result.has_ssid=1;result.ssid_bytes=frame[at+1];
            for(unsigned i=0;i<result.ssid_bytes;++i)result.ssid[i]=frame[at+2+i];
        }
        at+=2+frame[at+1];
    }
    /* Not the air's doing: a full count is this worker's own state, so it stays an error. */
    if(w->summary.received==UINT32_MAX)return -1;
    for(unsigned i=0;i<length;++i)w->frame[i]=frame[i];
    w->result=result;++w->summary.received;return 1;
}
static void completed(struct aic8800_wifi *w)
{
    /* Retain the active bound through the transport's post-callback observation,
     * even when this response changes state or clears the command deadline. */
    w->completion_deadline=w->deadline;
    if(w->command_deadline&&w->command_deadline<w->completion_deadline)
        w->completion_deadline=w->command_deadline;
}
static int elements(const uint8_t *p,unsigned bytes)
{
    unsigned at=0;while(at<bytes){if(bytes-at<2||p[at+1]>bytes-at-2)return 0;at+=2+p[at+1];}return 1;
}
/* The access point's EDCA parameters from the WMM parameter element of its association response (vendor element 221,
 * OUI 00:50:f2, type 2, subtype 1; WMM specification 2.2.2): after OUI, type, subtype, version, QoS info and a
 * reserved byte, four records of ACI/AIFSN (AIFSN bits 3:0, ACI 6:5: 0 best effort, 1 background, 2 video, 3 voice),
 * ECWmin bits 3:0 and ECWmax 7:4, and the TXOP limit in 32 us units, each kept for its hardware queue as an edcaACxReg
 * word. */
static void ap_edca(struct aic8800_wifi *w,const uint8_t *p,unsigned bytes)
{
    static const uint8_t queue[4]={1,0,2,3};
    w->ap_edca_found=0;
    for(unsigned at=0;at+2u<=bytes;at+=2u+p[at+1]){
        const uint8_t *e=p+at+2;
        if(p[at]!=221||p[at+1]<24||e[0]!=0x00||e[1]!=0x50||e[2]!=0xf2||e[3]!=2||e[4]!=1)continue;
        for(unsigned i=0;i<4;++i){
            const uint8_t *a=e+8+4*i;
            w->ap_edca[queue[a[0]>>5&3u]]=(uint32_t)(a[0]&15u)|(uint32_t)(a[1]&15u)<<4|(uint32_t)(a[1]>>4)<<8|
                (uint32_t)le16(a+2)<<12;
        }
        w->ap_edca_found=1;return;
    }
}
static void ap_idle(struct aic8800_wifi *w,const uint8_t *p,unsigned bytes)
{
    w->ap_max_idle=0;
    for(unsigned at=0;at+2u<=bytes;at+=2u+p[at+1])
        if(p[at]==90&&p[at+1]>=3){w->ap_max_idle=(uint16_t)le16(p+at+2);return;}
}
static void station_link(struct aic8800_wifi *w,enum aic8800_wifi_link link)
{
    /* Ordinary confirmations/indications do not resolve unsupported roaming.
     * Preserve that ownership uncertainty until external lifetime disposal. */
    if(w->link!=AIC8800_WIFI_LINK_UNRESOLVED)w->link=link;
}
static void station_set(struct aic8800_wifi *w,const struct aic8800_sdio_response *r,
    struct aic8800_wifi_station_event *event)
{
    size_t kept=r->parameter_bytes>sizeof(w->station_payload)?sizeof(w->station_payload):r->parameter_bytes;
    for(unsigned i=0;i<kept;++i)w->station_payload[i]=r->parameters[i];
    event->payload=w->station_payload;event->bytes=kept;event->link=w->link;
    w->station_event=*event;
}
static void station_finish(struct aic8800_wifi *w)
{
    if(w->station_accepted&&w->station_indicated){w->state=AIC8800_WIFI_READY;w->command_deadline=0;}
}
static enum aic8800_codec_result station_response(struct aic8800_wifi *w,
    const struct aic8800_sdio_response *r,unsigned *event_out)
{
    const uint8_t *p=r->parameters;
    if(r->message_id==0x1802) {
        if(r->parameter_bytes<852)goto malformed; /* Read through ac_param, the last field. */
        /* A roamed connection (roamed, byte 8) is not supported: the link's state is unknown, so the worker stops. */
        if(p[8]){w->link=AIC8800_WIFI_LINK_UNRESOLVED;goto malformed;}
        struct aic8800_wifi_station_event e={.kind=AIC8800_WIFI_ASSOCIATION,.status=le16(p),.vif=p[9],
            .ap_index=p[10],.channel_index=p[11],.qos=p[12],.acm=p[13],.request_ie_bytes=le16(p+14),
            .response_ie_bytes=le16(p+16),.aid=le16(p+820),.band=p[822],.frequency=le16(p+824),
            .width=p[826],.center_frequency1=le32(p+828),.center_frequency2=le32(p+832)};
        if(e.request_ie_bytes>800||e.response_ie_bytes>800-e.request_ie_bytes||
            !elements(p+20,e.request_ie_bytes)||!elements(p+20+e.request_ie_bytes,e.response_ie_bytes))goto malformed;
        for(unsigned i=0;i<6;++i)e.bssid[i]=p[2+i];
        for(unsigned i=0;i<4;++i)e.ac_parameters[i]=w->reported_edca[i]=le32(p+836+i*4);
        ap_edca(w,p+20+e.request_ie_bytes,e.response_ie_bytes);
        ap_idle(w,p+20+e.request_ie_bytes,e.response_ie_bytes);
        if(!e.status) {
            const struct aic8800_wifi_channel *c=&w->config.channels[w->target.channel_index];
            for(unsigned i=0;i<6;++i)if(e.bssid[i]!=w->target.bssid[i])goto malformed;
            /* The reference uses the reported width as the channel definition without a check (rwnx_msg_rx.c
             * rwnx_rx_sm_connect_ind); the firmware may report the access point's own width. Any defined width (20, 40, 80, 160 or 80+80 MHz) is kept in the event. */
            if(e.frequency!=c->frequency||e.band!=c->band||e.width>4||e.ap_index>=w->max_stations)goto malformed;
            w->ap_index=e.ap_index;w->peer_qos=e.qos;
            w->off_channel=0; /* Association supplies the new home context. */
            station_link(w,w->target.security==AIC8800_WIFI_OPEN?AIC8800_WIFI_ASSOCIATED_OPEN:AIC8800_WIFI_SECURITY_PENDING);
        }else station_link(w,AIC8800_WIFI_LINK_DOWN);
        completed(w);w->station_indicated=1;station_set(w,r,&e);station_finish(w);
        if(event_out)*event_out=AIC8800_WIFI_EVENT_STATION;
        return AIC8800_CODEC_OK;
    }
    if(r->message_id==0x1805||r->message_id==0x0043) {
        const int is_conn_loss=r->message_id==0x0043;
        if(r->parameter_bytes<(is_conn_loss?1u:5u))goto malformed; /* 0x0043: inst_nbr; 0x1805: reason, vif, ft_over_ds, reassoc */
        struct aic8800_wifi_station_event e={.kind=AIC8800_WIFI_DISCONNECTION,
            .status=is_conn_loss?0u:le16(p),.vif=is_conn_loss?p[0]:p[2],
            .ft_over_ds=is_conn_loss?0u:p[3],.reassoc=is_conn_loss?0u:p[4]};
        station_link(w,(!is_conn_loss&&(p[3]||p[4]))?AIC8800_WIFI_LINK_UNRESOLVED:AIC8800_WIFI_LINK_DOWN);
        /* An unsolicited loss terminates the link immediately. An outstanding
         * command still owns its CFM and deadline, including IND-before-CFM. */
        if((w->state==AIC8800_WIFI_WAITING&&(w->phase==CONNECT||w->phase==DISCONNECT))||
            (w->phase==DISCONNECT&&(w->state==AIC8800_WIFI_PREPARING||w->state==AIC8800_WIFI_REQUEST))) {
            completed(w);w->station_indicated=1;station_finish(w);
        }
        station_set(w,r,&e);if(event_out)*event_out=AIC8800_WIFI_EVENT_STATION;
        return AIC8800_CODEC_OK;
    }
    if(r->message_id==0x0044||r->message_id==0x0045) {
        /* Firmware announces both sides of a channel change (vendor lmac_msg.h). */
        if(r->message_id==0x0045){
            if(r->parameter_bytes<1)goto malformed;
            if(w->associated_scan&&station_up(w)&&p[0]==w->station_event.channel_index)w->off_channel=1;
        }else{
            if(r->parameter_bytes<4)goto malformed;
            if(w->associated_scan&&station_up(w))w->off_channel=p[1]||p[3]||p[0]!=w->station_event.channel_index;
            if(w->state==AIC8800_WIFI_READY&&!w->off_channel)w->associated_scan=0;
        }
        return AIC8800_CODEC_OK;
    }
    if(r->message_id==0x0060) {
        /* MM_PKTLOSS_IND: u8 vif_index, pad, u16 mac_addr[3], u32 num_packets. */
        if(r->parameter_bytes<12)goto malformed;
        const uint32_t lost=le32(p+8);
        unsigned match=1;
        for(unsigned i=0;i<6;++i)if(p[2+i]!=w->target.bssid[i])match=0;
        if(match&&lost){
            /* The vendor reports this indication as a loss sample. During a scan,
             * keep the association unless the firmware reports an actual disconnect. */
            if(!w->associated_scan)w->pktloss_detected=1;
            w->pktloss_count=lost>UINT32_MAX-w->pktloss_count?UINT32_MAX:w->pktloss_count+lost;
        }
        return AIC8800_CODEC_OK;
    }
    if((w->phase==CONNECT&&r->parameter_bytes<1)||r->parameter_bytes>sizeof(w->last_cfm))goto malformed;
    completed(w);w->last_cfm_id=r->message_id;w->last_cfm_bytes=r->parameter_bytes;
    for(unsigned i=0;i<r->parameter_bytes;++i)w->last_cfm[i]=p[i];
    if(w->phase==CONNECT&&p[0]) {
        if(w->station_indicated)goto malformed;
        struct aic8800_wifi_station_event e={.kind=AIC8800_WIFI_CONNECTION_REFUSED,.status=p[0],.vif=w->vif};
        /* CO_BUSY/CO_OP_IN_PROGRESS and unknown status cannot establish idle. */
        station_link(w,p[0]>=8?AIC8800_WIFI_LINK_UNRESOLVED:AIC8800_WIFI_LINK_DOWN);
        w->station_indicated=1;w->station_accepted=1;
        station_set(w,r,&e);station_finish(w);if(event_out)*event_out=AIC8800_WIFI_EVENT_STATION;
        return AIC8800_CODEC_OK;
    }
    w->station_accepted=1;w->command_deadline=0;station_finish(w);return AIC8800_CODEC_OK;
malformed:
    aic8800_wifi_stop(w,w->owner,AIC8800_WIFI_MESSAGE_ERROR);return AIC8800_CODEC_MALFORMED;
}
int aic8800_wifi_takes(const struct aic8800_wifi *w,uint16_t id,const uint8_t *p,size_t bytes)
{
    if(!w||!w->initialized||w->state==AIC8800_WIFI_FAULT)return 0;
    if(!p)bytes=0; /* Parameters the parser could not bound: too short for any field, so the parser rejects them. */
    if(id==0x0044||id==0x0045)return 1;
    if(id==0x1802) {
        if(bytes<852)return 1;
        if(p[9]!=w->vif)return 0;
        return p[8]||(w->state==AIC8800_WIFI_WAITING&&w->phase==CONNECT&&!w->station_indicated);
    }
    if(id==0x1805) {
        if(bytes<5)return 1;
        return p[2]==w->vif&&w->link!=AIC8800_WIFI_LINK_DOWN&&
            !(w->link==AIC8800_WIFI_CONNECTING&&w->state!=AIC8800_WIFI_WAITING);
    }
    if(id==0x0043) {
        if(bytes<1)return 1;
        return p[0]==w->vif&&w->link!=AIC8800_WIFI_LINK_DOWN&&
            !(w->link==AIC8800_WIFI_CONNECTING&&w->state!=AIC8800_WIFI_WAITING);
    }
    if(id==0x0060) {
        if(bytes<12)return 1;
        return p[0]==w->vif&&(w->link==AIC8800_WIFI_ASSOCIATED_OPEN||w->link==AIC8800_WIFI_SECURED);
    }
    if(w->state!=AIC8800_WIFI_WAITING)return 0;
    if(w->phase==SCAN&&id==0x1004)return bytes<12||p[8]==w->vif||p[8]==255;
    if(w->phase==SCAN&&id==0x1001)return bytes<3||(p[0]==w->vif&&!w->scan_done);
    if(id!=w->expected_cfm)return 0;
    if(w->phase==SCAN)return !w->summary.accepted;
    if(id==0x1801||id==0x1804)return !w->station_accepted;
    return 1;
}
static void finish_scan(struct aic8800_wifi *w)
{if(w->summary.accepted&&w->scan_done){w->state=AIC8800_WIFI_SCAN_DONE;w->command_deadline=0;}}
enum aic8800_codec_result aic8800_wifi_response(struct aic8800_wifi *w,const void *owner,
    const struct aic8800_sdio_response *r,uint64_t now,unsigned *event_out)
{
    if(event_out)*event_out=AIC8800_WIFI_NO_EVENT;
    if(!w||!w->initialized||w->owner!=owner||!r)return AIC8800_CODEC_INVALID;
    aic8800_wifi_observe(w,owner,now);if(w->state==AIC8800_WIFI_FAULT)return AIC8800_CODEC_INVALID;
    if(!r->has_message||!aic8800_wifi_takes(w,r->message_id,r->parameters,r->parameter_bytes))
        return AIC8800_CODEC_UNRELATED;
    if(r->message_id==0x1802||r->message_id==0x1805||r->message_id==0x0043||r->message_id==0x0044||r->message_id==0x0045||
        r->message_id==0x0060||
        (w->phase>=CONNECT&&(r->message_id==0x1801||r->message_id==0x1804)))return station_response(w,r,event_out);
    if(w->phase==SCAN&&r->message_id==0x1004) {
        /* A valid scan result emits an event; a skipped one is consumed quietly. */
        const int got=scan_result(w,r);
        if(got<0){aic8800_wifi_stop(w,owner,AIC8800_WIFI_RESULT_ERROR);return AIC8800_CODEC_MALFORMED;}
        if(got&&event_out)*event_out=AIC8800_WIFI_EVENT_SCAN;
        return AIC8800_CODEC_OK;
    }
    if(w->phase==SCAN&&r->message_id==0x1001) {
        if(r->parameter_bytes<3){aic8800_wifi_stop(w,owner,AIC8800_WIFI_MESSAGE_ERROR);return AIC8800_CODEC_MALFORMED;}
        /* A nonzero status ends the scan with the results it reported, as in the reference (rwnx_msg_rx.c
         * rwnx_rx_scanu_start_cfm completes the scan unaborted whatever the status); the summary keeps it. */
        completed(w);w->summary.status=r->parameters[1];w->summary.reported_results=r->parameters[2];w->scan_done=1;
        finish_scan(w);
        return AIC8800_CODEC_OK;
    }
    /* The bytes read below: a confirmation is longer only by fields or padding this driver does not use
     * (rwnx_cmds.c copies param_len as sent). MM_VERSION_CFM is read through max_vif_nb, byte 26. */
    unsigned required=0;
    if(w->phase==STACK_START)required=1;else if(w->phase==CALIBRATE)required=16;else if(w->phase==MAC)required=6;
    else if(w->phase==VERSION)required=27;else if(w->phase==ADD_IF)required=2;else if(w->phase==PROBE)required=8;
    if(r->parameter_bytes<required||r->parameter_bytes>sizeof(w->last_cfm)) {
        aic8800_wifi_stop(w,owner,AIC8800_WIFI_MESSAGE_ERROR);return AIC8800_CODEC_MALFORMED;
    }
    completed(w);w->last_cfm_id=r->message_id;w->last_cfm_bytes=r->parameter_bytes;
    for(unsigned i=0;i<r->parameter_bytes;++i)w->last_cfm[i]=r->parameters[i];
    const uint8_t *p=r->parameters;
    if(w->phase==STACK_START)w->band_5g=p[0];
    else if(w->phase==CALIBRATE)for(unsigned i=0;i<4;++i)w->calibration_addresses[i]=le32(p+4*i);
    else if(w->phase==MAC) {
        unsigned any=0;for(unsigned i=0;i<6;++i){w->mac[i]=p[i];any|=p[i];}
        if(!any||(p[0]&1)){aic8800_wifi_stop(w,owner,AIC8800_WIFI_MAC_ERROR);return AIC8800_CODEC_OK;}
    } else if(w->phase==VERSION) {
        for(unsigned i=0;i<6;++i)w->version[i]=le32(p+4*i);
        w->max_stations=le16(p+24);w->max_vifs=p[26];
        if(!(w->version[5]&(1u<<8))||!w->max_vifs){aic8800_wifi_stop(w,owner,AIC8800_WIFI_VERSION_ERROR);return AIC8800_CODEC_OK;}
        /* As in the source, power save stays off unless MM_FEAT_PS_BIT (2) is set. */
        w->power_mode=(w->version[5]&(1u<<2))?w->config.power_save:AIC8800_WIFI_POWER_OFF;
    } else if(w->phase==ADD_IF) {
        w->vif=p[1];
        if(p[0]||w->vif>=w->max_vifs){aic8800_wifi_stop(w,owner,AIC8800_WIFI_STATUS_ERROR);return AIC8800_CODEC_OK;}
        w->state=AIC8800_WIFI_READY;w->command_deadline=0;return AIC8800_CODEC_OK;
    } else if(w->phase==SCAN) {
        w->summary.accepted=1;w->command_deadline=0;finish_scan(w);return AIC8800_CODEC_OK;
    } else if(w->phase==PROBE) {
        if(w->answers<UINT32_MAX){
            const unsigned k=w->answers%AIC8800_WIFI_ANSWERS;
            w->answer[k].rate=le32(p);w->answer[k].failed=le32(p+4);w->answer[k].rssi=r->parameter_bytes>8?(int8_t)p[8]:0;
            ++w->answers;
        }
        w->probe_answered=1;w->probing=0;w->state=AIC8800_WIFI_READY;w->command_deadline=0;return AIC8800_CODEC_OK;
    }
    ++w->phase;w->command_deadline=0;w->state=AIC8800_WIFI_PREPARING;return AIC8800_CODEC_OK;
}
