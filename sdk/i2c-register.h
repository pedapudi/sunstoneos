#ifndef SUNSTONE_SDK_I2C_REGISTER_H
#define SUNSTONE_SDK_I2C_REGISTER_H

#include "sunstone_i2c.h"

/* Write one byte when length is zero. Otherwise read length bytes with
 * a repeated START. Both sensor drivers budget 5 ms per transaction.
 * Keep both messages live until the submitting task collects the result. */
static inline int i2c_register(unsigned bus, uint16_t address,
                               uint8_t reg, uint8_t value, uint8_t *data, unsigned length)
{
    uint8_t command[] = {reg, value};
    const struct ss_i2c_message messages[] = {
        {address, 0, command, length ? 1u : 2u},
        {address, SS_I2C_READ, data, length}
    };
    if (ss_i2c_submit(bus, messages, length ? 2 : 1, 5000) != 1) return 0;
    struct ss_i2c_result result;
    int status;
    while ((status = ss_i2c_result(bus, &result)) == 0) ss_i2c_wait(5000);
    return status == 1 && result.status == SS_I2C_OK;
}

#endif
