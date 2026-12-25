#include "a733_uart_stream.h"
#include <string.h>

/* The receive cause is known: publish the trace entry and let the owner wake its reader before the drain starts. */
static void stream_cause(void *context, unsigned cause)
{
    struct a733_uart_stream *s = context;
    if (cause != 4 && cause != 12) return;
    const uint32_t kept = atomic_load_explicit(&s->events, memory_order_relaxed);
    if (kept < s->trace_events) {
        s->trace[kept] = (struct ss_serial_event){s->entry_ticks, 0, 0, 0, 0, (uint8_t)cause, 0, {0, 0}};
        s->early_index = kept;
        atomic_store_explicit(&s->events, kept + 1, memory_order_release);
    }
    if (s->early) s->early(s->early_context);
}
static void ring_put(struct a733_uart_stream *s, uint8_t byte)
{
    const uint32_t head = atomic_load_explicit(&s->rx_head, memory_order_relaxed);
    if (head - atomic_load_explicit(&s->rx_tail, memory_order_acquire) >= s->rx_bytes) { ++s->rx_dropped; return; }
    s->rx[head % s->rx_bytes] = byte;
    atomic_store_explicit(&s->rx_head, head + 1, memory_order_release);
}
static void stream_first_rx(void *context, uint8_t byte)
{
    struct a733_uart_stream *s = context;
    ring_put(s, byte);
    if (s->early) s->early(s->early_context);
}
int a733_uart_stream_init(struct a733_uart_stream *s, struct a733_uart *uart, uint8_t *rx, uint32_t rx_bytes,
                           struct a733_uart_byte *scratch, struct ss_serial_event *trace, uint32_t trace_events)
{
    if (!a733_uart_stream_rx_valid(rx_bytes)) return 0;
    *s = (struct a733_uart_stream){.uart = uart, .rx = rx, .rx_bytes = rx_bytes, .scratch = scratch,
                                   .trace = trace, .trace_events = trace_events, .early_index = A733_UART_STREAM_EARLY_NONE};
    if (uart) {
        uart->cause_hook = trace_events ? stream_cause : NULL;
        uart->first_rx = trace_events ? NULL : stream_first_rx;
        uart->hook_context = s;
    }
    return 1;
}
int a733_uart_stream_irq(struct a733_uart_stream *s, uint64_t ticks)
{
    struct a733_uart *u = s->uart;
    const uint64_t deadline = ticks / 24u + A733_UART_STREAM_ISR_US;
    const unsigned fifo = u->plan.fifo_bytes;
    unsigned tx_level = 0, rx_level = 0;
    struct a733_uart_result r;
    s->entry_ticks = ticks;
    s->early_index = A733_UART_STREAM_EARLY_NONE;
    if (a733_uart_levels(u, deadline, &tx_level, &rx_level) != 1) return -1;
    const unsigned mode = atomic_load_explicit(&s->tx_state, memory_order_acquire);
    const uint8_t *span = mode == A733_STREAM_TX_SENDING ? s->tx_data + s->tx_done : NULL;
    const size_t left = mode == A733_STREAM_TX_SENDING ? s->tx_length - s->tx_done : 0;
    int state = a733_uart_interrupt(u, s->scratch, fifo, span, left, fifo, deadline, &r);
    if (state != A733_UART_READY) return -1;
    if (r.cause == 1) { ++s->spurious; return 0; }
    ++s->interrupts; ++s->cause[r.cause & 15u];
    const unsigned first = u->first_rx && r.received;
    for (size_t i = first; i < r.received; ++i) ring_put(s, s->scratch[i].value);
    /* A write: the first handler that served it, the one that wrote its last byte, then the TX-empty interrupt. */
    if (mode == A733_STREAM_TX_SENDING || mode == A733_STREAM_TX_TAIL) {
        if (!s->tx_result.first_ticks) s->tx_result.first_ticks = ticks;
        if (mode == A733_STREAM_TX_SENDING) {
            s->tx_done += (uint32_t)r.transmitted;
            s->tx_result.accepted = s->tx_done;
            if (s->tx_done == s->tx_length) {
                s->tx_result.accepted_ticks = ticks;
                /* The driver disarmed THRE with the span consumed; arm it again for the interrupt that says the FIFO emptied. */
                state = a733_uart_tx_irq(u, 1, deadline);
                if (state != A733_UART_READY) return -1;
                atomic_store_explicit(&s->tx_state, A733_STREAM_TX_TAIL, memory_order_release);
            }
        } else if (r.cause == 2) {
            s->tx_result.empty_ticks = ticks;
            s->tx_result.status = SS_SERIAL_TX_OK;
            atomic_store_explicit(&s->tx_state, A733_STREAM_TX_DONE, memory_order_release);
        }
    }
    const struct ss_serial_event done = {ticks, (uint16_t)rx_level, (uint16_t)tx_level, (uint16_t)r.received,
                                         (uint16_t)r.transmitted, (uint8_t)r.cause, (uint8_t)(r.errors & 0xff), {0, 0}};
    if (s->early_index != A733_UART_STREAM_EARLY_NONE) s->trace[s->early_index] = done;   /* the entry the early call published */
    else {
        const uint32_t kept = atomic_load_explicit(&s->events, memory_order_relaxed);
        if (kept < s->trace_events) {
            s->trace[kept] = done;
            atomic_store_explicit(&s->events, kept + 1, memory_order_release);
        } else atomic_fetch_add_explicit(&s->events_dropped, 1, memory_order_relaxed);
    }
    /* A reader can empty the ring and register again during a long drain. */
    if (!s->trace_events && (r.cause == 4 || r.cause == 12) && !r.errors)
        return r.received > (s->early ? first : 0u);
    /* An untraced TX FIFO refill publishes no result. TX_TAIL still signals completion. */
    return mode != A733_STREAM_TX_SENDING || r.cause != 2 || r.received || r.errors || s->trace_events;
}
int a733_uart_stream_write(struct a733_uart_stream *s, const void *data, uint32_t length, uint64_t ticks)
{
    s->tx_data = data; s->tx_length = length; s->tx_done = 0;
    s->tx_result = (struct ss_serial_tx_result){0};
    s->tx_result.armed_ticks = ticks;
    atomic_store_explicit(&s->tx_state, A733_STREAM_TX_SENDING, memory_order_release);
    return a733_uart_tx_irq(s->uart, 1, ticks / 24u + A733_UART_STREAM_ISR_US);
}
int a733_uart_stream_write_end(struct a733_uart_stream *s, int32_t status)
{
    const unsigned mode = atomic_load_explicit(&s->tx_state, memory_order_relaxed);
    if (mode != A733_STREAM_TX_SENDING && mode != A733_STREAM_TX_TAIL) return 0;
    s->tx_result.status = status;
    s->tx_result.accepted = s->tx_done;
    atomic_store_explicit(&s->tx_state, A733_STREAM_TX_DONE, memory_order_release);
    return 1;
}
uint32_t a733_uart_stream_read(struct a733_uart_stream *s, void *buffer, uint32_t capacity)
{
    uint8_t *out = buffer;
    const uint32_t head = atomic_load_explicit(&s->rx_head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&s->rx_tail, memory_order_relaxed), count = 0;
    while (tail != head && count < capacity) out[count++] = s->rx[tail++ % s->rx_bytes];
    atomic_store_explicit(&s->rx_tail, tail, memory_order_release);
    return count;
}
void a733_uart_stream_discard(struct a733_uart_stream *s)
{
    atomic_store_explicit(&s->rx_tail, atomic_load_explicit(&s->rx_head, memory_order_acquire), memory_order_release);
}
void a733_uart_stream_trace_clear(struct a733_uart_stream *s)
{
    atomic_store_explicit(&s->events, 0, memory_order_release);
    atomic_store_explicit(&s->events_dropped, 0, memory_order_release);
}
