#include "a733_uart_bus.h"
#include "a733_uart.h"

/* Main controllers: base 0x02500000 + 0x1000 n, SPI 4 + n so INTID 34 + n, gate bit 0 and reset bit 16 of CCU+0xe00 + 4n,
 * parent APB_UART (CCU+0x538); 256-byte FIFOs except UART0's 64. S_UART0 and S_UART1: base 0x07080000 and 0x07081000, SPI
 * 201 and 202 so INTID 233 and 234, gate bits 0 and 1 and reset bits 16 and 17 of R_CCU+0x18c, parent APBS1 (R_CCU+0x10);
 * 64-byte FIFOs. The board device tree and the pinned vendor driver agree (docs/uart.md). */
#define MAIN(n, fifo) {"UART" #n, n, 0x02500000u + 0x1000u * n, 0x02002e00u + 4u * n, 1u, 1u << 16, 0x02002538u, \
                       A733_UART_PARENT_APB_UART, 34 + n, fifo, 14 + n}
#define SUPPLY(n) {"S_UART" #n, 7 + n, 0x07080000u + 0x1000u * n, 0x0701018cu, 1u << n, 1u << (16 + n), 0x07010010u, \
                   A733_UART_PARENT_APBS1, 233 + n, 64, 50 + n}
static const struct a733_uart_port_data ports[A733_UART_PORT_COUNT] = {
    MAIN(0, 64), MAIN(1, 256), MAIN(2, 256), MAIN(3, 256), MAIN(4, 256), MAIN(5, 256), MAIN(6, 256),
    SUPPLY(0), SUPPLY(1)
};
const struct a733_uart_port_data *a733_uart_port_data(unsigned port)
{ return port < A733_UART_PORT_COUNT ? &ports[port] : NULL; }
