/* Model the public task interfaces, including delayed I2C completion. */
#include "adxl345.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "sunstone_i2c.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t reg[64] = {0xe5};
static const struct ss_i2c_message *pending;
static uint64_t ticks;
static unsigned bus_open, armed, index_seen, wakes, written;
static int complete, disconnected, overrun, overlap, late;
static struct ss_gpio_tally irq;

int ss_i2c_claim(unsigned bus, uint32_t hz)
{
    assert(!bus && hz == 100000);
    if (bus_open) return -1;
    return bus_open = 1;
}
int ss_i2c_submit(unsigned bus, const struct ss_i2c_message *m, uint32_t n, uint32_t timeout)
{
    assert(!bus && bus_open && !pending && timeout && m->address == 0x53 && !m->flags);
    assert((n == 1 && m->length == 2) || (n == 2 && m->length == 1 &&
           m[1].flags == SS_I2C_READ && m[1].address == 0x53));
    pending = m;
    complete = 0;
    return 1;
}
void ss_i2c_wait(uint32_t us)
{
    assert(pending && us);
    unsigned r = pending->data[0];
    if (pending->length == 2) {
        ++written;
        reg[r] = pending->data[1];
        if (reg[0x2d]) {
            assert(armed && reg[0x2d] == 8 && reg[0x2e] == 0x80 && !reg[0x2f]);
            assert(reg[0x2c] == 10 && reg[0x31] == 8 && !reg[0x38]);
        }
    } else {
        assert((!r && pending[1].length == 1) || (r == 0x30 && pending[1].length == 8));
        if (r && reg[0x2d]) assert(reg[0x30] & 0x80);
        memcpy(pending[1].data, reg + r, pending[1].length);
        if (r) reg[0x30] = 0;
        if (r && reg[0x2d] && overlap) {
            assert(index_seen == irq.edges);
            irq.last_ticks = ++ticks;
            ++irq.edges;
            reg[0x30] = 0x80;
        }
    }
    complete = 1;
}
int ss_i2c_result(unsigned bus, struct ss_i2c_result *result)
{
    assert(!bus && pending);
    if (!complete) return 0;
    pending = NULL;
    result->status = SS_I2C_OK;
    return 1;
}
int ss_i2c_close(unsigned bus)
{
    assert(!bus && !pending && bus_open);
    bus_open = 0;
    return 1;
}
int ss_gpio_claim(unsigned pin, const struct ss_gpio_config *c)
{
    assert(pin == 36 && c->mode == SS_GPIO_EDGE && c->edge == SS_GPIO_RISING && !reg[0x2e]);
    if (armed) return -1;
    index_seen = 0;
    irq = (struct ss_gpio_tally){0};
    return armed = 1;
}
int ss_gpio_close(unsigned pin)
{
    assert(armed && pin == 36 && !reg[0x2d] && !reg[0x2e]);
    armed = 0;
    return 1;
}
uint64_t ss_counter_ticks(void) { return ticks; }
void ss_progress(void) {}
uint32_t ss_pin_events(void) { return wakes; }
void ss_pin_wait(uint32_t seen, uint32_t us)
{
    assert(armed && reg[0x2d] && seen == wakes && us && wakes < 10);
    ++wakes;
    ticks += late ? 24 * us + 1 : 240000;
    if (disconnected || wakes == 1) return; /* Another pin woke the task. */
    irq.last_ticks = ticks;
    ++irq.edges;
    reg[0x30] = 0x80 | overrun;
    reg[0x32] = wakes;
    reg[0x34] = 0xfe;
    reg[0x35] = 0xff;
    reg[0x37] = 1;
}
int ss_gpio_event(unsigned pin, uint32_t index, struct ss_gpio_event *event)
{
    assert(armed && pin == 36 && index == index_seen);
    if (irq.edges == index) return 0;
    *event = (struct ss_gpio_event){irq.last_ticks, 1, index_seen++};
    return 1;
}
int ss_gpio_count(unsigned pin, struct ss_gpio_tally *out)
{
    assert(pin == 36 && armed);
    *out = irq;
    return 1;
}

int main(void)
{
    struct adxl345_sample s[2];
    bus_open = 1;
    assert(adxl345_capture(s, 1) == -1 && bus_open && !written);
    bus_open = 0;
    armed = 1;
    assert(adxl345_capture(s, 1) == -1 && !bus_open && armed && !written);
    armed = 0;
    assert(adxl345_capture(s, 2) == 1 && !bus_open && !armed);
    assert(s[0].ticks == 480000 && s[1].ticks == 720000 && s[0].xyz[0] == 2);
    assert(s[1].xyz[0] == 3 && s[1].xyz[1] == -2 && s[1].xyz[2] == 256);
    overlap = 1;
    assert(adxl345_capture(s, 1) == -1 && irq.edges == 2 && !bus_open && !armed);
    overlap = 0;
    late = 1;
    assert(adxl345_capture(s, 1) == -1 && irq.edges == 1 && !bus_open && !armed);
    late = 0;
    overrun = 1;
    assert(adxl345_capture(s, 1) == -1 && !bus_open && !armed);
    disconnected = 1;
    unsigned before = wakes;
    assert(adxl345_capture(s, 1) == -1 && !bus_open && !armed && wakes - before == 3);
    reg[0] = 0;
    written = 0;
    assert(adxl345_capture(s, 1) == -1 && !bus_open && !written);
    puts("PASS ADXL345 IRQ, XYZ, overlapping and late edges, overrun, missing edge, identity and cleanup");
}
