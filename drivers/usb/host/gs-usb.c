/* SPDX-License-Identifier: Apache-2.0 */
/* Protocol reference only (Linux v6.12, GPL-2.0-only):
 * https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/net/can/usb/gs_usb.c
 * SHA-256 9f533256512c342fa74dc0bd54b43de9bfc55049ba23c6b7cb79d518b6c74b55 */

#include "gs-usb.h"
#include "gs-wire.h"
#include "usb-host-memory.h"
#include <string.h>

enum phase {
    IDLE, FORMAT, CONFIG, RESET, LIMITS, LIMITS_EXT, NOMINAL, DATA, START,
    READY, RUNNING, DRAIN, STOP, FAILED, RESET_FAILED
};
/* Channels on one adapter share the bulk pair. Each adapter has its own
 * command state and transfer buffers, retained until its last callback. */
struct adapter {
    struct adapter *next;
    bool mounted;
    struct sunstone_usb_transport *usb;
    uint8_t address, in, out, interface_number, last_tx;
    bool control_busy, rx_busy, tx_busy;
    struct gs_channel *channels, *command, *sender;
    unsigned count, next_echo[UINT8_MAX + 1];
    uint8_t setup[8], control[72], rx[76], tx[76];
    size_t expected, tx_bytes;
    bool cancelling_rx;
};
static struct adapter *adapters;

static struct adapter *find(uint8_t address)
{
    for (struct adapter *a = adapters; a; a = a->next)
        if (a->address == address) return a;
    return NULL;
}

static bool supported(uint16_t vid, uint16_t pid)
{
    return (vid == 0x1d50 && pid == 0x606f) || (vid == 0x1209 && pid == 0x2323) ||
           (vid == 0x1cd2 && pid == 0x606f) ||
           (vid == 0x16d0 && (pid == 0x10b8 || pid == 0x0f30));
}

uint16_t gs_usb_open(struct sunstone_usb_transport *usb, uint8_t address, uint16_t vid,
                     uint16_t pid, const uint8_t *p, uint16_t bytes)
{
    if (!address || address >= 128 || find(address) || !usb->ops ||
        !supported(vid, pid) || bytes < 9 + 2 * 7 || p[0] != 9 || p[1] != 4 ||
        p[3] || p[4] != 2 || p[5] != 255)
        return 0;
    struct sunstone_usb_endpoint ep[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t *e = p + 9 + i * 7;
        unsigned dir = e[2] >> 7;
        if (e[0] != 7 || e[1] != 5 || !(e[2] & 15) || (e[2] & 0x70) ||
            e[3] != 2 || ep[dir].address)
            return 0;
        ep[dir] = (struct sunstone_usb_endpoint){e[2], e[3], e[6], e[4] | e[5] << 8};
    }
    struct adapter *a = usb_host_zalloc(sizeof(*a));
    if (!a) return 0;
    if (!usb->ops->open(usb, address, &ep[0]) || !usb->ops->open(usb, address, &ep[1])) {
        usb_host_free(a);
        return 0;
    }
    a->address = address;
    a->usb = usb;
    a->in = ep[1].address;
    a->out = ep[0].address;
    a->interface_number = p[2];
    a->next = adapters;
    adapters = a;
    return 9 + 2 * 7;
}

void gs_usb_mount(uint8_t address)
{
    struct adapter *a = find(address);
    if (a && !a->mounted) {
        a->mounted = true;
        os_can_attached(address, a->interface_number);
    }
}

void gs_usb_disconnect(uint8_t address)
{
    struct adapter *a = find(address);
    if (!a) return;
    if (a->mounted) os_can_attached(address, -1);
    a->address = 0;
    while (a->channels) {
        struct gs_channel *c = a->channels;
        a->channels = c->next;
        os_can_state(c, 0);
    }
}

void gs_usb_deinit(void)
{
    for (struct adapter *a = adapters; a; a = a->next)
        if (a->address) gs_usb_disconnect(a->address);
}

static bool fd(struct gs_channel *c) { return c->config.bus.data_bitrate != 0; }

static enum phase limits(struct adapter *gs, struct gs_channel *c)
{
    /* Original CANtact Pro firmware requires the LPC workaround without
     * reporting it. The shared VID and PID cannot identify that firmware. */
    unsigned features = gs->control[0] | gs->control[1] << 8;
    enum { LISTEN_ONLY = 1, CAN_FD = 256, LPC_QUIRK = 512, EXTENDED = 1024 };
    if ((c->config.bus.listen_only && !(features & LISTEN_ONLY)) ||
        (features & LPC_QUIRK) || (fd(c) && !(features & CAN_FD)))
        return FAILED;
    uint8_t *clock = gs->control + 4;
    if (!gs_timing(clock, c->config.bus.bitrate, c->nominal)) return FAILED;
    if (fd(c) && (features & EXTENDED)) {
        memcpy(c->clock, clock, sizeof(c->clock));
        return LIMITS_EXT;
    }
    if (fd(c) && !gs_timing(clock, c->config.bus.data_bitrate, c->data)) return FAILED;
    return NOMINAL;
}

static void control_done(void *context, unsigned result, size_t actual)
{
    struct adapter *gs = context;
    gs->control_busy = false;
    if (!gs->address) return;
    struct gs_channel *c = gs->command;
    if (c->phase == DRAIN) return;
    if (result || actual != gs->expected) {
        if (c->phase == STOP) c->phase = RESET_FAILED;
        else c->failed = true;
        return;
    }
    switch (c->phase) {
    case FORMAT: c->phase = CONFIG; break;
    case CONFIG:
        /* DEVICE_CONFIG.icount is the last channel index. */
        gs->count = gs->control[3] + 1u;
        os_can_channels(gs->address, gs->count);
        c->phase = RESET;
        break;
    case RESET: c->phase = LIMITS; break;
    case LIMITS: c->phase = limits(gs, c); break;
    case LIMITS_EXT:
        /* Only the eight data limits at offset 40 come from BT_CONST_EXT.
         * Prepend the shared BT_CONST clock for gs_timing. */
        memcpy(gs->control + 36, c->clock, sizeof(c->clock));
        c->phase = gs_timing(gs->control + 36, c->config.bus.data_bitrate, c->data) ? NOMINAL : FAILED;
        break;
    case NOMINAL: c->phase = fd(c) ? DATA : START; break;
    case DATA: c->phase = START; break;
    case START: c->phase = READY; break;
    case STOP: c->started = false; c->phase = c->failed ? FAILED : IDLE; break;
    default: break;
    }
}

static void configure(struct adapter *gs, struct gs_channel *c)
{
    struct sunstone_usb_transport *usb = gs->usb;
    if (gs->control_busy || !usb->ops->control_ready(usb, gs->address)) return;
    /* HOST_FORMAT and DEVICE_CONFIG use value one. Other requests select a channel. */
    static const uint8_t requests[][8] = {
        [FORMAT]     = {0x41,  0, 1, 0, 0, 0,  4},
        [CONFIG]     = {0xc1,  5, 1, 0, 0, 0, 12},
        [RESET]      = {0x41,  2, 0, 0, 0, 0,  8},
        [LIMITS]     = {0xc1,  4, 0, 0, 0, 0, 40},
        [LIMITS_EXT] = {0xc1, 11, 0, 0, 0, 0, 72},
        [NOMINAL]    = {0x41,  1, 0, 0, 0, 0, 20},
        [DATA]       = {0x41, 10, 0, 0, 0, 0, 20},
        [START]      = {0x41,  2, 0, 0, 0, 0,  8},
        [STOP]       = {0x41,  2, 0, 0, 0, 0,  8},
    };
    uint8_t *setup = gs->setup;
    memcpy(setup, requests[c->phase], sizeof(gs->setup));
    setup[4] = gs->interface_number;
    if (c->phase != FORMAT && c->phase != CONFIG) setup[2] = c->config.channel;
    uint8_t *payload = gs->control;
    if (c->phase == FORMAT) memcpy(payload, "\xef\xbe\x00\x00", 4);
    if (c->phase == NOMINAL) memcpy(payload, c->nominal, sizeof(c->nominal));
    if (c->phase == DATA) memcpy(payload, c->data, sizeof(c->data));
    if (c->phase == RESET || c->phase == STOP || c->phase == START) {
        memset(payload, 0, 8);
        if (c->phase == START) {
            payload[0] = 1;
            payload[4] = !!c->config.bus.listen_only;
            payload[5] = fd(c);
        }
    }
    gs->expected = setup[6];
    gs->command = c;
    gs->control_busy = true;
    if (!usb->ops->control(usb, gs->address, setup, payload, control_done, gs)) {
        gs->control_busy = false;
        c->phase = c->phase == STOP ? RESET_FAILED : FAILED;
        os_can_state(c, c->phase == RESET_FAILED ? -2 : -1);
    } else if (c->phase == START)
        c->started = true; /* Even a lost status stage can leave the bus active. */
}

static void rx_done(void *context, unsigned result, size_t actual)
{
    struct adapter *gs = context;
    gs->rx_busy = false;
    if (!gs->address) return;
    if (gs->cancelling_rx) {
        gs->cancelling_rx = false;
        return;
    }
    for (struct gs_channel *c = gs->channels; c; c = c->next) {
        /* A sibling can have IN armed when START reaches the adapter.
         * Buffer those frames even if the status callback runs later.
         * The application cannot read the ring until START succeeds. */
        if (!c->started || c->phase > RUNNING || c->failed) continue;
        if (result) {
            c->failed = true;
            continue;
        }
        /* Frames shorter than the channel field cannot be attributed. */
        if (actual >= 10 && gs->rx[9] != c->config.channel) continue;
        struct ss_can_frame frame = {0};
        uint32_t echo;
        if (!gs_decode(&frame, &echo, gs->rx, actual, fd(c), c->config.channel))
            frame.flags = SS_CAN_ERROR;
        else if (echo != UINT32_MAX) {
            os_can_echo(c, echo, gs->tx_busy && gs->sender == c);
            if (!(frame.flags & SS_CAN_OVERFLOW)) return;
            frame = (struct ss_can_frame){.flags = SS_CAN_ERROR | SS_CAN_OVERFLOW};
        }
        os_can_received(c, &frame);
        if (actual >= 10) return;
    }
}

static void tx_done(void *context, unsigned result, size_t actual)
{
    struct adapter *gs = context;
    gs->tx_busy = false;
    if (!gs->address || gs->sender->phase != RUNNING) return;
    if (result || actual != gs->tx_bytes) gs->sender->failed = true;
    else os_can_echo(gs->sender, UINT32_MAX, false);
}

static void transmit(struct adapter *gs)
{
    /* Visit the list once, starting just after the last sender. */
    struct gs_channel *start = gs->channels;
    if (!start || gs->tx_busy) return;
    for (struct gs_channel *c = start; c; c = c->next)
        if (c->config.channel == gs->last_tx && c->next) { start = c->next; break; }
    struct gs_channel *c = start;
    do {
        if (c->phase != RUNNING || c->config.bus.listen_only || c->failed || os_can_closing(c)) continue;
        uint32_t echo;
        const struct ss_can_frame *tx;
        /* Bound work even if a concurrent writer refills expired slots. */
        for (unsigned left = c->config.tx_frames; left && (tx = os_can_take_tx(c, &echo)); --left) {
            gs->tx_bytes = gs_encode(gs->tx, tx, echo, fd(c), c->config.channel);
            if (os_can_tx_expired(c)) continue;
            gs->sender = c;
            gs->last_tx = c->config.channel;
            gs->tx_busy = gs->tx_bytes && gs->usb->ops->submit(gs->usb, gs->address, gs->out,
                                                               gs->tx, gs->tx_bytes, tx_done, gs);
            if (!gs->tx_busy) c->failed = true;
            return;
        }
    } while ((c = c->next ? c->next : gs->channels) != start);
}

static void poll_adapter(struct adapter *gs)
{
    struct sunstone_usb_transport *usb = gs->usb;
    struct gs_channel *pending = os_can_pending(gs->address);
    if (!pending && !gs->channels && !gs->rx_busy) return;
    /* Finish the current control sequence before configuring a new arrival. */
    struct gs_channel **tail = &gs->channels;
    if (pending) while (*tail) tail = &(*tail)->next;
    while (pending) {
        struct gs_channel *c = pending;
        pending = c->next;
        c->next = *tail;
        *tail = c;
        c->echo_base = gs->next_echo[c->config.channel];
        c->phase = FORMAT;
    }
    bool receiving = false;
    for (struct gs_channel *c = gs->channels; c; c = c->next)
        if ((c->phase == RUNNING || c->phase == READY) && !c->failed && !os_can_closing(c))
            receiving = true;
    if (!receiving && gs->rx_busy && !gs->cancelling_rx)
        gs->cancelling_rx = usb->ops->cancel(usb, gs->address, gs->in, NULL);
    if (receiving && !gs->rx_busy)
        gs->rx_busy = usb->ops->submit(usb, gs->address, gs->in, gs->rx, sizeof(gs->rx), rx_done, gs);
    if (receiving && gs->rx_busy) transmit(gs);

    struct gs_channel **at = &gs->channels;
    while (*at) {
        struct gs_channel *c = *at;
        if ((c->phase == RUNNING || c->phase == READY) && receiving && !gs->rx_busy)
            c->failed = true;
        if (c->phase >= FORMAT && c->phase <= RUNNING && (c->failed || os_can_closing(c))) {
            c->phase = DRAIN;
            if (gs->control_busy && gs->command == c)
                usb->ops->cancel(usb, gs->address, 0, &gs->control_busy);
            if (gs->tx_busy && gs->sender == c)
                usb->ops->cancel(usb, gs->address, gs->out, NULL);
        }
        if (c->phase == READY && !gs->cancelling_rx) {
            c->phase = RUNNING;
            os_can_state(c, 1);
        }
        if (c->phase == DRAIN && !(gs->tx_busy && gs->sender == c) &&
            !(gs->control_busy && gs->command == c) && (receiving || !gs->rx_busy))
            c->phase = c->started ? STOP : c->failed ? FAILED : IDLE;
        /* HOST_FORMAT and DEVICE_CONFIG apply to the whole adapter. */
        if (gs->count && c->phase == FORMAT) c->phase = RESET;
        if (c->phase == RESET && c->config.channel >= gs->count) c->phase = FAILED;
        if (c->phase == FAILED && os_can_closing(c)) c->phase = IDLE;
        if (c->phase == IDLE) {
            *at = c->next;
            unsigned channel = c->config.channel;
            gs->next_echo[channel] = os_can_state(c, 0);
            continue;
        }
        if (c->phase == FAILED || c->phase == RESET_FAILED)
            os_can_state(c, c->phase == RESET_FAILED ? -2 : -1);
        else if (c->phase <= START || c->phase == STOP)
            configure(gs, c);
        at = &c->next;
    }
}

void gs_usb_poll(struct sunstone_usb_transport *usb)
{
    struct adapter **at = &adapters;
    while (*at) {
        struct adapter *a = *at;
        if (!a->address && !a->control_busy && !a->rx_busy && !a->tx_busy) {
            *at = a->next;
            usb_host_free(a);
            continue;
        }
        if (a->address && a->mounted && a->usb == usb) poll_adapter(a);
        at = &a->next;
    }
}
