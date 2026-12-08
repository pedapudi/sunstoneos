/* Exercise the actual ring operations with unread bytes across UINT32_MAX. */
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include "../drivers/uart/a733_uart_stream.c"

int main(void)
{
    uint8_t storage[1024], out[1024];
    struct a733_uart_stream s = {0};
    for (unsigned size = 1; size <= sizeof(storage); size *= 2) {
        assert(a733_uart_stream_init(&s, NULL, storage, size, NULL, NULL, 0));
        atomic_store(&s.rx_head, UINT32_MAX - size / 2);
        atomic_store(&s.rx_tail, UINT32_MAX - size / 2);
        /* Several complete turns, each keeping unread bytes at the wrap. */
        for (unsigned turn = 0; turn < 4; ++turn) {
            for (unsigned i = 0; i < size; ++i) ring_put(&s, (uint8_t)(i + turn));
            ring_put(&s, 0xff);
            assert(s.rx_dropped == turn + 1);
            assert(a733_uart_stream_read(&s, out, size) == size);
            for (unsigned i = 0; i < size; ++i) assert(out[i] == (uint8_t)(i + turn));
            assert(a733_uart_stream_read(&s, out, size) == 0);
        }
    }
    for (unsigned size = 0; size <= 17; ++size) {
        if (size && !(size & (size - 1))) continue;
        assert(!a733_uart_stream_init(&s, NULL, storage, size, NULL, NULL, 0));
        assert(s.rx_bytes == sizeof(storage)); /* refusal leaves the stream intact */
    }
    /* The capacities ss_serial_open accepts (apps/os/serial.c): powers of two from 1 to 2^24. */
    for (unsigned shift = 0; shift <= 24; ++shift) assert(a733_uart_stream_rx_valid(1u << shift));
    assert(!a733_uart_stream_rx_valid(0) && !a733_uart_stream_rx_valid(1023) && !a733_uart_stream_rx_valid(1u << 25));
    assert(!a733_uart_stream_rx_valid((1u << 24) + 1));
    puts("PASS serial ring wrap, FIFO order, full/empty and invalid-capacity refusal");
}
