#include "sunstone_mcp2515.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "sunstone_spi.h"
#include <string.h>

/* Microchip DS20001801J, sections 3-7, 10 and 12. */
enum {
    SPI = 3, RESET = 0xc0, WRITE = 2, READ = 3, MODIFY = 5,
    LOAD_TX0 = 0x40, SEND_TX0 = 0x81, READ_RX0 = 0x90, READ_RX1 = 0x94,
    CANSTAT = 0x0e, CANCTRL = 0x0f, RXM0 = 0x20, CNF3 = 0x28,
    CANINTE = 0x2b, CANINTF = 0x2c, EFLG = 0x2d, TXB0CTRL = 0x30,
    RXB0CTRL = 0x60, RXB1CTRL = 0x70,
    CONFIG = 0x80, LISTEN = 0x60, ABORT = 0x10, ONE_SHOT = 8,
    RX0 = 1, RX1 = 2, TX0 = 4, ERR = 0x20, MESSAGE_ERR = 0x80,
    OVERRUN = 0xc0, TXREQ = 8, TX_FAILED = 0x70, EXT = 8, RTR = 0x40
};

static struct {
    unsigned spi, pin, ready, failed, listen, pending, rx1_first;
    uint32_t rx_sequence;
    uint8_t deferred_rx;
} device;

static int transfer_until(const uint8_t *tx, unsigned n, uint8_t *rx, unsigned m, uint64_t deadline_us)
{
    int result = ss_spi_transfer_until(SPI, tx, n, rx, m, 0, 10000, deadline_us);
    if (result == SS_SPI_EXPIRED) return SS_CAN_EXPIRED;
    if (result != 1) device.failed = 1;
    return result;
}

static int transfer(const uint8_t *tx, unsigned n, uint8_t *rx, unsigned m)
{
    return transfer_until(tx, n, rx, m, UINT64_MAX) == 1;
}

static int read_regs(uint8_t reg, uint8_t *data, unsigned n)
{
    return transfer((uint8_t[]){READ, reg}, 2, data, n);
}

static int put(uint8_t reg, uint8_t value)
{
    return transfer((uint8_t[]){WRITE, reg, value}, 3, NULL, 0);
}

static int clear(uint8_t reg, uint8_t bits)
{
    return transfer((uint8_t[]){MODIFY, reg, bits, 0}, 4, NULL, 0);
}

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }

static int mode(uint8_t control)
{
    if (!put(CANCTRL, control)) return 0;
    /* Mode changes can wait for a transmission in progress. */
    uint64_t deadline = now_us() + 50000;
    do {
        uint8_t pair[2];
        if (!read_regs(CANSTAT, pair, 2)) return 0;
        if ((pair[0] & 0xe0) == (control & 0xe0) && pair[1] == control) return 1;
    } while (now_us() < deadline);
    return 0;
}

/* DS20001801K §5. One sync quantum, PropSeg and PS1 each 1..8, PS2
 * 2..8, SJW = 1. A bit takes 5..25 quanta of 2*(BRP+1) clocks each.
 * Prefer the finest exact division that allows sampling near 80%. */
static int timing(uint32_t osc, uint32_t rate, uint8_t *cnf)
{
    if ((osc != 8000000 && osc != 16000000 && osc != 20000000) ||
        !rate || rate > 1000000 || osc % (2 * rate)) return 0;
    unsigned clocks = osc / (2 * rate);
    unsigned tq = 0, first = 0;
    for (unsigned n = 25; n >= 5; --n) {
        if (clocks > 64 * n) break;
        if (clocks % n) continue;
        tq = n;
        unsigned tail = (n + 2) / 5;
        first = n - 1 - (tail < 2 ? 2 : tail);
        if (first <= 16) break;
        /* Sample at the latest possible point if no shorter division fits. */
        first = 16;
    }
    if (!tq) return 0;
    unsigned ps2 = tq - 1 - first;
    unsigned prop = first / 2, ps1 = first - prop;
    cnf[0] = ps2 - 1;
    cnf[1] = 0x80 | ((ps1 - 1) << 3) | (prop - 1);
    cnf[2] = clocks / tq - 1;
    return 1;
}

int ss_mcp2515_close(void)
{
    int result = 1;
    if (device.spi) {
        if (device.failed || (device.ready && (!mode(CONFIG | ABORT) || !put(CANINTE, 0)))) result = -1;
        if (ss_spi_close(SPI) != 1) result = -1;
    }
    if (device.pin && ss_gpio_close(device.pin) != 1) result = -1;
    memset(&device, 0, sizeof(device));
    return result;
}

int ss_mcp2515_open(const struct ss_can_config *c, uint32_t osc, unsigned cs, unsigned pin)
{
    uint8_t setup[] = {WRITE, RXM0, 0,0,0,0, 0,0,0,0, 0,0,0, RX0|RX1|TX0|ERR|MESSAGE_ERR, 0};
    uint8_t check[4];
    struct ss_spi_info port;
    if (device.spi || !c || c->data_bitrate || c->listen_only > 1 || cs > 1 ||
        !timing(osc, c->bitrate, setup + 10) ||
        ss_spi_info(SPI, &port) != 1 || port.rate_hz) return -1;
    if (pin) {
        /* INT stays low until service. Its falling edge wakes the task without a ring. */
        const struct ss_gpio_config edge = {.mode=SS_GPIO_EDGE, .edge=SS_GPIO_FALLING};
        if (ss_gpio_claim(pin, &edge) != 1) return -1;
        device.pin = pin;
    }
    const struct ss_spi_config bus = {.max_hz=10000000, .cs=cs, .setup_us=1, .hold_us=1};
    if (ss_spi_open(SPI, &bus) != 1) goto fail;
    device.spi = 1;
    /* Allow the oscillator to start before RESET and settle afterwards. */
    if (!ss_sleep_until(now_us() + 5000) || !transfer((uint8_t[]){RESET}, 1, NULL, 0) ||
        !ss_sleep_until(now_us() + 5000) || !read_regs(CANSTAT, check, 2) ||
        check[0] != CONFIG || check[1] != 0x87) goto fail;

    /* Both masks are zero. Each bank has a standard and an extended
     * filter. Keep validation enabled and roll RXB0 into RXB1. */
    if (!transfer(setup, sizeof(setup), NULL, 0) ||
        !put(0x01, 0) || !put(0x05, EXT) || !put(0x09, 0) || !put(0x11, EXT) ||
        !put(RXB0CTRL, 4) || !put(RXB1CTRL, 0) ||
        !read_regs(CNF3, check, sizeof(check)) || memcmp(check, setup + 10, sizeof(check))) goto fail;
    device.ready = 1;
    if (!mode(c->listen_only ? LISTEN : ONE_SHOT)) goto fail;
    device.listen = c->listen_only;
    return 1;
fail:
    ss_mcp2515_close();
    return -1;
}

int ss_mcp2515_write_until(const struct ss_can_frame *f, uint64_t deadline_us)
{
    if (!device.ready || device.failed || device.listen || !ss_can_valid_tx(f, 0)) return -1;
    if (deadline_us != UINT64_MAX && now_us() >= deadline_us) return SS_CAN_EXPIRED;
    if (device.pending) return 0;
    uint32_t sid = f->flags & SS_CAN_EXTENDED ? f->id >> 18 : f->id;
    uint8_t data[14] = {LOAD_TX0, sid >> 3, sid << 5, 0, 0, f->length};
    if (f->flags & SS_CAN_EXTENDED) {
        data[2] |= EXT | ((f->id >> 16) & 3);
        data[3] = f->id >> 8;
        data[4] = f->id;
    }
    unsigned n = 6;
    if (f->flags & SS_CAN_RTR) data[5] |= RTR;
    else {
        memcpy(data + n, f->data, f->length);
        n += f->length;
    }
    int result = transfer_until(data, n, NULL, 0, deadline_us);
    if (result != 1) return result;
    /* LOAD leaves TXREQ clear. Even if SEND expires in the SPI owner,
     * the next write can replace TXB0 without aborting a transmission. */
    if (deadline_us != UINT64_MAX && now_us() >= deadline_us) return SS_CAN_EXPIRED;
    result = transfer_until((uint8_t[]){SEND_TX0}, 1, NULL, 0, deadline_us);
    if (result == 1) device.pending = 1;
    return result;
}

int ss_mcp2515_write(const struct ss_can_frame *f)
{
    return ss_mcp2515_write_until(f, UINT64_MAX);
}

int ss_mcp2515_write_result(void)
{
    uint8_t tx, flags;
    if (!device.ready || device.failed || !device.pending || !read_regs(TXB0CTRL, &tx, 1)) return -1;
    if (tx & TXREQ) return 0;
    device.pending = 0;
    if (!read_regs(CANINTF, &flags, 1) || !clear(CANINTF, TX0)) return -1;
    return (flags & TX0) && !(tx & TX_FAILED) ? 1 : -1;
}

int ss_mcp2515_read(struct ss_can_frame *f)
{
    if (!device.ready || device.failed || !f) return -1;
    /* A full buffer stays locked until we read it. After reporting an
     * error, serve a waiting frame before sampling errors again. */
    uint8_t status[2] = {device.deferred_rx, 0};
    if (!device.deferred_rx && !read_regs(CANINTF, status, 2)) return -1;
    device.deferred_rx = 0;
    unsigned flags = status[0], overflow = status[1] & OVERRUN;
    unsigned errors = flags & (ERR | MESSAGE_ERR);
    if (errors || overflow) {
        uint64_t ticks = ss_counter_ticks();
        if ((errors && !clear(CANINTF, errors)) || (overflow && !clear(EFLG, overflow))) return -1;
        device.deferred_rx = flags & (RX0 | RX1);
        *f = (struct ss_can_frame){.flags=SS_CAN_ERROR | (overflow ? SS_CAN_OVERFLOW : 0),
                                   .source=SS_CAN_SPI_RX, .ticks=ticks, .sequence=device.rx_sequence++,
                                   .controller_overflow=!!overflow, .length=2, .data={status[1], flags}};
        return 1;
    }
    if (!(flags & (RX0 | RX1))) return 0;
    /* READ RX BUFFER clears only the consumed RXnIF at CS release. */
    unsigned second = (flags & RX1) && (!(flags & RX0) || device.rx1_first);
    uint8_t cmd = second ? READ_RX1 : READ_RX0, buf[13];
    if (!transfer(&cmd, 1, buf, sizeof(buf))) return -1;
    device.rx1_first = !second && (flags & RX1);
    uint32_t id = (buf[0] << 3) | (buf[1] >> 5);
    unsigned ext = buf[1] & EXT, remote = ext ? buf[4] & RTR : buf[1] & 0x10;
    if (ext) id = (id << 18) | ((buf[1] & 3) << 16) | (buf[2] << 8) | buf[3];
    unsigned n = buf[4] & 15;
    *f = (struct ss_can_frame){.source=SS_CAN_SPI_RX, .ticks=ss_counter_ticks(), .sequence=device.rx_sequence++,
                               .id=id, .length=n > 8 ? 8 : n,
                               .flags=(ext ? SS_CAN_EXTENDED : 0) | (remote ? SS_CAN_RTR : 0)};
    if (!remote) memcpy(f->data, buf + 5, f->length);
    return 1;
}

int ss_mcp2515_wait(uint32_t wait_us)
{
    if (!device.ready || device.failed || !device.pin) return -1;
    unsigned level;
    uint32_t seen = ss_pin_events();
    if (ss_gpio_read(device.pin, &level) != 1) return -1;
    if (!level || !wait_us) return !level;
    ss_pin_wait(seen, wait_us);
    return ss_gpio_read(device.pin, &level) == 1 ? !level : -1;
}
