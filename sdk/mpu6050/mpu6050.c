#include "mpu6050.h"
#include "sunstone_app.h"
#include "sunstone_gpio.h"
#include "../i2c-register.h"

enum { BUS = 0, ADDRESS = 0x68, INT_PIN = 36 };
enum { SMPLRT_DIV = 0x19, CONFIG, INT_ENABLE = 0x38, INT_STATUS = 0x3a,
       PWR_MGMT_1 = 0x6b, WHO_AM_I = 0x75 };
enum { RESET = 0x80, SLEEP = 0x40, PLL_X = 1, DATA_READY = 1 };

static uint32_t period_us;
static uint64_t delivered;

static int set(uint8_t reg, uint8_t value)
{
    return i2c_register(BUS, ADDRESS, reg, value, NULL, 0);
}

int mpu6050_close(void)
{
    if (!period_us) return -1;
    period_us = 0;
    int ok = set(INT_ENABLE, 0);
    if (!set(PWR_MGMT_1, SLEEP)) ok = 0;
    if (ss_gpio_close(INT_PIN) != 1) ok = 0;
    if (ss_i2c_close(BUS) != 1) ok = 0;
    return ok ? 1 : -1;
}

int mpu6050_open(unsigned hz)
{
    if (period_us || (hz != 50 && hz != 100 && hz != 200) ||
        ss_i2c_claim(BUS, 400000) != 1) return -1;
    const struct ss_gpio_config irq = {.mode = SS_GPIO_EDGE, .edge = SS_GPIO_RISING};
    uint8_t id;
    if (!i2c_register(BUS, ADDRESS, WHO_AM_I, 0, &id, 1) || id != 0x68 ||
        ss_gpio_claim(INT_PIN, &irq) != 1) {
        ss_i2c_close(BUS);
        return -1;
    }
    period_us = 1000000 / hz;
    /* Reset selects ±2 g, ±250 degrees/s and active-high interrupt pulses.
     * Wake on the internal clock and let the gyro start before selecting
     * its PLL. Filtering selects a 1 kHz base for the sample divider. */
    struct ss_gpio_tally start;
    if (!set(PWR_MGMT_1, RESET) || !ss_sleep_until(ss_counter_ticks()/24 + 100000) ||
        !set(PWR_MGMT_1, 0) || !ss_sleep_until(ss_counter_ticks()/24 + 60000) ||
        !set(PWR_MGMT_1, PLL_X) || !ss_sleep_until(ss_counter_ticks()/24 + 10000) ||
        !set(CONFIG, hz == 50 ? 4 : hz == 100 ? 3 : 2) ||
        !set(SMPLRT_DIV, 1000 / hz - 1) || ss_gpio_count(INT_PIN, &start) != 1 ||
        !set(INT_ENABLE, DATA_READY)) {
        mpu6050_close();
        return -1;
    }
    delivered = start.edges;
    return 1;
}

int mpu6050_read(struct mpu6050_sample *sample)
{
    if (!period_us || !sample) return -1;
    uint64_t deadline = ss_counter_ticks()/24 + 3 * period_us;
    uint64_t seen = delivered;
    for (;;) {
        uint32_t events = ss_pin_events();
        struct ss_gpio_tally edge, after;
        if (ss_gpio_count(INT_PIN, &edge) != 1) return -1;
        uint64_t now = ss_counter_ticks()/24;
        if (edge.last_ticks/24 > deadline) return -1;
        if (edge.edges == seen) {
            if (now >= deadline) return -1;
            ss_pin_wait(events, deadline - now);
            continue;
        }
        /* One burst reads status, acceleration, temperature and rotation.
         * A second pulse can race the status clear or data snapshot. Wait
         * for a fresh edge in that case and count both discarded samples. */
        uint8_t data[15];
        if (!i2c_register(BUS, ADDRESS, INT_STATUS, 0, data, sizeof data) ||
            ss_gpio_count(INT_PIN, &after) != 1) return -1;
        seen = after.edges;
        if (!(data[0] & DATA_READY) || seen != edge.edges ||
            ss_counter_ticks() - edge.last_ticks >= 24 * period_us) continue;
        sample->ticks = edge.last_ticks;
        sample->skipped = edge.edges - delivered - 1;
        for (unsigned i = 0; i < 3; ++i) {
            sample->accel[i] = (int16_t)(data[1 + 2*i] << 8 | data[2 + 2*i]);
            sample->gyro[i] = (int16_t)(data[9 + 2*i] << 8 | data[10 + 2*i]);
        }
        delivered = edge.edges;
        return 1;
    }
}
