/* SPDX-License-Identifier: Apache-2.0 */
/* USB CDC ECM 1.2. The pinned TinyUSB class/net/ecm_rndis_device.c and
 * TUD_CDC_ECM_DESCRIPTOR in device/usbd.h describe the peer's wire format. */
#include "ecm.h"
#include "usb-host-memory.h"
#include <string.h>

enum { FRAME = 1514 }; /* Ethernet header plus a 1500-byte IP packet, no FCS. */
struct adapter {
    struct adapter *next;
    uint8_t address, control, data, mac;
    struct sunstone_usb_endpoint notify, in, out;
    uint64_t attachment;
    bool used;
};
static struct adapter *adapters;
static struct adapter **by_address(uint8_t address)
{
    struct adapter **at = &adapters;
    while (*at && (*at)->address != address) at = &(*at)->next;
    return at;
}

struct buffers { uint8_t input[2048], output[FRAME]; };
static uint64_t attachments;
static struct session {
    struct sunstone_usb_transport *usb;
    struct adapter a;
    struct net_dev dev;
    uint8_t address;
    enum { LANG, MAC, ACTIVE, FILTER, RUN, FAILED, STOP } phase;
    bool control, notify, rx, tx, carrier, speed_tail;
    uint8_t string[26], language[2], event[16];
    struct buffers *buffers;
    size_t received, sending;
} e;

static unsigned word(const uint8_t *p) { return p[0] | p[1] << 8; }

/* One control interface with an interrupt pipe, followed by the union's
 * data interface with idle alternate 0 and bulk alternate 1. */
uint16_t usb_ecm_open(uint8_t address, const uint8_t *p, uint16_t bytes)
{
    if (!address || address >= 128 || *by_address(address) || bytes < 9 ||
        p[0] != 9 || p[1] != 4 || p[3] || p[4] != 1 || p[5] != 2 || p[6] != 6 || p[7]) return 0;
    struct adapter a = {.address = address, .control = p[2], .next = adapters};
    unsigned at = 9, alt = 0;
    while (at < bytes) {
        const uint8_t *d = p + at;
        unsigned len = d[0];
        if (len < 2 || len > bytes - at) return 0;
        if (d[1] == 0x24 && !alt) {
            if (len < 3) return 0;
            if (d[2] == 6) {
                if (len != 5 || d[3] != a.control || d[4] != a.control + 1 || a.data) return 0;
                a.data = d[4];
            } else if (d[2] == 15) {
                if (len != 13 || !d[3] || a.mac || word(d + 8) < FRAME) return 0;
                a.mac = d[3];
            }
        } else if (d[1] == 4) {
            if (alt >= 2 || len != 9 || !a.data || d[2] != a.data || d[3] != alt ||
                d[4] != alt * 2 || d[5] != 10 || d[6] || d[7]) return 0;
            ++alt;
        } else if (d[1] == 5) {
            if (len != 7 || !(d[2] & 15) || (d[2] & 0x70)) return 0;
            struct sunstone_usb_endpoint ep = {d[2], d[3], d[6], word(d + 4)};
            struct sunstone_usb_endpoint *slot = &a.notify;
            if (!alt) {
                if (!(d[2] & 128) || d[3] != 3 || ep.packet < 8) return 0;
            } else {
                /* The transport checks the packet size against the negotiated speed on open. */
                if (alt != 2 || d[3] != 2) return 0;
                slot = d[2] & 128 ? &a.in : &a.out;
            }
            if (slot->address) return 0;
            *slot = ep;
        } else break;
        at += len;
        if (a.in.address && a.out.address) break;
    }
    if (!a.mac || !a.notify.address || !a.in.address || !a.out.address || a.notify.address == a.in.address) return 0;
    struct adapter *entry = usb_host_alloc(sizeof(*entry));
    if (!entry) return 0;
    *entry = a;
    adapters = entry;
    return (uint16_t)at;
}

void usb_ecm_mount(uint8_t address)
{
    struct adapter *a = *by_address(address);
    if (a && !a->attachment && attachments != UINT64_MAX) a->attachment = ++attachments;
}

uint64_t usb_ecm_attachment(uint8_t address)
{
    const struct adapter *a = *by_address(address);
    return a && !a->used ? a->attachment : 0;
}

void usb_ecm_disconnect(uint8_t address)
{
    struct adapter **at = by_address(address);
    struct adapter *a = *at;
    if (!a) return;
    *at = a->next;
    usb_host_free(a);
    if (e.address == address) e.address = 0;
}

bool usb_ecm_deinit(void)
{
    while (adapters) usb_ecm_disconnect(adapters->address);
    e.address = 0;
    return true;
}

static bool read_mac(void)
{
    unsigned bits = 0;
    for (unsigned i = 0; i < 12; ++i) {
        unsigned c = e.string[2 + 2*i];
        if (e.string[3 + 2*i]) return false;
        if (c >= '0' && c <= '9') c -= '0';
        else if ((c | 32) >= 'a' && (c | 32) <= 'f') c = (c | 32) - 'a' + 10;
        else return false;
        e.dev.mac[i/2] = (uint8_t)(e.dev.mac[i/2] * 16 + c);
        bits |= c;
    }
    return bits && !(e.dev.mac[0] & 1);
}

static void configured(void *ctx, unsigned error, size_t n)
{
    (void)ctx;
    e.control = false;
    if (!e.address || e.phase == STOP) return;
    if (error) { e.phase = FAILED; return; }
    switch (e.phase) {
    case LANG:
        if (n != 4 || e.string[0] < 4 || e.string[1] != 3) break;
        memcpy(e.language, e.string + 2, 2);
        e.phase = MAC;
        return;
    case MAC:
        if (n != 26 || e.string[0] != 26 || e.string[1] != 3 || !read_mac()) break;
        e.phase = ACTIVE;
        return;
    case ACTIVE:
        if (n || !e.usb->ops->open(e.usb, e.address, &e.a.notify) ||
            !e.usb->ops->open(e.usb, e.address, &e.a.in) ||
            !e.usb->ops->open(e.usb, e.address, &e.a.out)) break;
        e.phase = FILTER;
        return;
    case FILTER:
        if (n) break;
        e.phase = RUN;
        return;
    default: break;
    }
    e.phase = FAILED;
}

static void configure(void)
{
    if (e.control || !e.usb->ops->control_ready(e.usb, e.address)) return;
    const uint8_t setup[][8] = {
        [LANG] = {0x80, 6, 0, 3, 0, 0, 4},
        [MAC] = {0x80, 6, e.a.mac, 3, e.language[0], e.language[1], 26},
        [ACTIVE] = {1, 11, 1, 0, e.a.data},
        /* Directed, broadcast and all multicast (including mDNS). */
        [FILTER] = {0x21, 0x43, 0x0e, 0, e.a.control}
    };
    e.control = e.usb->ops->control(e.usb, e.address, setup[e.phase], e.string, configured, NULL);
    if (!e.control) e.phase = FAILED;
}

static void notified(void *ctx, unsigned error, size_t n)
{
    (void)ctx;
    e.notify = false;
    if (!e.address || e.phase != RUN) return;
    if (error || n < 8) e.phase = FAILED;
    else if (e.speed_tail) e.speed_tail = false;
    else if (e.event[0] != 0xa1 || word(e.event + 4) != e.a.control) e.phase = FAILED;
    else if (e.event[1] == 0x2a && n == 8 && word(e.event + 6) == 8) e.speed_tail = true;
    else if (e.event[1] == 0) {
        if (n != 8 || word(e.event + 6) || word(e.event + 2) > 1) e.phase = FAILED;
        else if (e.event[2]) e.carrier = true;
        else {
            e.carrier = false;
            e.received = 0;
            /* Drop a frame still in software. A submitted frame must finish
             * through sent(), including any terminating zero-length packet.
             * A short or failed OUT leaves its frame boundary uncertain. */
            if (!e.tx) e.sending = 0;
            if (e.rx && !e.usb->ops->cancel(e.usb, e.address, e.a.in.address, NULL)) e.phase = FAILED;
        }
    }
}

static void received(void *ctx, unsigned error, size_t n)
{
    (void)ctx;
    e.rx = false;
    if (!e.address || e.phase != RUN) return;
    if (!e.carrier && (!error || error == 3)) return;
    if (error || n == sizeof(e.buffers->input)) e.phase = FAILED;
    else if (n >= 14 && n <= FRAME) e.received = n;
}

static void sent(void *ctx, unsigned error, size_t n)
{
    (void)ctx;
    e.tx = false;
    if (!e.address || e.phase != RUN) return;
    if (error || n != e.sending) e.phase = FAILED;
    e.sending = 0;
    /* ECM ends a frame with a short packet, including a zero-length packet
     * when the frame fills the last bulk packet. */
    if (e.phase == RUN && n && !(n % e.a.out.packet)) {
        e.tx = e.usb->ops->submit(e.usb, e.address, e.a.out.address, e.buffers->output, 0, sent, NULL);
        if (!e.tx) e.phase = FAILED;
    }
}

static unsigned room(void *ctx)
{
    (void)ctx;
    return e.address && e.phase == RUN && e.carrier && !e.tx && !e.sending;
}
static uint8_t *reserve(void *ctx, size_t n) { return room(ctx) && n <= FRAME ? e.buffers->output : NULL; }
static void commit(void *ctx, size_t n, unsigned priority)
{
    (void)priority;
    if (!room(ctx) || n < 14 || n > FRAME) { e.phase = FAILED; return; }
    e.sending = n;
}
static void flush(void *ctx)
{
    (void)ctx;
    if (!e.address || e.phase != RUN || !e.sending || e.tx) return;
    e.tx = e.usb->ops->submit(e.usb, e.address, e.a.out.address, e.buffers->output, e.sending, sent, NULL);
    if (!e.tx) e.phase = FAILED;
}

int usb_ecm_start(struct sunstone_usb_transport *usb, uint64_t attachment)
{
    static const struct net_dev_ops ops = {room, reserve, commit, flush};
    if (!usb || !usb->ops || !attachment || e.usb) return 0;
    struct adapter *a = adapters;
    while (a && a->attachment != attachment) a = a->next;
    if (!a || a->used) return 0;
    struct buffers *buffers = usb_host_alloc(sizeof(*buffers));
    if (!buffers) return 0;
    /* SET_INTERFACE resets the device's data toggles. xHCI retains its
     * endpoint contexts until detach, so consume this attachment once. */
    a->used = true;
    e = (struct session){.usb = usb, .address = a->address, .a = *a, .buffers = buffers,
                    .dev = {.ops = &ops, .mtu = FRAME - 14, .rx_burst = FRAME + 32}};
    return 1;
}

int usb_ecm_poll(struct net_dev **device, const uint8_t **frame, size_t *bytes)
{
    *device = NULL;
    *frame = NULL;
    *bytes = 0;
    if (!e.address || e.phase >= FAILED) return -1;
    if (e.phase < RUN) {
        configure();
        return e.phase == FAILED ? -1 : 0;
    }
    /* Keep link-up notifications queued until both old pipes drain. */
    if (!e.carrier && (e.rx || e.tx)) return 0;
    if (!e.notify) {
        size_t length = e.a.notify.packet == 8 ? 8 : sizeof(e.event);
        e.notify = e.usb->ops->submit(e.usb, e.address, e.a.notify.address, e.event, length, notified, NULL);
        if (!e.notify) { e.phase = FAILED; return -1; }
    }
    if (!e.carrier) return 0;
    *device = &e.dev;
    if (e.received) {
        *frame = e.buffers->input;
        *bytes = e.received;
        e.received = 0;
    } else if (!e.rx) {
        e.rx = e.usb->ops->submit(e.usb, e.address, e.a.in.address, e.buffers->input, sizeof(e.buffers->input), received, NULL);
        if (!e.rx) { e.phase = FAILED; return -1; }
    }
    return 1;
}

bool usb_ecm_stop(void)
{
    if (e.address && e.phase != STOP) {
        e.phase = STOP;
        if (e.control) e.usb->ops->cancel(e.usb, e.address, 0, &e.control);
        if (e.rx) e.usb->ops->cancel(e.usb, e.address, e.a.in.address, NULL);
        if (e.tx) e.usb->ops->cancel(e.usb, e.address, e.a.out.address, NULL);
        if (e.notify) e.usb->ops->cancel(e.usb, e.address, e.a.notify.address, NULL);
    }
    if (e.control || e.rx || e.tx || e.notify) return false;
    usb_host_free(e.buffers);
    e.buffers = NULL;
    e.usb = NULL;
    e.address = 0;
    return true;
}
