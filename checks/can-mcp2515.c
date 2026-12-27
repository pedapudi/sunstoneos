#include "sunstone_mcp2515.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "sunstone_spi.h"
#include <assert.h>
#include <string.h>

static uint8_t reg[128];
static unsigned spi, pin, stuck, fault, waits, overruns;
static uint64_t us, send_delay;

uint64_t ss_counter_ticks(void) { return 24 * us; }
int ss_sleep_until(uint64_t t) { us = t; return 1; }
int ss_spi_info(unsigned p, struct ss_spi_info *i)
{
    assert(p == 3);
    i->rate_hz = spi;
    return 1;
}
int ss_spi_open(unsigned p, const struct ss_spi_config *c)
{
    assert(!spi && p == 3 && !c->mode && c->cs == 1 && !c->flags && c->max_hz <= 10000000);
    return spi = 1;
}
int ss_spi_close(unsigned p) { assert(spi && p == 3); spi = 0; return 1; }
int ss_spi_transfer_until(unsigned p, const uint8_t *tx, uint32_t n, uint8_t *rx, uint32_t m,
                          uint32_t flags, uint32_t timeout, uint64_t start_before_us)
{
    assert(spi && p == 3 && n && !flags && timeout);
    if (tx[0] == 0x81) us += send_delay;
    if (us >= start_before_us) return SS_SPI_EXPIRED;
    us += 50;
    if (fault) { ++fault; return -1; }
    switch (tx[0]) {
    case 0xc0:
        memset(reg, 0, sizeof(reg));
        memset(reg + 0x20, 0xff, 8);
        reg[14] = 0x80;
        reg[15] = 0x87;
        break;
    case 2:
        assert(n > 2 && tx[1] + n - 2 <= sizeof(reg));
        memcpy(reg + tx[1], tx + 2, n - 2);
        if (tx[1] == 15 && !stuck) reg[14] = tx[2] & 0xe0;
        break;
    case 3:
        assert(n == 2 && tx[1] + m <= sizeof(reg));
        memcpy(rx, reg + tx[1], m);
        break;
    case 5:
        assert(n == 4 && tx[1] < sizeof(reg));
        reg[tx[1]] = (reg[tx[1]] & ~tx[2]) | (tx[2] & tx[3]);
        /* Another frame arrives while both buffers are still full. */
        if (tx[1] == 0x2d && (reg[0x2c] & 3) == 3) {
            reg[0x2c] |= 0x20;
            reg[0x2d] |= 0x80;
            ++overruns;
        }
        break;
    case 0x40:
        assert(n >= 6 && n <= 14 && !(reg[0x30] & 8));
        memcpy(reg + 0x31, tx + 1, n - 1);
        break;
    case 0x81:
        assert(n == 1 && reg[14] == 0);
        reg[0x30] = 8;
        break;
    case 0x90: case 0x94:
        assert(n == 1 && m == 13);
        memcpy(rx, reg + (tx[0] == 0x90 ? 0x61 : 0x71), m);
        reg[0x2c] &= ~(tx[0] == 0x90 ? 1 : 2);
        break;
    default: assert(0);
    }
    return 1;
}

int ss_gpio_claim(unsigned h, const struct ss_gpio_config *c)
{
    if (pin) return -1;
    assert(h == 36 && c->mode == SS_GPIO_EDGE && c->edge == SS_GPIO_FALLING && !c->events);
    return pin = 1;
}
int ss_gpio_close(unsigned h) { assert(pin && h == 36); pin = 0; return 1; }
int ss_gpio_read(unsigned h, unsigned *level)
{
    assert(pin && h == 36);
    *level = !(reg[0x2c] & reg[0x2b]);
    return 1;
}
uint32_t ss_pin_events(void) { return 7; }
void ss_pin_wait(uint32_t seen, uint32_t timeout)
{
    assert(seen == 7 && timeout == 1000);
    ++waits;
    reg[0x2c] = 3;
}

int main(void)
{
    struct ss_can_config c = {.bitrate=500000};
    struct ss_can_frame f = {.id=0x123, .length=2, .data={0x12,0xab}};
    spi = 1;
    assert(ss_mcp2515_open(&c, 16000000, 1, 36) == -1 && spi && !pin);
    spi = 0;
    pin = 1;
    assert(ss_mcp2515_open(&c, 16000000, 1, 36) == -1 && !spi && pin);
    pin = 0;
    c.data_bitrate = 1000000;
    assert(ss_mcp2515_open(&c, 16000000, 1, 36) == -1 && !spi && !pin);
    c.data_bitrate = 0;
    assert(ss_mcp2515_open(&c, 16000000, 1, 36) == 1);
    assert(reg[15] == 8 && reg[0x60] == 4 && reg[5] == 8 && reg[17] == 8);
    assert(!memcmp(reg + 0x20, (uint8_t[8]){0}, 8));
    assert(!memcmp(reg + 0x28, (uint8_t[]){2,0xad,0}, 3));
    uint64_t start = us;
    assert(ss_mcp2515_write_until(&f, start) == SS_CAN_EXPIRED && us == start);
    /* The load consumes 50 us. No request may follow at the deadline. */
    assert(ss_mcp2515_write_until(&f, start + 50) == SS_CAN_EXPIRED);
    assert(us == start + 50 && !reg[0x30] && ss_mcp2515_write_result() == -1);
    /* SEND reaches the owner after LOAD with no budget left to start. */
    send_delay = 10;
    assert(ss_mcp2515_write_until(&f, us + 60) == SS_CAN_EXPIRED);
    assert(!reg[0x30] && ss_mcp2515_write_result() == -1);
    send_delay = 0;
    f.data[0] = 0x34;
    assert(ss_mcp2515_write_until(&f, us + 51) == 1 && ss_mcp2515_write(&f) == 0);
    assert(!memcmp(reg + 0x31, (uint8_t[]){0x24,0x60,0,0,2,0x34,0xab}, 7));
    assert(ss_mcp2515_write_result() == 0);
    reg[0x30] = 0;
    reg[0x2c] = 4;
    assert(ss_mcp2515_write_result() == 1 && !reg[0x2c]);
    f = (struct ss_can_frame){.id=0x1abfdeff, .flags=SS_CAN_EXTENDED|SS_CAN_RTR, .length=8};
    assert(ss_mcp2515_write(&f) == 1);
    assert(!memcmp(reg + 0x31, (uint8_t[]){0xd5,0xeb,0xde,0xff,0x48}, 5));
    reg[0x30] = 0x60;
    reg[0x2c] = 4;
    assert(ss_mcp2515_write_result() == -1 && !reg[0x2c]);
    f.flags = SS_CAN_EXTENDED | SS_CAN_FD;
    assert(ss_mcp2515_write(&f) == -1);

    memcpy(reg + 0x61, (uint8_t[]){0x24,0x70,0,0,3,0x55}, 6);
    memcpy(reg + 0x71, (uint8_t[]){0xd5,0xeb,0xde,0xff,1,0xcc}, 6);
    assert(ss_mcp2515_wait(0) == 0 && !waits);
    assert(ss_mcp2515_wait(1000) == 1);
    assert(ss_mcp2515_read(&f) == 1 && f.id == 0x123 && f.flags == SS_CAN_RTR && f.length == 3 && !f.data[0]);
    assert(f.ticks == 24 * us && f.source == SS_CAN_SPI_RX && !f.sequence && !f.controller_overflow);
    assert(ss_mcp2515_wait(0) == 1 && waits == 1);
    reg[0x2c] |= 0x21;
    reg[0x2d] = 0x81;
    assert(ss_mcp2515_read(&f) == 1 && f.flags == (SS_CAN_ERROR | SS_CAN_OVERFLOW) && f.data[0] == 0x81);
    assert(f.ticks == 24 * (us - 100) && f.sequence == 1 && f.controller_overflow && !f.dropped);
    assert(overruns == 1 && reg[0x2d] == 0x81 && reg[0x2c] == 0x23);
    assert(ss_mcp2515_read(&f) == 1 && f.id == 0x1abfdeff && f.flags == SS_CAN_EXTENDED && f.data[0] == 0xcc);
    assert(ss_mcp2515_read(&f) == 1 && f.flags == (SS_CAN_ERROR | SS_CAN_OVERFLOW));
    assert(reg[0x2d] == 1 && reg[0x2c] == 1);
    assert(ss_mcp2515_read(&f) == 1 && f.id == 0x123 && ss_mcp2515_read(&f) == 0);
    assert(ss_mcp2515_close() == 1 && !pin && !spi && reg[14] == 0x80 && !reg[0x2b]);

    c.bitrate = 800000;
    assert(ss_mcp2515_open(&c, 16000000, 1, 0) == 1);
    /* Prescaler 1, 10 quanta (sync 1, propagation 3, PS1 4, PS2 2). */
    assert(!memcmp(reg + 0x28, (uint8_t[]){1,0x9a,0}, 3));
    assert(ss_mcp2515_close() == 1);
    assert(ss_mcp2515_open(&c, 20000000, 1, 0) == -1);
    c.bitrate = 5000;
    assert(ss_mcp2515_open(&c, 16000000, 1, 0) == 1);
    /* Prescaler 64 and all three programmable segments at their maxima. */
    assert(!memcmp(reg + 0x28, (uint8_t[]){7,0xbf,63}, 3));
    assert(ss_mcp2515_close() == 1);
    assert(ss_mcp2515_open(&c, 20000000, 1, 0) == -1);
    c.bitrate = 1250000;
    assert(ss_mcp2515_open(&c, 20000000, 1, 0) == -1);

    c.listen_only = 1;
    c.bitrate = 1000000;
    assert(ss_mcp2515_open(&c, 8000000, 1, 0) == -1);
    stuck = 1;
    assert(ss_mcp2515_open(&c, 16000000, 1, 36) == -1 && !pin && !spi);
    stuck = 0;
    assert(ss_mcp2515_open(&c, 16000000, 1, 0) == 1 && reg[14] == 0x60);
    assert(ss_mcp2515_write(&f) == -1 && ss_mcp2515_read(&f) == 0);
    fault = 1;
    assert(ss_mcp2515_read(&f) == -1 && ss_mcp2515_close() == -1 && fault == 2 && !spi);
    return 0;
}
