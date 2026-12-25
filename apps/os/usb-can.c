/* One application task exchanges frames with the USB owner. Neither borrows
 * the other's storage across a call. Only the owner touches USB transfers. */
#include "sunstone_usb_service.h"
#include "owner-memory.h"
#include "../../drivers/usb/host/gs-usb.h"

enum phase { CLOSED, OPENING, ACTIVE, CLOSING, FAILED, RESET_FAILED };
/* Each USB address publishes a new identity on mount. The low bytes
 * identify the address and interface in the same atomic snapshot. */
static struct adapter {
    atomic_uint_fast64_t mounted;
    atomic_uint channels;
    _Atomic(struct gs_channel *) pending;
    struct stream *streams; /* Application task only. */
} adapters[128];
static struct gs_channel detached;
static atomic_uint outstanding;
static atomic_bool retiring;
struct tx_slot { struct ss_can_frame frame; uint64_t deadline_us; int result; };
struct stream {
    struct gs_channel channel;
    struct stream *next;
    atomic_uint phase, read, written;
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
        adapters[address].channels = 0;
        adapters[address].pending = NULL;
    } else {
        struct gs_channel *c = atomic_exchange(&adapters[address].pending, &detached);
        while (c) {
            struct gs_channel *next = c->next;
            os_can_state(c, 0);
            c = next;
        }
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

static struct stream **lookup(uint64_t attachment, unsigned channel)
{
    unsigned address = (uint8_t)attachment;
    if (!address || address >= 128) return NULL;
    struct stream **at = &adapters[address].streams;
    while (*at && ((*at)->channel.config.attachment != attachment ||
                   (*at)->channel.config.channel != channel)) at = &(*at)->next;
    return at;
}

struct gs_channel *os_can_pending(uint8_t address)
{
    struct adapter *a = &adapters[address];
    return atomic_load_explicit(&a->pending, memory_order_relaxed) ?
           atomic_exchange(&a->pending, NULL) : NULL;
}

bool os_can_closing(struct gs_channel *c)
{
    struct stream *can = (struct stream *)c;
    return retiring || can->phase == CLOSING ||
           adapters[(uint8_t)c->config.attachment].mounted != c->config.attachment;
}

void os_can_channels(uint8_t address, unsigned channels) { adapters[address].channels = channels; }
unsigned ss_usb_can_channels(uint64_t attachment)
{
    unsigned address = (uint8_t)attachment;
    if (!address || address >= 128) return 0;
    unsigned count = adapters[address].channels;
    return adapters[address].mounted == attachment ? count : 0;
}

unsigned os_can_state(struct gs_channel *c, int state)
{
    struct stream *can = (struct stream *)c;
    if (!state) {
        unsigned next = c->echo_base + can->submitted;
        atomic_store_explicit(&can->phase, CLOSED, memory_order_release);
        atomic_fetch_sub(&outstanding, 1);
        os_usb_changed();
        return next;
    }
    unsigned before = atomic_load(&can->phase);
    unsigned after = state > 0 ? ACTIVE : FAILED;
    /* Close may have been posted while START was completing. */
    if (state == -2) {
        if (before != RESET_FAILED) { can->phase = RESET_FAILED; os_usb_changed(); }
    } else if (before != after && before != CLOSING &&
        atomic_compare_exchange_strong(&can->phase, &before, after)) os_usb_changed();
    return 0;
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
    struct stream **at = lookup(config->attachment, config->channel);
    if (*at) {
        unsigned phase = atomic_load_explicit(&(*at)->phase, memory_order_acquire);
        const struct ss_usb_can_config *c = &(*at)->channel.config;
        if (config->rx_frames != c->rx_frames || config->tx_frames != c->tx_frames ||
            config->bus.bitrate != c->bus.bitrate || config->bus.data_bitrate != c->bus.data_bitrate ||
            config->bus.listen_only != c->bus.listen_only) return -1;
        return phase == ACTIVE ? 1 : phase == OPENING ? 0 : -1;
    }
    /* The stream and both rings share one zeroed ledger allocation.
     * The owner takes pending opens together. Detach seals the list before
     * releasing its references, including opens racing the disconnect. */
    uint64_t bytes = sizeof(struct stream) + (uint64_t)config->rx_frames * sizeof(struct ss_can_frame) +
                     (uint64_t)config->tx_frames * sizeof(struct tx_slot);
    void *memory;
    if (os_memory_held_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE,
                               &memory) != SS_MEMORY_OK) return -1;
    struct stream *can = memory;
    can->outgoing = (struct tx_slot *)(can->incoming + config->rx_frames);
    can->channel.config = *config;
    can->phase = OPENING;
    *at = can;
    atomic_fetch_add(&outstanding, 1);
    struct gs_channel *head = atomic_load(&a->pending);
    do {
        if (head == &detached || a->mounted != config->attachment || retiring) {
            os_can_state(&can->channel, 0);
            return -1;
        }
        can->channel.next = head;
    } while (!atomic_compare_exchange_strong(&a->pending, &head, &can->channel));
    os_usb_wake();
    return 0;
}

int os_can_retire(int halted)
{
    retiring = true;
    if (halted) gs_usb_deinit(); /* Withdraw owner references after controller halt. */
    return !outstanding;
}

int ss_usb_can_close(uint64_t attachment, unsigned channel)
{
    struct stream **at = lookup(attachment, channel);
    if (!at || !*at) return -1;
    struct stream *can = *at;
    unsigned phase = atomic_load_explicit(&can->phase, memory_order_acquire);
    if (phase == CLOSED) {
        struct stream *next = can->next;
        if (os_memory_held_release(can) != SS_MEMORY_OK) return -1;
        *at = next;
        return 1;
    }
    if (phase == RESET_FAILED || !os_usb_allowed() ||
        os_usb_service_no_device() == SS_USB_HOST_FAILED) return -1;
    if (phase != CLOSING) {
        atomic_compare_exchange_strong(&can->phase, &phase, CLOSING);
        os_usb_wake();
    }
    return 0;
}

static struct stream *active(uint64_t attachment, unsigned channel)
{
    struct stream **at = lookup(attachment, channel);
    return at && *at && (*at)->phase == ACTIVE && adapters[(uint8_t)attachment].mounted == attachment &&
           os_usb_allowed() && os_usb_service_no_device() != SS_USB_HOST_FAILED ? *at : NULL;
}

int ss_usb_can_write(uint64_t attachment, unsigned channel, const struct ss_can_frame *frame, uint64_t deadline_us)
{
    struct stream *can = active(attachment, channel);
    if (!can || can->channel.config.bus.listen_only ||
        !ss_can_valid_tx(frame, can->channel.config.bus.data_bitrate != 0)) return -1;
    if (deadline_us != UINT64_MAX && ss_counter_ticks() / 24 >= deadline_us) return SS_CAN_EXPIRED;
    unsigned w = atomic_load_explicit(&can->posted, memory_order_relaxed);
    if (w - can->collected == can->channel.config.tx_frames) return 0;
    struct tx_slot *slot = &can->outgoing[w & (can->channel.config.tx_frames - 1)];
    slot->frame = *frame;
    slot->deadline_us = deadline_us;
    slot->result = 0;
    atomic_store_explicit(&can->posted, w + 1, memory_order_release);
    os_usb_wake();
    return 1;
}

const struct ss_can_frame *os_can_take_tx(struct gs_channel *c, uint32_t *echo)
{
    struct stream *can = (struct stream *)c;
    if (can->submitted == atomic_load_explicit(&can->posted, memory_order_acquire) ||
        atomic_load_explicit(&can->phase, memory_order_acquire) != ACTIVE) return NULL;
    /* Reserve the high bit so no echo uses the RX sentinel UINT32_MAX. */
    unsigned index = can->submitted++;
    *echo = (c->echo_base + index) & INT32_MAX;
    return &can->outgoing[index & (c->config.tx_frames - 1)].frame;
}

/* Called after encoding, with no OUT transfer in flight. A skipped echo
 * number still occupies its place in the ordered result queue. */
bool os_can_tx_expired(struct gs_channel *c)
{
    struct stream *can = (struct stream *)c;
    struct tx_slot *slot = &can->outgoing[(can->submitted - 1) & (can->channel.config.tx_frames - 1)];
    if (slot->deadline_us == UINT64_MAX || ss_counter_ticks() / 24 < slot->deadline_us) return false;
    slot->result = SS_CAN_EXPIRED;
    os_can_echo(c, UINT32_MAX, false);
    return true;
}

void os_can_echo(struct gs_channel *c, uint32_t echo, bool tx_busy)
{
    struct stream *can = (struct stream *)c;
    unsigned first = atomic_load_explicit(&can->completed, memory_order_relaxed);
    unsigned mask = can->channel.config.tx_frames - 1;
    unsigned index = echo - c->echo_base;
    if (echo <= INT32_MAX && ((index - first) & INT32_MAX) < can->submitted - first) {
        struct tx_slot *slot = &can->outgoing[index & mask];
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

int ss_usb_can_write_result(uint64_t attachment, unsigned channel)
{
    struct stream *can = active(attachment, channel);
    if (!can || can->collected == can->posted) return -1;
    if (can->collected == atomic_load_explicit(&can->completed, memory_order_acquire)) return 0;
    return can->outgoing[can->collected++ & (can->channel.config.tx_frames - 1)].result;
}

static void report_gap(struct ss_can_frame *frame, uint_fast64_t gap)
{
    frame->flags |= SS_CAN_OVERFLOW;
    frame->dropped = (gap >> 32) & INT32_MAX;
    frame->controller_overflow |= gap >> 63;
}

void os_can_received(struct gs_channel *c, const struct ss_can_frame *frame)
{
    struct stream *can = (struct stream *)c;
    unsigned w = atomic_load_explicit(&can->written, memory_order_relaxed);
    uint_fast64_t gap = atomic_load_explicit(&can->overflow, memory_order_relaxed);
    if (w - atomic_load_explicit(&can->read, memory_order_acquire) == can->channel.config.rx_frames) {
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
    struct ss_can_frame *slot = &can->incoming[w & (can->channel.config.rx_frames - 1)];
    *slot = *frame;
    slot->source = SS_CAN_USB_RX;
    slot->controller_overflow = !!(frame->flags & SS_CAN_OVERFLOW);
    slot->dropped = 0;
    if (gap && (gap = atomic_exchange(&can->overflow, 0))) report_gap(slot, gap);
    slot->ticks = ss_counter_ticks();
    atomic_store_explicit(&can->written, w + 1, memory_order_release);
    os_usb_changed();
}

int ss_usb_can_read(uint64_t attachment, unsigned channel, struct ss_can_frame *frame)
{
    struct stream *can = active(attachment, channel);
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
        *frame = can->incoming[r & (can->channel.config.rx_frames - 1)];
        atomic_store_explicit(&can->read, r + 1, memory_order_release);
    }
    frame->sequence = can->rx_sequence++;
    return 1;
}
