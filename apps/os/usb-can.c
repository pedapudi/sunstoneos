/* One application task exchanges frames with the USB owner. Neither borrows
 * the other's storage across a call. Only the owner touches USB transfers. */
#include "sunstone_usb_service.h"
#include "owner-memory.h"
#include "../../drivers/usb/host/gs-usb.h"

enum phase { CLOSED, OPENING, ACTIVE, CLOSING, FAILED, RESET_FAILED };
/* Each USB address publishes a new identity on mount. The low bytes
 * identify the address and interface in the same atomic snapshot. */
static atomic_uint_fast64_t adapters[128];
struct tx_slot { struct ss_can_frame frame; bool echoed; };
static struct {
    atomic_uint_fast64_t session;
    atomic_uint phase, channels, read, written;
    struct ss_usb_can_config config;
    struct ss_can_frame *incoming;
    struct tx_slot *outgoing;
    atomic_uint posted, completed;
    unsigned submitted, collected;
    uint32_t rx_sequence;
    /* Either the producer or the reader claims a gap. Keep the write
     * position (low 32 bits), drop count (bits 32..62) and any controller
     * overrun (bit 63) together so a claim cannot split them. */
    atomic_uint_fast64_t overflow;
} can;

void os_can_attached(uint8_t address, int interface_number)
{
    static uint64_t generation;
    uint64_t id = 0;
    if (interface_number >= 0) {
        if (generation == (UINT64_MAX >> 16)) return;
        id = (++generation << 16) | (unsigned)interface_number << 8 | address;
    }
    atomic_store_explicit(&adapters[address], id, memory_order_release);
    os_usb_changed();
}

int ss_usb_can_next(uint64_t after, struct ss_usb_can_adapter *adapter)
{
    if (!adapter || !os_usb_allowed() || os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    uint64_t next = 0;
    for (unsigned i = 1; i < 128; ++i) {
        uint64_t id = atomic_load_explicit(&adapters[i], memory_order_relaxed);
        if (id > after && (!next || id < next)) next = id;
    }
    if (!next) return 0;
    *adapter = (struct ss_usb_can_adapter){next, (uint8_t)next, (uint8_t)(next >> 8)};
    return 1;
}

static int current(void)
{
    uint64_t id = atomic_load(&can.session);
    unsigned address = (uint8_t)id;
    return address && address < 128 && atomic_load(&adapters[address]) == id;
}

int os_can_request(struct ss_usb_can_config *out)
{
    /* A detached stream can be closed and replaced between polls. Acquire
     * the matching session before reading its open or close request. */
    if (!current()) return 0;
    unsigned phase = atomic_load_explicit(&can.phase, memory_order_acquire);
    if (phase == CLOSING) return -1;
    if (phase != OPENING && phase != ACTIVE) return 0;
    if (out) *out = can.config;
    return (uint8_t)can.config.attachment;
}

void os_can_channels(unsigned channels) { can.channels = channels; }
unsigned ss_usb_can_channels(void) { return current() ? can.channels : 0; }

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

static int valid_depth(unsigned n) { return n && !(n & (n - 1)); }

int ss_usb_can_open(const struct ss_usb_can_config *config)
{
    if (!config || !config->bus.bitrate || config->bus.listen_only > 1 ||
        config->channel > UINT8_MAX || !valid_depth(config->rx_frames) || !valid_depth(config->tx_frames) ||
        !os_usb_allowed() || os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    unsigned address = (uint8_t)config->attachment;
    if (!address || address >= 128 || adapters[address] != config->attachment) return -1;
    unsigned phase = atomic_load_explicit(&can.phase, memory_order_acquire);
    if (phase != CLOSED) {
        const struct ss_usb_can_config *c = &can.config;
        if (config->attachment != c->attachment || config->channel != c->channel ||
            config->rx_frames != c->rx_frames || config->tx_frames != c->tx_frames ||
            config->bus.bitrate != c->bus.bitrate || config->bus.data_bitrate != c->bus.data_bitrate ||
            config->bus.listen_only != c->bus.listen_only) return -1;
        return phase == ACTIVE ? 1 : phase == OPENING ? 0 : -1;
    }
    uint64_t bytes = (uint64_t)config->rx_frames * sizeof(*can.incoming) +
                     (uint64_t)config->tx_frames * sizeof(*can.outgoing);
    void *memory;
    if (can.incoming || os_memory_held_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE,
                                               &memory) != SS_MEMORY_OK) return -1;
    can.incoming = memory;
    can.outgoing = (struct tx_slot *)(can.incoming + config->rx_frames);
    can.config = *config;
    can.channels = 0;
    can.read = can.written;
    can.rx_sequence = 0;
    /* Keep the sequence across sessions so delayed echoes cannot complete
     * a write posted after close. */
    can.collected = can.submitted = can.posted;
    can.completed = can.collected;
    can.session = config->attachment;
    atomic_store_explicit(&can.phase, OPENING, memory_order_release);
    os_usb_wake();
    return 0;
}

int os_can_retire(int halted)
{
    if (halted) {
        can.session = 0;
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
    if (phase == CLOSED || !current()) {
        if (can.incoming && os_memory_held_release(can.incoming) != SS_MEMORY_OK) return -1;
        can.incoming = NULL;
        can.outgoing = NULL;
        can.session = 0;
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
    if (!active() || can.config.bus.listen_only ||
        !ss_can_valid_tx(frame, can.config.bus.data_bitrate != 0)) return -1;
    unsigned w = atomic_load_explicit(&can.posted, memory_order_relaxed);
    if (w - can.collected == can.config.tx_frames) return 0;
    struct tx_slot *slot = &can.outgoing[w & (can.config.tx_frames - 1)];
    slot->frame = *frame;
    slot->echoed = false;
    atomic_store_explicit(&can.posted, w + 1, memory_order_release);
    os_usb_wake();
    return 1;
}

int os_can_take_tx(struct ss_can_frame *out, uint32_t *echo)
{
    if (can.submitted == atomic_load_explicit(&can.posted, memory_order_acquire) ||
        atomic_load_explicit(&can.phase, memory_order_acquire) != ACTIVE) return 0;
    *out = can.outgoing[can.submitted & (can.config.tx_frames - 1)].frame;
    /* Reserve the high bit so no echo uses the RX sentinel UINT32_MAX. */
    *echo = can.submitted++ & INT32_MAX;
    return 1;
}

void os_can_echo(uint32_t echo, bool tx_busy)
{
    unsigned first = atomic_load_explicit(&can.completed, memory_order_relaxed);
    unsigned mask = can.config.tx_frames - 1;
    if (echo <= INT32_MAX && ((echo - first) & INT32_MAX) < can.submitted - first)
        can.outgoing[echo & mask].echoed = true;
    /* Echoes can arrive out of order, even before the corresponding OUT
     * completion. Only the last submitted frame can still be on USB. */
    unsigned end = first;
    while (end != can.submitted - tx_busy && can.outgoing[end & mask].echoed) ++end;
    if (end != first) {
        atomic_store_explicit(&can.completed, end, memory_order_release);
        os_usb_changed();
    }
}

int ss_usb_can_write_result(void)
{
    if (!active() || can.collected == can.posted) return -1;
    if (can.collected == atomic_load_explicit(&can.completed, memory_order_acquire)) return 0;
    ++can.collected;
    return 1;
}

static void report_gap(struct ss_can_frame *frame, uint_fast64_t gap)
{
    frame->flags |= SS_CAN_OVERFLOW;
    frame->dropped = (gap >> 32) & INT32_MAX;
    frame->controller_overflow |= gap >> 63;
}

void os_can_received(const struct ss_can_frame *frame)
{
    unsigned w = atomic_load_explicit(&can.written, memory_order_relaxed);
    uint_fast64_t gap = atomic_load_explicit(&can.overflow, memory_order_relaxed);
    if (w - atomic_load_explicit(&can.read, memory_order_acquire) == can.config.rx_frames) {
        /* Only the reader can race this update, by claiming the previous gap. */
        uint_fast64_t next;
        do {
            next = gap | w;
            if (((gap >> 32) & INT32_MAX) < INT32_MAX) next += UINT64_C(1) << 32;
            if (frame->flags & SS_CAN_OVERFLOW) next |= UINT64_C(1) << 63;
        } while (!atomic_compare_exchange_strong(&can.overflow, &gap, next));
        if (!gap) os_usb_changed();
        return;
    }
    struct ss_can_frame *slot = &can.incoming[w & (can.config.rx_frames - 1)];
    *slot = *frame;
    slot->source = SS_CAN_USB_RX;
    slot->controller_overflow = !!(frame->flags & SS_CAN_OVERFLOW);
    slot->dropped = 0;
    if (gap && (gap = atomic_exchange(&can.overflow, 0))) report_gap(slot, gap);
    slot->ticks = ss_counter_ticks();
    atomic_store_explicit(&can.written, w + 1, memory_order_release);
    os_usb_changed();
}

int ss_usb_can_read(struct ss_can_frame *frame)
{
    if (!frame || !active()) return -1;
    unsigned r = atomic_load_explicit(&can.read, memory_order_relaxed);
    if (r == atomic_load_explicit(&can.written, memory_order_acquire)) {
        uint_fast64_t gap = atomic_load_explicit(&can.overflow, memory_order_acquire);
        uint64_t ticks;
        do {
            if (!gap || (uint32_t)gap != r) return 0;
            ticks = ss_counter_ticks();
        } while (!atomic_compare_exchange_strong(&can.overflow, &gap, 0));
        *frame = (struct ss_can_frame){.flags = SS_CAN_ERROR, .source = SS_CAN_USB_GAP, .ticks = ticks};
        report_gap(frame, gap);
    } else {
        *frame = can.incoming[r & (can.config.rx_frames - 1)];
        atomic_store_explicit(&can.read, r + 1, memory_order_release);
    }
    frame->sequence = can.rx_sequence++;
    return 1;
}
