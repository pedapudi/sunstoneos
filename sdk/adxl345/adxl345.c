#include "adxl345.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "sunstone_i2c.h"

enum { BUS = 0, ADDRESS = 0x53, INT1_PIN = 36 };
enum { DEVID = 0x00, BW_RATE = 0x2c, POWER_CTL, INT_ENABLE, INT_MAP,
       INT_SOURCE, DATA_FORMAT, FIFO_CTL = 0x38 };
enum { DATA_READY = 0x80, OVERRUN = 1, FULL_RES = 8, MEASURE = 8 };

/* At 100 kHz the longest transaction takes about 1 ms on the wire.
 * Allow half a 100 Hz sample period for the controller and interrupts.
 * Keep both messages live until the submitting task collects the result. */
static int transfer(uint8_t reg, uint8_t value, uint8_t *data, unsigned length)
{
    uint8_t command[] = {reg, value};
    const struct ss_i2c_message messages[] = {
        {ADDRESS, 0, command, length ? 1u : 2u},
        {ADDRESS, SS_I2C_READ, data, length}
    };
    if (ss_i2c_submit(BUS, messages, length ? 2 : 1, 5000) != 1) return 0;
    struct ss_i2c_result result;
    int status;
    while ((status = ss_i2c_result(BUS, &result)) == 0) ss_i2c_wait(5000);
    return status == 1 && result.status == SS_I2C_OK;
}

static int set(uint8_t reg, uint8_t value)
{
    return transfer(reg, value, NULL, 0);
}

static int sample(unsigned index, struct adxl345_sample *out)
{
    /* Three sample periods cover the typical 11.1 ms startup. Wakes
     * from other pins must not restart the timeout. */
    const uint64_t deadline = ss_counter_ticks() / 24 + 30000;
    struct ss_gpio_event edge;
    for (;;) {
        uint32_t seen = ss_pin_events();
        int status = ss_gpio_event(INT1_PIN, index, &edge);
        if (status < 0) return 0;
        if (status == 1) break;
        uint64_t now = ss_counter_ticks() / 24;
        if (now >= deadline) return 0;
        ss_pin_wait(seen, (uint32_t)(deadline - now));
    }
    /* A single burst covers INT_SOURCE, DATA_FORMAT and all six axis
     * bytes. Reading the axes clears DATA_READY. Without a FIFO a second
     * conversion can replace the sample, so reject a late read as well. */
    uint8_t data[8];
    uint32_t lost;
    if (!edge.level || !transfer(INT_SOURCE, 0, data, sizeof data) ||
        (data[0] & (DATA_READY | OVERRUN)) != DATA_READY || data[1] != FULL_RES ||
        ss_counter_ticks() - edge.ticks >= 240000 ||
        ss_gpio_lost(INT1_PIN, &lost) != 1 || lost) return 0;
    out->ticks = edge.ticks;
    for (unsigned i = 0; i < 3; ++i)
        out->xyz[i] = (int16_t)(data[2 + 2*i] | data[3 + 2*i] << 8);
    return 1;
}

int adxl345_capture(struct adxl345_sample *samples, unsigned count)
{
    if (!samples || !count || ss_i2c_claim(BUS, 100000) != 1) return -1;
    int ok = 0;
    uint8_t id, stale[8];
    const struct ss_gpio_config irq = {.mode = SS_GPIO_EDGE, .edge = SS_GPIO_RISING, .events = 1};
    if (!transfer(DEVID, 0, &id, 1) || id != 0xe5 ||
        ss_gpio_claim(INT1_PIN, &irq) != 1) goto close_bus;
    /* Configure in standby, with interrupts disabled. Bypass the FIFO,
     * select 100 Hz and ±2 g, route to INT1 and clear any old sample. */
    if (!set(POWER_CTL, 0) || !set(INT_ENABLE, 0) || !set(FIFO_CTL, 0) ||
        !set(BW_RATE, 0x0a) || !set(DATA_FORMAT, FULL_RES) || !set(INT_MAP, 0) ||
        !transfer(INT_SOURCE, 0, stale, sizeof stale)) goto close_pin;
    ok = set(INT_ENABLE, DATA_READY) && set(POWER_CTL, MEASURE);
    for (unsigned i = 0; ok && i < count; ++i) {
        ok = sample(i, &samples[i]);
        if (ok) ss_progress();
    }
    if (!set(POWER_CTL, 0)) ok = 0;
    if (!set(INT_ENABLE, 0)) ok = 0;
close_pin:
    if (ss_gpio_close(INT1_PIN) != 1) ok = 0;
close_bus:
    if (ss_i2c_close(BUS) != 1) ok = 0;
    return ok ? 1 : -1;
}
