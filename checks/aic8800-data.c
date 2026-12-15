/* Reuse host callbacks at an explicit initialized, associated checkpoint. */
#define AIC8800_RUNTIME_FIXTURE_MAIN data_runtime_unused_main
#include "aic8800-runtime.c"
#undef AIC8800_RUNTIME_FIXTURE_MAIN
#include "aic8800_data.h"
static struct aic8800_wifi wifi;
static struct aic8800_data data;
static uint8_t expected[2][1536], rx_packet[128], ethernet[1514];
static unsigned sent_data,last_frames,aggregate_case;
/* arrive_on_write: a received record reaches the card as that many data writes from now ends, its interrupt raised while
 * the write held the data lines, so the controller's latch does not set (m.irq_seen). */
static int arrive_on_write;
static int uncertain_write, late_bus;
static int data_clock(void *ctx,uint64_t *out)
{
    if(late_bus&&data.state==AIC8800_DATA_DONE)m.now=data.deadline;
    return now_cb(ctx,out);
}
static unsigned flow_reads;static uint64_t flow_read_at; /* CMD52 reads of the flow-control register (function 1, 3) */
/* A chip that keeps its own buffer count: pool buffers, shared by data frames waiting for the air (none leave here:
 * the air is busy) and frames it has received that the host has not read yet. The flow-control register reads the
 * free count. A data frame written with no buffer free wedges it: the register then reads 0 and it delivers nothing. */
/* An asleep chip (one never sent the host-awake request) keeps the frames it holds and sends none; the request 0x11
 * to function 1 register 2 wakes it: it clears bit 0 of that register, sets bit 4 of register 1 and sends them. */
static struct {unsigned enabled,pool,queued,received,wedged,asleep,woke;} chip;
static unsigned wifi_commands;
/* Function 1 register 2 writes (the host-awake handshake), in order. */
static uint8_t awake_writes[16];static unsigned awake_count;
/* The frame cap's cases: a chip 24 buffers above the cap, and the buffers its air frees after a measured hold, a little
 * more than half the cap so that the next wait falls inside the 10 ms bound. */
#define CAP_POOL (AIC8800_FRAME_CAP+24u)
#define DRAINED (AIC8800_FRAME_CAP/2u+AIC8800_FRAME_CAP/16u)
static unsigned chip_free(void){return chip.wedged?0:chip.pool-chip.queued-chip.received;}
static int data_write(void *ctx,uint32_t off,uint32_t value)
{
    if(chip.enabled&&chip.received&&!m.card[1][4])chip.received=0; /* the host has read them */
    if(off==0x18&&!(value&(1u<<21))&&(value&63)==52){const uint32_t arg=m.regs[0x1c/4];
        if(!(arg>>31)&&((arg>>28)&7)==1&&((arg>>9)&0x1ffff)==3){++flow_reads;flow_read_at=m.now;
            if(chip.enabled)m.card[1][3]=(uint8_t)chip_free();}
        if((arg>>31)&&((arg>>28)&7)==1&&((arg>>9)&0x1ffff)==2&&awake_count<16u)awake_writes[awake_count++]=(uint8_t)arg;
        if(chip.enabled&&((arg>>28)&7)==1&&((arg>>9)&0x1ffff)==2){
            if((arg>>31)&&(arg&0xff)==0x11){if(chip.asleep)chip.queued=0;chip.asleep=0;chip.woke=1;}
            else if(!(arg>>31)&&chip.woke){m.card[1][2]&=(uint8_t)~1u;m.card[1][1]|=0x10;}}}
    if(uncertain_write&&off==0x200&&m.write&&m.position==4){++m.accesses;return 0;}
    int ok=write_cb(ctx,off,value);
    if(off==0x200&&m.write&&m.position==m.bytes&&wifi.state==AIC8800_WIFI_REQUEST)++wifi_commands;
    else if(off==0x200&&m.write&&m.position==m.bytes) {
        ++sent_data;assert(m.bytes==data.request_bytes&&!memcmp(m.transmitted,data.request,m.bytes));
        if(arrive_on_write&&!--arrive_on_write){m.card[1][4]=1;m.irq_edge=1;m.irq_level=1;m.irq_seen=1;}
        last_frames=data.lent; /* each frame takes one of the chip's buffers */
        if(chip.enabled){if(chip_free()<last_frames)chip.wedged=1;else chip.queued+=last_frames;}
        assert(host.request.data==data.request); /* CMD53 borrows the worker's packet. */
        if(!aggregate_case)assert(last_frames==1&&!memcmp(m.transmitted,expected[data.result.eapol?0:1],m.bytes));
    }
    return ok;
}
static struct {
    unsigned count;
    struct aic8800_data_frame frames[8];
    uint8_t bytes[8][1514];
    int follow[8], last[8];
} rx_log;
static struct { unsigned count; uint16_t last_id; uint8_t last_type; } raw_log;
static unsigned raw_mark;
static uint8_t free_credit_on_rx;
static int on_data_rx(void *ctx, const struct aic8800_data_frame *f, int follow, int last)
{
    (void)ctx;
    if (rx_log.count < 8u) {
        unsigned k = rx_log.count;
        rx_log.frames[k] = *f;
        memcpy(rx_log.bytes[k], f->ethernet, f->bytes);
        rx_log.frames[k].ethernet = rx_log.bytes[k];
        rx_log.follow[k] = follow; rx_log.last[k] = last;
    }
    ++rx_log.count;
    return 1;
}
static void on_data_unclaimed(void *ctx, const struct aic8800_sdio_response *r)
{
    (void)ctx;
    ++raw_log.count; raw_log.last_id = r->message_id; raw_log.last_type = r->transport_type;
    if (free_credit_on_rx) { m.card[1][3] = free_credit_on_rx; free_credit_on_rx = 0; }
}
static void checkpoint(int secure)
{
    reset_model();host.state=SUNXI_SDIO_READY;host.card_hz=375000;
    host.config.ops.read32=transport_read;host.config.ops.write32=data_write;host.config.ops.now=data_clock;
    card.host=&host;card.initialized=1;card.state=SDIO_CARD_READY;card.function_count=2;card.capabilities=2;
    card.functions[1].has_manufacturer=1;card.functions[1].manufacturer=0xc8a1;card.functions[1].device=0x0082;
    card.functions[2].has_manufacturer=1;card.functions[2].manufacturer=0xc8a1;card.functions[2].device=0x0182;
    card.functions[1].max_block_bytes=512;card.functions[1].enable_timeout_ms=100;
    m.card[1][3]=3;memset(&transport,0,sizeof(transport));memset(receive,0,sizeof(receive));
    memset(&firmware,0,sizeof(firmware));memset(&runtime,0,sizeof(runtime));memset(&wifi,0,sizeof(wifi));memset(&data,0,sizeof(data));
    struct aic8800_transport_config tc={.variant=AIC8800_TRANSPORT_D80_BOOTSTRAP,.pad=AIC8800_PAD_KEEP,
        .ticks_per_ms=10,.command_timeout=200,.poll_interval=5};
    assert(aic8800_transport_init(&transport,&card,&tc));
    firmware.initialized=1;firmware.owner=&transport;firmware.state=AIC8800_FW_START_CONFIRMED;
    transport.firmware=&firmware;transport.state=AIC8800_TRANSPORT_START_CONFIRMED;
    struct aic8800_runtime_config rc={.read_platform_id=platform_id,.context=&m,.binding_timeout=2000};
    assert(aic8800_runtime_init(&runtime,&rc));assert(aic8800_transport_start_runtime(&transport,&runtime,m.now+10000));
    struct aic8800_wifi_config wc={.rf_profile_record=1,.channel_policy_record=2,
        .profile=1,.channel_count=1,.channels={{2412,0,1,17}}};
    assert(aic8800_wifi_init(&wifi,&wc));{unsigned tries=0;while(tries<200&&!aic8800_transport_start_wifi(&transport,&wifi,m.now+8000)){step();++tries;}assert(tries<200);} /* after the runtime's 5 ms wake */
    wifi.state=AIC8800_WIFI_READY;wifi.vif=1;wifi.max_stations=8;wifi.max_vifs=4;wifi.ap_index=3;
    wifi.link=secure?AIC8800_WIFI_SECURITY_PENDING:AIC8800_WIFI_ASSOCIATED_OPEN;wifi.association_generation=1;
    const uint8_t mac[]={2,1,2,3,4,5},ap[]={2,0x11,0x22,0x33,0x44,0x55};
    memcpy(wifi.mac,mac,6);memcpy(wifi.target.bssid,ap,6);
    wifi.target.security=secure?AIC8800_WIFI_WPA2_PSK_CCMP:AIC8800_WIFI_OPEN;
    assert(aic8800_data_init(&data));assert(aic8800_transport_start_data(&transport,&data));
    assert(!aic8800_data_init(&data));sent_data=0;uncertain_write=late_bus=0;
    memset(&rx_log,0,sizeof(rx_log));memset(&raw_log,0,sizeof(raw_log));raw_mark=0;
    aic8800_transport_set_rx(&transport,on_data_rx,NULL);
    aic8800_transport_set_unclaimed(&transport,on_data_unclaimed,NULL);
}
static void frame(int control)
{
    memset(ethernet,0,sizeof(ethernet));memcpy(ethernet,wifi.target.bssid,6);memcpy(ethernet+6,wifi.mac,6);
    ethernet[12]=control?0x88:8;ethernet[13]=control?0x8e:0;
    if(control){ethernet[14]=2;ethernet[15]=1;}else for(unsigned i=14;i<sizeof(ethernet);++i)ethernet[i]=(uint8_t)i;
}
static void bus_done(void)
{
    for(unsigned i=0;i<1000&&!data.result.bus_transferred&&transport.state!=AIC8800_TRANSPORT_FAULT;++i)step();
    assert(data.result.bus_transferred);
}
static void rx(const uint8_t *p,unsigned n)
{
    idle();memset(receive,0,sizeof(receive));memcpy(receive,p,n);m.card[1][4]=1;
}
/* The board's event-driven owner (apps/os/board-radio.c event_work): it polls only when the transport reports work, a
 * card interrupt is latched, or the transport's next deadline comes; otherwise it sleeps. The card raises its
 * interrupt while a receive record waits. Returns the owner wakes until done(), or 0 when the owner would sleep with
 * no wake left before limit ticks. */
static unsigned event_owner(int (*done)(void),uint64_t limit)
{
    const uint64_t end=m.now+limit;
    for(unsigned wakes=1;m.now<end;++wakes){
        if(done())return wakes;
        m.irq_level=m.card[1][4]!=0;if(m.irq_level)sunxi_sdio_poll(&host);
        if(transport.pending||aic8800_transport_event_work(&transport,m.now)){step();continue;}
        const uint64_t due=aic8800_transport_event_deadline(&transport,m.now);
        if(!due||due<=m.now||due>=end)return 0;
        m.now=due-1;step();
    }
    return 0;
}
static int record_seen(void){return raw_log.count>raw_mark;}
static int waiting_for_interrupt(void){return transport.irq_wait&&transport.rx_idle&&!host.sdio_pending;}
static void cfm(uint8_t *p,uint32_t status,uint32_t index)
{memset(p,0,12);p[0]=8;p[2]=0x12;put32(p+4,status);put32(p+8,index);}
static void wait_rx(unsigned n)
{
    unsigned base=rx_log.count;
    for(unsigned i=0;i<1000&&rx_log.count<base+n&&transport.state!=AIC8800_TRANSPORT_FAULT;++i)step();
    assert(rx_log.count==base+n);
}
static void raw(void)
{
    unsigned rbase=raw_log.count,dbase=rx_log.count;
    for(unsigned i=0;i<1000&&raw_log.count==rbase&&transport.state!=AIC8800_TRANSPORT_FAULT;++i)step();
    assert(raw_log.count==rbase+1u&&rx_log.count==dbase);idle();
}
/* QoS MPDU carrying a two-subframe A-MSDU: IPv4 with four and six payload
 * bytes, the first padded to four bytes. Optional damage tests refusal. */
static unsigned amsdu(uint8_t *record,unsigned damage)
{
    memset(record,0,256);memcpy(record,rx_packet,60);
    uint8_t *m=record+60;m[0]=0x88;m[1]=2;memcpy(m+4,wifi.mac,6);memcpy(m+10,wifi.target.bssid,6);
    memcpy(m+16,wifi.target.bssid,6);m[24]=0x80;
    const uint8_t snap[]={0xaa,0xaa,3,0,0,0,8,0};uint8_t *q=m+26;
    memcpy(q,wifi.mac,6);memcpy(q+6,wifi.target.bssid,6);q[13]=12;memcpy(q+14,snap,8);
    for(unsigned i=0;i<4;++i)q[22+i]=(uint8_t)(1+i);
    q+=28;q[0]=0xff;q[5]=0xff;q[1]=q[2]=q[3]=q[4]=0xff;q[6]=9;q[13]=14;memcpy(q+14,snap,8);
    for(unsigned i=0;i<6;++i)q[22+i]=(uint8_t)(0x40+i);
    if(damage==1)q[13]=15;      /* Declared length runs past the MPDU. */
    if(damage==2){q[20]=0x88;q[21]=0x8e;} /* EAPOL inside an aggregate. */
    unsigned n=26+28+28;record[0]=(uint8_t)n;record[1]=0;return n+60;
}
static void amsdu_cases(void)
{
    uint8_t record[256];
    memset(&rx_log,0,sizeof(rx_log));
    rx(record,amsdu(record,0));wait_rx(2);
    const struct aic8800_data_frame *v0=&rx_log.frames[0],*v1=&rx_log.frames[1];
    assert(!v0->eapol&&v0->bytes==18&&!rx_log.follow[0]&&!rx_log.last[0]);
    assert(!memcmp(v0->ethernet,wifi.mac,6)&&!memcmp(v0->ethernet+6,wifi.target.bssid,6));
    assert(v0->ethernet[12]==8&&v0->ethernet[13]==0&&v0->ethernet[14]==1&&v0->ethernet[17]==4);
    assert(v1->bytes==20&&v1->ethernet[0]==0xff&&rx_log.follow[1]&&rx_log.last[1]);
    assert(v1->ethernet[6]==9&&v1->ethernet[14]==0x40&&v1->ethernet[19]==0x45);
    idle();
    for(unsigned damage=1;damage<=2;++damage){rx(record,amsdu(record,damage));raw();}
}
/* The PHY rate kept from a unicast record's receive vector, in Mbit/s rounded down: IEEE 802.11-2020 rate tables. */
static void rate_cases(void)
{
    static const struct {uint8_t v12,v16,v18,v19,v21,v23,v24;uint16_t mbit;} cases[]={
        {0x00,0x20,0,0,0,0,0,5},      /* DSSS/CCK code 2: 5.5 Mbit/s */
        {0x00,0xc0,0,0,0,0,0,54},     /* OFDM code 12 */
        {0x02,0,0x04,7,0,0,0,72},     /* HT-MF MCS 7, 20 MHz, short GI: 72.2 */
        {0x12,0,0,7,0,0,0,135},       /* HT-MF MCS 7, 40 MHz, long GI */
        {0x02,0,0,15,0,0,0,130},      /* HT-MF MCS 15: two streams of MCS 7 */
        {0x24,0,0x04,0,0x09,0,0,433}, /* VHT MCS 9, 80 MHz, short GI */
        {0x04,0,0,0,0x08,0,0,78},     /* VHT MCS 8, 20 MHz, long GI */
        {0x05,0,0,0,0,0,0x0b,143},    /* HE-SU MCS 11, 20 MHz, 0.8 us GI: 143.4 */
        {0x05,0,0x04,0,0,0,0x07,81},  /* HE-SU MCS 7, 1.6 us GI: 81.2 */
        {0x05,0,0x08,0,0,0,0x07,73},  /* HE-SU MCS 7, 3.2 us GI: 73.1 */
        {0x05,0,0,0x04,0,0,0x03,17},  /* HE-SU MCS 3 with DCM: 34.4 halved */
        {0x06,0,0,0,0,0x40,0x07,37},  /* HE-MU MCS 7 on a 106-tone RU: 37.5 */
        {0x05,0,0x0c,0,0,0,0x07,0},   /* HE GI code 3 is undefined */
        {0x02,0,0,32,0,0,0,0},        /* HT MCS 32 is outside the table */
    };
    uint8_t record[256];
    for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        unsigned n=amsdu(record,0);record[12]=cases[i].v12;record[16]=cases[i].v16;record[18]=cases[i].v18;
        record[19]=cases[i].v19;record[21]=cases[i].v21;record[23]=cases[i].v23;record[24]=cases[i].v24;
        const uint64_t before=data.rx_rate_sum;
        data.rx_rate=0xee;memset(&rx_log,0,sizeof(rx_log));rx(record,n);wait_rx(2);
        assert(data.rx_rate==(cases[i].mbit>255?255:cases[i].mbit));
        assert(data.rx_rate_sum-before==cases[i].mbit);
        idle();
    }
}
/* The records of the last transfer: each frame's first payload byte, at most 64; returns the frames before the end
 * mark, and checks that each matches the golden frame but for that byte and that the mark and its block are whole. */
static unsigned transfer_frames(uint8_t first[64])
{
    unsigned at=0,frames=0;
    while(at+4<=m.bytes){
        const unsigned length=(m.transmitted[at]|(unsigned)m.transmitted[at+1]<<8)&0x0fffu;if(!length)break;
        assert(length==28+1500&&frames<64);first[frames++]=m.transmitted[at+32];
        uint8_t record[1532];memcpy(record,m.transmitted+at,sizeof(record));record[32]=expected[1][32];
        assert(!memcmp(record,expected[1],sizeof(record)));at+=1532;
    }
    assert(at%512?at+4<=m.bytes&&!m.transmitted[at]&&!m.transmitted[at+1]&&!m.transmitted[at+2]&&!m.transmitted[at+3]:1);
    assert(m.bytes==((at%512?at+4:at)+511)/512*512);
    return frames;
}
static void pack_frame(uint8_t marker,int ahead,uint64_t deadline)
{
    ethernet[14]=marker;assert(aic8800_transport_send_data_ahead(&transport,ethernet,sizeof(ethernet),ahead,deadline));
}
/* Aggregation, as the vendor's aicwf_sdio_send (aic8800_fdrv/aicwf_sdio.c): the frames packed while a frame waits for the
 * chip's buffers go in one transfer, at most the free count less the reserve and at most AIC8800_DATA_AGGREGATE, each
 * as its own record and the transfer ended by a zero-length header; frames from the urgent queue go ahead of the data
 * in their own order, and a frame that waits past its deadline leaves alone. */
static void aggregate_cases(void)
{
    struct aic8800_data_result result;uint8_t first[64];
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));aggregate_case=1;
    chip.enabled=1;chip.pool=40;chip.queued=35;chip.received=chip.wedged=chip.woke=chip.asleep=0;m.card[1][3]=40;
    transport.flow_reference=1; /* no frame cap: the reserve alone limits the transfer */
    for(unsigned i=0;i<5;++i)pack_frame((uint8_t)(0x40+i),0,m.now+2000);
    assert(data.frames==5);
    for(unsigned i=0;i<1000&&sent_data<1u;++i)step();
    assert(sent_data==1&&last_frames==3&&transfer_frames(first)==3&&first[0]==0x40&&first[2]==0x42&&m.bytes==4608);
    for(unsigned i=0;i<1000&&data.frames!=2u;++i)step();
    assert(data.frames==2&&data.state==AIC8800_DATA_REQUEST&&chip.queued==38);
    chip.queued=35;for(unsigned i=0;i<1000&&sent_data<2u;++i)step();
    assert(sent_data==2&&last_frames==2&&transfer_frames(first)==2&&first[0]==0x43&&first[1]==0x44&&m.bytes==3072);
    for(unsigned i=0;i<1000&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&result.bus_transferred&&!result.expired);
    assert(data.frames_sent==5&&data.transfers==2&&!data.frames_expired);idle();
    /* Frames from the urgent queue go ahead of the data, in their order. */
    chip.queued=38;pack_frame(0x50,0,m.now+2000);pack_frame(0x51,0,m.now+2000);pack_frame(0x60,1,m.now+2000);
    pack_frame(0x61,1,m.now+2000);chip.queued=0;for(unsigned i=0;i<1000&&sent_data<3u;++i)step();
    assert(sent_data==3&&transfer_frames(first)==4&&first[0]==0x60&&first[1]==0x61&&first[2]==0x50&&first[3]==0x51);
    for(unsigned i=0;i<1000&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result));idle();
    /* At most 64 frames are packed, and a chip with 127 free buffers takes them all in one 98,304-byte transfer. */
    chip.queued=38;{unsigned packed=0;ethernet[14]=0x70;
        while(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),transport.deadline))++packed; /* 0.5 s on this bus */
        assert(packed==AIC8800_DATA_AGGREGATE&&data.frames==AIC8800_DATA_AGGREGATE);}
    chip.pool=127;chip.queued=0;for(unsigned i=0;i<20000&&sent_data<4u;++i)step();
    assert(sent_data==4&&last_frames==64&&transfer_frames(first)==64&&m.bytes==98304);
    for(unsigned i=0;i<20000&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result));idle();chip.pool=40;
    /* A frame that waits past its deadline leaves alone; the one packed after it, with a later deadline, stays. The
     * chip still delivers frames meanwhile, so the transport does not count it wedged. */
    chip.queued=38;pack_frame(0x80,0,m.now+300);pack_frame(0x81,0,m.now+2000);
    for(unsigned i=0;i<1000&&!(transport.credit_until>m.now);++i)step();
    {uint8_t notice[12];cfm(notice,0,0);rx(notice,sizeof(notice));}raw();
    for(unsigned i=0;i<1000&&data.frames==2u;++i)step();
    assert(data.frames==1&&data.frames_expired==1&&data.state==AIC8800_DATA_REQUEST&&transport.state==AIC8800_TRANSPORT_RUNTIME);
    chip.queued=0;for(unsigned i=0;i<1000&&sent_data<5u;++i)step();
    assert(sent_data==5&&transfer_frames(first)==1&&first[0]==0x81);
    for(unsigned i=0;i<1000&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&!result.expired);idle();
    transport.flow_reference=0;chip.enabled=0;chip.queued=0;
    /* The frame cap holds data frames, not the frames packed ahead of them. A chip of CAP_POOL buffers holds 14 more
     * frames than the cap that it has received and the host has not yet read, so the count reads that many in use with
     * 10 free: the cap holds the data frame, but a TCP acknowledgement packed ahead goes alone, as during a download. */
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    chip.enabled=1;chip.pool=CAP_POOL;chip.queued=chip.received=chip.wedged=chip.woke=chip.asleep=0;m.card[1][3]=CAP_POOL;
    pack_frame(0x90,0,m.now+2000);bus_done();assert(transport.credit_pool==CAP_POOL&&aic8800_transport_take_data_result(&transport,&result));
    idle();chip.queued=0;
    {uint8_t burst[12];cfm(burst,0,0);memset(receive,0,sizeof(receive));memcpy(receive,burst,sizeof(burst));
     m.card[1][4]=1;chip.received=AIC8800_FRAME_CAP+14u;}
    const unsigned caps=transport.flow.holds_cap,before=sent_data;
    pack_frame(0x91,0,m.now+2000);pack_frame(0x92,1,m.now+2000);
    for(unsigned i=0;i<1000&&sent_data==before;++i)step();
    assert(sent_data==before+1&&transfer_frames(first)==1&&first[0]==0x92&&transport.flow.used==AIC8800_FRAME_CAP+14u&&transport.flow.holds_cap==caps);
    chip.enabled=0;chip.queued=chip.received=0;aggregate_case=0;
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
}
/* The network task's in-place pair (aic8800_data_reserve and aic8800_data_commit) packs the bytes a copied send packs,
 * with the payload 4-byte aligned. With confirmations asked for, the last frame lent carries the first confirmation
 * host id, and the firmware's confirmation of it is consumed and counted. */
static void in_place_cases(void)
{
    static uint8_t copied[3*1532];uint32_t ends[3];struct aic8800_data_result result;
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    for(unsigned i=0;i<3;++i){ethernet[14]=(uint8_t)(0xa0+i);
        assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),transport.deadline));}
    memcpy(copied,data.request,sizeof(copied));memcpy(ends,data.ends,sizeof(ends));
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    assert(aic8800_transport_data_room(&transport)==AIC8800_DATA_AGGREGATE);
    assert(!aic8800_transport_data_reserve(&transport,sizeof(ethernet)+1));
    for(unsigned i=0;i<3;++i){
        uint8_t *p=aic8800_transport_data_reserve(&transport,sizeof(ethernet));assert(p&&!((uintptr_t)(p+14)&3u));
        ethernet[14]=(uint8_t)(0xa0+i);memcpy(p,ethernet,sizeof(ethernet));
        assert(aic8800_transport_data_commit(&transport,sizeof(ethernet),1,transport.deadline));
    }
    assert(aic8800_transport_data_room(&transport)==AIC8800_DATA_AGGREGATE-3u);
    assert(!memcmp(data.request,copied,sizeof(copied))&&!memcmp(data.ends,ends,sizeof(ends)));
    data.confirm=1;chip.enabled=1;chip.pool=40;chip.queued=chip.received=chip.wedged=chip.woke=chip.asleep=0;
    m.card[1][3]=40;transport.flow_reference=1;aggregate_case=1;
    aic8800_transport_data_flush(&transport);
    for(unsigned i=0;i<1000&&!sent_data;++i)step();
    const uint8_t *hostid=m.transmitted+2u*1532u+8u;
    assert(sent_data==1&&last_frames==3&&(hostid[0]|(uint32_t)hostid[1]<<8|(uint32_t)hostid[2]<<16|(uint32_t)hostid[3]<<24)==
        (0x80000000u|AIC8800_DATA_CONFIRM_BASE));
    for(unsigned i=0;i<1000&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&result.bus_transferred);idle();
    uint8_t notice[12];cfm(notice,1,0x80000000u|AIC8800_DATA_CONFIRM_BASE);chip.queued=0;rx(notice,sizeof(notice));
    for(unsigned i=0;i<1000&&!data.confirmations;++i)step();
    assert(data.confirmations==1&&!transport.rx_paused&&transport.state==AIC8800_TRANSPORT_RUNTIME);
    transport.flow_reference=0;chip.enabled=0;chip.queued=0;aggregate_case=0;
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
}
/* A frame with nothing after its Ethernet header goes out with 46 zero bytes, by either way in, over whatever the request
 * held before; the frame after it follows at its end. */
static void empty_payload_case(void)
{
    for(unsigned in_place=0;in_place<2;++in_place){
        checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
        memset(data.request,0xa5,sizeof(data.request));
        if(in_place){
            uint8_t *p=aic8800_transport_data_reserve(&transport,14);assert(p);memcpy(p,ethernet,14);
            assert(aic8800_transport_data_commit(&transport,14,1,transport.deadline));
        }else assert(aic8800_transport_send_data(&transport,ethernet,14,transport.deadline));
        assert(data.ends[0]==80u&&data.request[0]==28+46&&!data.request[1]&&data.request[4]==46&&!data.request[5]);
        assert(!memcmp(data.request+12,ethernet,14));
        for(unsigned i=32;i<80;++i)assert(!data.request[i]);
        assert(aic8800_transport_send_data(&transport,ethernet,15,transport.deadline)&&data.request[84]==1&&!data.request[85]);
    }
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
}
/* A scan on the association (`wifi scan` from a shell on the link it scans). The association stands while the Wi-Fi
 * worker is busy with it: a frame packed before the request is neither dropped nor a fault, the open port keeps its
 * authority, and frames arrive. Frames go once the firmware has acknowledged the request, wait while it is off the
 * association's channel (MM_CHANNEL_PRE_SWITCH_IND to MM_CHANNEL_SWITCH_IND, as the vendor stops and starts the
 * interface's queues, rwnx_msg_rx.c), and go as before once the scan has completed. */
static void associated_scan_cases(void)
{
    struct aic8800_data_result result;struct aic8800_wifi_scan_summary summary;uint8_t record[32];
    const uint8_t home[]={2,0,0,0},finish[]={1,0,0};
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    wifi.station_event.channel_index=2;wifi_commands=0;
    m.card[1][3]=2; /* the chip at its reserve: a command goes, a data frame waits */
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    assert(aic8800_transport_scan(&transport,m.now+5000)&&wifi.associated_scan);
    for(unsigned i=0;i<400&&wifi.state!=AIC8800_WIFI_WAITING;++i)step();
    assert(wifi_commands==1&&aic8800_wifi_waiting_for_confirmation(&wifi)&&transport.state==AIC8800_TRANSPORT_RUNTIME);
    assert(data.state==AIC8800_DATA_REQUEST&&data.frames==1&&data.open_authority==5&&!sent_data);
    m.card[1][3]=3;for(unsigned i=0;i<100;++i)step();
    assert(!sent_data); /* the request's confirmation serializes the command lane */
    memset(record,0,sizeof(record));message(record,0x1009,finish,2);rx(record,sizeof(record));
    bus_done();assert(sent_data==1&&wifi.state==AIC8800_WIFI_WAITING);
    for(unsigned i=0;i<400&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&result.bus_transferred&&!result.expired);
    memset(&rx_log,0,sizeof(rx_log));rx(rx_packet,128);wait_rx(1);assert(rx_log.frames[0].generation==1);idle();
    memset(record,0,sizeof(record));message(record,0x0045,home,1);rx(record,sizeof(record));
    for(unsigned i=0;i<400&&!wifi.off_channel;++i)step();
    assert(wifi.off_channel&&!aic8800_transport_data_room(&transport));idle();
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    for(unsigned i=0;i<100;++i)step();
    assert(sent_data==1&&data.state==AIC8800_DATA_REQUEST&&transport.state==AIC8800_TRANSPORT_RUNTIME);
    memset(record,0,sizeof(record));message(record,0x0044,home,4);rx(record,sizeof(record));
    for(unsigned i=0;i<400&&sent_data<2;++i)step();
    assert(sent_data==2&&!wifi.off_channel);
    for(unsigned i=0;i<400&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&result.bus_transferred);
    memset(record,0,sizeof(record));message(record,0x1001,finish,3);rx(record,sizeof(record));
    for(unsigned i=0;i<400&&wifi.state!=AIC8800_WIFI_SCAN_DONE;++i)step();
    idle();assert(aic8800_transport_take_scan(&transport,&summary)&&wifi.state==AIC8800_WIFI_READY&&!wifi.associated_scan);
    assert(data.open_authority==5&&aic8800_transport_data_room(&transport)==AIC8800_DATA_AGGREGATE);
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    for(unsigned i=0;i<400&&sent_data<3;++i)step();
    assert(sent_data==3&&transport.state==AIC8800_TRANSPORT_RUNTIME);
}
int main(int argc,char **argv)
{
    assert(argc==3||(argc==4&&(!strcmp(argv[3],"--retained-disconnect")||!strcmp(argv[3],"--high-bit-cfm"))));FILE *f=fopen(argv[1],"rb");assert(f);assert(fread(expected,1536,2,f)==2&&fgetc(f)==EOF);assert(!fclose(f));
    f=fopen(argv[2],"rb");assert(f);assert(fread(rx_packet,1,128,f)==128&&fgetc(f)==EOF);assert(!fclose(f));
    if(argc==4&&!strcmp(argv[3],"--high-bit-cfm")) {
        checkpoint(1);frame(1);assert(aic8800_transport_send_data(&transport,ethernet,18,m.now+2000));bus_done();
        uint8_t record[12];cfm(record,6,0);record[2]=0x92;rx(record,sizeof(record));
        for(unsigned i=0;i<400&&data.state!=AIC8800_DATA_DONE&&transport.state!=AIC8800_TRANSPORT_FAULT;++i)step();
        struct aic8800_data_result result;assert(aic8800_transport_take_data_result(&transport,&result));
        assert(result.raw_status==6&&result.firmware_status_valid&&result.retry_required&&result.software_retry_required);
        assert(!result.acknowledged&&!result.tx_done&&result.bus_transferred);
        puts("AIC data: confirmation type bit7 is ignored; retry status remains distinct from ACK and bus completion");return 0;
    }
    if(argc==4) {
        checkpoint(1);frame(1);assert(aic8800_transport_send_data(&transport,ethernet,18,m.now+2000));bus_done();
        uint8_t record[24]={0},loss[]={3,0,1,0,0,0};message(record,0x1805,loss,6);rx(record,sizeof(record));
        for(unsigned i=0;i<400&&transport.state!=AIC8800_TRANSPORT_FAULT;++i)step();
        assert(raw_log.count==1&&raw_log.last_id==0x1805);
        assert(wifi.station_event.kind==AIC8800_WIFI_DISCONNECTION);
        /* The handshake that sent the frame failed with the link (aic8800_supplicant_fail): the frame is discarded as an
         * ordinary one is, and the transport stays up for recovery. */
        assert(data.state==AIC8800_DATA_IDLE&&data.result.expired&&transport.state!=AIC8800_TRANSPORT_FAULT);
        puts("AIC data: unsolicited disconnect keeps the raw and parsed event and discards the EAPOL frame awaiting its confirmation");return 0;
    }
    checkpoint(1);frame(0);assert(!aic8800_transport_authorize_open_data(&transport,5));
    assert(!aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    frame(1);assert(aic8800_transport_send_data(&transport,ethernet,18,m.now+2000));
    assert(!aic8800_transport_send_data(&transport,ethernet,18,m.now+2000));
    assert(!aic8800_transport_disconnect(&transport,3,m.now+2000));
    m.card[1][3]=2;for(unsigned i=0;i<100;++i)step();assert(!sent_data&&data.state==AIC8800_DATA_REQUEST);
    m.card[1][3]=3;bus_done();assert(data.state==AIC8800_DATA_WAITING&&sent_data==1);
    uint8_t reply[24];cfm(reply,0,0);rx(reply,12);raw();assert(data.state==AIC8800_DATA_WAITING);
    cfm(reply,9,17);rx(reply,12);raw();assert(data.state==AIC8800_DATA_WAITING);
    cfm(reply,9,0x80000000u);rx(reply,12);
    for(unsigned i=0;i<300&&data.state!=AIC8800_DATA_DONE;++i)step();
    struct aic8800_data_result result;assert(!aic8800_transport_take_data_result(&transport,(void *)data.request));
    assert(aic8800_transport_take_data_result(&transport,&result));
    assert(result.eapol&&result.bus_transferred&&result.firmware_status_valid&&result.tx_done&&result.acknowledged);
    assert(!result.retry_required&&!result.software_retry_required&&result.raw_index==0x80000000u);
    memset(&rx_log,0,sizeof(rx_log));rx(rx_packet,128);wait_rx(1);
    const struct aic8800_data_frame *view=&rx_log.frames[0];
    assert(view->eapol&&view->bytes==18&&view->generation==1);
    assert(!memcmp(view->ethernet,wifi.mac,6)&&!memcmp(view->ethernet+6,wifi.target.bssid,6));
    assert(view->ethernet[12]==0x88&&view->ethernet[14]==2);idle();
    /* Monitor, other-interface and non-data records, a CCMP status whose security header does not fit the frame, and
     * malformed EAPOL stay raw. */
    const unsigned offsets[]={36,48,49,60,95};
    const uint8_t masks[]={12,0x80,3,4,0xff};
    for(unsigned i=0;i<5;++i){uint8_t record[128];memcpy(record,rx_packet,128);record[offsets[i]]^=masks[i];rx(record,128);raw();}
    assert(data.rx_drop[0]==1&&data.rx_drop[2]==1&&data.rx_drop[3]==1&&data.rx_drop[4]==1&&data.rx_drop[6]==1);
    /* As in the reference host (rwnx_rx.c), the hardware A-MSDU flag yields to the QoS control's and the LLC header is
     * not checked: these records are delivered. */
    const unsigned taken[]={48,84};const uint8_t flips[]={1,1};
    for(unsigned i=0;i<2;++i){uint8_t record[128];memcpy(record,rx_packet,128);record[taken[i]]^=flips[i];
        memset(&rx_log,0,sizeof(rx_log));rx(record,128);wait_rx(1);idle();}
    /* QoS without reorder/AMSDU has a bounded two-byte header extension. */
    uint8_t qos[128];memcpy(qos,rx_packet,128);memmove(qos+86,qos+84,12);qos[84]=qos[85]=0;qos[60]|=0x80;qos[0]+=2;
    memset(&rx_log,0,sizeof(rx_log));rx(qos,128);wait_rx(1);assert(rx_log.frames[0].bytes==18);idle();
    /* A reorder-flagged MPDU is delivered in arrival order. */
    qos[48]|=0x20;memset(&rx_log,0,sizeof(rx_log));rx(qos,128);wait_rx(1);assert(rx_log.frames[0].bytes==18);idle();
    cfm(reply,9,0);rx(reply,12);raw(); /* stale CFM cannot complete another packet */

    checkpoint(0);frame(0);assert(!aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    assert(aic8800_transport_authorize_open_data(&transport,5));
    assert(!aic8800_transport_send_data(&transport,data.request,18,m.now+2000));
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    bus_done();assert(aic8800_transport_take_data_result(&transport,&result));
    assert(!result.eapol&&result.bus_transferred&&!result.firmware_status_valid&&!result.acknowledged);
    idle();++wifi.association_generation;
    assert(!aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000)&&!data.open_authority);
    assert(aic8800_transport_authorize_open_data(&transport,6));
    uint8_t ip[128];memcpy(ip,rx_packet,128);ip[90]=8;ip[91]=0;
    memset(&rx_log,0,sizeof(rx_log));rx(ip,128);wait_rx(1);
    assert(!rx_log.frames[0].eapol&&rx_log.frames[0].generation==2);idle();
    amsdu_cases();rate_cases();
    wifi.link=AIC8800_WIFI_LINK_UNRESOLVED;step();assert(!data.open_authority&&data.state==AIC8800_DATA_IDLE);

    checkpoint(1);frame(1);assert(aic8800_transport_send_data(&transport,ethernet,18,m.now+2000));
    /* An EAPOL frame awaiting its confirmation when the link goes down is discarded: its handshake has failed. */
    bus_done();wifi.link=AIC8800_WIFI_LINK_DOWN;step();
    assert(data.state==AIC8800_DATA_IDLE&&data.result.expired&&transport.state!=AIC8800_TRANSPORT_FAULT);
    checkpoint(1);frame(1);assert(aic8800_transport_send_data(&transport,ethernet,18,m.now+2000));
    uncertain_write=1;for(unsigned i=0;i<500&&transport.state!=AIC8800_TRANSPORT_FAULT;++i)step();
    assert(data.state==AIC8800_DATA_FAULT&&!data.result.bus_transferred&&data.request[2]==1);retained_fault();
    checkpoint(1);frame(1);assert(aic8800_transport_send_data(&transport,ethernet,18,m.now+2000));
    bus_done();m.now=data.deadline;step();assert(data.error==AIC8800_DATA_TIME_ERROR);retained_fault();
    /* Flow control. Each data frame reads the chip's free buffers immediately before its transfer. Against a chip that
     * keeps its own count (eight buffers, the air busy), an aggregate of six received frames arriving after the second
     * transfer takes the buffers a reading before it showed free: the third frame must wait for the host to read them
     * rather than overrun the chip. A count kept from one reading across transfers sends it and wedges the chip. */
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    chip.enabled=1;chip.pool=8;chip.queued=chip.received=chip.wedged=0;flow_reads=0;
    for(unsigned i=0;i<4;++i){
        if(i==2){uint8_t burst[12];cfm(burst,0,0);memset(receive,0,sizeof(receive));memcpy(receive,burst,sizeof(burst));
            m.card[1][4]=1;chip.received=6;}
        assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
        for(unsigned j=0;j<1000&&!data.result.bus_transferred&&!chip.wedged&&transport.state!=AIC8800_TRANSPORT_FAULT;++j)step();
        assert(!chip.wedged&&data.result.bus_transferred&&aic8800_transport_take_data_result(&transport,&result));idle();}
    assert(sent_data==4&&chip.queued==4&&flow_reads>=5);chip.enabled=0;
    /* A reading at the reserve ends the frame's turn. The next reading comes after the vendor's back-off
     * (aicwf_sdio_flow_ctrl: 200 us for the first 29 readings, then 2 ms up to the 39th, then 10 ms; 2, 20 and 100
     * ticks here) or after a received record, and the receive status is not read without the card's interrupt. */
    m.card[1][3]=6;flow_reads=0;
    for(unsigned i=0;i<4;++i){assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
        bus_done();assert(aic8800_transport_take_data_result(&transport,&result));idle();}
    assert(flow_reads==4&&sent_data==8);
    m.card[1][3]=2;flow_reads=0;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    for(unsigned i=0;i<1000&&flow_reads<1;++i)step();
    assert(flow_reads==1);
    {uint64_t last=flow_read_at;
     for(unsigned k=2;k<=41;++k){
        for(unsigned i=0;i<4000&&flow_reads<k;++i)step();
        const uint64_t gap=flow_read_at-last,want=k<=30?2u:k<=40?20u:100u;last=flow_read_at;
        assert(flow_reads==k&&gap>=want&&gap<=want+8);}
     assert(sent_data==8);}
    const uint64_t again=flow_read_at;uint8_t notice[12];cfm(notice,0,0);rx(notice,sizeof(notice));raw();
    for(unsigned i=0;i<1000&&flow_reads<42;++i)step();
    assert(flow_reads==42&&flow_read_at-again<100&&sent_data==8);
    m.card[1][3]=3;bus_done();assert(sent_data==9&&aic8800_transport_take_data_result(&transport,&result));idle();
    /* Run 92c1c521's stall under the event-driven owner: the chip's free buffers stay at 2, the reserve, with one data
     * frame waiting for them, and a record waits to be received with the card's interrupt raised. The record must be
     * received within a few owner wakes, well before the frame's 2,000-tick deadline, and the frame must not go. */
    host.events=1;m.allow_irq_ack=1;m.card[1][3]=2;
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    for(unsigned i=0;i<100&&!(transport.credit_until>m.now);++i)step();
    assert(data.state==AIC8800_DATA_REQUEST&&transport.credit_until>m.now&&transport.credit_read==2);
    /* Held, with the card's interrupt delivered as an event: the credit is re-read after each back-off, and the receive
     * status is not read until the interrupt comes. */
    {const unsigned status=transport.trace_status_reads,reads=flow_reads;
     for(unsigned i=0;i<400&&flow_reads<reads+3u;++i)step();
     assert(flow_reads>=reads+3u&&transport.trace_status_reads==status&&sent_data==9);}
    cfm(notice,0,0);memset(receive,0,sizeof(receive));memcpy(receive,notice,sizeof(notice));m.card[1][4]=1;
    raw_mark=raw_log.count;
    const unsigned wakes=event_owner(record_seen,1000);
    printf("credit stall: owner wakes to the held record %u, sent %u, data state %d, phase %u, irq_wait %u\n",
        wakes,sent_data,(int)data.state,transport.phase,transport.irq_wait);
    assert(wakes&&wakes<20&&sent_data==9&&data.state==AIC8800_DATA_REQUEST);
    idle();host.events=0;m.card[1][3]=3;bus_done();assert(sent_data==10&&aic8800_transport_take_data_result(&transport,&result));idle();
    /* A frame that waits past its deadline for buffers while the chip still delivers frames (a busy medium) is dropped
     * alone: the worker finishes it unsent and the next frame goes. */
    m.card[1][3]=2;flow_reads=0;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+300));
    for(unsigned i=0;i<1000&&!(transport.credit_until>m.now);++i)step();
    cfm(notice,0,0);rx(notice,sizeof(notice));raw();
    for(unsigned i=0;i<1000&&data.state==AIC8800_DATA_REQUEST;++i)step();
    assert(data.state==AIC8800_DATA_DONE&&transport.state==AIC8800_TRANSPORT_RUNTIME&&sent_data==10);
    assert(aic8800_transport_take_data_result(&transport,&result)&&result.expired&&!result.bus_transferred);idle();
    m.card[1][3]=3;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    bus_done();assert(sent_data==11&&aic8800_transport_take_data_result(&transport,&result)&&!result.expired);idle();
    /* Run a983ea13's holds: the card keeps its interrupt raised while a second record waits, so the controller's latch,
     * acknowledged before the first record's status read, does not set again. A frame held after the first record must
     * read the status rather than wait for an interrupt that will not come. */
    host.events=1;m.irq_edge=1;m.irq_seen=0;m.card[1][3]=2;
    cfm(notice,0,0);memset(receive,0,sizeof(receive));memcpy(receive,notice,sizeof(notice));m.card[1][4]=1;rx_more=1;
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    raw_mark=raw_log.count;assert(event_owner(record_seen,1000));
    raw_mark=raw_log.count;
    {const unsigned wakes=event_owner(record_seen,1000);
     printf("raised interrupt: owner wakes to the second record %u, data state %d\n",wakes,(int)data.state);
     assert(wakes&&wakes<20&&!rx_more&&data.state==AIC8800_DATA_REQUEST);}
    host.events=0;m.irq_edge=0;m.irq_level=0;m.card[1][3]=3;
    bus_done();assert(sent_data==12&&aic8800_transport_take_data_result(&transport,&result)&&!result.expired);idle();
    /* After a data write the vendor reads no receive status (aicwf_sdio_tx_process). Here every write is followed by
     * one, since the controller's latch can miss a card interrupt raised during the write: packed frames go with one
     * credit reading and one status read each, and a record that arrives after the burst raises the latch and is
     * still received. */
    host.events=1;m.allow_irq_ack=1;m.card[1][3]=3;
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    bus_done();assert(sent_data==13&&aic8800_transport_take_data_result(&transport,&result));idle();
    assert(transport.rx_idle);
    {const unsigned status=transport.trace_status_reads;flow_reads=0;transport.config.ticks_per_ms=100;
     for(unsigned i=0;i<3;++i)assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
     for(unsigned i=0;i<1000&&data.state!=AIC8800_DATA_DONE;++i)step();
     assert(aic8800_transport_take_data_result(&transport,&result)&&!result.expired);idle();
     transport.config.ticks_per_ms=10;
     assert(sent_data==16&&flow_reads==3&&transport.trace_status_reads==status+3u&&transport.irq_wait);
     cfm(notice,0,0);memset(receive,0,sizeof(receive));memcpy(receive,notice,sizeof(notice));m.card[1][4]=1;
     raw_mark=raw_log.count;assert(event_owner(record_seen,1000)&&transport.trace_status_reads>status+1u);}
    m.irq_level=0;idle();
    /* A record whose interrupt the latch missed: the card raised it while a write held the data lines and holds it
     * raised, so the latch does not set. The status read after the write finds the record, where without it the
     * record waited for the chip's sleep timer (run 8da576ba went 230 ms without receiving during an upload). */
    {const uint32_t found=transport.unlatched.found;const unsigned sent=sent_data;
     assert(event_owner(waiting_for_interrupt,1000));
     cfm(notice,0,0);memset(receive,0,sizeof(receive));memcpy(receive,notice,sizeof(notice));arrive_on_write=1;
     assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
     const uint64_t from=m.now;raw_mark=raw_log.count;
     for(unsigned i=0;i<100&&raw_log.count==raw_mark;++i)step();
     printf("missed latch: record received %llu ticks after the frame was handed over, %u unprompted reads\n",
         (unsigned long long)(m.now-from),(unsigned)transport.unlatched.reads);
     assert(raw_log.count>raw_mark&&sent_data==sent+1u&&m.now-from<60u&&transport.unlatched.found==found+1u&&
         transport.unlatched.blocks_max>=1u);
     m.irq_edge=0;}
    for(unsigned i=0;i<100&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&!result.expired);
    m.irq_level=0;idle();
    /* The same during an upload, where packed frames keep coming: the record waits behind one write, not until the
     * last of 40 frames is written. */
    {const unsigned sent=sent_data;transport.config.ticks_per_ms=100;
     assert(event_owner(waiting_for_interrupt,1000));
     cfm(notice,0,0);memset(receive,0,sizeof(receive));memcpy(receive,notice,sizeof(notice));arrive_on_write=2;
     for(unsigned i=0;i<40;++i)assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+4000));
     uint64_t arrived=0;raw_mark=raw_log.count;
     for(unsigned i=0;i<2000&&raw_log.count==raw_mark;++i){step();if(!arrived&&sent_data==sent+2u)arrived=m.now;}
     printf("missed latch during an upload: record received %llu ticks after it arrived, %u of 40 frames written\n",
         (unsigned long long)(m.now-arrived),sent_data-sent);
     assert(arrived&&raw_log.count>raw_mark&&m.now-arrived<=130u&&sent_data-sent<40u);
     m.irq_edge=0;}
    for(unsigned i=0;i<4000&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&!result.expired);
    transport.config.ticks_per_ms=10;m.irq_level=0;idle();
    /* As run a983ea13: the card holds its interrupt raised for a second record, so the latch, acknowledged before the
     * first record's status read, does not set again. A frame held for buffers until the first record arrives, then
     * written, must be followed by a status read, since no interrupt will announce the second record. */
    m.irq_edge=1;m.irq_seen=0;m.card[1][3]=2;
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    for(unsigned i=0;i<100&&!(transport.credit_until>m.now);++i)step();
    cfm(notice,0,0);memset(receive,0,sizeof(receive));memcpy(receive,notice,sizeof(notice));m.card[1][4]=1;rx_more=1;
    free_credit_on_rx=3;raw_mark=raw_log.count;assert(event_owner(record_seen,1000));
    raw_mark=raw_log.count;
    {const uint64_t from=m.now;const unsigned wakes=event_owner(record_seen,1000);
     /* Read straight after the write (24 ticks here), not when the idle chip's sleep timer next reads it (325). */
     assert(wakes&&!rx_more&&sent_data==58&&m.now-from<100u);}
    for(unsigned i=0;i<100&&data.state!=AIC8800_DATA_DONE;++i)step();
    assert(aic8800_transport_take_data_result(&transport,&result)&&!result.expired);idle();
    host.events=0;m.irq_edge=0;m.irq_level=0;
    /* The frame cap. A chip of CAP_POOL buffers (24 more than the cap; the board's reads 127), read as its capacity at
     * the runtime's first reading, with the air busy (none leave), and no received rate known: frames go back to back,
     * one reading each, while fewer than AIC8800_FRAME_CAP buffers are in use. The next frame waits at the cap with 24
     * buffers still free, well above the reserve, and is read again one bus frame time later, still held. When the air
     * frees four buffers, with no record or confirmation to say so, it goes. An air-time cap at an assumed 1 Mbit/s held
     * every frame after the first here. */
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    data.rx_rate=0;chip.enabled=1;chip.pool=CAP_POOL;chip.queued=chip.received=chip.wedged=0;m.card[1][3]=CAP_POOL;
    for(unsigned i=0;i<AIC8800_FRAME_CAP;++i){
        flow_reads=0;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
        bus_done();assert(flow_reads==1&&aic8800_transport_take_data_result(&transport,&result));idle();}
    assert(chip.queued==AIC8800_FRAME_CAP&&transport.credit_pool==CAP_POOL);
    const uint32_t caps=transport.flow.holds_cap,before=sent_data;
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    for(unsigned i=0;i<1000&&transport.flow.holds_cap<caps+1u;++i)step();
    const uint64_t cap_read=flow_read_at;
    for(unsigned i=0;i<1000&&transport.flow.holds_cap<caps+2u;++i)step();
    /* One bus frame time apart (82 ticks), not the reserve's 200 us back-off: the chip has room. */
    assert(flow_read_at-cap_read>=82u&&flow_read_at-cap_read<=90u);
    assert(transport.flow.holds_cap==caps+2u&&transport.flow.reason==2u&&transport.flow.used==AIC8800_FRAME_CAP&&
        transport.credit_read==CAP_POOL-AIC8800_FRAME_CAP&&sent_data==before&&data.state==AIC8800_DATA_REQUEST);
    chip.queued-=4;bus_done();
    assert(sent_data==before+1&&transport.flow.used==AIC8800_FRAME_CAP-4u&&aic8800_transport_take_data_result(&transport,&result));
    idle();
    /* The drain measured: 4 buffers freed in the bus frame time after the cap hold. Filled to the cap again, the next
     * hold reads again when half the cap should have drained at that rate, half the cap x 85 / 4 ticks, here bounded by
     * the vendor's longest back-off step (10 ms, 100 ticks). When the air then frees DRAINED, a little more than half
     * the cap, the next hold waits half the cap / DRAINED of that interval, between one bus frame time and the bound; a
     * frame for the urgent lane ends that wait at once. */
    assert(transport.drain.freed==4u&&transport.drain.ticks>=82u&&transport.drain.ticks<=90u);
    const uint64_t most=100u;
    for(unsigned round=0;round<2;++round){
        while(chip.queued<AIC8800_FRAME_CAP){assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
            bus_done();assert(aic8800_transport_take_data_result(&transport,&result));idle();}
        const uint32_t holds=transport.flow.holds_cap;const unsigned sent=sent_data;
        assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
        for(unsigned i=0;i<1000&&transport.flow.holds_cap<holds+1u;++i)step();
        const uint64_t want=(transport.drain.ticks*(AIC8800_FRAME_CAP/2u)+transport.drain.freed-1u)/transport.drain.freed;
        const uint64_t expect=want<most?want:most;
        assert(transport.credit_until>=flow_read_at+expect&&transport.credit_until<=flow_read_at+expect+8u);
        if(!round){
            assert(want>most);chip.queued-=DRAINED;
            for(unsigned i=0;i<1000&&sent_data==sent;++i)step();
            assert(sent_data==sent+1&&transport.drain.freed==DRAINED);
            bus_done();assert(aic8800_transport_take_data_result(&transport,&result));idle();
            continue;}
        assert(want<most&&want>=82u);
        const unsigned reads=flow_reads;
        {unsigned i=0;while(i++<100&&!aic8800_transport_send_data_ahead(&transport,ethernet,sizeof(ethernet),1,m.now+2000))step();
         assert(i<=100&&m.now<transport.credit_until);}
        for(unsigned i=0;i<200&&sent_data==sent;++i)step();
        assert(sent_data==sent+1&&flow_reads==reads+1&&m.now<transport.credit_until);
        chip.queued-=8;
        for(unsigned i=0;i<1000&&data.state!=AIC8800_DATA_DONE;++i)step();
        assert(sent_data==sent+2&&aic8800_transport_take_data_result(&transport,&result));idle();
    }
    /* A count above the capacity counts as none in use. Once the chip has read 20 above its capacity and its frames
     * have gone, it reads its capacity again with the air idle: the next frame goes. The largest count ever seen, kept
     * as the capacity, would count 20 in use for good and hold every later frame at the cap. */
    chip.enabled=0;m.card[1][3]=CAP_POOL+20u;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    bus_done();assert(transport.flow.used==0&&aic8800_transport_take_data_result(&transport,&result));idle();
    m.card[1][3]=CAP_POOL;flow_reads=0;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
    bus_done();assert(flow_reads==1&&transport.credit_pool==CAP_POOL&&aic8800_transport_take_data_result(&transport,&result));idle();
    chip.enabled=0;chip.queued=0;m.now+=2000;
    /* Power control as the vendor runs it. The runtime starts with the chip allowed to sleep, so the first frame is
     * preceded by the wake request 0x11 to function 1 register 2 and reads of it until bit 0 clears. 30 ms after the
     * last bus transfer, with nothing to send and nothing waiting, the owner's timer lets the chip sleep (0x02); the
     * next frame wakes it again, and so does a received record, after it is handled. */
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    chip.enabled=1;chip.pool=CAP_POOL;chip.queued=chip.received=chip.wedged=chip.asleep=0;chip.woke=1;m.card[1][3]=CAP_POOL;
    awake_count=0;assert(transport.power.asleep);
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));bus_done();
    assert(aic8800_transport_take_data_result(&transport,&result));idle();
    assert(awake_count==1&&awake_writes[0]==0x11&&!transport.power.asleep&&transport.power.wakes==1&&!transport.power.missed);
    const uint64_t last=transport.power.active_at;
    {   /* The owner sleeps until the idle timer, then lets the chip sleep; this polled host does so at its first poll
         * after the timer (5 ticks apart), and the write takes a few ticks. */
        for(unsigned i=0;i<1000&&!transport.power.asleep;++i){
            if(transport.pending||aic8800_transport_event_work(&transport,m.now)){step();continue;}
            const uint64_t due=aic8800_transport_event_deadline(&transport,m.now);
            assert(due&&due>m.now);m.now=due;step();}
        assert(transport.power.asleep&&transport.power.sleeps==1&&awake_count==2&&awake_writes[1]==0x02&&
            m.now>=last+300u&&m.now<=last+310u);
    }
    idle();
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));bus_done();
    assert(aic8800_transport_take_data_result(&transport,&result));idle();
    assert(awake_count==3&&awake_writes[2]==0x11&&!transport.power.asleep&&transport.power.wakes==2);
    m.now+=400;for(unsigned i=0;i<100&&!transport.power.asleep;++i)step();
    assert(transport.power.asleep&&awake_count==4&&awake_writes[3]==0x02);idle();
    {uint8_t notice[12];cfm(notice,0,0);rx(notice,sizeof(notice));}raw();
    for(unsigned i=0;i<100&&transport.power.asleep;++i)step();
    assert(!transport.power.asleep&&awake_count==5&&awake_writes[4]==0x11&&transport.power.wakes==3);
    chip.enabled=0;chip.woke=0;m.now+=2000;
    /* The reference flow control (flow_reference, as at run 2ce0ccea): with the cap's frames in the chip and 24
     * buffers free, the frame goes, since only the reserve holds a frame, and with no hold no stall probe runs. */
    chip.enabled=1;chip.pool=CAP_POOL;chip.queued=AIC8800_FRAME_CAP;chip.received=chip.wedged=chip.woke=chip.asleep=0;
    transport.flow_reference=1;
    {const unsigned before=sent_data;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+3000));
     bus_done();assert(sent_data==before+1&&!transport.probe.stage&&aic8800_transport_take_data_result(&transport,&result)&&
        !result.expired);}
    transport.flow_reference=0;idle();chip.enabled=0;chip.queued=0;m.now+=2000;
    /* The stall probe, as on the board in run c0eb811d: an asleep chip holds the frames the cap allows, with 24
     * buffers free, sends none and delivers nothing. After AIC8800_PROBE_AFTER_MS of the next frame's hold the transport
     * reads function 1 registers 1 to 4, writes the wake request 0x11 to register 2, reads it until bit 0 clears, reads
     * 1 to 4 again and asks the firmware for the access point's station statistics (MM_GET_STA_INFO_REQ with its station
     * index). Here the chip wakes on the request and sends its frames, the firmware answers with a transmit rate and
     * failure count, which the worker keeps, the link stays up and the frame goes. The probe starts at the first reading after the wait, at
     * most one bus frame time (82 ticks here) later, and its own reads take a few ticks more. */
    chip.enabled=1;chip.pool=CAP_POOL;chip.queued=AIC8800_FRAME_CAP;chip.received=chip.wedged=chip.woke=0;chip.asleep=1;
    m.card[1][1]=m.card[1][2]=m.card[1][4]=0;
    const unsigned probe_sent=sent_data,probe_commands=wifi_commands;const uint64_t probe_start=m.now;
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+3000));
    for(unsigned i=0;i<20000&&transport.probe.stage!=4u;++i)step();
    assert(transport.probe.stage==4u&&transport.probe.flags==3u&&transport.probe.wake_reads==1u&&sent_data==probe_sent&&
        m.now-probe_start>=AIC8800_PROBE_AFTER_MS*10u&&m.now-probe_start<AIC8800_PROBE_AFTER_MS*10u+200u);
    assert(!transport.probe.before[0]&&!transport.probe.before[1]&&transport.probe.before[2]==CAP_POOL-AIC8800_FRAME_CAP&&
        transport.probe.after[0]==0x10&&transport.probe.after[1]==0x10&&transport.probe.after[2]==CAP_POOL);
    for(unsigned i=0;i<1000&&wifi.state!=AIC8800_WIFI_WAITING;++i)step();
    assert(wifi.state==AIC8800_WIFI_WAITING&&wifi_commands==probe_commands+1&&!wifi.probe_answered&&sent_data==probe_sent);
    assert(wifi.expected_cfm==0x76&&wifi.request[16]==wifi.ap_index&&transport.probe.answer==1u);
    {uint8_t answer[32]={0},parameters[12]={0};put32(parameters,0x2c0b);put32(parameters+4,77);
     message(answer,0x76,parameters,12);rx(answer,sizeof(answer));}
    for(unsigned i=0;i<1000&&wifi.state!=AIC8800_WIFI_READY;++i)step();
    assert(wifi.probe_answered&&wifi.state==AIC8800_WIFI_READY&&wifi.link==AIC8800_WIFI_ASSOCIATED_OPEN);
    assert(wifi.answers==1u&&wifi.answer[0].rate==0x2c0bu&&wifi.answer[0].failed==77u&&!wifi.answer[0].rssi);
    bus_done();assert(sent_data==probe_sent+1&&aic8800_transport_take_data_result(&transport,&result)&&!result.expired);
    idle();chip.enabled=0;chip.queued=0;m.now+=2000;
    aggregate_cases();in_place_cases();empty_payload_case();
    /* A frame held at the reserve for its whole deadline while the chip delivers nothing: the chip has wedged, and
     * the transport fails so that the radio's failure shutdown runs and its record returns. */
    const unsigned wedge_sent=sent_data;
    m.card[1][3]=2;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+300));
    for(unsigned i=0;i<1000&&transport.state==AIC8800_TRANSPORT_RUNTIME;++i)step();
    assert(transport.state==AIC8800_TRANSPORT_FAULT&&transport.error==AIC8800_TRANSPORT_DATA_ERROR&&sent_data==wedge_sent);
    /* Unsolicited SM_DISCONNECT_IND while ordinary unsent data frames are packed: frames are discarded
     * cleanly and the transport stays alive in RUNTIME instead of faulting. */
    {
        checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
        m.card[1][3]=2;assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));
        for(unsigned i=0;i<50&&data.state!=AIC8800_DATA_REQUEST;++i)step();
        assert(data.state==AIC8800_DATA_REQUEST&&!data.lent&&data.frames==1);
        uint8_t loss_rec[24]={0},loss[]={3,0,1,0,0,0};message(loss_rec,0x1805,loss,6);rx(loss_rec,sizeof(loss_rec));
        for(unsigned i=0;i<400&&wifi.link!=AIC8800_WIFI_LINK_DOWN;++i)step();
        assert(wifi.link==AIC8800_WIFI_LINK_DOWN&&transport.state==AIC8800_TRANSPORT_RUNTIME);
        assert(data.state==AIC8800_DATA_IDLE&&!data.frames&&data.frames_expired>=1);
    }
    /* Post-probe TX stall when firmware answers MM_GET_STA_INFO_REQ during the hold: transport signals
     * recoverable data_link_lost instead of faulting permanently. */
    {
        checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
        transport.credit_pool=CAP_POOL;
        chip.enabled=1;chip.pool=CAP_POOL;chip.queued=AIC8800_FRAME_CAP;chip.received=0;chip.wedged=0;chip.woke=0;chip.asleep=0;
        m.card[1][1]=m.card[1][2]=m.card[1][4]=0;
        assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+3000));
        for(unsigned i=0;i<20000&&transport.probe.stage!=4u;++i)step();
        assert(transport.probe.stage==4u);
        for(unsigned i=0;i<1000&&wifi.state!=AIC8800_WIFI_WAITING;++i)step();
        assert(wifi.expected_cfm==0x76);
        uint8_t answer[32]={0},parameters[12]={0};put32(parameters,0x2c0b);put32(parameters+4,99);
        message(answer,0x76,parameters,12);rx(answer,sizeof(answer));
        for(unsigned i=0;i<1000&&wifi.state!=AIC8800_WIFI_READY;++i)step();
        assert(wifi.probe_answered);
        for(unsigned i=0;i<20000&&!transport.data_link_lost&&transport.state==AIC8800_TRANSPORT_RUNTIME;++i)step();
        assert(transport.data_link_lost&&transport.state==AIC8800_TRANSPORT_RUNTIME&&data.state==AIC8800_DATA_IDLE);
        chip.enabled=0;chip.wedged=0;
    }
    associated_scan_cases();
    checkpoint(0);frame(0);assert(aic8800_transport_authorize_open_data(&transport,5));
    assert(aic8800_transport_send_data(&transport,ethernet,sizeof(ethernet),m.now+2000));late_bus=1;
    bus_done();assert(data.state==AIC8800_DATA_FAULT&&data.result.bus_transferred);retained_fault();
    puts("AIC data: source descriptors, credits, packed transfers, in-place packing and transfer confirmations, EAPOL status, open-port authority, retained RX, reorder-flagged and A-MSDU receive, generation revocation, a scan on the association, recoverable link loss and uncertain completion passed");return 0;
}
