#include "adxl345.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "../i2c-register.h"

enum { BUS = 0, ADDRESS = 0x53, INT1_PIN = 36 };
enum { DEVID = 0x00, BW_RATE = 0x2c, POWER_CTL, INT_ENABLE, INT_MAP,
       INT_SOURCE, DATA_FORMAT, FIFO_CTL = 0x38 };
enum { DATA_READY = 0x80, OVERRUN = 1, FULL_RES = 8, MEASURE = 8 };
enum { TICKS_PER_US = 24, PERIOD_TICKS = 10000 * TICKS_PER_US };

static int set(uint8_t reg, uint8_t value)
{
    return i2c_register(BUS, ADDRESS, reg, value, NULL, 0);
}

static int sample(unsigned index, uint64_t start, struct adxl345_sample *out)
{
    /* Three sample periods cover the typical 11.1 ms startup. Wakes
     * from other pins must not restart the timeout. */
    const uint64_t deadline = ss_counter_ticks() + 3 * PERIOD_TICKS;
    struct ss_gpio_event edge;
    for (;;) {
        uint32_t seen = ss_pin_events();
        int status = ss_gpio_event(INT1_PIN, index, &edge);
        if (status < 0) return 0;
        if (status == 1) break;
        uint64_t now = ss_counter_ticks();
        if (now >= deadline) return 0;
        ss_pin_wait(seen, (deadline - now + TICKS_PER_US - 1) / TICKS_PER_US);
    }
    /* A single burst covers INT_SOURCE, DATA_FORMAT and all six axis
     * bytes. Reading the axes clears DATA_READY. Without a FIFO a second
     * conversion can replace the sample, so reject a late read as well. */
    uint8_t data[8];
    if (!edge.level || edge.ticks < start || edge.ticks > deadline ||
        !i2c_register(BUS, ADDRESS, INT_SOURCE, 0, data, sizeof data) ||
        (data[0] & (DATA_READY | OVERRUN)) != DATA_READY || data[1] != FULL_RES ||
        ss_counter_ticks() - edge.ticks >= PERIOD_TICKS) return 0;
    /* Taking the event freed its ring slot. A second edge during the
     * burst can occupy that slot without increasing the loss count. */
    struct ss_gpio_tally after;
    if (ss_gpio_count(INT1_PIN, &after) != 1 || after.edges != (uint64_t)index + 1) return 0;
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
    if (!i2c_register(BUS, ADDRESS, DEVID, 0, &id, 1) || id != 0xe5 ||
        ss_gpio_claim(INT1_PIN, &irq) != 1) goto close_bus;
    /* Configure in standby, with interrupts disabled. Bypass the FIFO,
     * select 100 Hz and ±2 g, route to INT1 and clear any old sample. */
    if (!set(POWER_CTL, 0) || !set(INT_ENABLE, 0) || !set(FIFO_CTL, 0) ||
        !set(BW_RATE, 0x0a) || !set(DATA_FORMAT, FULL_RES) || !set(INT_MAP, 0) ||
        !i2c_register(BUS, ADDRESS, INT_SOURCE, 0, stale, sizeof stale)) goto close_pin;
    ok = set(INT_ENABLE, DATA_READY);
    const uint64_t start = ss_counter_ticks();
    if (ok) ok = set(POWER_CTL, MEASURE);
    for (unsigned i = 0; ok && i < count; ++i) {
        ok = sample(i, start, &samples[i]);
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
