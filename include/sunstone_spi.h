#ifndef SUNSTONE_SPI_H
#define SUNSTONE_SPI_H
/* SPI controllers as the board routes them (include/sunstone_board.h, struct sunstone_spi_route): on the Orange Pi Zero
 * 3W, SPI3 on the 40-pin header (clock 23, MOSI 19, MISO 21, chip selects 24 and 26; board manual V1.0 section 3.16.3).
 * A port is the controller's number, 0 to 4 for SPI0 to SPI4.
 *
 * The OS owner of the controller (apps/os/spi.c) brings it up from reset at open, leases its pins and its clock, and runs
 * each transfer from the controller's interrupt: the handler refills the transmit FIFO and drains the receive FIFO,
 * and the calling task sleeps until the transfer ends. Each call blocks its task until the OS has done it and returns 1
 * done, -1 refused or failed, or SS_SPI_EXPIRED for a missed start deadline. A pin that another class also routes
 * (I2C2 and I2C3 share PE1 to PE4, UART6 PE0 and PE1) goes to whichever opens first. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define SS_SPI_LSB_FIRST 1u        /* bit order: least significant bit first */
#define SS_SPI_CS_ACTIVE_HIGH 2u   /* chip select asserted high */
struct ss_spi_config {
    uint32_t max_hz;     /* the fastest clock the peripheral accepts; the OS runs at the fastest 24 MHz / (M * N) not above it */
    uint8_t mode;        /* SPI mode 0 to 3: CPOL in bit 1, CPHA in bit 0 */
    uint8_t cs;          /* the chip select line of the route, 0 or 1 */
    uint16_t flags;      /* SS_SPI_LSB_FIRST, SS_SPI_CS_ACTIVE_HIGH */
    uint32_t setup_us;   /* the peripheral's minimum time from chip select to the first clock, and from the last clock */
    uint32_t hold_us;    /* to chip select release; 0 for none */
};
/* Open or reconfigure an unclaimed port. Invalid settings leave the current
 * port running. A hardware or pin lease failure during reconfiguration can
 * leave it closed. The supported rate range is 24194 Hz through 24 MHz. */
int ss_spi_open(unsigned port, const struct ss_spi_config *config);
/* Open only if free. Until the calling task closes the port, all opens
 * and claims fail and only that task can transfer or close. Close even
 * after a transfer timeout to release the claim. */
int ss_spi_claim(unsigned port, const struct ss_spi_config *config);
/* One transaction with chip select held throughout. With rx_bytes == tx_bytes and SS_SPI_DUPLEX, the bytes are
 * exchanged full duplex. Otherwise the tx bytes are sent first and then rx_bytes are clocked in (either may be 0): a
 * command and its response. At most 0xffffff bytes in all. The buffers stay unchanged and valid until the call returns.
 * timeout_us bounds the transaction: at its end the OS resets the controller and the port must be opened again. */
#define SS_SPI_DUPLEX 1u
int ss_spi_transfer(unsigned port, const uint8_t *tx, uint32_t tx_bytes, uint8_t *rx, uint32_t rx_bytes,
    uint32_t flags, uint32_t timeout_us);
/* The owner checks start_before_us (ss_counter_ticks()/24, UINT64_MAX for
 * no expiry) at dispatch and after chip-select setup, before filling the
 * FIFO. SS_SPI_EXPIRED means no bytes were clocked. Chip select may have
 * pulsed. timeout_us still bounds the transaction once admitted. */
enum { SS_SPI_EXPIRED = -2 };
int ss_spi_transfer_until(unsigned port, const uint8_t *tx, uint32_t tx_bytes, uint8_t *rx, uint32_t rx_bytes,
    uint32_t flags, uint32_t timeout_us, uint64_t start_before_us);
struct ss_spi_info {
    uint32_t port, rate_hz, clock_word, interrupts, transfers, fault, fault_detail;
};
/* The programmed rate, counters and the port's first failure (0 none; enum in apps/os/spi.c). 1 filled. */
int ss_spi_info(unsigned port, struct ss_spi_info *info);
/* Disable the controller, hold it in reset and return its pins and clock. 1 closed. */
int ss_spi_close(unsigned port);

#ifdef __cplusplus
}
#endif
#endif
