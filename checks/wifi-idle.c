/* The radio's network device (drivers/net/aic8800_netdev.c) on an idle link: it sends its access point an empty data
 * frame within the access point's stated idle period (IEEE 802.11-2020 9.4.2.78), and sleeps otherwise. The transport,
 * the data worker and the network task are models; the device and its reordering are the product's. */
#include "aic8800_netdev.h"
#include "aic8800_supplicant.h"
#include "sunstone_deadline.h"
#include "sunstone_net_memory.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct aic8800_wifi wifi = {.mac = {2, 0, 0, 0, 0, 1}, .target.bssid = {2, 0, 0, 0, 0, 2}};
static struct aic8800_data data;
static struct sunxi_sdio host;
static struct sdio_card card = {.host = &host};
static struct aic8800_dispatch dispatcher = {.initialized = 1};
static struct aic8800_sdio_transport transport = {.state = AIC8800_TRANSPORT_RUNTIME, .dispatcher = &dispatcher,
    .wifi = &wifi, .data = &data, .card = &card, .deadline = UINT64_MAX};
static struct aic8800_netdev dev;
static struct net_dev *task_dev;
static uint64_t now, heard;   /* the time, and when the access point last heard a frame */
static unsigned room, frames, passes, app_frame;
static uint8_t frame[64];

uint64_t sunstone_deadline_now_us(void) { return now; }
void *sunstone_net_memory(size_t bytes) { return malloc(bytes); }
void sunstone_net_memory_release(void *p) { free(p); }
int aic8800_transport_attachment_ready(const struct aic8800_sdio_transport *t) { return t == &transport; }
void aic8800_transport_set_rx(struct aic8800_sdio_transport *t, aic8800_transport_rx_fn rx, void *ctx) { (void)t; (void)rx; (void)ctx; }
void aic8800_transport_poll_at(struct aic8800_sdio_transport *t, uint64_t at) { (void)t; (void)at; }
int aic8800_transport_take_data_result(struct aic8800_sdio_transport *t, struct aic8800_data_result *r) { (void)t; (void)r; return 0; }
unsigned aic8800_transport_data_room(const struct aic8800_sdio_transport *t) { (void)t; return room; }
uint8_t *aic8800_transport_data_reserve(struct aic8800_sdio_transport *t, size_t bytes)
{ (void)t; return room && bytes <= sizeof frame ? frame : NULL; }
int aic8800_transport_data_commit(struct aic8800_sdio_transport *t, size_t bytes, unsigned ac, uint64_t deadline)
{
    (void)t; (void)deadline;
    assert(ac == 1 && !memcmp(frame, wifi.target.bssid, 6) && !memcmp(frame + 6, wifi.mac, 6));
    assert(bytes == (app_frame ? 60u : 14u) && frame[12] == 0x08 && !frame[13]);
    ++frames; heard = now;
    return 1;
}
void aic8800_transport_data_flush(struct aic8800_sdio_transport *t) { (void)t; }
struct net *net_create(const struct net_env *env, struct net_dev *d, const struct net_params *p)
{ (void)env; (void)p; task_dev = d; return (struct net *)&passes; }
void net_set_address(struct net *n, uint32_t a, uint32_t m, uint32_t g) { (void)n; (void)a; (void)m; (void)g; }
void net_dhcp_start(struct net *n, uint64_t at) { (void)n; (void)at; }
void net_dhcp_start_reboot(struct net *n, uint64_t at, uint32_t address) { (void)n; (void)at; (void)address; }
void net_link_down(struct net *n, uint64_t at) { (void)n; (void)at; }
void net_link_up(struct net *n, uint64_t at) { (void)n; (void)at; }
void net_time_server(struct net *n, uint32_t a, uint16_t p) { (void)n; (void)a; (void)p; }
void net_rx(struct net *n, const uint8_t *f, size_t len, uint64_t at) { (void)n; (void)f; (void)len; (void)at; }
void net_rx_end(struct net *n, uint64_t at) { (void)n; (void)at; }
void *net_sock_app(const struct net_sock *s) { (void)s; return NULL; }
/* The network task has no timer of its own here; with app_frame it sends one frame. */
uint64_t net_pass(struct net *n, uint64_t at)
{
    (void)n; (void)at; ++passes;
    if (task_dev->ops->tx_room(task_dev->ctx) && app_frame) {
        uint8_t *f = task_dev->ops->tx_reserve(task_dev->ctx, 60);
        memcpy(f, wifi.target.bssid, 6); memcpy(f + 6, wifi.mac, 6); f[12] = 8; f[13] = 0;
        task_dev->ops->tx_commit(task_dev->ctx, 60, 0);
    }
    return UINT64_MAX;
}
static int entropy(void *ctx, uint32_t *w) { (void)ctx; *w = 7; return 1; }

/* Sleep to the device's own deadline, as the radio's owner does, until `until`; the longest silence the access point saw. */
static uint64_t idle(uint64_t until)
{
    uint64_t longest = 0;
    for (unsigned polls = 0; ; ) {
        const uint64_t next = aic8800_netdev_deadline(&dev), last = heard;
        assert(next > now);
        if (next > until) break;
        now = host.last_now = next;
        assert(aic8800_netdev_work(&dev, now) && aic8800_netdev_poll_at(&dev, now) && !aic8800_netdev_work(&dev, now));
        if (now - last > longest) longest = now - last;
        assert(++polls < 100);
    }
    now = host.last_now = until;
    return until - heard > longest ? until - heard : longest;
}

int main(void)
{
    const uint64_t second = 1000000, limit = 292 * 1024000ull; /* hostapd's element for its default of 300 s */
    const struct aic8800_network_config config = {.transport = &transport, .dispatcher = &dispatcher, .random32 = entropy,
        .tx_timeout = second, .dhcp = 1};
    now = host.last_now = second; room = 8;
    wifi.association_generation = 1; wifi.link = AIC8800_WIFI_SECURED; wifi.ap_max_idle = 292;
    int task;
    assert(aic8800_netdev_activate(&dev, &config, (TaskHandle_t)&task, (TaskHandle_t)&task));
    assert(aic8800_netdev_poll_at(&dev, now) && !frames);

    /* An hour with nothing to say: never silent for the limit, even had any one frame been lost, and few wakes. */
    heard = now; passes = 0;
    assert(idle(now + 3600 * second) <= limit / 2 && frames == 24 && passes == 24);

    /* The application's own frame restarts the time. */
    const uint64_t sent = now; unsigned before = frames;
    app_frame = 1; dev.next = now; assert(aic8800_netdev_poll_at(&dev, now)); app_frame = 0;
    assert(frames == before + 1 && aic8800_netdev_deadline(&dev) == sent + limit / 2);

    /* Due with no room: the owner sleeps until the radio frees some, then sends. */
    room = 0; now = host.last_now = sent + limit / 2; before = frames;
    assert(aic8800_netdev_poll_at(&dev, now) && frames == before);
    assert(!aic8800_netdev_work(&dev, now) && aic8800_netdev_deadline(&dev) == UINT64_MAX);
    room = 8; now += second; host.last_now = now;
    assert(aic8800_netdev_work(&dev, now) && aic8800_netdev_poll_at(&dev, now) && frames == before + 1);

    /* A lost link owes nothing; the next association brings its own limit, or none. */
    assert(aic8800_netdev_link_down(&dev, now) && aic8800_netdev_deadline(&dev) == UINT64_MAX);
    ++wifi.association_generation; wifi.ap_max_idle = 10;
    assert(aic8800_netdev_resume(&dev, now) && aic8800_netdev_poll_at(&dev, now));
    assert(aic8800_netdev_deadline(&dev) == now + 10 * 1024000ull / 2);
    assert(aic8800_netdev_link_down(&dev, now));
    ++wifi.association_generation; wifi.ap_max_idle = 0; before = frames;
    assert(aic8800_netdev_resume(&dev, now) && aic8800_netdev_poll_at(&dev, now));
    assert(aic8800_netdev_deadline(&dev) == UINT64_MAX && frames == before);
    puts("PASS idle Wi-Fi link: a frame within half the access point's idle period, restarted by traffic, held without room, none without a stated period");
    return 0;
}
