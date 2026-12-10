/* Runtime receive of one aggregate larger than 4,096 bytes through the real
 * dispatcher, transport, controller and card code on the existing model. */
#define AIC8800_RUNTIME_FIXTURE_MAIN runtime_fixture_unused_main
#include "aic8800-runtime.c"
#undef AIC8800_RUNTIME_FIXTURE_MAIN
#include "aic8800_dispatch.h"
#include "aic8800_wifi.h"
#include "aic8800_data.h"

static struct aic8800_dispatch dispatch;
static struct aic8800_wifi batch_wifi;
static struct aic8800_data batch_data;
static unsigned clock_reads;
static int counted_now(void *ctx, uint64_t *out)
{
    ++clock_reads;
    return now_cb(ctx, out);
}
static size_t append_plain_rx(uint8_t *dst, const uint8_t mac[6], const uint8_t bssid[6], const uint8_t sa[6],
    uint16_t seq, int qos, uint8_t tid, int reorder, uint16_t etype, const uint8_t *payload, size_t plen)
{
    const uint8_t snap[6] = {0xaa, 0xaa, 3, 0, 0, 0};
    const size_t hdr = qos ? 26u : 24u;
    const size_t mpdu = hdr + 8u + plen;
    const size_t rec = 60u + mpdu;
    const size_t consumed = (rec + 3u) & ~(size_t)3u;
    memset(dst, 0, consumed);
    dst[0] = (uint8_t)mpdu; dst[1] = (uint8_t)(mpdu >> 8); dst[2] = 0x80;
    dst[48] = (uint8_t)(0x40u | (reorder ? 0x20u : 0u)); dst[49] = 1; dst[50] = 3;
    uint8_t *m = dst + 60;
    m[0] = qos ? 0x88 : 0x08; m[1] = 0x02;
    memcpy(m + 4, mac, 6); memcpy(m + 10, bssid, 6); memcpy(m + 16, sa, 6);
    m[22] = (uint8_t)(seq << 4); m[23] = (uint8_t)(seq >> 4);
    if (qos) m[24] = tid;
    memcpy(m + hdr, snap, 6);
    m[hdr + 6] = (uint8_t)(etype >> 8); m[hdr + 7] = (uint8_t)etype;
    memcpy(m + hdr + 8, payload, plen);
    return consumed;
}
static size_t append_amsdu_rx(uint8_t *dst, const uint8_t mac[6], const uint8_t bssid[6], const uint8_t sa[6],
    uint16_t seq, uint8_t tid, const uint8_t *p0, size_t l0, const uint8_t *p1, size_t l1)
{
    const uint8_t snap[6] = {0xaa, 0xaa, 3, 0, 0, 0};
    const size_t s0 = (14u + 8u + l0 + 3u) & ~(size_t)3u;
    const size_t s1 = 14u + 8u + l1;
    const size_t mpdu = 26u + s0 + s1;
    const size_t rec = 60u + mpdu;
    const size_t consumed = (rec + 3u) & ~(size_t)3u;
    memset(dst, 0, consumed);
    dst[0] = (uint8_t)mpdu; dst[1] = (uint8_t)(mpdu >> 8); dst[2] = 0x80;
    dst[48] = 0x60; dst[49] = 1; dst[50] = 3;
    uint8_t *m = dst + 60;
    m[0] = 0x88; m[1] = 0x02;
    memcpy(m + 4, mac, 6); memcpy(m + 10, bssid, 6); memcpy(m + 16, sa, 6);
    m[22] = (uint8_t)(seq << 4); m[23] = (uint8_t)(seq >> 4);
    m[24] = (uint8_t)(0x80u | tid);
    uint8_t *a = m + 26;
    memcpy(a, mac, 6); memcpy(a + 6, sa, 6);
    a[12] = (uint8_t)((8u + l0) >> 8); a[13] = (uint8_t)(8u + l0);
    memcpy(a + 14, snap, 6); a[20] = 0x08; a[21] = 0x00; memcpy(a + 22, p0, l0);
    uint8_t *b = a + s0;
    memcpy(b, mac, 6); memcpy(b + 6, sa, 6);
    b[12] = (uint8_t)((8u + l1) >> 8); b[13] = (uint8_t)(8u + l1);
    memcpy(b + 14, snap, 6); b[20] = 0x08; b[21] = 0x00; memcpy(b + 22, p1, l1);
    return consumed;
}
struct batch_rx_log {
    unsigned count;
    uint8_t data[16][1514];
    uint16_t bytes[16];
    uint16_t seq[16];
    uint8_t tid[16], follow[16], last[16], amsdu[16], reorder[16];
};
static int batch_rx_cb(void *ctx, const struct aic8800_data_frame *f, int follow, int last)
{
    struct batch_rx_log *l = ctx;
    assert(l->count < 16u && f->bytes <= 1514u);
    unsigned i = l->count++;
    memcpy(l->data[i], f->ethernet, f->bytes);
    l->bytes[i] = f->bytes; l->seq[i] = (uint16_t)(f->sequence >> 4);
    l->tid[i] = f->tid; l->follow[i] = (uint8_t)follow; l->last[i] = (uint8_t)last;
    l->amsdu[i] = f->amsdu; l->reorder[i] = f->reorder;
    return 1;
}
static void test_batch_data_drain(void)
{
    static struct batch_rx_log log;
    memset(&log, 0, sizeof(log));
    memset(&dispatch, 0, sizeof(dispatch));
    memset(&batch_wifi, 0, sizeof(batch_wifi));
    memset(&batch_data, 0, sizeof(batch_data));
    fresh(0);
    host.config.ops.now = counted_now;
    struct aic8800_wifi_config wc = {.rf_profile_record = 1, .channel_policy_record = 2,
        .profile = 1, .channel_count = 1, .channels = {{2412, 0, 1, 17}}};
    assert(aic8800_wifi_init(&batch_wifi, &wc));
    for (unsigned i = 0; i < 200 && !aic8800_transport_start_wifi(&transport, &batch_wifi, m.now + 8000); ++i) step();
    batch_wifi.state = AIC8800_WIFI_READY; batch_wifi.vif = 1; batch_wifi.max_stations = 8;
    batch_wifi.max_vifs = 4; batch_wifi.ap_index = 3;
    batch_wifi.link = AIC8800_WIFI_ASSOCIATED_OPEN; batch_wifi.association_generation = 1;
    const uint8_t mac[6] = {2, 1, 2, 3, 4, 5}, bssid[6] = {2, 0x11, 0x22, 0x33, 0x44, 0x55}, sa[6] = {2, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    memcpy(batch_wifi.mac, mac, 6); memcpy(batch_wifi.target.bssid, bssid, 6);
    batch_wifi.target.security = AIC8800_WIFI_OPEN;
    assert(aic8800_data_init(&batch_data));
    assert(aic8800_transport_start_data(&transport, &batch_data));
    assert(aic8800_transport_authorize_open_data(&transport, 1));
    assert(aic8800_dispatch_init(&dispatch, &transport));

    /* Build one mixed aggregate: 8 plain QoS MPDUs + 1 two-subframe A-MSDU +
     * 1 unclaimed 0x11 command + 1 non-QoS MPDU + 1 EAPOL + 1 plain QoS MPDU. */
    memset(receive, 0, sizeof(receive));
    size_t at = 0;
    uint8_t payload[1400];
    for (unsigned i = 0; i < 8; ++i) {
        for (size_t j = 0; j < sizeof(payload); ++j) payload[j] = (uint8_t)(i * 17u + j);
        at += append_plain_rx(receive + at, mac, bssid, sa, (uint16_t)(10u + i), 1, 0, 1, 0x0800, payload, sizeof(payload));
    }
    uint8_t sub0[64], sub1[96];
    for (size_t j = 0; j < sizeof(sub0); ++j) sub0[j] = (uint8_t)(0x40u + j);
    for (size_t j = 0; j < sizeof(sub1); ++j) sub1[j] = (uint8_t)(0x80u + j);
    at += append_amsdu_rx(receive + at, mac, bssid, sa, 18, 0, sub0, sizeof(sub0), sub1, sizeof(sub1));
    uint8_t param = 9;
    at += message(receive + at, 0x2345, &param, 1);
    uint8_t p_nonqos[48];
    for (size_t j = 0; j < sizeof(p_nonqos); ++j) p_nonqos[j] = (uint8_t)(0xc0u + j);
    at += append_plain_rx(receive + at, mac, bssid, sa, 19, 0, 0, 0, 0x0800, p_nonqos, sizeof(p_nonqos));
    const uint8_t eapol_body[4] = {1, 3, 0, 0};
    at += append_plain_rx(receive + at, mac, bssid, sa, 20, 1, 0, 0, 0x888e, eapol_body, sizeof(eapol_body));
    uint8_t p_tail[32];
    for (size_t j = 0; j < sizeof(p_tail); ++j) p_tail[j] = (uint8_t)(0xe0u + j);
    at += append_plain_rx(receive + at, mac, bssid, sa, 21, 1, 2, 1, 0x0800, p_tail, sizeof(p_tail));

    size_t blocks = (at + 511u) / 512u;
    assert(blocks < 112u);
    m.card[1][4] = (uint8_t)blocks;
    /* Advance until CMD53 RX is ready to complete, then count clock reads across the first batch drain. */
    for (unsigned i = 0; i < 4000 && log.count == 0 && !dispatch.faulted; ++i) {
        ++m.now;
        clock_reads = 0;
        assert(aic8800_dispatch_poll_data(&dispatch, batch_rx_cb, &log) == 0);
    }
    /* All 8 plain MPDUs + both A-MSDU subframes (10 Ethernet frames) must drain in one call with <= 6 clock reads
     * (including the CMD53 completion poll; previously 10 frames took 40+ clock reads across 10 separate polls). */
    assert(!dispatch.faulted && log.count == 10u && clock_reads <= 6u);
    for (unsigned i = 0; i < 8; ++i) {
        assert(log.bytes[i] == 14u + sizeof(payload) && log.seq[i] == 10u + i && log.tid[i] == 0);
        assert(!log.follow[i] && log.last[i] && !log.amsdu[i] && log.reorder[i]);
        assert(!memcmp(log.data[i], mac, 6) && !memcmp(log.data[i] + 6, sa, 6));
        assert(log.data[i][12] == 0x08 && log.data[i][13] == 0x00);
        for (size_t j = 0; j < sizeof(payload); ++j) assert(log.data[i][14u + j] == (uint8_t)(i * 17u + j));
    }
    assert(log.bytes[8] == 14u + sizeof(sub0) && log.seq[8] == 18u && log.amsdu[8] && !log.follow[8] && !log.last[8]);
    assert(!memcmp(log.data[8], mac, 6) && !memcmp(log.data[8] + 6, sa, 6) && !memcmp(log.data[8] + 14, sub0, sizeof(sub0)));
    assert(log.bytes[9] == 14u + sizeof(sub1) && log.seq[9] == 18u && log.amsdu[9] && log.follow[9] && log.last[9]);
    assert(!memcmp(log.data[9], mac, 6) && !memcmp(log.data[9] + 6, sa, 6) && !memcmp(log.data[9] + 14, sub1, sizeof(sub1)));

    /* Drain the remainder (unclaimed 0x11, non-QoS MPDU, EAPOL, trailing QoS MPDU, END). */
    for (unsigned i = 0; i < 100 && (log.count < 12u || dispatch.event_count < 1u || transport.cursor < transport.rx_bytes); ++i) {
        ++m.now;
        assert(aic8800_dispatch_poll_data(&dispatch, batch_rx_cb, &log) == 0);
    }
    assert(!dispatch.faulted && log.count == 12u && transport.cursor == transport.rx_bytes && !transport.held);
    assert(log.bytes[10] == 14u + sizeof(p_nonqos) && log.seq[10] == 19u && log.tid[10] == 0xffu && !log.reorder[10]);
    assert(!memcmp(log.data[10] + 14, p_nonqos, sizeof(p_nonqos)));
    assert(log.bytes[11] == 14u + sizeof(p_tail) && log.seq[11] == 21u && log.tid[11] == 2u && log.reorder[11]);
    assert(!memcmp(log.data[11] + 14, p_tail, sizeof(p_tail)));
    struct aic8800_dispatch_record rec;
    assert(aic8800_dispatch_take_record(&dispatch, &rec) && rec.kind == AIC8800_DISPATCH_UNCLAIMED && rec.message_id == 0x2345);
    struct aic8800_dispatch_event ev;
    assert(aic8800_dispatch_take_event(&dispatch, &ev) && ev.kind == AIC8800_DISPATCH_EAPOL && ev.bytes == 18u);
    assert(ev.payload[12] == 0x88 && ev.payload[13] == 0x8e);
}
int main(void)
{
    begin(AIC8800_PAD_KEEP);setup();identity(2000);
    while(transport.state==AIC8800_TRANSPORT_IDENTITY)step();
    assert(transport.state==AIC8800_TRANSPORT_COMPLETE);
    base_transport=transport;base_host=host;base_card=card;base_model=m;
    fresh(0);assert(aic8800_dispatch_init(&dispatch,&transport));
    /* Three 1,500-byte data records, a 4,604-byte print record and an
     * unrelated control message: 9,124 bytes reported as 18 blocks. */
    memset(receive,0,sizeof(receive));size_t at=0;
    for(unsigned i=0;i<3;++i,at+=1500){receive[at]=0xa0;receive[at+1]=5;receive[at+2]=0x80;receive[at+60]=(uint8_t)(0xb0+i);}
    receive[at]=0xf8;receive[at+1]=0x11;receive[at+2]=0x13;receive[at+4]=0xc0;at+=4604;
    uint8_t parameter=7;at+=message(receive+at,0x1234,&parameter,1);
    assert(at==9124);
    uint64_t transfers=transport.completed_transfers;m.card[1][4]=18;
    for(unsigned i=0;i<4000&&dispatch.retired_records<5&&!dispatch.faulted;++i){++m.now;aic8800_dispatch_poll(&dispatch);}
    assert(!dispatch.faulted&&transport.state==AIC8800_TRANSPORT_RUNTIME&&dispatch.retired_records==5);
    /* One CMD53 read the complete aggregate. */
    assert(transport.completed_transfers==transfers+1&&transport.rx_bytes==18*512&&host.request.bytes==18*512);
    assert(dispatch.record_count==4&&dispatch.discarded_diagnostics==1);
    uint64_t last=0;
    for(unsigned i=0;i<4;++i){
        struct aic8800_dispatch_record r;assert(aic8800_dispatch_take_record(&dispatch,&r)&&r.sequence>last);last=r.sequence;
        if(i<3)assert(r.kind==AIC8800_DISPATCH_UNSUPPORTED_DATA&&r.bytes==1500&&!r.truncated&&r.payload[60]==0xb0+i);
        else assert(r.kind==AIC8800_DISPATCH_PRINT&&r.bytes==AIC8800_DISPATCH_RECORD_BYTES&&r.truncated&&r.payload[4]==0xc0);
    }
    for(unsigned i=0;i<100&&transport.cursor!=transport.rx_bytes;++i){++m.now;aic8800_dispatch_poll(&dispatch);}
    assert(transport.cursor==transport.rx_bytes&&!transport.held&&!dispatch.faulted);
    test_batch_data_drain();
    puts("Radio transport aggregate: one 18-block CMD53, records parsed in order, long diagnostic truncated, batch in-place data drain verified");
    return 0;
}
