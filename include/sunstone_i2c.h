#ifndef SUNSTONE_I2C_H
#define SUNSTONE_I2C_H
/* Header I2C class (docs/status/buses-rtc.md). An application opens a
 * controller by its number and the rate it wants (ss_i2c_open); it declares
 * nothing beforehand.
 *
 * The OS offers a controller when the board description routes it to the
 * header (TWI0 to TWI3 and
 * S_TWI2; the camera buses TWI9 and TWI11, the Type-C bus S_TWI1 and the PMIC
 * bus S_TWI0 are not header buses). A header pin that another device also uses goes to
 * whichever opens first: I2S capture holds PB8 while it is open, so TWI1's open is refused then, and the reverse). A controller is touched only between its
 * open and its close. Bus numbers are enum a733_i2c_bus_id in include/a733_i2c_bus.h:
 * 0 TWI0, 1 TWI1, 2 TWI2, 3 TWI3, 4 S_TWI2.
 *
 * Open, submit and close are calls of the owner task of the I2C service, which
 * serves every bus: each returns when the owner has run it, and calls of several
 * tasks queue in the order they arrive. An open or a close returns 1 or -1, never
 * 0. A submit returns 1 once the transfer has started, and never waits for it:
 * ss_i2c_result and ss_i2c_wait follow it. A transfer is a list of messages
 * ending with one STOP, with a repeated START between messages. The
 * controller interrupt completes it: the OS reads each received byte and
 * writes each sent byte in that interrupt, and wakes the application task at
 * the final one. The owner starts a transfer in the submit call; there is no
 * polling and no tick wait. If the transfer is still active when the owner
 * handles the deadline (timeout_us after START), it reports SS_I2C_TIMEOUT
 * and requests STOP unless the controller reports arbitration loss.
 *
 * The caller keeps the message list and its buffers unchanged and valid from
 * ss_i2c_submit until that task collects the result or close succeeds. Each
 * bus accepts one transfer at a time, including any uncollected result. If
 * the OS cannot prove that a bus was released, it retains the bus and refuses
 * further open, submit and close calls. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define SS_I2C_READ 1u
struct ss_i2c_message {
    uint16_t address;   /* seven-bit address, not shifted */
    uint16_t flags;     /* SS_I2C_READ or 0 */
    uint8_t *data;
    uint32_t length;    /* a write may be empty (an address probe); a read needs a byte */
};
enum ss_i2c_status {
    SS_I2C_OK = 1,
    SS_I2C_NACK_ADDRESS = 2,
    SS_I2C_NACK_DATA = 3,
    SS_I2C_ARBITRATION = 4,
    SS_I2C_BUS_ERROR = 5,
    SS_I2C_TIMEOUT = 6,
    SS_I2C_UNEXPECTED = 7
};
struct ss_i2c_result {
    int32_t status;             /* enum ss_i2c_status */
    uint32_t hardware_status;   /* the controller's last TWI_STAT code (0x20: address not acknowledged) */
    uint32_t messages;          /* index of the message in progress when the transfer ended */
    uint32_t reserved;
    uint64_t started_ticks;     /* system counter (24 MHz) when the OS requested START */
    uint64_t finished_ticks;    /* system counter in the interrupt that ended the transfer */
};
#define SS_I2C_LINES_UNSAMPLED 0xffffffffu
struct ss_i2c_info {
    uint32_t bus, rate_hz;      /* programmed SCL rate, at most the rate asked for */
    uint32_t input_hz;          /* the controller's parent clock */
    uint32_t clock_word;        /* TWI_CCR as programmed */
    uint32_t interrupts;        /* controller interrupts served */
    uint32_t spurious;          /* interrupts with no flag set, or a flag with no transfer */
    uint32_t strays;            /* interrupts that arrived while the bus was not live */
    uint32_t gic_intid;
    uint32_t idle_starts;       /* transfers that began with the previous STOP complete and both lines high */
    uint32_t busy_starts;       /* transfers that began before the bus read idle */
    uint32_t lines_open;        /* 1 SCL and SDA high, 0 one low, SS_I2C_LINES_UNSAMPLED: sampled once the bus is open */
    uint32_t lines_close;       /* the same, sampled by the owner before it closes the gate */
    uint32_t fault, fault_detail; /* the first failure of the bus, 0 for none */
};

/* Enable the controller at up to rate_hz, at most 400 kHz (fast mode). The OS
 * takes the clock lease and the pin lease, releases the controller from reset,
 * programs the rate and unmasks the interrupt. -1 if the bus is not offered,
 * the rate is above 400 kHz, or the controller or its pins are not in the
 * state the OS expects. On an open bus, only the same requested rate
 * returns 1. One close releases the bus. */
int ss_i2c_open(unsigned bus, uint32_t rate_hz);
/* Like open, but returns -1 for any open bus. Use this when a library will close the bus itself. */
int ss_i2c_claim(unsigned bus, uint32_t rate_hz);
/* Start a transfer: 1 started, 0 the bus still has a transfer or an uncollected
 * result, -1 refused (invalid list, closed bus, service stopping or bus busy
 * without a normal STOP). After timeout, lost arbitration, bus error or
 * unexpected status, the OS accepts a retry only once the controller is idle
 * and both lines are high. */
int ss_i2c_submit(unsigned bus, const struct ss_i2c_message *messages, uint32_t count, uint32_t timeout_us);
/* Collect the calling task's result once. Returns 1 with the result and frees
 * the slot, 0 while the task's transfer is active, or -1 if it owns no transfer. */
int ss_i2c_result(unsigned bus, struct ss_i2c_result *result);
/* Wait at most wait_us for a transfer submitted by this task to finish on any
 * bus. Returns immediately if the task has a result or no pending transfer.
 * Call the class operation again after waking. Wake-ups may coalesce. */
void ss_i2c_wait(uint32_t wait_us);
/* Counters and observations of the bus: valid at any time for a header bus, and the way to read why an open failed
 * (fault, fault_detail) and the line samples taken at open and at close. 1 filled, -1 not a header bus. */
int ss_i2c_info(unsigned bus, struct ss_i2c_info *info);
/* Release the controller: interrupt masked, bus idle, gate and reset closed, pins
 * and clock lease returned. Close aborts an active transfer with a timeout and
 * discards any uncollected result on success. 1 closed, -1 failed (the bus is retained).
 * The OS closes every open bus before it returns to the host; closing first is
 * how an application proves the release itself. */
int ss_i2c_close(unsigned bus);

#ifdef __cplusplus
}
#endif
#endif
