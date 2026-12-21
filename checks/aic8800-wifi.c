#define AIC8800_RUNTIME_FIXTURE_MAIN wifi_runtime_fixture_unused_main
#include "aic8800-runtime.c"
#undef AIC8800_RUNTIME_FIXTURE_MAIN
#include "aic8800_wifi.h"
#include "aic8800_security.h"
#define SUNSTONE_AIC8800_FAULT_SITE_CAPTURE
#include "aic8800_fault_site.h"
static struct aic8800_wifi wifi, ready_wifi;
static struct aic8800_sdio_transport ready_transport;
static struct aic8800_runtime ready_runtime;
static struct aic8800_firmware ready_firmware;
static struct sunxi_sdio ready_host;
static struct sdio_card ready_card;
static struct model ready_model;
static uint8_t transcript[14][512];
static unsigned command_at, scan_count, one_channel, active_scan; /* one_channel: the scan must cover only the channels of that mask */
static int drop_scan, corrupt_result, fail_scan_tx, final_status;
static int late_completion_clock(void *ctx,uint64_t *now)
{
    (void)ctx;
    if(wifi.state==AIC8800_WIFI_SCAN_DONE)m.now=wifi.deadline;
    *now=m.now;return 1;
}

static unsigned result_record(uint8_t *p,int foreign)
{
    uint8_t params[54]={0};params[0]=42;params[2]=0x80;params[4]=0x6c;params[5]=9;
    params[7]=255;params[8]=foreign?2:1;params[9]=(uint8_t)-48;
    params[12]=0x80;
    for(unsigned i=0;i<6;++i)params[28+i]=(uint8_t)(0x22+i);
    params[48]=0;params[49]=corrupt_result==1?31:4;memcpy(params+50,"test",4);
    if(corrupt_result==2){params[0]=0xf5;params[1]=3;} /* 1,013 bytes: past the buffer and the message */
    if(corrupt_result==3)params[4]=0x71;                   /* 2417 MHz: not a configured channel */
    if(corrupt_result==4)return message(p,0x1004,params,8); /* ends inside the result's header */
    if(corrupt_result==5)params[12]=0x40;                  /* a probe request */
    return message(p,0x1004,params,sizeof(params));
}
static int wifi_write(void *ctx,uint32_t off,uint32_t value)
{
    if(fail_scan_tx&&off==0x200&&m.write&&m.position==4){++m.accesses;return 0;}
    int result=write_cb(ctx,off,value);
    if(off!=0x200||!m.write||m.position!=m.bytes)return result;
    uint16_t id=(uint16_t)(m.transmitted[8]|(uint16_t)m.transmitted[9]<<8);
    if(active_scan&&id==0x1000){
        /* The scan of a channel that may initiate: the channel's flag word without NO_IR and one SSID, the wildcard
         * (slot 0 stays a zero length), counted after the vif and the channel count. */
        uint8_t want[512];memcpy(want,transcript[command_at],512);
        want[16+3]=0;want[16+368]=1;
        assert(command_at<14&&m.bytes==512&&!memcmp(m.transmitted,want,512));++command_at;
    }else if(one_channel&&id==0x1000){
        /* The scan request of a subset: those channels in order at the head of the table, counted, the rest as the full one. */
        uint8_t want[512];memcpy(want,transcript[command_at],512);
        memset(want+16,0,12);unsigned n=0;
        for(unsigned c=0;c<2;++c)if(one_channel>>c&1u)memcpy(want+16+6*n++,transcript[command_at]+16+6*c,6);
        want[16+367]=(uint8_t)n;
        assert(command_at<14&&m.bytes==512&&!memcmp(m.transmitted,want,512));++command_at;
    }else{assert(command_at<14&&m.bytes==512&&!memcmp(m.transmitted,transcript[command_at],512));++command_at;}
    memset(receive,0,sizeof(receive));uint8_t p[28]={0};unsigned n=0,at=0;uint16_t cfm=id+1;
    if(id==0x69){n=16;for(unsigned i=0;i<4;++i)put32(p+4*i,0x200000+i*0x1000);}
    else if(id==0x73){n=6;p[0]=2;for(unsigned i=1;i<6;++i)p[i]=(uint8_t)i;}
    else if(id==4){
        n=28;put32(p,0x06090101);put32(p+20,1u<<8);p[24]=8;p[26]=4;
        /* Binding arrives while VERSION still awaits CFM. The same aggregate
         * supplies that CFM before binding may become the next transmitted op. */
        at=message(receive,0x417,challenge_bytes,16);
    }else if(id==6){n=2;p[1]=1;}
    else if(id==0x415){n=1;assert(platform_calls==1);}
    else if(id==0x1000){
        ++scan_count;if(drop_scan)return result;
        p[0]=0xa5;p[1]=0x5a;at=message(receive,0x1009,p,2); /* Source ignores this CFM payload. */
        at+=result_record(receive+at,1);at+=result_record(receive+at,0);
        p[0]=1;p[1]=(uint8_t)final_status;p[2]=1;message(receive+at,0x1001,p,3);
        m.card[1][4]=1;return result;
    }else {n=3;p[0]=0x5a;} /* Ignored confirmations have no invented zero status. */
    message(receive+at,cfm,p,n);m.card[1][4]=1;return result;
}
static void save_ready(void)
{
    ready_model=m;ready_host=host;ready_card=card;ready_transport=transport;
    ready_runtime=runtime;ready_firmware=firmware;ready_wifi=wifi;
}
static void restore_ready(void)
{
    m=ready_model;host=ready_host;card=ready_card;transport=ready_transport;
    runtime=ready_runtime;firmware=ready_firmware;wifi=ready_wifi;
    memset(receive,0,sizeof(receive));command_at=13;scan_count=0;
    drop_scan=corrupt_result=fail_scan_tx=final_status=one_channel=active_scan=0;
}
static void wifi_fault(void)
{
    assert(wifi.state==AIC8800_WIFI_FAULT);retained_fault();
}
static unsigned scan_seen;
static void on_wifi_unclaimed(void *ctx,const struct aic8800_sdio_response *raw)
{
    (void)ctx;
    assert(raw->message_id==0x1004);
    if(raw->parameter_bytes>=12&&raw->parameters[8]==1&&!corrupt_result){
        const struct aic8800_wifi_scan_result *view=&wifi.result;
        assert(view->frame_bytes==42&&view->frequency==2412&&view->rssi_dbm==-48);
        assert(view->has_ssid&&view->ssid_bytes==4&&!memcmp(view->ssid,"test",4));
        assert(view->frame==wifi.frame&&!memcmp(view->bssid,"\x22\x23\x24\x25\x26\x27",6));
        ++scan_seen;
    }else assert(raw->parameter_bytes>=12&&raw->parameters[8]==2);
}
static void run_scan(void)
{
    scan_seen=0;aic8800_transport_set_unclaimed(&transport,on_wifi_unclaimed,NULL);
    for(unsigned i=0;i<1200&&wifi.state!=AIC8800_WIFI_SCAN_DONE&&wifi.state!=AIC8800_WIFI_FAULT;++i)step();
    assert(scan_seen==!corrupt_result);
}
/* Confirmation lengths, as the reference's command manager reads them (rwnx_cmds.c copies param_len as sent and the
 * handlers read only their fields): each message is accepted at the bytes this driver reads and refused one byte
 * shorter. Longer messages keep the bytes read; the station payload and the security copy stay within their storage. */
static struct aic8800_wifi_config length_config={.rf_profile_record=1,.channel_policy_record=2,
    .profile=1,.channel_count=1,.channels={{2412,0,1,17}},.he=1};
static unsigned last_event;
static enum aic8800_codec_result length_case(struct aic8800_wifi *w,unsigned phase,uint16_t id,const uint8_t *p,unsigned n)
{
    memset(w,0,sizeof(*w));assert(aic8800_wifi_init(w,&length_config));assert(aic8800_wifi_claim(w,&transport,1,100000,1));
    w->state=AIC8800_WIFI_WAITING;w->phase=phase;w->expected_cfm=phase==12?0x1009:(phase==13?0x1801:id);
    w->vif=1;w->max_vifs=4;w->max_stations=8;w->command_deadline=100000;w->link=AIC8800_WIFI_CONNECTING;
    struct aic8800_sdio_response r={.has_message=1,.message_id=id,.parameter_bytes=n,.parameters=p};
    last_event=AIC8800_WIFI_NO_EVENT;
    return aic8800_wifi_response(w,&transport,&r,2,&last_event);
}
static void length_refused(struct aic8800_wifi *w,unsigned phase,uint16_t id,const uint8_t *p,unsigned n)
{
    assert(length_case(w,phase,id,p,n)==AIC8800_CODEC_MALFORMED);
    assert(w->state==AIC8800_WIFI_FAULT&&w->error==AIC8800_WIFI_MESSAGE_ERROR);
}
static void confirmation_lengths(void)
{
    static struct aic8800_wifi w;static uint8_t p[1024];
    /* The startup phases follow the vendor's order (aic8800_wifi.c): stack start 0, firmware version 1, power 2,
     * calibration 3, MAC 4, reset 5, version 6, ME configuration 7, channels 8, start 9, coexistence 10,
     * interface 11, then scan 12 and connect 13. MM_SET_STACK_START_CFM: is_5g_support, read. */
    memset(p,0,sizeof(p));p[0]=1;
    assert(length_case(&w,0,0x7c,p,2)==AIC8800_CODEC_OK&&w.state==AIC8800_WIFI_PREPARING&&w.band_5g==1);
    length_refused(&w,0,0x7c,p,0);
    /* MM_SET_RF_CALIB_CFM: four 32-bit addresses. */
    memset(p,0,sizeof(p));for(unsigned i=0;i<4;++i)put32(p+4*i,0x200000+i*0x1000);
    assert(length_case(&w,3,0x6a,p,16)==AIC8800_CODEC_OK&&w.state==AIC8800_WIFI_PREPARING&&w.calibration_addresses[3]==0x203000);
    length_refused(&w,3,0x6a,p,15);
    /* MM_GET_MAC_ADDR_CFM: six address bytes. */
    memset(p,0,sizeof(p));p[0]=2;for(unsigned i=1;i<6;++i)p[i]=(uint8_t)i;
    assert(length_case(&w,4,0x74,p,6)==AIC8800_CODEC_OK&&w.state==AIC8800_WIFI_PREPARING&&w.mac[5]==5);
    length_refused(&w,4,0x74,p,5);
    /* MM_VERSION_CFM: read through max_vif_nb (byte 26); the 28th byte is padding. */
    memset(p,0,sizeof(p));put32(p,0x06090101);put32(p+20,1u<<8);p[24]=8;p[26]=4;
    assert(length_case(&w,6,0x05,p,27)==AIC8800_CODEC_OK&&w.state==AIC8800_WIFI_PREPARING&&w.max_vifs==4&&w.max_stations==8);
    length_refused(&w,6,0x05,p,26);
    /* MM_ADD_IF_CFM: status and inst_nbr. */
    memset(p,0,sizeof(p));p[1]=1;
    assert(length_case(&w,11,0x07,p,2)==AIC8800_CODEC_OK&&w.state==AIC8800_WIFI_READY&&w.vif==1);
    length_refused(&w,11,0x07,p,1);
    /* SCANU_START_CFM: vif_idx, status and result_cnt. */
    memset(p,0,sizeof(p));p[0]=1;p[2]=3;
    assert(length_case(&w,12,0x1001,p,3)==AIC8800_CODEC_OK&&w.scan_done&&w.summary.reported_results==3);
    length_refused(&w,12,0x1001,p,2);
    /* SM_CONNECT_CFM: status. */
    memset(p,0,sizeof(p));
    assert(length_case(&w,13,0x1801,p,1)==AIC8800_CODEC_OK&&w.station_accepted);
    length_refused(&w,13,0x1801,p,0);
    /* SM_CONNECT_IND: read through ac_param, which ends at byte 852. A refused association (status 1) is
     * judged without the target checks; a longer indication is held at the 852 bytes read. */
    memset(p,0,sizeof(p));p[0]=1;p[9]=1;
    assert(length_case(&w,13,0x1802,p,852)==AIC8800_CODEC_OK&&last_event==AIC8800_WIFI_EVENT_STATION&&w.station_event.bytes==852);
    assert(w.link==AIC8800_WIFI_LINK_DOWN&&w.state!=AIC8800_WIFI_FAULT);
    assert(length_case(&w,13,0x1802,p,900)==AIC8800_CODEC_OK&&last_event==AIC8800_WIFI_EVENT_STATION&&w.station_event.bytes==852);
    length_refused(&w,13,0x1802,p,851);
    /* The access point's EDCA parameters come from the WMM parameter element of its association response, each record
     * to its hardware queue by ACI (best effort 1, background 0, video 2, voice 3), and the firmware's report from
     * ac_param: here the WMM specification's default access point values. */
    {
        static const uint8_t wmm[26]={221,24,0x00,0x50,0xf2,2,1,1,0,0, 0x03,0xa4,0,0, 0x27,0xa4,0,0, 0x42,0x43,94,0,
            0x62,0x32,47,0};
        memset(p,0,sizeof(p));p[0]=1;p[9]=1;p[16]=sizeof(wmm);memcpy(p+20,wmm,sizeof(wmm));put32(p+836+4,0x138542);
        assert(length_case(&w,13,0x1802,p,852)==AIC8800_CODEC_OK&&last_event==AIC8800_WIFI_EVENT_STATION&&w.ap_edca_found);
        assert(w.ap_edca[0]==0xa47&&w.ap_edca[1]==0xa43&&w.ap_edca[2]==0x5e432&&w.ap_edca[3]==0x2f322);
        assert(w.reported_edca[1]==0x138542&&!w.reported_edca[0]);
    }
    /* The access point's idle limit comes from the BSS Max Idle Period element of the association response, not from
     * the request before it; a response without the element states none. */
    {
        static const uint8_t ies[14]={90,3,1,0,0, 45,2,9,9, 90,3,0x24,0x01,0};
        memset(p,0,sizeof(p));p[0]=1;p[9]=1;p[14]=5;p[16]=9;memcpy(p+20,ies,sizeof(ies));
        assert(length_case(&w,13,0x1802,p,852)==AIC8800_CODEC_OK&&w.ap_max_idle==292);
        /* The next association of the same worker. */
        p[16]=4;w.state=AIC8800_WIFI_WAITING;w.link=AIC8800_WIFI_CONNECTING;w.station_accepted=w.station_indicated=0;
        const struct aic8800_sdio_response next={.has_message=1,.message_id=0x1802,.parameter_bytes=852,.parameters=p};
        assert(aic8800_wifi_response(&w,&transport,&next,3,&last_event)==AIC8800_CODEC_OK&&!w.ap_max_idle);
    }
    /* SM_DISCONNECT_IND: reason, vif_idx, ft_over_ds and reassoc; the sixth byte is padding. */
    memset(p,0,sizeof(p));p[2]=1;
    assert(length_case(&w,13,0x1805,p,5)==AIC8800_CODEC_OK&&last_event==AIC8800_WIFI_EVENT_STATION&&w.link==AIC8800_WIFI_LINK_DOWN);
    length_refused(&w,13,0x1805,p,4);
    /* MM_CONNECTION_LOSS_IND: single inst_nbr byte. */
    memset(p,0,sizeof(p));p[0]=1;
    assert(length_case(&w,13,0x0043,p,1)==AIC8800_CODEC_OK&&last_event==AIC8800_WIFI_EVENT_STATION&&w.link==AIC8800_WIFI_LINK_DOWN);
    length_refused(&w,13,0x0043,p,0);
    /* MM_PKTLOSS_IND: vif_index, pad, 6-byte BSSID, 4-byte num_packets. */
    memset(p,0,sizeof(p));p[0]=1;for(unsigned i=0;i<6;++i)p[2+i]=(uint8_t)(0x22+i);put32(p+8,16);
    {
        memset(&w,0,sizeof(w));assert(aic8800_wifi_init(&w,&length_config));assert(aic8800_wifi_claim(&w,&transport,1,100000,1));
        w.state=AIC8800_WIFI_READY;w.vif=1;w.link=AIC8800_WIFI_SECURED;for(unsigned i=0;i<6;++i)w.target.bssid[i]=(uint8_t)(0x22+i);
        struct aic8800_sdio_response r={.has_message=1,.message_id=0x0060,.parameter_bytes=12,.parameters=p};
        assert(aic8800_wifi_response(&w,&transport,&r,2,&last_event)==AIC8800_CODEC_OK&&w.pktloss_detected&&w.pktloss_count==16);
        r.parameter_bytes=11;
        assert(aic8800_wifi_response(&w,&transport,&r,2,&last_event)==AIC8800_CODEC_MALFORMED&&w.state==AIC8800_WIFI_FAULT);
    }

    /* MM_KEY_ADD_CFM: status and hw_key_idx. The board's firmware sends these two bytes alone (run 6, entry
     * 1794745255109339882-f869332f); the reference struct's two alignment bytes are not read. */
    static struct aic8800_security s;static const uint8_t key[16]={1};static uint8_t supplicant_stub;
    for(unsigned n=1;n<=70;++n) {
        if(n>2&&n!=4&&n!=70)continue;
        memset(&w,0,sizeof(w));assert(aic8800_wifi_init(&w,&length_config));assert(aic8800_wifi_claim(&w,&transport,1,100000,1));
        w.state=AIC8800_WIFI_READY;w.link=AIC8800_WIFI_SECURITY_PENDING;w.target.security=AIC8800_WIFI_WPA2_PSK_CCMP;
        w.association_generation=1;w.vif=1;w.ap_index=0;
        memset(&s,0,sizeof(s));assert(aic8800_security_init(&s));
        assert(aic8800_security_claim(&s,&transport,&w,(struct aic8800_supplicant *)(void *)&supplicant_stub,1));
        assert(aic8800_security_add(&s,&transport,1,0,key,2,100000)&&aic8800_security_sent(&s,&transport));
        memset(p,0,sizeof(p));p[1]=10;
        struct aic8800_sdio_response r={.has_message=1,.message_id=37,.parameter_bytes=n,.parameters=p};
        enum aic8800_codec_result result=aic8800_security_response(&s,&transport,&r,3);
        if(n<2) {
            assert(result==AIC8800_CODEC_MALFORMED&&s.state==AIC8800_SECURITY_FAULT&&
                s.stop_reason==AIC8800_SECURITY_STOP_CONFIRMATION&&s.seen_cfm_bytes==1);
        } else {
            assert(result==AIC8800_CODEC_OK&&s.state==AIC8800_SECURITY_DONE&&s.keys[0].valid&&s.keys[0].hardware_index==10);
            assert(s.last_cfm_bytes==(n>sizeof(s.last_cfm)?sizeof(s.last_cfm):n)&&s.seen_cfm_bytes==n);
        }
    }
}
static void associated_scan(void)
{
    restore_ready();
    wifi.link=AIC8800_WIFI_SECURED;
    wifi.station_event.channel_index=2;
    assert(aic8800_wifi_scan(&wifi,&transport,m.now,m.now+2000));
    aic8800_wifi_step(&wifi,&transport,m.now);
    assert(aic8800_wifi_sent(&wifi,&transport));
    assert(aic8800_wifi_waiting_for_confirmation(&wifi));
    const uint8_t home[]={2,0,0,0}, off[]={3,0,0,0}, finish[]={1,0,0};
    struct aic8800_sdio_response r={.has_message=1,.message_id=0x1009};
    assert(aic8800_wifi_response(&wifi,&transport,&r,m.now,NULL)==AIC8800_CODEC_OK);
    assert(!aic8800_wifi_waiting_for_confirmation(&wifi));
    r.message_id=0x0045;r.parameter_bytes=1;r.parameters=home;
    assert(aic8800_wifi_response(&wifi,&transport,&r,m.now,NULL)==AIC8800_CODEC_OK&&wifi.off_channel);
    r.message_id=0x0044;r.parameter_bytes=4;r.parameters=off;
    assert(aic8800_wifi_response(&wifi,&transport,&r,m.now,NULL)==AIC8800_CODEC_OK&&wifi.off_channel);
    uint8_t loss[12]={1};
    memcpy(loss+2,wifi.target.bssid,6);put32(loss+8,4);
    r.message_id=0x0060;r.parameter_bytes=sizeof loss;r.parameters=loss;
    assert(aic8800_wifi_response(&wifi,&transport,&r,m.now,NULL)==AIC8800_CODEC_OK);
    assert(wifi.pktloss_count==4&&!wifi.pktloss_detected);
    r.message_id=0x1001;r.parameter_bytes=3;r.parameters=finish;
    assert(aic8800_wifi_response(&wifi,&transport,&r,m.now,NULL)==AIC8800_CODEC_OK);
    assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&wifi.off_channel);
    struct aic8800_wifi_scan_summary summary;
    assert(aic8800_transport_take_scan(&transport,&summary)&&wifi.associated_scan);
    r.message_id=0x0044;r.parameter_bytes=4;r.parameters=home;
    assert(aic8800_wifi_response(&wifi,&transport,&r,m.now,NULL)==AIC8800_CODEC_OK);
    assert(!wifi.off_channel&&!wifi.associated_scan&&wifi.link==AIC8800_WIFI_SECURED);
    r.message_id=0x0043;r.parameter_bytes=1;r.parameters=finish;
    assert(aic8800_wifi_response(&wifi,&transport,&r,m.now,NULL)==AIC8800_CODEC_OK);
    assert(wifi.link==AIC8800_WIFI_LINK_DOWN);
    restore_ready();
}
/* The dispatcher claims a record by aic8800_wifi_takes and faults on one it claimed that the worker neither consumed,
 * held nor stopped on (aic8800_dispatch.c). Every record type in every worker state, station event held or not: the
 * handler takes exactly the records the predicate names. A scan result the worker skips is consumed, not left over. */
static struct aic8800_wifi agreement_before, agreement_after;
static unsigned agreement_records(uint8_t records[][1024],uint16_t *ids,uint16_t *bytes)
{
    unsigned n=0;
    #define RECORD(id_,len_) (ids[n]=(id_),bytes[n]=(len_),memset(records[n],0,1024),records[n++]+16)
    static const uint16_t cfms[]={0x7c,0x81,0x78,0x6a,0x74,1,5,0x1401,0x1403,0x7f,3,0x66,7,0x1009,0x1801,0x1804,0x76};
    for(unsigned i=0;i<sizeof(cfms)/sizeof(cfms[0]);++i){(void)RECORD(cfms[i],0);(void)RECORD(cfms[i],32);}
    (void)RECORD(0x7ffe,4);
    static const uint8_t vifs[]={1,2,255};
    for(unsigned v=0;v<4;++v)for(unsigned kind=0;kind<4;++kind){
        uint8_t *q=RECORD(0x1004,54);q[0]=42;q[4]=0x6c;q[5]=9;q[8]=v<3?vifs[v]:1;q[9]=(uint8_t)-48;q[12]=0x80;
        q[48]=0;q[49]=4;memcpy(q+50,"test",4);
        if(kind==1)q[4]=0x71;      /* 2417 MHz: not a configured channel */
        if(kind==2)q[12]=0x40;     /* a probe request */
        if(kind==3)q[49]=31;       /* an element past the frame */
    }
    (void)RECORD(0x1004,8);
    for(unsigned v=1;v<=2;++v){uint8_t *q=RECORD(0x1001,3);q[0]=(uint8_t)v;q[2]=1;}
    (void)RECORD(0x1001,2);
    for(unsigned v=1;v<=2;++v)for(unsigned reassoc=0;reassoc<2;++reassoc){uint8_t *q=RECORD(0x1805,5);q[0]=3;q[2]=(uint8_t)v;q[4]=(uint8_t)reassoc;}
    (void)RECORD(0x1805,3);
    for(unsigned v=1;v<=2;++v){uint8_t *q=RECORD(0x0043,1);q[0]=(uint8_t)v;}
    (void)RECORD(0x0043,0);
    (void)RECORD(0x0044,4); (void)RECORD(0x0044,3);
    (void)RECORD(0x0045,1); (void)RECORD(0x0045,0);
    for(unsigned v=1;v<=2;++v){uint8_t *q=RECORD(0x0060,12);q[0]=(uint8_t)v;put32(q+8,4);}
    (void)RECORD(0x0060,11);
    for(unsigned v=1;v<=2;++v)for(unsigned roamed=0;roamed<2;++roamed)for(unsigned status=0;status<2;++status){
        uint8_t *q=RECORD(0x1802,900);q[0]=(uint8_t)status;q[8]=(uint8_t)roamed;q[9]=(uint8_t)v;}
    (void)RECORD(0x1802,100);
    for(unsigned status=0;status<2;++status){uint8_t *q=RECORD(0x1801,1);q[0]=(uint8_t)status;}
    #undef RECORD
    return n;
}
static void claim_agreement(void)
{
    static uint8_t records[112][1024];static uint16_t ids[112],bytes[112];
    const unsigned count=agreement_records(records,ids,bytes);assert(count<=112);
    static const enum aic8800_wifi_state states[]={AIC8800_WIFI_PREPARING,AIC8800_WIFI_REQUEST,AIC8800_WIFI_WAITING,
        AIC8800_WIFI_READY,AIC8800_WIFI_SCAN_DONE};
    static const uint16_t sent[]={0x7b,0x80,0x77,0x69,0x73,0,4,0x1400,0x1402,0x7e,2,0x65,6,0x1000,0x1800,0x1803,0x75};
    unsigned taken=0,left=0,skipped=0;
    for(unsigned s=0;s<sizeof(states)/sizeof(states[0]);++s)for(unsigned phase=0;phase<17;++phase)
    for(unsigned link=0;link<=AIC8800_WIFI_SECURED;++link)for(unsigned flags=0;flags<16;++flags)for(unsigned i=0;i<=count;++i){
        struct aic8800_wifi *w=&agreement_before;*w=ready_wifi;
        w->state=states[s];w->phase=(uint8_t)phase;w->expected_cfm=phase==13?0x1009:(uint16_t)(sent[phase]+1);
        w->link=(enum aic8800_wifi_link)link;w->deadline=UINT64_MAX;w->command_deadline=w->completion_deadline=0;
        w->station_indicated=!!(flags&1);w->station_accepted=!!(flags&2);
        w->summary.accepted=!!(flags&4);w->scan_done=!!(flags&8);
        /* The last case carries no message: no worker takes it. */
        const int message_record=i<count;const unsigned k=message_record?i:0;
        const struct aic8800_sdio_response r={.record=records[k],.record_bytes=16u+bytes[k],.consumed=(16u+bytes[k]+3u)&~3u,
            .transport_type=0x11,.has_message=(uint8_t)message_record,.message_id=ids[k],.parameters=records[k]+16,
            .parameter_bytes=bytes[k]};
        const int takes=message_record&&aic8800_wifi_takes(w,ids[k],records[k]+16,bytes[k]);
        /* Parameters the parser cannot bound are judged as too short, without reading them. */
        assert(aic8800_wifi_takes(w,ids[k],NULL,SIZE_MAX)==aic8800_wifi_takes(w,ids[k],records[k]+16,0));
        struct aic8800_wifi *a=&agreement_after;*a=*w;
        unsigned ev=AIC8800_WIFI_NO_EVENT;
        const enum aic8800_codec_result result=aic8800_wifi_response(a,&transport,&r,w->last_now,&ev);
        const int handled=result!=AIC8800_CODEC_UNRELATED||a->state==AIC8800_WIFI_FAULT;
        if(handled!=takes){
            fprintf(stderr,"claim %d, handling %d: state %u phase %u link %u flags %#x id %#x bytes %u result %d\n",
                takes,handled,(unsigned)states[s],phase,link,flags,ids[k],bytes[k],(int)result);
            abort();
        }
        if(a->summary.skipped!=w->summary.skipped){assert(result==AIC8800_CODEC_OK&&ev==AIC8800_WIFI_NO_EVENT);++skipped;}
        if(takes)++taken;else ++left;
    }
    assert(taken&&left&&skipped);
    printf("claim agreement: %u records taken, %u left, %u skipped results consumed\n",taken,left,skipped);
}
int main(int argc,char **argv)
{
    assert(argc==3||(argc==4&&!strcmp(argv[3],"completion-deadline")));FILE *f=fopen(argv[1],"rb");assert(f);
    assert(fread(transcript,512,14,f)==14&&fgetc(f)==EOF);assert(!fclose(f));
    f=fopen(argv[2],"rb");assert(f);assert(fread(challenge_bytes,1,16,f)==16);assert(!fclose(f));
    if(argc==4) {
        /* The transport observes after parsing; isolate that closing boundary
         * without repeating initialization or scan traffic already checked. */
        struct aic8800_wifi_config c={.rf_profile_record=1,.channel_policy_record=2,
            .profile=1,.channel_count=1,.channels={{2412,0,1,17}}};
        assert(aic8800_wifi_init(&wifi,&c));assert(aic8800_wifi_claim(&wifi,&transport,1,100,1));
        wifi.state=AIC8800_WIFI_WAITING;wifi.phase=12;wifi.vif=1;wifi.summary.accepted=1;
        uint8_t bytes[3]={1,0,0};struct aic8800_sdio_response r={.has_message=1,.message_id=0x1001,
            .parameter_bytes=3,.parameters=bytes};
        assert(aic8800_wifi_response(&wifi,&transport,&r,99,NULL)==AIC8800_CODEC_OK);
        assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&wifi.completion_deadline==100);
        uint64_t now;assert(late_completion_clock(&m,&now));aic8800_wifi_observe(&wifi,&transport,now);
        assert(wifi.state==AIC8800_WIFI_FAULT&&wifi.error==AIC8800_WIFI_TIME_ERROR&&wifi.scan_done);
        /* Also preserve a shorter command bound when advancing to preparation. */
        memset(&wifi,0,sizeof(wifi));assert(aic8800_wifi_init(&wifi,&c));assert(aic8800_wifi_claim(&wifi,&transport,1,100,1));
        wifi.state=AIC8800_WIFI_WAITING;wifi.phase=5;wifi.expected_cfm=1;wifi.command_deadline=50;
        r.message_id=1;r.parameter_bytes=0;r.parameters=NULL;
        assert(aic8800_wifi_response(&wifi,&transport,&r,49,NULL)==AIC8800_CODEC_OK);
        assert(wifi.state==AIC8800_WIFI_PREPARING&&wifi.completion_deadline==50);
        aic8800_wifi_observe(&wifi,&transport,50);
        assert(wifi.state==AIC8800_WIFI_FAULT&&wifi.error==AIC8800_WIFI_TIME_ERROR);
        puts("AIC Wi-Fi: final and intermediate confirmation deadlines survive state changes");return 0;
    }
    confirmation_lengths();
    begin(AIC8800_PAD_KEEP);setup();identity(2000);
    while(transport.state==AIC8800_TRANSPORT_IDENTITY)step();
    base_transport=transport;base_host=host;base_card=card;base_model=m;
    fresh(0);host.config.ops.write32=wifi_write;
    struct aic8800_wifi_config c={.rf_profile_record=1,.channel_policy_record=2,
        .profile=1,.channel_count=2,.channels={{2412,0,1,17},{5180,1,5,10}},.he=1}; /* HE as the vendor, for the transcript */
    c.channels[0].flags=0;assert(!aic8800_wifi_init(&wifi,&c));c.channels[0].flags=1;
    assert(aic8800_wifi_init(&wifi,&c));assert(!aic8800_wifi_init(&wifi,&c));
    {unsigned tries=0;while(tries<200&&!aic8800_transport_start_wifi(&transport,&wifi,m.now+8000)){step();++tries;}assert(tries<200);} /* after the runtime's 5 ms wake */
    for(unsigned i=0;i<3000&&wifi.state!=AIC8800_WIFI_READY;++i)step();
    assert(wifi.state==AIC8800_WIFI_READY&&command_at==13&&runtime.binding_confirmed);
    /* Management confirmations count toward the trace's slowest confirmation (here all answer at once). */
    assert(transport.trace_slow_id&&transport.trace_slow_ms<10u);
    assert(wifi.calibration_addresses[3]==0x203000&&wifi.mac[0]==2&&wifi.mac[5]==5);
    assert(wifi.version[0]==0x06090101&&wifi.max_stations==8&&wifi.max_vifs==4&&wifi.vif==1);
    idle();save_ready();

    assert(aic8800_transport_scan(&transport,m.now+2000));run_scan();
    assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&wifi.summary.accepted&&wifi.scan_done&&scan_count==1);
    idle();struct aic8800_wifi_scan_summary summary;
    assert(!aic8800_transport_scan(&transport,m.now+1000));
    transport.pending=1; /* The associated data path can already own the next SDIO transfer. */
    assert(aic8800_transport_take_scan(&transport,&summary));
    transport.pending=0;
    assert(summary.received==1&&summary.reported_results==1&&!summary.status&&wifi.state==AIC8800_WIFI_READY);

    /* A result from the air this worker cannot use is skipped and counted by its reason; the scan completes. An
     * unknown channel and a message too short for the header once stopped the worker. */
    static const struct { enum aic8800_wifi_skip reason; uint16_t frequency, bytes; uint8_t band; } skips[]={
        {AIC8800_WIFI_SKIP_ELEMENTS,2412,54,0},{AIC8800_WIFI_SKIP_SHORT,2412,54,0},{AIC8800_WIFI_SKIP_CHANNEL,2417,54,0},
        {AIC8800_WIFI_SKIP_SHORT,2412,8,0},{AIC8800_WIFI_SKIP_OTHER,2412,54,0}};
    for(int corrupt=1;corrupt<=5;++corrupt) {
        /* A message too short to name its interface is counted whichever interface sent it: the scan sends two. */
        const unsigned count=corrupt==4?2u:1u;
        restore_ready();corrupt_result=corrupt;assert(aic8800_transport_scan(&transport,m.now+2000));run_scan();
        assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&!wifi.error&&wifi.summary.received==0&&wifi.summary.skipped==count);
        idle();assert(aic8800_transport_take_scan(&transport,&summary)&&summary.skipped==count&&summary.reported_results==1);
        const struct aic8800_wifi_scan_skips *k=&wifi.skips;
        for(unsigned i=0;i<AIC8800_WIFI_SKIPS;++i)assert(k->by_reason[i]==(i==skips[corrupt-1].reason?count:0u));
        assert(k->last_reason==skips[corrupt-1].reason&&k->last_frequency==skips[corrupt-1].frequency);
        assert(k->last_bytes==skips[corrupt-1].bytes&&k->last_band==skips[corrupt-1].band);
    }
    /* A scan of a subset of the configured channels sends those channels only, in one request, and refuses an empty
     * mask or a channel the configuration lacks; the full scan after it sends them all again. */
    for(unsigned mask=1;mask<=3;++mask){
        restore_ready();one_channel=mask;assert(aic8800_transport_scan_channels(&transport,mask,m.now+2000));
        assert(!aic8800_transport_scan_channels(&transport,mask,m.now+2000)&&wifi.scan_mask==mask);run_scan();
        assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&!wifi.error&&wifi.scan_done&&scan_count==1);
        idle();assert(aic8800_transport_take_scan(&transport,&summary));
    }
    restore_ready();assert(!aic8800_transport_scan_channels(&transport,0,m.now+2000)&&!aic8800_transport_scan_channels(&transport,4,m.now+2000));
    /* A channel may be let initiate; the scan then probes with the wildcard SSID, one zero-length name. A channel that
     * requires radar detection never is, and nothing changes while a command is in flight. */
    restore_ready();
    assert(!wifi.probe_wildcard);
    assert(aic8800_transport_permit_initiation(&transport,0)&&!(wifi.config.channels[0].flags&1)&&wifi.probe_wildcard);
    assert(!aic8800_transport_permit_initiation(&transport,1)&&wifi.config.channels[1].flags==5);   /* radar */
    assert(!aic8800_transport_permit_initiation(&transport,2));                                     /* no such channel */
    active_scan=1;assert(aic8800_transport_scan(&transport,m.now+2000));
    assert(!aic8800_transport_permit_initiation(&transport,0));
    run_scan();assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&!wifi.error);idle();
    assert(aic8800_transport_take_scan(&transport,&summary));
    restore_ready();assert(aic8800_transport_scan(&transport,m.now+2000)&&!wifi.scan_mask);run_scan();
    assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&!wifi.error);idle();assert(aic8800_transport_take_scan(&transport,&summary));
    /* A nonzero completion status ends the scan with its results and keeps the status, as the reference does. */
    restore_ready();final_status=7;assert(aic8800_transport_scan(&transport,m.now+2000));run_scan();
    assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&wifi.summary.status==7&&!wifi.error);
    idle();assert(aic8800_transport_take_scan(&transport,&summary)&&summary.status==7);final_status=0;
    restore_ready();drop_scan=1;assert(aic8800_transport_scan(&transport,m.now+2000));
    for(unsigned i=0;i<500&&wifi.state!=AIC8800_WIFI_WAITING;++i)step();
    assert(scan_count==1);m.now=wifi.command_deadline;step();assert(wifi.error==AIC8800_WIFI_TIME_ERROR);
    {   /* Before the security stage, the record's fault site names the confirmation the Wi-Fi worker waited for. */
        struct aic8800_fault_site site;aic8800_fault_site_capture(&site,&transport,NULL,0);
        assert(site.expected_cfm==0x1009&&site.transport_error==AIC8800_TRANSPORT_WIFI_ERROR&&!site.security);}
    wifi_fault();
    restore_ready();fail_scan_tx=1;assert(aic8800_transport_scan(&transport,m.now+2000));
    for(unsigned i=0;i<500&&wifi.state!=AIC8800_WIFI_FAULT;++i)step();
    assert(m.position==4&&host.request.data==transport.tx&&wifi.request[9]==0x10);wifi_fault();
    /* Expected rates for choosing among one network's access points: HT, VHT and HE capability elements present, an
     * HT operation element with a secondary channel above and any width allowed, and a VHT operation element of 80 MHz.
     * A 2.4 GHz access point at -45 dBm runs MCS 11: 143.4 Mbit/s at 20 MHz, 286.8 at 40. A 5 GHz one at -60 dBm with
     * 80 MHz runs MCS 5 there (-66 dBm plus 6 dB), 288.1 Mbit/s, and ranks above it; at -67 dBm it runs MCS 3, 144.1. */
    {uint8_t ies[]={45,2,0x60,0, 191,2,0x20,0, 255,2,35,0, 61,3,6,0,0, 192,3,1,42,0};unsigned width=0;
     ies[15]=0;assert(aic8800_wifi_expected_kbit(0,1,-45,ies,sizeof(ies)-5,&width)==143400&&width==20);
     ies[15]=5;assert(aic8800_wifi_expected_kbit(0,1,-45,ies,sizeof(ies),&width)==286800&&width==40);
     assert(aic8800_wifi_expected_kbit(1,1,-60,ies,sizeof(ies),&width)==288136&&width==80);
     assert(aic8800_wifi_expected_kbit(1,1,-67,ies,sizeof(ies),&width)==144068&&width==80);
     assert(aic8800_wifi_expected_kbit(1,1,-90,ies,sizeof(ies),&width)==1000);
     /* A probe answer's rate_info (IEEE 802.11-2020 rate tables): HE 80 MHz MCS 11, one stream, 0.8 us guard: 600.5
      * Mbit/s; VHT 80 MHz MCS 9, one stream, long guard: 390; HT 20 MHz MCS 7: 65 (72.2 short guard); OFDM code 12: 54. */
     assert(aic8800_wifi_rate_kbit(5u<<11|2u<<7|11u)==600490);
     assert(aic8800_wifi_rate_kbit(4u<<11|2u<<7|9u)==390000);
     assert(aic8800_wifi_rate_kbit(2u<<11|7u)==65000&&aic8800_wifi_rate_kbit(2u<<11|1u<<9|7u)==72222);
     assert(aic8800_wifi_rate_kbit(12u)==54000&&aic8800_wifi_rate_kbit(7u<<11)==0);
     /* With HE disabled, the lower-signal VHT candidate outranks the HT candidate. */
     assert(aic8800_wifi_expected_kbit(0,0,-45,ies,sizeof(ies),&width)==150000&&width==40);
     assert(aic8800_wifi_expected_kbit(1,0,-63,ies,sizeof(ies),&width)==195000&&width==80);
     ies[1]=200;assert(aic8800_wifi_expected_kbit(1,1,-40,ies,sizeof(ies),&width)==54000&&width==20);} /* malformed: no element read */
    associated_scan();
    claim_agreement();
    puts("AIC Wi-Fi: claim agreement, source ABI/sequence, calibration, management, binding serialization, passive scan, expected rates, retained failures and confirmation lengths passed");
    return 0;
}
