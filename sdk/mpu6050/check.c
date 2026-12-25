#include "mpu6050.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "sunstone_i2c.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t reg[128] = {[0x75] = 0x68};
static struct ss_gpio_tally irq;
static uint64_t ticks;
static int bus_open, armed, pending, race, disconnected;

uint64_t ss_counter_ticks(void) { return ticks; }
int ss_sleep_until(uint64_t us) { ticks = us * 24; return 1; }
uint32_t ss_pin_events(void) { return irq.edges; }

static void pulse(void)
{
    assert(armed && reg[0x38] == 1 && reg[0x6b] == 1);
    ticks += (reg[0x19] + 1) * 24000;
    irq.last_ticks = ticks;
    reg[0x3a] = 1;
    reg[0x3c] = ++irq.edges;
}
void ss_pin_wait(uint32_t seen, uint32_t us)
{
    assert(seen == irq.edges && us);
    if (disconnected) ticks += us * 24;
    else pulse();
}
int ss_gpio_claim(unsigned pin, const struct ss_gpio_config *c)
{
    assert(pin == 36 && c->mode == SS_GPIO_EDGE && c->edge == SS_GPIO_RISING && !c->events);
    irq = (struct ss_gpio_tally){0};
    return armed = 1;
}
int ss_gpio_count(unsigned pin, struct ss_gpio_tally *out)
{
    assert(pin == 36 && armed);
    *out = irq;
    return 1;
}
int ss_gpio_close(unsigned pin)
{
    assert(armed && pin == 36 && !reg[0x38] && reg[0x6b] == 0x40);
    armed = 0;
    return 1;
}
int ss_i2c_claim(unsigned bus, uint32_t hz)
{
    assert(!bus && !bus_open && hz == 400000);
    return bus_open = 1;
}
int ss_i2c_submit(unsigned bus, const struct ss_i2c_message *m, uint32_t n, uint32_t timeout)
{
    assert(!bus && bus_open && !pending && timeout && m->address == 0x68 && !m->flags);
    unsigned r = m->data[0];
    if (n == 1) {
        assert(armed && m->length == 2);
        if (r == 0x6b && m->data[1] == 0x80) memset(reg, 0, 0x75);
        reg[r] = m->data[1];
    } else {
        assert(n == 2 && m->length == 1 && m[1].flags == SS_I2C_READ && m[1].address == 0x68);
        assert((r == 0x75 && m[1].length == 1) || (r == 0x3a && m[1].length == 15));
        memcpy(m[1].data, reg + r, m[1].length);
        if (r == 0x3a) {
            reg[r] = 0;
            if (race) { race = 0; pulse(); }
        }
    }
    return pending = 1;
}
int ss_i2c_result(unsigned bus, struct ss_i2c_result *out)
{
    assert(!bus && pending);
    out->status = SS_I2C_OK;
    pending = 0;
    return 1;
}
void ss_i2c_wait(uint32_t us) { (void)us; assert(0); }
int ss_i2c_close(unsigned bus)
{
    assert(!bus && bus_open && !pending);
    bus_open = 0;
    return 1;
}

int main(void)
{
    struct mpu6050_sample s;
    assert(mpu6050_open(100) == 1 && reg[0x19] == 9 && reg[0x1a] == 3);
    reg[0x3d] = 0xff;
    reg[0x3e] = 0xfe;
    reg[0x3f] = 0x40;
    reg[0x41] = 42; /* Skip temperature. */
    reg[0x43] = 0x80;
    reg[0x46] = 131;
    reg[0x47] = 1;
    pulse(); pulse(); pulse();
    assert(mpu6050_read(&s) == 1 && s.skipped == 2 && s.ticks == ticks);
    assert(s.accel[0] == 3 && s.accel[1] == -2 && s.accel[2] == 16384);
    assert(s.gyro[0] == -32768 && s.gyro[1] == 131 && s.gyro[2] == 256);
    race = 1;
    assert(mpu6050_read(&s) == 1 && s.accel[0] == 6 && s.skipped == 2 && s.ticks == ticks);
    disconnected = 1;
    assert(mpu6050_read(&s) == -1 && ticks == s.ticks + 720000);
    assert(mpu6050_close() == 1 && !armed && !bus_open);
    disconnected = 0;
    assert(mpu6050_open(200) == 1 && reg[0x19] == 4 && reg[0x1a] == 2);
    assert(mpu6050_read(&s) == 1 && !s.skipped && s.accel[0] == 1);
    assert(mpu6050_close() == 1);
    reg[0x75] = 0;
    assert(mpu6050_open(50) == -1 && !armed && !bus_open);
    puts("PASS MPU-6050 six axes, IRQ gaps, overlapping read, timeout, restart and identity");
}
