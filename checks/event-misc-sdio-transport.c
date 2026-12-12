/* Reuse the source-backed card/bootstrap model; the interrupt binding itself
 * is exercised by event-misc-sdio.c with the real scheduler. */
#define AIC8800_TRANSPORT_FIXTURE_MAIN transport_reference_main
#include "aic8800-sdio-transport.c"
/* The card raises its interrupt just after an empty status read. The model
 * sets the controller's SDIO latch once and leaves the card's line low, so a
 * latch cleared by software is not set again (edge latching; the manual does
 * not say which, and this is the reading under which a lost wake is possible). */
static int raise_after_empty, empty_read_issued, raised;
static int raise_write(void *context, uint32_t offset, uint32_t value)
{
    if (offset == 0x18 && !(value & (1u << 21)) && (value & 63) == 52) {
        uint32_t arg = m.regs[0x1c / 4];
        if (raise_after_empty && !raised && !(arg >> 31) && ((arg >> 28) & 7) == 1 &&
            ((arg >> 9) & 0x1ffff) == 4 && !m.card[1][4]) empty_read_issued = 1;
    }
    return transport_write(context, offset, value);
}
static int raise_now(void *context, uint64_t *out)
{
    /* The first clock read after the host returns the empty result: the
     * command is over and the transport has not yet acted on the value. */
    if (empty_read_issued && !raised && host.state == SUNXI_SDIO_READY) {
        raised = 1; m.card[1][4] = 1; m.regs[0x38 / 4] |= 1u << 16;
    }
    return now_cb(context, out);
}
/* The owner sleeps only on an empty latch. A latch that is set when it arms
 * (sunxi_sdio_event_prepare reads RINT after writing IMASK) wakes it. */
static void interrupt_after_empty_read(void)
{
    begin(AIC8800_PAD_KEEP);setup();host.events=1;m.allow_irq_ack=1;drop_setup_confirmation=1;
    host.config.ops.write32=raise_write;host.config.ops.now=raise_now;
    raise_after_empty=1;empty_read_issued=raised=0;identity(2000);
    for(unsigned i=0;i<1000&&transport.state==AIC8800_TRANSPORT_IDENTITY;++i){
        if(transport.irq_wait&&!transport.pending&&!aic8800_transport_event_work(&transport,m.now)){
            uint64_t until;
            assert(raised&&sunxi_sdio_event_prepare(&host,&until)==1&&host.sdio_pending);
        }
        step();
    }
    assert(raised&&transport.state==AIC8800_TRANSPORT_COMPLETE);
    raise_after_empty=0;
}
/* A soft interrupt with zero count (0x80) holds DAT1 low while the host reads
 * and clears register 1. A confirmation queued before the clear produces no
 * second edge on an edge-latched host; sleeping on the stale 0x80 loses it. */
static int soft_race, soft_cleared, soft_queued;
static int soft_write(void *context, uint32_t offset, uint32_t value)
{
    if (offset == 0x18 && !(value & (1u << 21)) && (value & 63) == 52) {
        uint32_t arg = m.regs[0x1c / 4];
        unsigned write = arg >> 31, fn = (arg >> 28) & 7, addr = (arg >> 9) & 0x1ffff;
        /* While the host reads reg 1 to clear the soft interrupt, the confirmation
         * arrives in reg 4 without raising a new edge on RINT[16]. */
        if (soft_race && !write && fn == 1 && addr == 1 && !soft_queued) {
            soft_queued = 1;
            m.card[1][4] = 1;
        }
        if (soft_race && write && fn == 1 && addr == 1 && !(arg & 1u)) {
            soft_cleared = 1;
        }
    }
    return transport_write(context, offset, value);
}
static void soft_interrupt_before_confirmation(void)
{
    begin(AIC8800_PAD_KEEP); setup(); host.events = 1; m.allow_irq_ack = 1; drop_setup_confirmation = 1;
    host.config.ops.write32 = soft_write;
    soft_race = 1; soft_cleared = soft_queued = 0;
    identity(2000);
    /* Wait until the transport reads reg 4 empty and enters irq_wait, then deliver
     * a soft interrupt with count 0 (0x80) and reg 1 bit 0 set. */
    for (unsigned i = 0; i < 1000 && !transport.irq_wait; ++i) step();
    assert(transport.irq_wait && !transport.pending);
    m.card[1][1] = 0x13; m.card[1][4] = 0x80;
    m.irq_level = 1; sunxi_sdio_poll(&host); assert(host.sdio_pending);
    m.irq_level = 0; /* edge-latched: no further RINT[16] while DAT1 stays low */
    for (unsigned i = 0; i < 1000 && transport.state == AIC8800_TRANSPORT_IDENTITY; ++i) {
        if (transport.irq_wait && !transport.pending && !aic8800_transport_event_work(&transport, m.now)) {
            uint64_t until;
            /* Must never sleep with the confirmation waiting unlatched in reg 4. */
            assert(!soft_queued || sunxi_sdio_event_prepare(&host, &until) == 1);
        }
        step();
    }
    assert(soft_queued && soft_cleared && transport.state == AIC8800_TRANSPORT_COMPLETE);
    assert(m.card[1][1] == 0x12);
    soft_race = 0;
}
/* When a card interrupt latches during an empty reg 4 read (pre-read latch was
 * clear), the transport re-reads immediately with zero poll delay. */
static int raise_during_read, during_raised;
static int during_write(void *context, uint32_t offset, uint32_t value)
{
    int r = transport_write(context, offset, value);
    if (offset == 0x18 && !(value & (1u << 21)) && (value & 63) == 52) {
        uint32_t arg = m.regs[0x1c / 4];
        if (raise_during_read && !during_raised && !(arg >> 31) && ((arg >> 28) & 7) == 1 &&
            ((arg >> 9) & 0x1ffff) == 4 && !m.card[1][4]) {
            /* Raise RINT[16] before transfer_step finishes the CMD52 so host.sdio_pending
             * transitions 0 -> 1 during the empty read itself. */
            during_raised = 1; m.card[1][4] = 1; m.regs[0x38 / 4] |= 1u << 16;
        }
    }
    return r;
}
static void fresh_irq_during_empty_read_rereads_immediately(void)
{
    begin(AIC8800_PAD_KEEP); setup(); host.events = 1; m.allow_irq_ack = 1; drop_setup_confirmation = 1;
    host.config.ops.write32 = during_write;
    raise_during_read = 1; during_raised = 0;
    identity(2000);
    for (unsigned i = 0; i < 1000 && transport.state == AIC8800_TRANSPORT_IDENTITY; ++i) {
        if (during_raised && !transport.pending) {
            /* No poll_interval sleep after a fresh interrupt during the empty read. */
            assert(!transport.wait_until);
        }
        step();
    }
    assert(during_raised && transport.state == AIC8800_TRANSPORT_COMPLETE);
    raise_during_read = 0;
}
int main(void)
{
    begin(AIC8800_PAD_KEEP);setup();
    /* The controller fixture has separately tested event preparation. This
     * case starts at its READY handoff to isolate protocol sleep selection. */
    host.events=1;m.allow_irq_ack=1;drop_setup_confirmation=1;identity(2000);
    for(unsigned i=0;i<1000&&!transport.irq_wait;++i)step();
    assert(transport.irq_wait&&!transport.pending&&host.state==SUNXI_SDIO_READY);
    unsigned commands=m.command_count;
    assert(!aic8800_transport_event_work(&transport,m.now));
    assert(aic8800_transport_event_deadline(&transport,m.now)==transport.deadline);
    for(unsigned i=0;i<100;++i)step();
    assert(m.command_count==commands&&!aic8800_transport_event_work(&transport,m.now));
    m.irq_level=1;sunxi_sdio_poll(&host);assert(host.sdio_pending);
    assert(aic8800_transport_event_work(&transport,m.now));
    m.irq_level=0;m.card[1][4]=1;
    for(unsigned i=0;i<1000&&transport.state==AIC8800_TRANSPORT_IDENTITY;++i)step();
    assert(transport.state==AIC8800_TRANSPORT_COMPLETE&&!aic8800_transport_event_work(&transport,m.now));
    begin(AIC8800_PAD_KEEP);setup();host.events=1;m.allow_irq_ack=1;zero_credit=1;identity(2000);
    for(unsigned i=0;i<100&&!transport.wait_until;++i)step();
    assert(transport.wait_until>m.now&&!transport.pending);
    uint64_t due=transport.wait_until;
    assert(aic8800_transport_event_deadline(&transport,m.now)==due);
    assert(!aic8800_transport_event_work(&transport,due-1)&&aic8800_transport_event_work(&transport,due));
    commands=m.command_count;while(m.now+1<due)step();assert(m.command_count==commands);
    step();assert(m.now==due&&m.command_count==commands+1); /* admitted at the due time and issued in the same call */
    interrupt_after_empty_read();
    soft_interrupt_before_confirmation();
    fresh_irq_during_empty_read_rereads_immediately();
    puts("PASS AIC empty receive waits for function IRQ; credit retries keep exact declared cadence; empty-read and soft-interrupt races stay awake");
}
