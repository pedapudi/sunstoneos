#ifndef SUNSTONE_A733_UART_BUS_H
#define SUNSTONE_A733_UART_BUS_H
/* Per-part data of the nine A733 UART controllers (UART0 to UART6 and S_UART0 to S_UART1; A733 User Manual V1.00 section
 * 18.10). All nine share the register map that drivers/uart/a733_uart.c drives; they differ in base address, FIFO depth,
 * interrupt, DMA request, gate and reset word and parent clock. That data is this table, so a service that owns a
 * controller carries no per-port code. Board routing (pins and header positions) is in the board description. */
#include <stddef.h>
#include <stdint.h>

#define A733_UART_PORT_COUNT 9u
enum a733_uart_parent { A733_UART_PARENT_APB_UART, A733_UART_PARENT_APBS1 };
struct a733_uart_port_data {
    const char *name;
    uint8_t port;                 /* UART0..6 are 0..6, S_UART0..1 are 7..8 */
    uintptr_t base;
    uintptr_t bgr;                /* gate and reset word */
    uint32_t gate, reset;         /* bit masks within bgr */
    uintptr_t parent_register;    /* APB_UART (CCU+0x538) or APBS1 (R_CCU+0x10) */
    enum a733_uart_parent parent;
    uint16_t intid;               /* GIC interrupt ID (SPI number plus 32) */
    uint16_t fifo_bytes;
    uint8_t dma_request;          /* DMA0 request line shared by RX and TX */
};
const struct a733_uart_port_data *a733_uart_port_data(unsigned port);
#endif
