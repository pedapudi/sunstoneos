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
static uint8_t transcript[15][512];
static unsigned command_at, scan_count;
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
    assert(command_at<15&&m.bytes==512&&!memcmp(m.transmitted,transcript[command_at],512));++command_at;
    uint16_t id=(uint16_t)(m.transmitted[8]|(uint16_t)m.transmitted[9]<<8);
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
    memset(receive,0,sizeof(receive));command_at=14;scan_count=0;
    drop_scan=corrupt_result=fail_scan_tx=final_status=0;
}
static void wifi_fault(void)
{
    assert(wifi.state==AIC8800_WIFI_FAULT);retained_fault();
}
static void run_scan(void)
{
    unsigned seen=0;
    for(unsigned i=0;i<1200&&wifi.state!=AIC8800_WIFI_SCAN_DONE&&wifi.state!=AIC8800_WIFI_FAULT;++i){
        step();
        if(transport.held){
            struct aic8800_wifi_scan_result view;
            if(aic8800_transport_peek_scan(&transport,&view)){
                assert(view.frame_bytes==42&&view.frequency==2412&&view.rssi_dbm==-48);
                assert(view.has_ssid&&view.ssid_bytes==4&&!memcmp(view.ssid,"test",4));
                assert(view.frame==wifi.frame&&!memcmp(view.bssid,"\x22\x23\x24\x25\x26\x27",6));
                unsigned before=m.command_count;step();assert(m.command_count==before);
                assert(!aic8800_transport_peek_scan(&transport,(void *)wifi.frame));
                assert(!aic8800_transport_scan(&transport,m.now+1000));++seen;
            }else{
                struct aic8800_sdio_response raw;assert(aic8800_transport_peek(&transport,&raw));
                /* A foreign VIF's result, or one whose frame was skipped, stays raw. */
                assert(raw.message_id==0x1004&&(raw.parameters[8]==2||corrupt_result));
            }
            assert(aic8800_transport_consume(&transport));
        }
    }
    assert(seen==!corrupt_result);
}
/* Confirmation lengths, as the reference's command manager reads them (rwnx_cmds.c copies param_len as sent and the
 * handlers read only their fields): each message is accepted at the bytes this driver reads and refused one byte
 * shorter. Longer messages keep the bytes read; the station payload and the security copy stay within their storage. */
static struct aic8800_wifi_config length_config={.rf_profile_record=1,.channel_policy_record=2,
    .profile=1,.channel_count=1,.channels={{2412,0,1,17}},.he=1};
static enum aic8800_codec_result length_case(struct aic8800_wifi *w,unsigned phase,uint16_t id,const uint8_t *p,unsigned n)
{
    memset(w,0,sizeof(*w));assert(aic8800_wifi_init(w,&length_config));assert(aic8800_wifi_claim(w,&transport,1,100000,1));
    w->state=AIC8800_WIFI_WAITING;w->phase=phase;w->expected_cfm=phase==13?0x1009:(phase==14?0x1801:id);
    w->vif=1;w->max_vifs=4;w->max_stations=8;w->command_deadline=100000;w->link=AIC8800_WIFI_CONNECTING;
    struct aic8800_sdio_response r={.has_message=1,.message_id=id,.parameter_bytes=n,.parameters=p};
    return aic8800_wifi_response(w,&transport,&r,2);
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
     * calibration 3, MAC 4, reset 5, version 6, ME configuration 7, channels 8, channel access 9, start 10,
     * coexistence 11, interface 12, then scan 13 and connect 14. MM_SET_STACK_START_CFM: is_5g_support, read. */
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
    assert(length_case(&w,12,0x07,p,2)==AIC8800_CODEC_OK&&w.state==AIC8800_WIFI_READY&&w.vif==1);
    length_refused(&w,12,0x07,p,1);
    /* SCANU_START_CFM: vif_idx, status and result_cnt. */
    memset(p,0,sizeof(p));p[0]=1;p[2]=3;
    assert(length_case(&w,13,0x1001,p,3)==AIC8800_CODEC_OK&&w.scan_done&&w.summary.reported_results==3);
    length_refused(&w,13,0x1001,p,2);
    /* SM_CONNECT_CFM: status. */
    memset(p,0,sizeof(p));
    assert(length_case(&w,14,0x1801,p,1)==AIC8800_CODEC_OK&&w.station_accepted);
    length_refused(&w,14,0x1801,p,0);
    /* SM_CONNECT_IND: read through ac_param, which ends at byte 852. A refused association (status 1) is
     * judged without the target checks; a longer indication is held at the 852 bytes read. */
    memset(p,0,sizeof(p));p[0]=1;p[9]=1;
    assert(length_case(&w,14,0x1802,p,852)==AIC8800_CODEC_UNRELATED&&w.station_held&&w.station_event.bytes==852);
    assert(w.link==AIC8800_WIFI_LINK_DOWN&&w.state!=AIC8800_WIFI_FAULT);
    assert(length_case(&w,14,0x1802,p,900)==AIC8800_CODEC_UNRELATED&&w.station_held&&w.station_event.bytes==852);
    length_refused(&w,14,0x1802,p,851);
    /* The access point's EDCA parameters come from the WMM parameter element of its association response, each record
     * to its hardware queue by ACI (best effort 1, background 0, video 2, voice 3), and the firmware's report from
     * ac_param: here the WMM specification's default access point values. */
    {
        static const uint8_t wmm[26]={221,24,0x00,0x50,0xf2,2,1,1,0,0, 0x03,0xa4,0,0, 0x27,0xa4,0,0, 0x42,0x43,94,0,
            0x62,0x32,47,0};
        memset(p,0,sizeof(p));p[0]=1;p[9]=1;p[16]=sizeof(wmm);memcpy(p+20,wmm,sizeof(wmm));put32(p+836+4,0x138542);
        assert(length_case(&w,14,0x1802,p,852)==AIC8800_CODEC_UNRELATED&&w.ap_edca_found);
        assert(w.ap_edca[0]==0xa47&&w.ap_edca[1]==0xa43&&w.ap_edca[2]==0x5e432&&w.ap_edca[3]==0x2f322);
        assert(w.reported_edca[1]==0x138542&&!w.reported_edca[0]);
    }
    /* SM_DISCONNECT_IND: reason, vif_idx, ft_over_ds and reassoc; the sixth byte is padding. */
    memset(p,0,sizeof(p));p[2]=1;
    assert(length_case(&w,14,0x1805,p,5)==AIC8800_CODEC_UNRELATED&&w.station_held&&w.link==AIC8800_WIFI_LINK_DOWN);
    length_refused(&w,14,0x1805,p,4);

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
int main(int argc,char **argv)
{
    assert(argc==3||(argc==4&&!strcmp(argv[3],"completion-deadline")));FILE *f=fopen(argv[1],"rb");assert(f);
    assert(fread(transcript,512,15,f)==15&&fgetc(f)==EOF);assert(!fclose(f));
    f=fopen(argv[2],"rb");assert(f);assert(fread(challenge_bytes,1,16,f)==16);assert(!fclose(f));
    if(argc==4) {
        /* The transport observes after parsing; isolate that closing boundary
         * without repeating initialization or scan traffic already checked. */
        struct aic8800_wifi_config c={.rf_profile_record=1,.channel_policy_record=2,
            .profile=1,.channel_count=1,.channels={{2412,0,1,17}}};
        assert(aic8800_wifi_init(&wifi,&c));assert(aic8800_wifi_claim(&wifi,&transport,1,100,1));
        wifi.state=AIC8800_WIFI_WAITING;wifi.phase=13;wifi.vif=1;wifi.summary.accepted=1;
        uint8_t bytes[3]={1,0,0};struct aic8800_sdio_response r={.has_message=1,.message_id=0x1001,
            .parameter_bytes=3,.parameters=bytes};
        assert(aic8800_wifi_response(&wifi,&transport,&r,99)==AIC8800_CODEC_OK);
        assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&wifi.completion_deadline==100);
        uint64_t now;assert(late_completion_clock(&m,&now));aic8800_wifi_observe(&wifi,&transport,now);
        assert(wifi.state==AIC8800_WIFI_FAULT&&wifi.error==AIC8800_WIFI_TIME_ERROR&&wifi.scan_done);
        /* Also preserve a shorter command bound when advancing to preparation. */
        memset(&wifi,0,sizeof(wifi));assert(aic8800_wifi_init(&wifi,&c));assert(aic8800_wifi_claim(&wifi,&transport,1,100,1));
        wifi.state=AIC8800_WIFI_WAITING;wifi.phase=5;wifi.expected_cfm=1;wifi.command_deadline=50;
        r.message_id=1;r.parameter_bytes=0;r.parameters=NULL;
        assert(aic8800_wifi_response(&wifi,&transport,&r,49)==AIC8800_CODEC_OK);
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
    assert(wifi.state==AIC8800_WIFI_READY&&command_at==14&&runtime.binding_confirmed);
    /* Management confirmations count toward the trace's slowest confirmation (here all answer at once). */
    assert(transport.trace_slow_id&&transport.trace_slow_ms<10u);
    assert(wifi.calibration_addresses[3]==0x203000&&wifi.mac[0]==2&&wifi.mac[5]==5);
    assert(wifi.version[0]==0x06090101&&wifi.max_stations==8&&wifi.max_vifs==4&&wifi.vif==1);
    idle();save_ready();

    assert(aic8800_transport_scan(&transport,m.now+2000));run_scan();
    assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&wifi.summary.accepted&&wifi.scan_done&&scan_count==1);
    idle();struct aic8800_wifi_scan_summary summary;
    assert(!aic8800_transport_scan(&transport,m.now+1000));
    assert(aic8800_transport_take_scan(&transport,&summary));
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
        assert(wifi.state==AIC8800_WIFI_SCAN_DONE&&!wifi.error&&!wifi.held&&wifi.summary.received==0&&wifi.summary.skipped==count);
        idle();assert(aic8800_transport_take_scan(&transport,&summary)&&summary.skipped==count&&summary.reported_results==1);
        const struct aic8800_wifi_scan_skips *k=&wifi.skips;
        for(unsigned i=0;i<AIC8800_WIFI_SKIPS;++i)assert(k->by_reason[i]==(i==skips[corrupt-1].reason?count:0u));
        assert(k->last_reason==skips[corrupt-1].reason&&k->last_frequency==skips[corrupt-1].frequency);
        assert(k->last_bytes==skips[corrupt-1].bytes&&k->last_band==skips[corrupt-1].band);
    }
    restore_ready();final_status=7;assert(aic8800_transport_scan(&transport,m.now+2000));run_scan();
    assert(wifi.summary.status==7&&wifi.error==AIC8800_WIFI_STATUS_ERROR);wifi_fault();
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
    {uint8_t ies[]={45,2,0,0, 191,2,0,0, 255,2,35,0, 61,3,6,0,0, 192,3,1,42,0};unsigned width=0;
     ies[15]=0;assert(aic8800_wifi_expected_kbit(0,-45,ies,sizeof(ies)-5,&width)==143400&&width==20);
     ies[15]=5;assert(aic8800_wifi_expected_kbit(0,-45,ies,sizeof(ies),&width)==286800&&width==40);
     assert(aic8800_wifi_expected_kbit(1,-60,ies,sizeof(ies),&width)==288136&&width==80);
     assert(aic8800_wifi_expected_kbit(1,-67,ies,sizeof(ies),&width)==144068&&width==80);
     assert(aic8800_wifi_expected_kbit(1,-90,ies,sizeof(ies),&width)==1000);
     ies[1]=200;assert(aic8800_wifi_expected_kbit(1,-40,ies,sizeof(ies),&width)==54000&&width==20);} /* malformed: no element read */
    puts("AIC Wi-Fi: source ABI/sequence, calibration, management, binding serialization, passive scan, expected rates, retained failures and confirmation lengths passed");
    return 0;
}
