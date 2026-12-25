/* One application task exchanges frames with the USB owner. Neither borrows
 * the other's storage across a call. Only the owner touches USB transfers. */
#include "sunstone_usb_service.h"
#include "owner-memory.h"
#include "../../drivers/usb/host/gs-usb.h"

enum phase { CLOSED, OPENING, ACTIVE, CLOSING, FAILED, RESET_FAILED };
/* Each USB address publishes a new identity on mount. The low bytes
 * identify the address and interface in the same atomic snapshot. */
static struct adapter {
    atomic_uint_fast64_t mounted, session;
    atomic_uint phase;
    unsigned next_echo;
    struct stream *stream;
} adapters[128];
struct tx_slot { struct ss_can_frame frame; uint64_t deadline_us; int result; };
struct stream {
    atomic_uint channels, read, written;
    struct ss_usb_can_config config;
    struct tx_slot *outgoing;
    atomic_uint posted, completed;
    unsigned submitted, collected;
    uint32_t rx_sequence;
    /* Either the producer or the reader claims a gap. Keep the write
     * position (low 32 bits), drop count (bits 32..62) and any controller
     * overrun (bit 63) together so a claim cannot split them. */
    atomic_uint_fast64_t overflow;
    struct ss_can_frame incoming[];
};

void os_can_attached(uint8_t address, int interface_number)
{
    static uint64_t generation;
    uint64_t id = 0;
    if (interface_number >= 0) {
        if (generation == (UINT64_MAX >> 16)) return;
        id = (++generation << 16) | (unsigned)interface_number << 8 | address;
    }
    atomic_store_explicit(&adapters[address].mounted, id, memory_order_release);
    os_usb_changed();
}

int ss_usb_can_next(uint64_t after, struct ss_usb_can_adapter *adapter)
{
    if (!adapter || !os_usb_allowed() || os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    uint64_t next = 0;
    for (unsigned i = 1; i < 128; ++i) {
        uint64_t id = atomic_load_explicit(&adapters[i].mounted, memory_order_relaxed);
        if (id > after && (!next || id < next)) next = id;
    }
    if (!next) return 0;
    *adapter = (struct ss_usb_can_adapter){next, (uint8_t)next, (uint8_t)(next >> 8)};
    return 1;
}

static struct adapter *lookup(uint64_t attachment)
{
    unsigned address = (uint8_t)attachment;
    if (!address || address >= 128 || adapters[address].session != attachment) return NULL;
    return &adapters[address];
}

static int current(struct adapter *a)
{
    uint64_t id = atomic_load(&a->session);
    return id && a->mounted == id;
}

int os_can_request(uint8_t address, struct ss_usb_can_config *out)
{
    struct adapter *a = &adapters[address];
    /* A detached stream can be closed and replaced between polls. Acquire
     * the matching session before reading its open or close request. */
    if (!current(a)) return 0;
    unsigned phase = atomic_load_explicit(&a->phase, memory_order_acquire);
    if (phase == CLOSING) return -1;
    if (phase != OPENING && phase != ACTIVE) return 0;
    if (out) *out = a->stream->config;
    return (uint8_t)a->stream->config.attachment;
}

void os_can_channels(uint8_t address, unsigned channels) { adapters[address].stream->channels = channels; }
unsigned ss_usb_can_channels(uint64_t attachment)
{
    struct adapter *a = lookup(attachment);
    return a && current(a) ? a->stream->channels : 0;
}

void os_can_state(uint8_t address, int state)
{
    struct adapter *a = &adapters[address];
    unsigned before = atomic_load_explicit(&a->phase, memory_order_acquire);
    unsigned after = state > 0 ? ACTIVE : !state ? CLOSED :
                     state == -2 ? RESET_FAILED : FAILED;
    /* Close may have been posted while START was completing. */
    if ((state > 0 && before != OPENING) || (!state && before != CLOSING) ||
        (state == -1 && before == CLOSING) ||
        before == RESET_FAILED || before == after) return;
    if (atomic_compare_exchange_strong(&a->phase, &before, after)) os_usb_changed();
}

static int valid_depth(unsigned n) { return n && !(n & (n - 1)); }

int ss_usb_can_open(const struct ss_usb_can_config *config)
{
    if (!config || !config->bus.bitrate || config->bus.listen_only > 1 ||
        config->channel > UINT8_MAX || !valid_depth(config->rx_frames) || !valid_depth(config->tx_frames) ||
        !os_usb_allowed() || os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    unsigned address = (uint8_t)config->attachment;
    if (!address || address >= 128 || adapters[address].mounted != config->attachment) return -1;
    struct adapter *a = &adapters[address];
    unsigned phase = atomic_load_explicit(&a->phase, memory_order_acquire);
    if (phase != CLOSED) {
        const struct ss_usb_can_config *c = &a->stream->config;
        if (config->attachment != c->attachment || config->channel != c->channel ||
            config->rx_frames != c->rx_frames || config->tx_frames != c->tx_frames ||
            config->bus.bitrate != c->bus.bitrate || config->bus.data_bitrate != c->bus.data_bitrate ||
            config->bus.listen_only != c->bus.listen_only) return -1;
        return phase == ACTIVE ? 1 : phase == OPENING ? 0 : -1;
    }
    /* The stream and both rings share one zeroed ledger allocation.
     * OPENING publishes the pointer. Only the owner can acknowledge CLOSED
     * or withdraw the attachment, after its last access to this stream. */
    uint64_t bytes = sizeof(struct stream) + (uint64_t)config->rx_frames * sizeof(struct ss_can_frame) +
                     (uint64_t)config->tx_frames * sizeof(struct tx_slot);
    void *memory;
    if (a->stream || os_memory_held_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE,
                                            &memory) != SS_MEMORY_OK) return -1;
    struct stream *can = memory;
    can->outgoing = (struct tx_slot *)(can->incoming + config->rx_frames);
    can->config = *config;
    can->posted = can->completed = can->collected = can->submitted = a->next_echo;
    a->stream = can;
    a->session = config->attachment;
    atomic_store_explicit(&a->phase, OPENING, memory_order_release);
    os_usb_wake();
    return 0;
}

static int retire(struct adapter *a, int halted)
{
    if (halted) {
        a->session = 0;
        return 1;
    }
    unsigned phase = atomic_load_explicit(&a->phase, memory_order_acquire);
    if (phase == CLOSED || !current(a)) return 1;
    if (phase != CLOSING && phase != RESET_FAILED)
        atomic_compare_exchange_strong(&a->phase, &phase, CLOSING);
    return 0;
}

int os_can_retire(int halted)
{
    int idle = 1;
    for (unsigned i = 1; i < 128; ++i)
        if (adapters[i].session) idle &= retire(&adapters[i], halted);
    return idle;
}

int ss_usb_can_close(uint64_t attachment)
{
    struct adapter *a = lookup(attachment);
    if (!a) return -1;
    unsigned phase = atomic_load_explicit(&a->phase, memory_order_acquire);
    if (phase == CLOSED || !current(a)) {
        /* Delayed echoes must not complete writes after a reopen. */
        a->next_echo = a->stream->posted;
        if (os_memory_held_release(a->stream) != SS_MEMORY_OK) return -1;
        a->stream = NULL;
        a->session = 0;
        atomic_store(&a->phase, CLOSED);
        return 1;
    }
    if (phase == RESET_FAILED || !os_usb_allowed() ||
        os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    if (phase != CLOSING) {
        retire(a, 0);
        os_usb_wake();
    }
    return 0;
}

static struct stream *active(uint64_t attachment)
{
    struct adapter *a = lookup(attachment);
    return a && atomic_load_explicit(&a->phase, memory_order_acquire) == ACTIVE &&
           current(a) && os_usb_allowed() && os_usb_service_no_device() != SS_USB_HOST_FAILED ? a->stream : NULL;
}

int ss_usb_can_write(uint64_t attachment, const struct ss_can_frame *frame, uint64_t deadline_us)
{
    struct stream *can = active(attachment);
    if (!can || can->config.bus.listen_only ||
        !ss_can_valid_tx(frame, can->config.bus.data_bitrate != 0)) return -1;
    if (deadline_us != UINT64_MAX && ss_counter_ticks() / 24 >= deadline_us) return SS_CAN_EXPIRED;
    unsigned w = atomic_load_explicit(&can->posted, memory_order_relaxed);
    if (w - can->collected == can->config.tx_frames) return 0;
    struct tx_slot *slot = &can->outgoing[w & (can->config.tx_frames - 1)];
    slot->frame = *frame;
    slot->deadline_us = deadline_us;
    slot->result = 0;
    atomic_store_explicit(&can->posted, w + 1, memory_order_release);
    os_usb_wake();
    return 1;
}

const struct ss_can_frame *os_can_take_tx(uint8_t address, uint32_t *echo)
{
    struct stream *can = adapters[address].stream;
    if (can->submitted == atomic_load_explicit(&can->posted, memory_order_acquire) ||
        atomic_load_explicit(&adapters[address].phase, memory_order_acquire) != ACTIVE) return NULL;
    /* Reserve the high bit so no echo uses the RX sentinel UINT32_MAX. */
    *echo = can->submitted++ & INT32_MAX;
    return &can->outgoing[*echo & (can->config.tx_frames - 1)].frame;
}

/* Called after encoding, with no OUT transfer in flight. A skipped echo
 * number still occupies its place in the ordered result queue. */
bool os_can_tx_expired(uint8_t address)
{
    struct stream *can = adapters[address].stream;
    struct tx_slot *slot = &can->outgoing[(can->submitted - 1) & (can->config.tx_frames - 1)];
    if (slot->deadline_us == UINT64_MAX || ss_counter_ticks() / 24 < slot->deadline_us) return false;
    slot->result = SS_CAN_EXPIRED;
    os_can_echo(address, UINT32_MAX, false);
    return true;
}

void os_can_echo(uint8_t address, uint32_t echo, bool tx_busy)
{
    struct stream *can = adapters[address].stream;
    unsigned first = atomic_load_explicit(&can->completed, memory_order_relaxed);
    unsigned mask = can->config.tx_frames - 1;
    if (echo <= INT32_MAX && ((echo - first) & INT32_MAX) < can->submitted - first) {
        struct tx_slot *slot = &can->outgoing[echo & mask];
        if (!slot->result) slot->result = 1;
    }
    /* Echoes can arrive out of order, even before the corresponding OUT
     * completion. Only the last submitted frame can still be on USB. */
    unsigned end = first;
    while (end != can->submitted - tx_busy && can->outgoing[end & mask].result) ++end;
    if (end != first) {
        atomic_store_explicit(&can->completed, end, memory_order_release);
        os_usb_changed();
    }
}

int ss_usb_can_write_result(uint64_t attachment)
{
    struct stream *can = active(attachment);
    if (!can || can->collected == can->posted) return -1;
    if (can->collected == atomic_load_explicit(&can->completed, memory_order_acquire)) return 0;
    return can->outgoing[can->collected++ & (can->config.tx_frames - 1)].result;
}

static void report_gap(struct ss_can_frame *frame, uint_fast64_t gap)
{
    frame->flags |= SS_CAN_OVERFLOW;
    frame->dropped = (gap >> 32) & INT32_MAX;
    frame->controller_overflow |= gap >> 63;
}

void os_can_received(uint8_t address, const struct ss_can_frame *frame)
{
    struct stream *can = adapters[address].stream;
    unsigned w = atomic_load_explicit(&can->written, memory_order_relaxed);
    uint_fast64_t gap = atomic_load_explicit(&can->overflow, memory_order_relaxed);
    if (w - atomic_load_explicit(&can->read, memory_order_acquire) == can->config.rx_frames) {
        /* Only the reader can race this update, by claiming the previous gap. */
        uint_fast64_t next;
        do {
            next = gap | w;
            if (((gap >> 32) & INT32_MAX) < INT32_MAX) next += UINT64_C(1) << 32;
            if (frame->flags & SS_CAN_OVERFLOW) next |= UINT64_C(1) << 63;
        } while (!atomic_compare_exchange_strong(&can->overflow, &gap, next));
        if (!gap) os_usb_changed();
        return;
    }
    struct ss_can_frame *slot = &can->incoming[w & (can->config.rx_frames - 1)];
    *slot = *frame;
    slot->source = SS_CAN_USB_RX;
    slot->controller_overflow = !!(frame->flags & SS_CAN_OVERFLOW);
    slot->dropped = 0;
    if (gap && (gap = atomic_exchange(&can->overflow, 0))) report_gap(slot, gap);
    slot->ticks = ss_counter_ticks();
    atomic_store_explicit(&can->written, w + 1, memory_order_release);
    os_usb_changed();
}

int ss_usb_can_read(uint64_t attachment, struct ss_can_frame *frame)
{
    struct stream *can = active(attachment);
    if (!frame || !can) return -1;
    unsigned r = atomic_load_explicit(&can->read, memory_order_relaxed);
    if (r == atomic_load_explicit(&can->written, memory_order_acquire)) {
        uint_fast64_t gap = atomic_load_explicit(&can->overflow, memory_order_acquire);
        uint64_t ticks;
        do {
            if (!gap || (uint32_t)gap != r) return 0;
            ticks = ss_counter_ticks();
        } while (!atomic_compare_exchange_strong(&can->overflow, &gap, 0));
        *frame = (struct ss_can_frame){.flags = SS_CAN_ERROR, .source = SS_CAN_USB_GAP, .ticks = ticks};
        report_gap(frame, gap);
    } else {
        *frame = can->incoming[r & (can->config.rx_frames - 1)];
        atomic_store_explicit(&can->read, r + 1, memory_order_release);
    }
    frame->sequence = can->rx_sequence++;
    return 1;
}
