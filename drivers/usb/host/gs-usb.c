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
    uint8_t address, in, out, interface_number, channel;
    bool control_busy, rx_busy, tx_busy;
    enum phase phase;
    struct ss_can_config config;
    unsigned tx_frames;
    uint8_t setup[8], control[72], clock[4], nominal[20], data[20], rx[76], tx[76];
    size_t expected, rx_bytes, tx_bytes;
    bool failed, started;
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
}

void gs_usb_deinit(void)
{
    for (struct adapter *a = adapters; a; a = a->next)
        if (a->address) gs_usb_disconnect(a->address);
}

static bool fd(struct adapter *gs) { return gs->config.data_bitrate != 0; }

static enum phase limits(struct adapter *gs)
{
    /* Original CANtact Pro firmware requires the LPC workaround without
     * reporting it. The shared VID and PID cannot identify that firmware. */
    unsigned features = gs->control[0] | gs->control[1] << 8;
    enum { LISTEN_ONLY = 1, CAN_FD = 256, LPC_QUIRK = 512, EXTENDED = 1024 };
    if ((gs->config.listen_only && !(features & LISTEN_ONLY)) ||
        (features & LPC_QUIRK) || (fd(gs) && !(features & CAN_FD)))
        return FAILED;
    uint8_t *clock = gs->control + 4;
    if (!gs_timing(clock, gs->config.bitrate, gs->nominal)) return FAILED;
    if (fd(gs) && (features & EXTENDED)) {
        memcpy(gs->clock, clock, sizeof(gs->clock));
        return LIMITS_EXT;
    }
    if (fd(gs) && !gs_timing(clock, gs->config.data_bitrate, gs->data)) return FAILED;
    return NOMINAL;
}

static void control_done(void *context, unsigned result, size_t actual)
{
    struct adapter *gs = context;
    gs->control_busy = false;
    if (!gs->address || gs->phase == DRAIN) return;
    if (result || actual != gs->expected) {
        if (gs->phase == STOP) gs->phase = RESET_FAILED;
        else gs->failed = true;
        return;
    }
    switch (gs->phase) {
    case FORMAT: gs->phase = CONFIG; break;
    case CONFIG:
        /* DEVICE_CONFIG.icount is the last channel index. */
        os_can_channels(gs->address, gs->control[3] + 1u);
        gs->phase = gs->channel <= gs->control[3] ? RESET : FAILED;
        break;
    case RESET: gs->phase = LIMITS; break;
    case LIMITS: gs->phase = limits(gs); break;
    case LIMITS_EXT:
        /* Only the eight data limits at offset 40 come from BT_CONST_EXT.
         * Prepend the shared BT_CONST clock for gs_timing. */
        memcpy(gs->control + 36, gs->clock, sizeof(gs->clock));
        gs->phase = gs_timing(gs->control + 36, gs->config.data_bitrate, gs->data) ? NOMINAL : FAILED;
        break;
    case NOMINAL: gs->phase = fd(gs) ? DATA : START; break;
    case DATA: gs->phase = START; break;
    case START: gs->phase = READY; break;
    case STOP: gs->started = false; gs->phase = gs->failed ? FAILED : IDLE; break;
    default: break;
    }
}

static void configure(struct adapter *gs)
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
    memcpy(setup, requests[gs->phase], sizeof(gs->setup));
    setup[4] = gs->interface_number;
    if (gs->phase != FORMAT && gs->phase != CONFIG) setup[2] = gs->channel;
    uint8_t *payload = gs->control;
    if (gs->phase == FORMAT) memcpy(payload, "\xef\xbe\x00\x00", 4);
    if (gs->phase == NOMINAL) payload = gs->nominal;
    if (gs->phase == DATA) payload = gs->data;
    if (gs->phase == RESET || gs->phase == STOP || gs->phase == START) {
        memset(payload, 0, 8);
        if (gs->phase == START) {
            payload[0] = 1;
            payload[4] = !!gs->config.listen_only;
            payload[5] = fd(gs);
        }
    }
    gs->expected = setup[6];
    gs->control_busy = true;
    if (!usb->ops->control(usb, gs->address, setup, payload, control_done, gs)) {
        gs->control_busy = false;
        gs->phase = gs->phase == STOP ? RESET_FAILED : FAILED;
        os_can_state(gs->address, gs->phase == RESET_FAILED ? -2 : -1);
    } else if (gs->phase == START)
        gs->started = true; /* Even a lost status stage can leave the bus active. */
}

static void rx_done(void *context, unsigned result, size_t actual)
{
    struct adapter *gs = context;
    gs->rx_busy = false;
    if (!gs->address || gs->phase != RUNNING) return;
    if (result) gs->failed = true;
    else gs->rx_bytes = actual;
}

static void tx_done(void *context, unsigned result, size_t actual)
{
    struct adapter *gs = context;
    gs->tx_busy = false;
    if (!gs->address || gs->phase != RUNNING) return;
    if (result || actual != gs->tx_bytes) gs->failed = true;
    else os_can_echo(gs->address, UINT32_MAX, false);
}

static bool traffic(struct adapter *gs)
{
    struct sunstone_usb_transport *usb = gs->usb;
    struct ss_can_frame frame = {0};
    if (!gs->rx_busy) {
        uint32_t echo;
        if (gs->rx_bytes && gs_decode(&frame, &echo, gs->rx, gs->rx_bytes, fd(gs), gs->channel)) {
            if (echo == UINT32_MAX) os_can_received(gs->address, &frame);
            else {
                os_can_echo(gs->address, echo, gs->tx_busy);
                /* The adapter can report lost RX frames on a TX echo. */
                if (frame.flags & SS_CAN_OVERFLOW)
                    os_can_received(gs->address, &(struct ss_can_frame){.flags = SS_CAN_ERROR | SS_CAN_OVERFLOW});
            }
        } else if (gs->rx_bytes && (gs->rx_bytes < 10 || gs->rx[9] == gs->channel)) {
            os_can_received(gs->address, &(struct ss_can_frame){.flags = SS_CAN_ERROR});
        }
        gs->rx_bytes = 0;
        gs->rx_busy = usb->ops->submit(usb, gs->address, gs->in, gs->rx,
                                      sizeof(gs->rx), rx_done, gs);
        if (!gs->rx_busy) return false;
    }
    uint32_t echo;
    const struct ss_can_frame *tx;
    if (gs->config.listen_only || gs->tx_busy) return true;
    /* A concurrent writer can refill expired slots. Visit at most one ring
     * per poll so its deadlines cannot starve other adapters. */
    for (unsigned left = gs->tx_frames; left && (tx = os_can_take_tx(gs->address, &echo)); --left) {
        gs->tx_bytes = gs_encode(gs->tx, tx, echo, fd(gs), gs->channel);
        if (os_can_tx_expired(gs->address)) continue;
        gs->tx_busy = gs->tx_bytes && usb->ops->submit(usb, gs->address, gs->out, gs->tx,
                                                      gs->tx_bytes, tx_done, gs);
        return gs->tx_busy;
    }
    return true;
}

static void poll_adapter(struct adapter *gs)
{
    struct sunstone_usb_transport *usb = gs->usb;
    struct ss_usb_can_config config;
    int request = os_can_request(gs->address, gs->phase == IDLE ? &config : NULL);
    if (gs->phase == IDLE) {
        if (request <= 0) {
            if (request < 0) os_can_state(gs->address, 0);
            return;
        }
        gs->failed = false;
        gs->channel = config.channel;
        gs->config = config.bus;
        gs->tx_frames = config.tx_frames;
        gs->phase = FORMAT;
    }
    if ((gs->phase == READY || gs->phase == RUNNING) && request > 0 && !gs->failed) {
        if (traffic(gs)) {
            if (gs->phase == READY) {
                gs->phase = RUNNING;
                os_can_state(gs->address, 1);
            }
            return;
        }
        gs->failed = true;
    }
    if (gs->phase >= FORMAT && gs->phase <= RUNNING && (request <= 0 || gs->failed)) {
        gs->phase = DRAIN;
        if (gs->control_busy) usb->ops->cancel(usb, gs->address, 0, &gs->control_busy);
        if (gs->rx_busy) usb->ops->cancel(usb, gs->address, gs->in, NULL);
        if (gs->tx_busy) usb->ops->cancel(usb, gs->address, gs->out, NULL);
    }
    if (gs->phase == DRAIN) {
        if (gs->rx_busy || gs->tx_busy || gs->control_busy) return;
        gs->tx_bytes = gs->rx_bytes = 0;
        gs->phase = gs->started ? STOP : gs->failed ? FAILED : IDLE;
    }
    if (gs->phase == FAILED && request <= 0) gs->phase = IDLE;
    if (gs->phase == IDLE) {
        if (request < 0) os_can_state(gs->address, 0);
    } else if (gs->phase == FAILED || gs->phase == RESET_FAILED) {
        os_can_state(gs->address, gs->phase == RESET_FAILED ? -2 : -1);
    } else {
        configure(gs);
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
