/* Reuse the existing register model without running its independent suite. */
#define main sdio_component_fixture_unused_main
#include "sdio-controller.c"
#undef main
#include "aic8800_sdio_transport.h"

static struct aic8800_sdio_transport transport;
static uint8_t receive[AIC8800_TRANSPORT_RX_BYTES];
static unsigned transmissions, receive_commands, receive_bytes, credit_reads, enable_reads, pad_writes;
static int add_unrelated, malformed, response_status, ready_delay, zero_credit, fail_setup;
static int large_aggregate, byte_words = 128;
static uint64_t large_read_timeout;
static uint64_t pad_time, byte_mode_time;
static uint64_t pad_ticks;
static unsigned pad_fraction,pad_cost,native_time;
static int drop_setup_confirmation, fail_pad_restore, setup_write_applied, fail_tx;
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}
static void confirmation(uint8_t *p, uint32_t address, uint32_t value)
{
    p[0] = 20; p[2] = 0x11; p[4] = 1; p[5] = 4; p[10] = 8;
    put32(p + 16, address); put32(p + 20, value);
}
static void tx_done(void)
{
    ++transmissions;
    int write_setup = transmissions == 1;
    assert(m.transmitted[0] == (write_setup ? 20 : 16) && m.transmitted[2] == 0x11);
    assert(m.transmitted[3] == (write_setup ? 0x7e : 0xd5));
    assert(m.transmitted[8] == (write_setup ? 2 : 0) && m.transmitted[9] == 4);
    assert(m.transmitted[14] == (write_setup ? 8 : 4));
    for (unsigned i = write_setup ? 24 : 20; i < 512; ++i) assert(m.transmitted[i] == 0);
    uint32_t address = get32(m.transmitted + 16);
    if (write_setup) {
        assert(address == 0x40500058 && get32(m.transmitted + 20) == 0x40);
        setup_write_applied = 1;
    } else {
        assert(address == (transmissions == 2 ? 0x40500000u : 4u));
        assert(transport.setup_confirmed && setup_write_applied);
        if (transport.config.pad == AIC8800_PAD_WRITE_80)
            assert(m.card[0][0xf1] == 0 && m.now - pad_time >= 10);
    }
    memset(receive, 0, sizeof(receive));
    unsigned at = 0;
    if (add_unrelated && transmissions == 1) {
        confirmation(receive, 0x12345678, 0xabcdef12); at = 24;
    }
    if (large_aggregate && transmissions == 1) {
        /* Three 1,500-byte print records place the confirmation at byte 4,512. */
        for (unsigned i = 0; i < 3; ++i, at += 1504) {
            receive[at] = 0xdc; receive[at + 1] = 5; receive[at + 2] = 0x13; receive[at + 4] = (uint8_t)(0x61 + i);
        }
    }
    if (write_setup) {
        /* The published sender imposes no echo semantics on these CFM fields. */
        confirmation(receive + at, 0xdeadbeef, 0x11223344); receive[at + 4] = 3;
    } else confirmation(receive + at, address, transmissions == 2 ? 0x00c30000u : 0x70u);
    if (malformed) receive[10] = 9; /* Both confirmations declare eight bytes. */
    m.card[1][4] = drop_setup_confirmation && write_setup ? 0 :
        large_aggregate && write_setup ? 10 : response_status ? (uint8_t)response_status : 1;
    m.card[1][5] = (uint8_t)byte_words;
}
static unsigned rx_more; /* records the card still holds after the one being read: the same record again */
static int transport_read(void *context, uint32_t offset, uint32_t *out)
{
    if (offset != 0x200) return read_cb(context, offset, out);
    ++m.accesses;
    if (m.fail_fifo && m.position == 4) return 0;
    assert(m.active && !m.write && !m.stall_fifo && m.position + 4 <= m.bytes);
    *out = get32(receive + m.position); m.position += 4; ++m.words;
    if (m.position == m.bytes) { m.regs[0x38 / 4] |= 8; m.card[1][4] = rx_more ? 1 : 0; if (rx_more) --rx_more; }
    return 1;
}
static int transport_write(void *context, uint32_t offset, uint32_t value)
{
    if (offset == 0x18 && !(value & (1u << 21))) {
        uint32_t arg = m.regs[0x1c / 4]; unsigned cmd = value & 63;
        unsigned fn = (arg >> 28) & 7, addr = (arg >> 9) & 0x1ffff;
        if (cmd == 52 && (arg >> 31)) {
            if (fn == 0 && addr == 2 && !ready_delay) m.card[0][3] |= (uint8_t)arg;
            if (fn == 0 && (addr == 0xf1 || addr == 0xf2)) {m.now+=pad_cost; ++pad_writes; pad_time = m.now;pad_ticks=m.now*24+pad_fraction;}
            if (fail_pad_restore && fn == 0 && addr == 0xf1 && (uint8_t)arg == 0) {
                assert(write_cb(context, offset, value)); return 0;
            }
            if (fn == 1 && addr == 7) {byte_mode_time = m.now;if(native_time)assert(m.now*24+pad_fraction-pad_ticks>=1000*24);}
            if (fail_setup && fn == 0 && addr == 0x111) {
                assert(write_cb(context, offset, value)); return 0; /* Write took effect. */
            }
        } else if (cmd == 52) {
            if (fn == 0 && addr == 3 && ++enable_reads >= 3) m.card[0][3] |= 2;
            if (fn == 1 && addr == 3) { ++credit_reads; m.card[1][3] = zero_credit || credit_reads < 3 ? 0 : 1; }
        } else if (cmd == 53) {
            assert(fn == 1 && !(arg & (1u << 26))); /* Fixed FIFO address. */
            assert(m.card[0][0x110] == 0 && m.card[0][0x111] == 2 && (m.card[0][3] & 2));
            if (arg >> 31) assert(addr == 0x10 && m.regs[0x14 / 4] == 512);
            else {
                assert(addr == 0x0f); ++receive_commands;
                receive_bytes = m.regs[0x14 / 4];
                if (receive_bytes > 4096) large_read_timeout = host.deadline - m.now;
            }
        }
    }
    if (fail_tx && offset == 0x200 && m.write && m.position == 4) { ++m.accesses; return 0; }
    int result = write_cb(context, offset, value);
    if (offset == 0x200 && m.write && m.position == m.bytes) tx_done();
    return result;
}
static void begin_ticks(enum aic8800_transport_pad pad,uint64_t ticks_per_ms)
{
    /* Each case discards a complete simulated device; no live hardware exists. */
    reset_model();
    struct sunxi_sdio_config cfg = host.config;
    cfg.ops.read32 = transport_read; cfg.ops.write32 = transport_write;
    memset(&host, 0, sizeof(host)); assert(sunxi_sdio_init(&host, &cfg));
    memset(&transport, 0, sizeof(transport)); memset(receive, 0, sizeof(receive));
    transmissions = receive_commands = receive_bytes = credit_reads = enable_reads = pad_writes = 0;
    add_unrelated = malformed = response_status = ready_delay = zero_credit = fail_setup = 0;
    large_aggregate = 0; byte_words = 128; large_read_timeout = 0;
    pad_time = byte_mode_time = 0;
    pad_ticks=pad_fraction=pad_cost=0;native_time=ticks_per_ms==1000;
    drop_setup_confirmation = fail_pad_restore = setup_write_applied = fail_tx = 0;
    prepare(); enumerate(); /* Real controller and card APIs, existing model. */
    struct aic8800_transport_config tc = { .variant = AIC8800_TRANSPORT_D80_BOOTSTRAP,
        .pad = pad, .ticks_per_ms = ticks_per_ms, .command_timeout = 100, .poll_interval = 5 };
    m.card[0][2] = 4; m.card[0][3] = 4; m.card[0][4] = 0x80; m.card[1][0] = 0x40;
    m.card[1][1] = 0x10; /* The chip reports itself awake (function 1 register 1 bit 4). */
    m.card[0][0x110] = 64;
    /* The vendor matches c8a1:0182 on function 2 and runs I/O on function 1: an identity only on function 1, or none
     * on function 2, is refused; the board's shape (function 1 c8a1:0082, function 2 c8a1:0182) is admitted. */
    {
        struct sdio_card saved = card;
        card.functions[2].device = 0x0082; card.functions[1].device = 0x0182;
        assert(!aic8800_transport_init(&transport, &card, &tc));
        card.functions[2].has_manufacturer = 0; card.functions[2].device = 0x0182;
        assert(!aic8800_transport_init(&transport, &card, &tc));
        card = saved; card.functions[1].device = 0x0082; card.functions[2].device = 0x0182;
        /* A refusal names its group: function 1's block size under 512, no enable timeout, a wrong function 2. */
        assert(!aic8800_transport_init_refusals(&transport, &card, &tc));
        card.functions[1].max_block_bytes = 256;
        assert(aic8800_transport_init_refusals(&transport, &card, &tc) == 32u);
        card.functions[1].max_block_bytes = saved.functions[1].max_block_bytes; card.functions[1].enable_timeout_ms = 0;
        assert(aic8800_transport_init_refusals(&transport, &card, &tc) == 64u);
        card.functions[1].enable_timeout_ms = saved.functions[1].enable_timeout_ms; card.functions[2].device = 0x0082;
        assert(aic8800_transport_init_refusals(&transport, &card, &tc) == 8u);
        card = saved; card.functions[1].device = 0x0082; card.functions[2].device = 0x0182;
    }
    assert(aic8800_transport_init(&transport, &card, &tc));
    assert(!aic8800_transport_init(&transport, &card, &tc));
    assert(aic8800_transport_setup(&transport, m.now + 2000));
}
static void begin(enum aic8800_transport_pad pad){begin_ticks(pad,10);}
static void step(void)
{
    ++m.now; unsigned words = m.words;
    aic8800_transport_poll(&transport);
    assert(m.words - words <= SUNXI_SDIO_FIFO_BUDGET);
}
static void setup(void)
{
    for (unsigned i = 0; i < 300 && transport.state == AIC8800_TRANSPORT_SETUP; ++i) step();
    assert(transport.state == AIC8800_TRANSPORT_READY);
    assert(transport.prior_enable == 4 && m.card[0][2] == 6 && m.card[0][4] == 0x87);
    assert(m.card[1][0] == 0x47 && transport.prior_block_bytes == 64);
    assert(byte_mode_time - pad_time >= 10 && m.card[1][7] == 1);
    /* The vendor loader's wake before the first message: 0x11 to register 2, answered at once here. */
    assert(m.card[1][2] == 0x11 && transport.power.writes == 1 && transport.power.reads == 1);
    assert(m.regs[0x30 / 4] == 0); /* Controller delivery remains disabled. */
}
static void identity(uint64_t duration)
{
    struct aic8800_identity_admission a = { .record = 1, .address = 0x40500058, .value = 0x40,
        .awake = 1, .no_outstanding_debug_operations = 1 };
    a.record = 0; assert(!aic8800_transport_read_identity(&transport, &a, m.now + duration));
    a.record = 1; assert(aic8800_transport_read_identity(&transport, &a, m.now + duration));
}
static struct { unsigned count; uint8_t types[8], byte4[8]; uint32_t addrs[8], vals[8]; size_t rec_bytes[8]; } ulog;
static void on_unclaimed(void *ctx, const struct aic8800_sdio_response *r)
{
    (void)ctx;
    if (ulog.count < 8u) {
        unsigned k = ulog.count;
        ulog.types[k] = r->transport_type; ulog.addrs[k] = r->address; ulog.vals[k] = r->value;
        ulog.rec_bytes[k] = r->record_bytes; ulog.byte4[k] = r->record_bytes > 4 ? r->record[4] : 0;
    }
    ++ulog.count;
}
static void stopped(void)
{
    assert(transport.state == AIC8800_TRANSPORT_FAULT && host.state == SUNXI_SDIO_FAULT);
    unsigned before = m.accesses;
    aic8800_transport_poll(&transport); assert(m.accesses == before);
    assert(!aic8800_transport_setup(&transport, m.now + 1000));
}
static void good(void)
{
    begin(AIC8800_PAD_WRITE_80); ready_delay = 1; setup();
    memset(&ulog, 0, sizeof(ulog)); aic8800_transport_set_unclaimed(&transport, on_unclaimed, NULL);
    assert(pad_writes == 2 && m.card[0][0xf1] == 0x80 && enable_reads >= 3);
    add_unrelated = 1; identity(2000);
    for (unsigned i = 0; i < 600 && transport.state == AIC8800_TRANSPORT_IDENTITY; ++i) step();
    assert(transport.state == AIC8800_TRANSPORT_COMPLETE && transmissions == 3 && receive_commands == 3);
    assert(ulog.count == 1 && ulog.addrs[0] == 0x12345678 && ulog.vals[0] == 0xabcdef12);
    assert(transport.identity.revision == 3 && transport.identity.is_h && transport.identity.subrevision == 7);
    assert(transport.identity.known_revision && credit_reads >= 5);
    assert(transport.setup_confirmation.address == 0xdeadbeef &&
        transport.setup_confirmation.value == 0x11223344 && transport.setup_confirmed);
    assert(pad_writes == 3 && m.card[0][0xf1] == 0);
}
static void errors(void)
{
    begin(AIC8800_PAD_KEEP); setup(); assert(pad_writes == 1 && m.card[0][0xf1] == 0);
    zero_credit = 1; identity(40);
    while (transport.state == AIC8800_TRANSPORT_IDENTITY) step();
    assert(transport.error == AIC8800_TRANSPORT_TIMEOUT && transmissions == 0); stopped();

    /* A chip that never reports itself awake: the setup wake writes 0x11 twenty times, reading register 1 ten times
     * 200 us apart after each and waiting 100 us before the next write, then carries on as the vendor's loader does.
     * At 10 ticks per ms that is 20 x (9 x 2 + 1) ticks of waits plus the transfers. */
    begin(AIC8800_PAD_KEEP); m.card[1][1] = 0;
    {   uint64_t start = m.now; uint64_t woke = 0;
        for (unsigned i = 0; i < 3000 && transport.state == AIC8800_TRANSPORT_SETUP; ++i) {
            step(); if (!woke && transport.power.writes) woke = m.now; }
        assert(transport.state == AIC8800_TRANSPORT_READY && transport.power.writes == 20 && transport.power.reads == 10);
        assert(m.now - woke >= 20u * 19u - 1u && m.now - start < 2000u); }

    begin(AIC8800_PAD_KEEP); fail_setup = 1;
    while (transport.state == AIC8800_TRANSPORT_SETUP) step();
    assert(transport.error == AIC8800_TRANSPORT_HOST_ERROR && m.card[0][0x111] == 2);
    assert(transport.pending && host.request.command == 52); stopped();

    /* Byte mode over 512 bytes stays out of bounds. A status of 0x80 is the chip's soft interrupt with nothing to read:
     * the transport writes function 1 register 1 back less bit 0, as the vendor does, and keeps waiting, here until
     * the identity read's bound. */
    const int statuses[] = { 120, 0x80, 120 };
    for (unsigned i = 0; i < 3; ++i) {
        begin(AIC8800_PAD_KEEP); setup(); response_status = statuses[i]; identity(2000);
        if (i == 0) byte_words = 129;
        if (i == 1) m.card[1][1] = 0x13;
        if (i == 2) malformed = 1;
        while (transport.state == AIC8800_TRANSPORT_IDENTITY) step();
        assert(transport.error == (i == 0 ? AIC8800_TRANSPORT_RX_BOUNDS :
            i == 1 ? AIC8800_TRANSPORT_TIMEOUT : AIC8800_TRANSPORT_MESSAGE_ERROR));
        assert(i != 1 || m.card[1][1] == 0x12);
        assert(transport.raw_rx_status == statuses[i]);
        assert(receive_commands == (i == 2 ? 1u : 0u)); stopped();
    }
    /* A full-size 1,500-byte IP fragment plus radio framing needs four
     * blocks. The separate soft interrupt must also preserve longer counts
     * and the function-1 byte-mode marker. */
    const unsigned ready_statuses[] = {4u, 0x88u, 0xf8u, 0xf0u};
    const unsigned ready_bytes[] = {4u * 512u, 8u * 512u, 512u, AIC8800_TRANSPORT_RX_BYTES};
    for (unsigned i = 0; i < sizeof(ready_statuses) / sizeof(ready_statuses[0]); ++i) {
        begin(AIC8800_PAD_KEEP); setup(); response_status = (int)ready_statuses[i]; identity(2000);
        if (ready_statuses[i] & 0x80u) m.card[1][1] = 0x13;
        while (transport.state == AIC8800_TRANSPORT_IDENTITY && !receive_commands) step();
        assert(receive_commands == 1 && receive_bytes == ready_bytes[i]);
        assert(!(ready_statuses[i] & 0x80u) || m.card[1][1] == 0x12);
    }
    begin(AIC8800_PAD_KEEP); setup(); m.fail_fifo = 1; identity(2000);
    while (transport.state == AIC8800_TRANSPORT_IDENTITY) step();
    assert(transport.error == AIC8800_TRANSPORT_HOST_ERROR && transport.last_result.transferred == 4);
    assert(host.request.data == transport.rx && transport.rx[0] == 20 && transport.pending); stopped();

    begin(AIC8800_PAD_KEEP); setup(); drop_setup_confirmation = 1; identity(2000);
    for (unsigned i = 0; i < 300 && !transmissions; ++i) step();
    assert(transmissions == 1); m.now = transport.deadline; step();
    assert(transport.error == AIC8800_TRANSPORT_TIMEOUT); stopped();
}
/* Ten blocks exceed the former 4,096-byte buffer. One CMD53 reads the whole
 * aggregate, as the pinned source's single sdio_readsb does, with a command
 * timeout for each started 4,096 bytes. */
static void aggregate(void)
{
    begin(AIC8800_PAD_KEEP); setup(); large_aggregate = 1;
    memset(&ulog, 0, sizeof(ulog)); aic8800_transport_set_unclaimed(&transport, on_unclaimed, NULL);
    identity(2000);
    uint64_t transfers = transport.completed_transfers;
    for (unsigned i = 0; i < 1000 && !transport.setup_confirmed && transport.state == AIC8800_TRANSPORT_IDENTITY; ++i) step();
    assert(transport.setup_confirmed && receive_commands == 1 && ulog.count == 3);
    for (unsigned i = 0; i < 3; ++i)
        assert(ulog.types[i] == 0x13 && ulog.rec_bytes[i] == 1504 && ulog.byte4[i] == 0x61 + i);
    /* One transmit and one receive transfer; the timeout covers two units. */
    assert(transport.completed_transfers - transfers >= 2 && large_read_timeout > 100 && large_read_timeout <= 200);
    for (unsigned i = 0; i < 1000 && transport.state == AIC8800_TRANSPORT_IDENTITY; ++i) step();
    assert(transport.state == AIC8800_TRANSPORT_COMPLETE && transmissions == 3 && receive_commands == 3);
}
static void bootstrap_failures(void)
{
    uint8_t bytes[28], original[28]; memset(bytes, 0xa5, sizeof(bytes));
    memcpy(original, bytes, sizeof(bytes));
    assert(aic8800_sdio_encode_bootstrap_setup(bytes, 23) == AIC8800_CODEC_TRUNCATED);
    assert(!memcmp(bytes, original, sizeof(bytes)));
    assert(aic8800_sdio_encode_bootstrap_setup(bytes, sizeof(bytes)) == AIC8800_CODEC_OK);
    assert(!memcmp(bytes + 24, original + 24, 4));
    struct aic8800_sdio_response out, before;
    memset(&out, 0xa5, sizeof(out)); before = out;
    memset(bytes, 0, sizeof(bytes)); confirmation(bytes, 9, 10); bytes[4] = 3;
    bytes[10] = 7;
    assert(aic8800_sdio_decode_bootstrap_setup_response(bytes, 24, &out) == AIC8800_CODEC_MALFORMED);
    assert(!memcmp(&out, &before, sizeof(out)));
    bytes[10] = 8;
    assert(aic8800_sdio_decode_bootstrap_setup_response(bytes, 23, &out) == AIC8800_CODEC_TRUNCATED);
    assert(!memcmp(&out, &before, sizeof(out)));

    begin(AIC8800_PAD_KEEP); setup(); drop_setup_confirmation = 1; identity(150);
    while (transport.state == AIC8800_TRANSPORT_IDENTITY) step();
    assert(transport.error == AIC8800_TRANSPORT_TIMEOUT && setup_write_applied);
    assert(transmissions == 1 && !transport.setup_confirmed && receive_commands == 0); stopped();

    begin(AIC8800_PAD_WRITE_80); setup(); fail_pad_restore = 1; identity(2000);
    while (transport.state == AIC8800_TRANSPORT_IDENTITY) step();
    assert(transport.error == AIC8800_TRANSPORT_HOST_ERROR && setup_write_applied);
    assert(transmissions == 1 && transport.setup_confirmed && m.card[0][0xf1] == 0);
    assert(host.request.command == 52 && transport.pending); stopped();

    begin(AIC8800_PAD_KEEP); setup(); fail_tx = 1; identity(2000);
    while (transport.state == AIC8800_TRANSPORT_IDENTITY) step();
    assert(transport.error == AIC8800_TRANSPORT_HOST_ERROR && !transport.setup_confirmed);
    assert(transport.last_result.transferred == 4 && host.request.data == transport.tx);
    assert(transmissions == 0 && transport.pending); stopped();
}
static unsigned consume_observations;
static unsigned consume_clock_mode;
static int consume_now(void *context, uint64_t *out)
{
    ++consume_observations;
    assert(transport.entered); /* Counter callbacks cannot reenter poll. */
    uint64_t p = transport.progress;
    aic8800_transport_poll(&transport);
    assert(transport.progress == p);
    if (consume_clock_mode == 3) {
        ++m.accesses; return 0;
    }
    return now_cb(context, out);
}
static void consume_deadline(void)
{
    /* Verify monotonic clock, deadline, counter failure and reentry guard on
     * the single poll path. Mode 4 passes a caller's reading older than the
     * host's last one, as the session does after its lease renewal reads the
     * clock: that is no regression and must not fault. */
    for (unsigned mode = 0; mode < 5; ++mode) {
        begin(AIC8800_PAD_KEEP); setup(); drop_setup_confirmation = 1; identity(2000);
        for (unsigned i = 0; i < 300 && !transmissions; ++i) step();
        assert(transmissions == 1 && transport.state == AIC8800_TRANSPORT_IDENTITY);
        unsigned commands = m.command_count;
        consume_observations = 0; consume_clock_mode = mode;
        host.config.ops.now = consume_now;
        if (mode == 1) m.now = transport.deadline;
        if (mode == 2) m.now = host.last_now - 1;
        if (mode == 0 || mode == 4) ++m.now;
        if (mode == 4) aic8800_transport_poll_at(&transport, host.last_now - 1);
        else aic8800_transport_poll(&transport);
        assert(!transport.entered && (mode == 4 || consume_observations >= 1u));
        if (mode == 0 || mode == 4) {
            assert(transport.state == AIC8800_TRANSPORT_IDENTITY);
        } else {
            assert(m.command_count == commands);
            assert(transport.error == (mode == 1 ? AIC8800_TRANSPORT_TIMEOUT : AIC8800_TRANSPORT_HOST_ERROR));
            assert(host.result.error == (mode == 1 ? SUNXI_SDIO_TIMEOUT :
                mode == 2 ? SUNXI_SDIO_CLOCK_ERROR : SUNXI_SDIO_IO_ERROR));
            stopped();
        }
    }
}
#ifndef AIC8800_TRANSPORT_FIXTURE_MAIN
#define AIC8800_TRANSPORT_FIXTURE_MAIN main
#endif
static void minimum_pad_intervals(void)
{
    for(unsigned variant=1;variant<=2;++variant)for(unsigned costly=0;costly<2;++costly){
        begin_ticks((enum aic8800_transport_pad)variant,1000);pad_fraction=23;pad_cost=costly?17:0;
        for(unsigned i=0;i<300&&pad_writes<(variant==2?2u:1u);++i)step();
        /* Finish the immediate modeled command at the same physical instant.
         * Timestamping before its costly write would shorten this hold. */
        for(unsigned i=0;i<20&&(transport.phase!=11||transport.pending);++i)aic8800_transport_poll(&transport);
        assert(transport.phase==11&&!transport.pending&&transport.wait_until==m.now+1001);
        uint64_t anchor=m.now;unsigned commands=m.command_count;
        m.now=anchor+1000;pad_fraction=0;aic8800_transport_poll(&transport);
        assert(transport.phase==11&&m.command_count==commands&&!byte_mode_time);
        ++m.now;for(unsigned i=0;i<20&&!byte_mode_time;++i)aic8800_transport_poll(&transport);
        assert(byte_mode_time&&m.now*24+pad_fraction-pad_ticks>=1000*24);
        setup();
        if(variant==2){
            pad_fraction=23;identity(4000);
            for(unsigned i=0;i<300&&(transport.phase!=24||transport.pending);++i)step();
            assert(transport.phase==24&&!transport.pending);
            anchor=transport.wait_until-1001;commands=m.command_count;
            m.now=anchor+1000;pad_fraction=0;aic8800_transport_poll(&transport);
            assert(transport.phase==24&&m.command_count==commands);
            ++m.now;aic8800_transport_poll(&transport);assert(transport.phase!=24);
        }
    }
    begin_ticks(AIC8800_PAD_KEEP,1000);
    for(unsigned i=0;i<300&&(transport.phase!=11||transport.pending);++i)step();
    assert(transport.phase==11);unsigned commands=m.command_count;m.now=transport.deadline;
    aic8800_transport_poll(&transport);
    assert(transport.state==AIC8800_TRANSPORT_FAULT&&transport.error==AIC8800_TRANSPORT_TIMEOUT&&m.command_count==commands&&!byte_mode_time);
}
int AIC8800_TRANSPORT_FIXTURE_MAIN(int argc, char **argv)
{
    minimum_pad_intervals();
    if (argc == 2 && !strcmp(argv[1], "bootstrap")) {
        good(); bootstrap_failures();
        puts("AIC SDIO bootstrap: fixed write, non-echo confirmation, pad restore, identity and retained uncertainty passed");
    } else if (argc == 2 && !strcmp(argv[1], "consume")) {
        consume_deadline();
        puts("AIC SDIO consume: valid retirement, deadline, clock regression, counter failure, late completion and reentry passed");
    } else {
        assert(argc == 1); good(); errors(); aggregate(); bootstrap_failures(); consume_deadline();
        puts("AIC SDIO transport: setup, identity, retained unrelated messages, 10-block aggregate, bounds, deadlines and uncertain writes passed");
    }
    return 0;
}
