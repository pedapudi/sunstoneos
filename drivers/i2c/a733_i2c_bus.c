/* Interrupt-driven master engine for the header two-wire controllers.
 * Protocol and status codes: A733 User Manual V1.00 section 18.11.6 (TWI
 * engine operation) and 18.11.9 (registers). The sequence for each byte is the
 * manual's: the interrupt reports a status, software writes the next byte or
 * control word, and writing INT_FLAG (bit 3) releases the clock stretch. */
#include "a733_i2c_bus.h"

/* The fastest rate an application may ask for at open: fast mode, 400 kHz, the rate the vendor's fast-mode duty setting is
 * made for (a733_i2c_clock_word) and the rate the board's device tree requests. The empty-bus
 * scan ran every controller at 385 to 400 kHz (docs/status/buses-rtc.md); no faster rate has been tried. */
#define FAST_MODE_HZ 400000u
static const struct a733_i2c_bus_data buses[A733_I2C_BUS_COUNT] = {
    /* Main controllers: SPI 11 to 14, so INTIDs 43 to 46; gate 0 and reset 16 of
     * CCU+0xe80 to 0xe8c; source APB1 (CCU+0x518). */
    [A733_I2C_TWI0] = {"TWI0", 0x02510000, 0x02002e80, 1u, 1u << 16, 0x02002518, A733_I2C_PARENT_APB1, 43, FAST_MODE_HZ},
    [A733_I2C_TWI1] = {"TWI1", 0x02511000, 0x02002e84, 1u, 1u << 16, 0x02002518, A733_I2C_PARENT_APB1, 44, FAST_MODE_HZ},
    [A733_I2C_TWI2] = {"TWI2", 0x02512000, 0x02002e88, 1u, 1u << 16, 0x02002518, A733_I2C_PARENT_APB1, 45, FAST_MODE_HZ},
    [A733_I2C_TWI3] = {"TWI3", 0x02513000, 0x02002e8c, 1u, 1u << 16, 0x02002518, A733_I2C_PARENT_APB1, 46, FAST_MODE_HZ},
    /* S_TWI2: SPI 205, so INTID 237; R_CCU+0x19c gate 2 and reset 18; source APBS1
     * (R_CCU+0x10). The word is shared with S_TWI0 and S_TWI1. */
    [A733_I2C_S_TWI2] = {"S_TWI2", 0x07085000, 0x0701019c, 1u << 2, 1u << 18, 0x07010010, A733_I2C_PARENT_APBS1, 237, FAST_MODE_HZ},
};
const struct a733_i2c_bus_data *a733_i2c_bus_data(unsigned bus)
{ return bus < A733_I2C_BUS_COUNT ? &buses[bus] : NULL; }

int a733_i2c_clock_word(uint32_t input_hz, uint32_t target_hz, uint32_t *word, uint32_t *rate_hz)
{
    if (!input_hz || !target_hz || !word || !rate_hz) return 0;
    uint64_t best = 0;
    uint32_t best_word = 0;
    for (unsigned n = 0; n < 8; ++n)
        for (unsigned m = 0; m < 16; ++m) {
            uint64_t d = ((uint64_t)1 << n) * (m + 1u) * 10u;
            /* Not above the target; the smallest divisor gives the highest rate. */
            if ((uint64_t)input_hz > (uint64_t)target_hz * d) continue;
            if (!best || d < best) { best = d; best_word = (m << 3) | n; }
        }
    if (!best || input_hz / best == 0) return 0;
    *rate_hz = (uint32_t)(input_hz / best);
    *word = best_word | (*rate_hz > 100000u ? 1u << 8 : 0u);   /* the fast mode's 30% high time is too short at 100 kHz */
    return 1;
}

static uint32_t rd(struct a733_i2c_engine *e, uint32_t o) { return e->io.read(e->io.context, o); }
static void wr(struct a733_i2c_engine *e, uint32_t o, uint32_t v) { e->io.write(e->io.context, o, v); }
#define CTRL (A733_I2C_CNTR_BUS_EN | A733_I2C_CNTR_INT_EN)

void a733_i2c_engine_init(struct a733_i2c_engine *e, const struct a733_i2c_io *io)
{
    *e = (struct a733_i2c_engine){.io = *io};
}
static int valid(const struct a733_i2c_message *m, uint32_t count)
{
    if (!m || !count) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (m[i].address > 0x7f || (m[i].flags & ~A733_I2C_READ)) return 0;
        if ((m[i].flags & A733_I2C_READ) && !m[i].length) return 0;
        if (m[i].length && !m[i].data) return 0;
    }
    return 1;
}
int a733_i2c_engine_begin(struct a733_i2c_engine *e, const struct a733_i2c_message *m, uint32_t count)
{
    if (e->active) return 0;
    if (!valid(m, count)) { e->result = A733_I2C_REFUSED; return 0; }
    e->messages = m; e->count = count; e->index = 0; e->cursor = 0;
    e->last_status = 0; e->result = A733_I2C_PENDING; e->active = 1; e->expected = 0x08;
    wr(e, A733_I2C_CNTR, CTRL | A733_I2C_CNTR_START);
    return 1;
}
static int finish(struct a733_i2c_engine *e, enum a733_i2c_result r, uint32_t control)
{
    wr(e, A733_I2C_CNTR, control);
    e->result = r; e->active = 0;
    return 1;
}
/* The message list is exhausted or the next message begins. */
static int next(struct a733_i2c_engine *e)
{
    if (e->index + 1 < e->count) {
        ++e->index; e->cursor = 0; e->expected = 0x10;
        wr(e, A733_I2C_CNTR, CTRL | A733_I2C_CNTR_FLAG | A733_I2C_CNTR_START);
        return 0;
    }
    return finish(e, A733_I2C_OK, CTRL | A733_I2C_CNTR_FLAG | A733_I2C_CNTR_STOP);
}
int a733_i2c_engine_irq(struct a733_i2c_engine *e)
{
    uint32_t control = rd(e, A733_I2C_CNTR);
    if (!(control & A733_I2C_CNTR_FLAG)) { ++e->spurious; return 0; }
    ++e->interrupts;
    uint32_t status = rd(e, A733_I2C_STAT);
    e->last_status = status;
    if (!e->active) {
        /* A flag with no transfer: release the controller, never leave a level
         * interrupt asserted. */
        wr(e, A733_I2C_CNTR, CTRL | A733_I2C_CNTR_FLAG | (status == 0x38 ? 0u : A733_I2C_CNTR_STOP));
        ++e->spurious;
        return 0;
    }
    /* Check the outstanding command before touching DATA. A late receive status
     * can fit the new read's length even before its address has been sent. */
    if (status != e->expected) {
        if (status == 0x38) /* lost arbitration: release without STOP */
            return finish(e, A733_I2C_ARBITRATION, CTRL | A733_I2C_CNTR_FLAG);
        enum a733_i2c_result error = A733_I2C_UNEXPECTED;
        if (status == 0x00) error = A733_I2C_BUS_ERROR;
        else if ((status == 0x20 && e->expected == 0x18) || (status == 0x48 && e->expected == 0x40))
            error = A733_I2C_NACK_ADDRESS;
        else if (status == 0x30 && e->expected == 0x28) error = A733_I2C_NACK_DATA;
        return finish(e, error, CTRL | A733_I2C_CNTR_FLAG | A733_I2C_CNTR_STOP);
    }
    const struct a733_i2c_message *m = &e->messages[e->index];
    switch (status) {
    case 0x08: case 0x10: /* START or repeated START sent */
        e->expected = (m->flags & A733_I2C_READ) ? 0x40 : 0x18;
        wr(e, A733_I2C_DATA, ((uint32_t)m->address << 1) | (m->flags & A733_I2C_READ));
        break;
    case 0x18: case 0x28: /* write address or data acknowledged */
        if (e->cursor == m->length) return next(e);
        e->expected = 0x28;
        wr(e, A733_I2C_DATA, m->data[e->cursor++]);
        break;
    case 0x40: case 0x50: case 0x58: /* read address acknowledged or byte received */
        if (status != 0x40) m->data[e->cursor++] = (uint8_t)rd(e, A733_I2C_DATA);
        if (status == 0x58) return next(e);
        /* The master acknowledges every byte except the last. */
        e->expected = e->cursor + 1 < m->length ? 0x50 : 0x58;
        wr(e, A733_I2C_CNTR, CTRL | A733_I2C_CNTR_FLAG | (e->expected == 0x50 ? A733_I2C_CNTR_ACK : 0u));
        return 0;
    default:
        return finish(e, A733_I2C_UNEXPECTED, CTRL | A733_I2C_CNTR_FLAG | A733_I2C_CNTR_STOP);
    }
    wr(e, A733_I2C_CNTR, CTRL | A733_I2C_CNTR_FLAG);
    return 0;
}
int a733_i2c_engine_abort(struct a733_i2c_engine *e)
{
    if (!e->active) return 0;
    /* Arbitration can be lost while the owner masks the interrupt to abort. */
    if ((rd(e, A733_I2C_CNTR) & A733_I2C_CNTR_FLAG) && rd(e, A733_I2C_STAT) == 0x38) {
        e->last_status = 0x38;
        return finish(e, A733_I2C_TIMEOUT, CTRL | A733_I2C_CNTR_FLAG);
    }
    return finish(e, A733_I2C_TIMEOUT, CTRL | A733_I2C_CNTR_FLAG | A733_I2C_CNTR_STOP);
}
int a733_i2c_engine_lines_high(struct a733_i2c_engine *e)
{
    return (rd(e, A733_I2C_LCR) & (A733_I2C_LCR_SCL | A733_I2C_LCR_SDA)) == (A733_I2C_LCR_SCL | A733_I2C_LCR_SDA);
}
int a733_i2c_engine_idle(struct a733_i2c_engine *e)
{
    uint32_t control = rd(e, A733_I2C_CNTR);
    return !e->active && !(control & (A733_I2C_CNTR_START | A733_I2C_CNTR_STOP | A733_I2C_CNTR_FLAG)) &&
        rd(e, A733_I2C_STAT) == A733_I2C_STAT_IDLE && a733_i2c_engine_lines_high(e);
}
void a733_i2c_engine_reset(struct a733_i2c_engine *e)
{
    wr(e, A733_I2C_EFR, 0);
    wr(e, A733_I2C_SRST, 1);
}
int a733_i2c_engine_reset_done(struct a733_i2c_engine *e)
{ return !(rd(e, A733_I2C_SRST) & 1u); }
void a733_i2c_engine_enable(struct a733_i2c_engine *e, uint32_t clock_word)
{
    wr(e, A733_I2C_CCR, clock_word);
    wr(e, A733_I2C_EFR, 0);
    wr(e, A733_I2C_CNTR, CTRL);
}
void a733_i2c_engine_disable(struct a733_i2c_engine *e)
{
    wr(e, A733_I2C_CNTR, 0);
}
