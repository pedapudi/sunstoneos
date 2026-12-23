/* One application task exchanges frames with the USB owner. Neither borrows
 * the other's storage across a call. Only the owner touches USB transfers. */
#include "sunstone_usb_service.h"
#include "../../drivers/usb/host/gs-usb.h"

enum phase { CLOSED, OPENING, ACTIVE, CLOSING, FAILED, RESET_FAILED };
enum tx_state { FREE, POSTED, SUBMITTED, SENT, REJECTED };
/* Sixteen frames cover about 1 ms of full classic frames at 1 Mbit/s.
 * Keep receiving when full so an echo cannot wait behind the reader. */
enum { RX_COUNT = 16 };
static struct {
    atomic_uint generation, session, phase, tx, read, written;
    struct ss_can_config config;
    struct ss_can_frame outgoing, incoming[RX_COUNT];
    /* A loss follows write position w. Store w + 1 in a wider type so
     * zero still means no loss when the unsigned counters wrap. */
    atomic_uint_fast64_t overflow;
} can;

void os_can_attached(int attached)
{
    /* Odd generations are live. Old requests cannot reach a replacement
     * even when the USB address and endpoint numbers are reused. */
    unsigned g = atomic_load_explicit(&can.generation, memory_order_relaxed);
    if ((g & 1u) == (unsigned)attached) return;
    can.overflow = 0;
    atomic_store_explicit(&can.generation, g + 1u, memory_order_release);
    os_usb_changed();
}

static int current(void)
{
    unsigned g = atomic_load_explicit(&can.generation, memory_order_acquire);
    return (g & 1u) && atomic_load_explicit(&can.session, memory_order_acquire) == g;
}

int os_can_request(struct ss_can_config *out)
{
    /* A new session publishes its configuration after closing the old
     * one. Read its phase only after acquiring the matching session. */
    if (!current()) return 0;
    unsigned phase = atomic_load_explicit(&can.phase, memory_order_acquire);
    if (phase == CLOSING) return -1;
    if (phase != OPENING && phase != ACTIVE) return 0;
    *out = can.config;
    return 1;
}

void os_can_state(int state)
{
    unsigned before = atomic_load_explicit(&can.phase, memory_order_acquire);
    unsigned after = state > 0 ? ACTIVE : !state ? CLOSED :
                     state == -2 ? RESET_FAILED : FAILED;
    if (state > 0) can.overflow = 0;
    /* Close may have been posted while START was completing. */
    if ((state > 0 && before != OPENING) || (!state && before != CLOSING) ||
        (state == -1 && before == CLOSING) ||
        before == RESET_FAILED || before == after) return;
    if (atomic_compare_exchange_strong(&can.phase, &before, after)) os_usb_changed();
}

int ss_usb_can_open(const struct ss_can_config *config)
{
    if (!config || !config->bitrate || config->listen_only > 1 || !os_usb_allowed() ||
        os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    unsigned phase = atomic_load_explicit(&can.phase, memory_order_acquire);
    if (phase != CLOSED) {
        if (!current() || config->bitrate != can.config.bitrate ||
            config->data_bitrate != can.config.data_bitrate ||
            config->listen_only != can.config.listen_only) return -1;
        return phase == ACTIVE ? 1 : phase == OPENING ? 0 : -1;
    }
    unsigned g = atomic_load_explicit(&can.generation, memory_order_acquire);
    if (!(g & 1u)) return 0;
    can.config = *config;
    atomic_store(&can.tx, FREE);
    atomic_store(&can.read, atomic_load(&can.written));
    atomic_store(&can.session, g);
    atomic_store_explicit(&can.phase, OPENING, memory_order_release);
    os_usb_wake();
    return 0;
}

int os_can_retire(int halted)
{
    if (halted) {
        os_can_attached(0);
        return 1;
    }
    unsigned phase = atomic_load_explicit(&can.phase, memory_order_acquire);
    if (phase == CLOSED || !current()) return 1;
    if (phase != CLOSING && phase != RESET_FAILED)
        atomic_compare_exchange_strong(&can.phase, &phase, CLOSING);
    return 0;
}

int ss_usb_can_close(void)
{
    unsigned phase = atomic_load_explicit(&can.phase, memory_order_acquire);
    if (phase == CLOSED) return 1;
    if (!current()) {
        atomic_store(&can.phase, CLOSED);
        return 1;
    }
    if (phase == RESET_FAILED || !os_usb_allowed() ||
        os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    if (phase != CLOSING) {
        os_can_retire(0);
        os_usb_wake();
    }
    return 0;
}

static int active(void)
{
    return atomic_load_explicit(&can.phase, memory_order_acquire) == ACTIVE &&
           current() && os_usb_allowed() && os_usb_service_no_device() != SS_USB_HOST_FAILED;
}

int ss_usb_can_write(const struct ss_can_frame *frame)
{
    if (!active() || can.config.listen_only || !ss_can_valid_tx(frame, can.config.data_bitrate != 0)) return -1;
    if (atomic_load_explicit(&can.tx, memory_order_acquire) != FREE) return 0;
    can.outgoing = *frame;
    atomic_store_explicit(&can.tx, POSTED, memory_order_release);
    os_usb_wake();
    return 1;
}

int os_can_take_tx(struct ss_can_frame *out)
{
    if (atomic_load_explicit(&can.tx, memory_order_acquire) != POSTED ||
        atomic_load_explicit(&can.phase, memory_order_acquire) != ACTIVE) return 0;
    *out = can.outgoing;
    atomic_store_explicit(&can.tx, SUBMITTED, memory_order_release);
    return 1;
}

void os_can_sent(int ok)
{
    atomic_store_explicit(&can.tx, ok ? SENT : REJECTED, memory_order_release);
    os_usb_changed();
}

int ss_usb_can_write_result(void)
{
    if (!active()) return -1;
    unsigned tx = atomic_load_explicit(&can.tx, memory_order_acquire);
    if (tx == POSTED || tx == SUBMITTED) return 0;
    atomic_store_explicit(&can.tx, FREE, memory_order_release);
    return tx == SENT ? 1 : -1;
}

void os_can_received(const struct ss_can_frame *frame)
{
    unsigned w = atomic_load_explicit(&can.written, memory_order_relaxed);
    if (w - atomic_load_explicit(&can.read, memory_order_acquire) == RX_COUNT) {
        if (!atomic_exchange_explicit(&can.overflow, (uint_fast64_t)w + 1, memory_order_release))
            os_usb_changed();
        return;
    }
    struct ss_can_frame *slot = &can.incoming[w % RX_COUNT];
    *slot = *frame;
    /* Either flag the next frame or let a reader report the gap once
     * the queue drains, even when the bus goes quiet. */
    if (atomic_load_explicit(&can.overflow, memory_order_relaxed) &&
        atomic_exchange_explicit(&can.overflow, 0, memory_order_relaxed))
        slot->flags |= SS_CAN_OVERFLOW;
    atomic_store_explicit(&can.written, w + 1, memory_order_release);
    os_usb_changed();
}

int ss_usb_can_read(struct ss_can_frame *frame)
{
    if (!frame || !active()) return -1;
    unsigned r = atomic_load_explicit(&can.read, memory_order_relaxed);
    if (r == atomic_load_explicit(&can.written, memory_order_acquire)) {
        uint_fast64_t gap = (uint_fast64_t)r + 1;
        if (!atomic_compare_exchange_strong(&can.overflow, &gap, 0)) return 0;
        *frame = (struct ss_can_frame){.flags = SS_CAN_ERROR | SS_CAN_OVERFLOW};
        return 1;
    }
    *frame = can.incoming[r % RX_COUNT];
    atomic_store_explicit(&can.read, r + 1, memory_order_release);
    return 1;
}
