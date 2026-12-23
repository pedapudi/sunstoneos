/* Host model of the serial-loopback run: the application (apps/serial-loopback/main.c), the stream engine
 * (drivers/uart/a733_uart_stream.c) and the UART driver (drivers/uart/a733_uart.c) run unmodified against a model of the
 * DesignWare UART in its internal loop and a fake serial class that stands in for apps/os/serial.c (the owner task latency,
 * the interrupt entry latency, the counter). Time is the 24 MHz system counter; every register access costs ACCESS_TICKS.
 *
 * The UART model has what the run measures: a TX FIFO and a one-character shifter that sends a frame of 160 * divisor ticks (177 at divisor 1),
 * the loop that delivers each character to the RX FIFO (overrun when it is full), the receive trigger (half full with FCR 0x80),
 * the character timeout (four character times after the last arrival or read, cleared by reading RBR), the TX-empty
 * interrupt (the FIFO empty, cleared by reading IIR or writing THR), HALT.HTX and the level registers TFL and RFL.
 *
 * Usage: serial-loopback-model OUTPUT.bin [mutant]   where mutant is one of: none, trigger-one (the old 64-byte-port FCR),
 * fifo16 (a 16-byte FIFO), no-timeout (the receive timeout never fires), missed-wake (the reader sleeps to its deadline). */
#include "sunstone_app.h"
#include "task.h"
void serial_loopback_main(void);
#include "sunstone_serial.h"
#include "a733_uart.h"
#include "a733_uart_stream.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ACCESS_TICKS 6u          /* 0.25 us for one register access */
#define IRQ_LATENCY 72u          /* 3 us from the line rising to the handler */
#define OWNER_LATENCY 480u       /* 20 us from a call to the owner task acting on it */
#define OPEN_TICKS 12000u        /* 0.5 ms to bring a port up */

static uint64_t now;
static const char *mutant = "none";

/* --- the UART ------------------------------------------------------------------------------------------------------- */
struct hw {
    unsigned fifo, trigger;
    uint32_t div, ier, lcr, mcr, halt, lsr_err, dll, dlh;
    uint8_t tx[256], rx[256];
    unsigned txn, rxn;
    unsigned over;   /* RFL counts a byte that did not fit, as on the board; here until the next read of the FIFO */
    int shifting, thre_pending, timeout_flag, enabled;
    uint8_t shift;
    uint64_t shift_done, last_activity;
    uint64_t irq_due;
    int in_handler, in_owner;   /* the owner's driver calls run in a critical section: no handler then */
    struct a733_uart_stream *stream;
};
static struct hw hw;
static unsigned event_seq;
static unsigned owner_pending;      /* 0 none, 1 write start, 2 control */
static uint64_t owner_due;

static uint64_t frame(void) { return hw.div > 1 ? 160u * hw.div : 177u; }
static int halted(void) { return hw.halt & 1u; }
static unsigned cause(void)
{
    if ((hw.ier & 4u) && hw.lsr_err) return 6;
    if ((hw.ier & 1u) && hw.rxn >= hw.trigger) return 4;
    if ((hw.ier & 1u) && hw.timeout_flag && hw.rxn) return 12;
    if ((hw.ier & 2u) && hw.thre_pending) return 2;
    return 1;
}
static void start_transmit(void)
{
    if (hw.shifting || !hw.txn || halted()) return;
    hw.shift = hw.tx[0];
    memmove(hw.tx, hw.tx + 1, --hw.txn);
    hw.shifting = 1;
    hw.shift_done = now + frame();
    if (!hw.txn) hw.thre_pending = 1;
}
static uint64_t timeout_at(void) { return hw.last_activity + 4u * frame(); }
static void deliver(void)
{
    hw.shifting = 0;
    if (hw.mcr & 0x10u) {
        if (hw.rxn < hw.fifo) hw.rx[hw.rxn++] = hw.shift; else { hw.lsr_err |= 2u; hw.over = 1; }
        hw.last_activity = now;
        hw.timeout_flag = 0;
    }
    start_transmit();
}
static void dispatch(void);
static void settle_line(void)
{
    if (!hw.irq_due && !hw.in_handler && !hw.in_owner && hw.enabled && cause() != 1) hw.irq_due = now + IRQ_LATENCY;
}
/* Run the hardware and the owner to time to, dispatching the interrupt handler when its line is up. */
static void owner_run(void);
static void advance(uint64_t to)
{
    for (;;) {
        uint64_t next = to;
        if (hw.shifting && hw.shift_done < next) next = hw.shift_done;
        if (!hw.timeout_flag && hw.rxn && strcmp(mutant, "no-timeout") && timeout_at() < next) next = timeout_at();
        if (hw.irq_due && !hw.in_handler && !hw.in_owner && hw.irq_due < next) next = hw.irq_due;
        if (owner_pending && !hw.in_handler && !hw.in_owner && owner_due < next) next = owner_due;
        if (next < now) next = now;
        now = next;
        int acted = 0;
        if (hw.shifting && hw.shift_done <= now) { deliver(); acted = 1; }
        if (!hw.timeout_flag && hw.rxn && strcmp(mutant, "no-timeout") && timeout_at() <= now) { hw.timeout_flag = 1; acted = 1; }
        if (owner_pending && !hw.in_handler && !hw.in_owner && owner_due <= now) { owner_run(); acted = 1; }
        if (hw.irq_due && !hw.in_handler && !hw.in_owner && hw.irq_due <= now) { hw.irq_due = 0; if (cause() != 1) dispatch(); acted = 1; }
        settle_line();
        if (!acted && now >= to) return;
    }
}
static void tick(unsigned n) { advance(now + n); }

static uint32_t reg_read(uint32_t o)
{
    tick(ACCESS_TICKS);
    uint32_t v = 0;
    switch (o) {
    case 0x00: /* RBR */
        if (hw.lcr & 0x80u) return hw.dll;
        if (hw.rxn) { v = hw.rx[0]; memmove(hw.rx, hw.rx + 1, --hw.rxn); }
        hw.over = 0; hw.timeout_flag = 0; hw.last_activity = now;
        break;
    case 0x04: v = (hw.lcr & 0x80u) ? hw.dlh : hw.ier; break;
    case 0x08: { unsigned c = cause(); v = 0xc0u | (c == 1 ? 1u : c);
                 if (c == 2) hw.thre_pending = 0; break; }
    case 0x0c: v = hw.lcr; break;
    case 0x10: v = hw.mcr; break;
    case 0x14: v = (hw.rxn ? 1u : 0u) | hw.lsr_err | (hw.txn ? 0u : 0x20u) | (!hw.txn && !hw.shifting ? 0x40u : 0u);
               hw.lsr_err = 0; break;
    case 0x18: v = 0; break;
    case 0x7c: v = ((hw.shifting || hw.txn) ? 1u : 0u) | (hw.txn < hw.fifo ? 2u : 0u) | (!hw.txn ? 4u : 0u) |
                   (hw.rxn ? 8u : 0u) | (hw.rxn == hw.fifo ? 16u : 0u); break;
    case 0x80: v = hw.txn; break;
    case 0x84: v = hw.rxn + hw.over; break;
    case 0xa4: v = hw.halt; break;
    default: assert(!"unmodeled register read");
    }
    settle_line();
    return v;
}
static void reg_write(uint32_t o, uint32_t v)
{
    tick(ACCESS_TICKS);
    switch (o) {
    case 0x00:
        if (hw.lcr & 0x80u) { hw.dll = v & 255u; break; }
        if (hw.txn < hw.fifo) hw.tx[hw.txn++] = (uint8_t)v;
        hw.thre_pending = 0;
        start_transmit();
        break;
    case 0x04:
        if (hw.lcr & 0x80u) { hw.dlh = v & 255u; break; }
        if ((v & 2u) && !(hw.ier & 2u) && !hw.txn) hw.thre_pending = 1;
        hw.ier = v & 15u;
        break;
    case 0x08:
        hw.trigger = (v & 0xc0u) == 0x80u ? hw.fifo / 2u : 1u;
        if (!strcmp(mutant, "trigger-one")) hw.trigger = 1;
        if (v & 2u) { hw.rxn = 0; hw.timeout_flag = 0; }
        if (v & 4u) { hw.txn = 0; hw.thre_pending = 1; }
        break;
    case 0x0c: hw.lcr = v; break;
    case 0x10: hw.mcr = v & 0xffu; break;
    case 0xa4:
        hw.halt = v & 3u;   /* the update bit clears itself at once */
        hw.div = hw.dll | (hw.dlh << 8);
        start_transmit();
        break;
    default: assert(!"unmodeled register write");
    }
    settle_line();
}

/* --- the driver's view ---------------------------------------------------------------------------------------------- */
static int model_read(void *c, uintptr_t a, uint32_t *v) { (void)c; *v = reg_read((uint32_t)(a & 0xfffu)); return 1; }
static int model_write(void *c, uintptr_t a, uint32_t v) { (void)c; reg_write((uint32_t)(a & 0xfffu), v); return 1; }
static int model_now(void *c, uint64_t *t) { (void)c; *t = now / 24u; return 1; }
static const struct a733_uart_ops ops = {model_read, model_write, model_now};

/* --- the fake class ------------------------------------------------------------------------------------------------- */
#define PORTS 9
static struct {
    struct a733_uart uart;
    struct a733_uart_stream stream;
    uint8_t rx[1024], scratch[512];
    struct ss_serial_event trace[64];
    int open, mode_loop;
    struct ss_serial_format format;
    const uint8_t *tx_data; uint32_t tx_length, tx_timeout_us; uint64_t tx_deadline;
    unsigned control_state; unsigned control_op, control_arg; int control_status; struct ss_serial_state control_out;
    struct ss_serial_tx_result done; int tx_state;
} port[PORTS];
static unsigned current;
static const unsigned fifo_of[PORTS] = {64, 256, 256, 256, 256, 256, 256, 64, 64};
static unsigned fifo_for(unsigned p) { return !strcmp(mutant, "fifo16") ? 16u : fifo_of[p]; }

/* The early wake: once for each receive-data or timeout interrupt, before the drain has put a byte in the ring, with the trace entry
 * already published (ticks and cause). */
static unsigned early_calls, early_head_entry, early_events_entry;
static uint64_t early_ticks_entry;
static void early_wake(void *context)
{
    struct a733_uart_stream *s = context;
    ++early_calls;
    assert(atomic_load(&s->rx_head) == early_head_entry);
    if (early_events_entry >= s->trace_events) return;   /* the trace is full: no entry to publish */
    assert(atomic_load(&s->events) == early_events_entry + 1u && s->early_index == early_events_entry);
    assert(s->trace[s->early_index].ticks == early_ticks_entry && (s->trace[s->early_index].cause == 4 || s->trace[s->early_index].cause == 12));
}
static void dispatch(void)
{
    hw.in_handler = 1;
    const unsigned before = early_calls, rx_causes = hw.stream->cause[4] + hw.stream->cause[12];
    early_ticks_entry = now;
    early_head_entry = atomic_load(&hw.stream->rx_head);
    early_events_entry = atomic_load(&hw.stream->events);
    int r = a733_uart_stream_irq(hw.stream, now);
    hw.in_handler = 0;
    assert(r >= 0);
    assert(early_calls - before == hw.stream->cause[4] + hw.stream->cause[12] - rx_causes);
    if (r > 0) ++event_seq;
    settle_line();
}
/* The owner's work for the port in use, run when its latency has passed. */
static unsigned want_write, want_control;
static void owner_work(void)
{
    typeof(port[0]) *p = &port[current];
    if (want_write) {
        want_write = 0;
        p->tx_deadline = now + (uint64_t)p->tx_timeout_us * 24u;
        int s = a733_uart_stream_write(&p->stream, p->tx_data, p->tx_length, now);
        assert(s == A733_UART_READY);
        p->tx_state = A733_STREAM_TX_SENDING;
        atomic_store(&p->stream.tx_state, A733_STREAM_TX_SENDING);
    }
    if (want_control) {
        want_control = 0;
        struct ss_serial_state st = {0};
        int s = A733_UART_READY;
        const uint64_t dl = now / 24u + 20000u;
        switch (p->control_op) {
        case SS_SERIAL_RX_IRQ: s = a733_uart_rx_irq(&p->uart, p->control_arg, dl); break;
        case SS_SERIAL_HOLD_TX: s = a733_uart_hold_tx(&p->uart, p->control_arg, dl); break;
        case SS_SERIAL_FLUSH: s = a733_uart_flush(&p->uart, dl); a733_uart_stream_discard(&p->stream); break;
        case SS_SERIAL_SAMPLE: {
            unsigned tx = 0, rx = 0;
            s = a733_uart_levels(&p->uart, dl, &tx, &rx) == 1 ? A733_UART_READY : -1;
            if (s == A733_UART_READY) s = a733_uart_line_status(&p->uart, dl, &st.lsr);
            st.tx_level = tx; st.rx_level = rx;
            st.usr = reg_read(0x7c); st.lcr = reg_read(0x0c); st.mcr = reg_read(0x10); st.ier = reg_read(0x04);
            st.halt = reg_read(0xa4); st.line_errors = p->uart.errors;
            break; }
        case SS_SERIAL_TRACE_CLEAR: a733_uart_stream_trace_clear(&p->stream); break;
        default: s = -1;
        }
        p->control_status = s == A733_UART_READY ? 1 : -1;
        p->control_out = st;
        p->control_state = 2;
    }
    ++event_seq;
}
static void owner_run(void) { owner_pending = 0; hw.in_owner = 1; owner_work(); hw.in_owner = 0; settle_line(); }

uint64_t ss_counter_ticks(void) { return now; }
void ss_progress(void) {}
int ss_clock_ready(void) { return 1; }
int ss_throttled(void) { return 0; }
void ss_usb_wait(uint32_t us) { (void)us; }
static const char *output_path;
_Noreturn void ss_finish(const void *data, size_t size)
{
    FILE *f = fopen(output_path, "wb");
    assert(f && fwrite(data, 1, size, f) == size);
    fclose(f);
    exit(0);
}
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity) { (void)priority; (void)stack_bytes; (void)affinity; return 0; }
int ss_progress_window(uint64_t window_us) { (void)window_us; return 0; }
_Noreturn void ss_fail(uint32_t d) { fprintf(stderr, "ss_fail %#x\n", d); exit(2); }

/* The lower-priority writer runs once the reader blocks on the same core. */
static void (*writer)(void *);
void *ss_task_create_static_affinity_set(void (*entry)(void *), const char *name, uint32_t words, void *arg,
                                        unsigned long priority, void *stack, void *tcb, unsigned long affinity)
{
    assert(!writer && name && words && !arg && priority == 1 && stack && affinity == SS_CORE(2));
    writer = entry;
    return tcb;
}
void vTaskSuspend(TaskHandle_t task) { assert(!task); }

uint32_t ss_serial_events(void) { return event_seq; }
void ss_serial_wait(uint32_t seen, uint32_t wait_us)
{
    const uint64_t until = now + (uint64_t)(wait_us ? wait_us : 1u) * 24u;
    if (writer && event_seq == seen) {
        writer(NULL);
        writer = NULL;
        if (!strcmp(mutant, "missed-wake")) advance(until);
    }
    while (event_seq == seen && now < until) {
        uint64_t step = until;
        advance(step < now + 24u ? step : now + 24u);   /* the wait ends at the first event, tested every microsecond */
    }
}
int ss_serial_open(unsigned n, const struct ss_serial_format *f)
{
    typeof(port[0]) *p = &port[n];
    if (p->open) return 1;
    /* The model's ring and trace are the sizes the application asks for at open. */
    assert(f->rx_bytes == sizeof(p->rx) && f->trace == sizeof(p->trace) / sizeof(p->trace[0]));
    current = n;
    memset(&hw, 0, sizeof(hw));
    hw.fifo = fifo_for(n);
    advance(now + OPEN_TICKS);
    memset(p, 0, sizeof(*p));
    struct a733_uart_format wire = {n, f->data_bits, f->stop_half_bits, f->parity, 0, 24000000u, f->baud, 5000u};
    int s = a733_uart_begin(&p->uart, &ops, p, &wire, now / 24u + 20000u);
    assert(s == A733_UART_CONFIGURING);
    while (p->uart.state == A733_UART_CONFIGURING) { advance(now + 480u); s = a733_uart_poll(&p->uart); }
    assert(p->uart.state == A733_UART_READY);
    p->uart.plan.fifo_bytes = hw.fifo;   /* the planner knows the part; the mutant changes the model's */
    s = a733_uart_mode(&p->uart, A733_UART_MODE_LOOPBACK, now / 24u + 20000u);
    assert(s == A733_UART_READY && p->uart.mode == A733_UART_MODE_LOOPBACK);
    a733_uart_stream_init(&p->stream, &p->uart, p->rx, sizeof(p->rx), (struct a733_uart_byte *)p->scratch, p->trace, 64);
    p->stream.early = early_wake; p->stream.early_context = &p->stream;
    hw.stream = &p->stream;
    hw.enabled = 1;
    p->open = 1; p->format = *f; p->mode_loop = 1;
    settle_line();
    ++event_seq;
    return 1;
}
int ss_serial_write(unsigned n, const void *data, uint32_t length, uint32_t timeout_us)
{
    typeof(port[0]) *p = &port[n];
    if (!p->open || !length || !timeout_us) return -1;
    if (p->tx_state != A733_STREAM_TX_FREE) return 0;
    p->tx_data = data; p->tx_length = length; p->tx_timeout_us = timeout_us;
    p->tx_state = A733_STREAM_TX_SUBMITTED;
    want_write = 1; owner_pending = 1; owner_due = now + OWNER_LATENCY;
    return 1;
}
int ss_serial_write_result(unsigned n, struct ss_serial_tx_result *out)
{
    typeof(port[0]) *p = &port[n];
    unsigned t = atomic_load(&p->stream.tx_state);
    if (p->tx_state == A733_STREAM_TX_SUBMITTED) return 0;
    if (t == A733_STREAM_TX_DONE) { *out = p->stream.tx_result; atomic_store(&p->stream.tx_state, A733_STREAM_TX_FREE); p->tx_state = A733_STREAM_TX_FREE; return 1; }
    if (p->tx_state == A733_STREAM_TX_FREE) return -1;
    if (now >= p->tx_deadline && p->tx_deadline) {
        a733_uart_tx_irq(&p->uart, 0, now / 24u + 20000u);
        a733_uart_stream_write_end(&p->stream, SS_SERIAL_TX_TIMEOUT);
        *out = p->stream.tx_result; atomic_store(&p->stream.tx_state, A733_STREAM_TX_FREE); p->tx_state = A733_STREAM_TX_FREE;
        return 1;
    }
    return 0;
}
int ss_serial_read(unsigned n, void *buffer, uint32_t capacity) { return (int)a733_uart_stream_read(&port[n].stream, buffer, capacity); }
int ss_serial_event(unsigned n, uint32_t index, struct ss_serial_event *e)
{
    if (index >= atomic_load(&port[n].stream.events)) return 0;
    *e = port[n].stream.trace[index];
    return 1;
}
int ss_serial_info(unsigned n, struct ss_serial_info *info)
{
    typeof(port[0]) *p = &port[n];
    *info = (struct ss_serial_info){.port = n, .mode = p->format.mode, .baud_request = p->format.baud,
        .baud_actual = p->uart.plan.actual_baud, .divisor = p->uart.plan.divisor, .fifo_bytes = fifo_for(n),
        .plan_fcr = p->uart.plan.fcr, .plan_lcr = p->uart.plan.lcr, .plan_mcr = p->uart.plan.mcr,
        .interrupts = p->stream.interrupts, .spurious = p->stream.spurious, .line_errors = p->uart.errors,
        .rx_dropped = p->stream.rx_dropped, .events = atomic_load(&p->stream.events),
        .events_dropped = atomic_load(&p->stream.events_dropped)};
    memcpy(info->cause, p->stream.cause, sizeof(info->cause));
    return 1;
}
int ss_serial_control(unsigned n, unsigned op, uint32_t arg, struct ss_serial_state *state)
{
    typeof(port[0]) *p = &port[n];
    if (!p->open) return -1;
    if (p->control_state == 2) {
        p->control_state = 0;
        if (state) *state = p->control_out;
        return p->control_status;
    }
    if (p->control_state == 1) return 0;
    p->control_op = op; p->control_arg = arg; p->control_state = 1;
    want_control = 1; owner_pending = 1; owner_due = now + OWNER_LATENCY;
    return 0;
}
int ss_serial_close(unsigned n)
{
    typeof(port[0]) *p = &port[n];
    p->open = 0;
    hw.enabled = 0;
    advance(now + OPEN_TICKS);
    return 1;
}

int main(int argc, char **argv)
{
    assert(argc >= 2);
    output_path = argv[1];
    if (argc > 2) mutant = argv[2];
    serial_loopback_main();
    return 0;
}
