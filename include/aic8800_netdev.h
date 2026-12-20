/* The AIC8800 as the network task's device (network/net.h struct net_dev), run by the radio owner on its own task
 * beside the radio's interrupt (docs/designs/network-stack.md 3.1). Each poll steps the transport, hands the received
 * transfer's frames through reordering to net_rx and ends the transfer with net_rx_end, then runs net_pass when it is
 * due. The pass builds frames in place in the data worker's request (aic8800_data_reserve and aic8800_data_commit).
 * The owner sleeps until the radio's interrupt, a wake from net_notify or the earliest of aic8800_netdev_deadline and
 * the transport's own deadline. */
#ifndef SUNSTONE_AIC8800_NETDEV_H
#define SUNSTONE_AIC8800_NETDEV_H
#include "aic8800_sdio_transport.h"
#include "aic8800_dispatch.h"
#include "aic8800_address_trace.h"
#include "aic8800_tcp_trace.h"
#include "FreeRTOS.h"
#include "task.h"
#include "../network/net.h"
#include "../network/reorder.h"
#include <stdatomic.h>
/* The largest MPDU this station accepts, the most one held MPDU's subframes take (aic8800_netdev.c reorder_init). */
#define AIC8800_MPDU_BYTES 11454u
/* The radio's network: its transport and dispatcher, a fixed IPv4 address or DHCP, and the entropy the network's
 * secret comes from. */
struct aic8800_network_config {
    struct aic8800_sdio_transport *transport;
    struct aic8800_dispatch *dispatcher;
    uint8_t address[4],netmask[4],gateway[4]; /* the fixed address, when dhcp is zero */
    uint64_t tx_timeout; /* a frame's bound on the bus, in the transport's counter units */
    /* Exact 1 on success; production cryptographic entropy. random32 may return 0 for a temporary refusal; any other
     * failure refuses activation. */
    int (*random32)(void *,uint32_t *);
    void *entropy_context;
    uint64_t entropy_record; /* the entropy qualification record the station admitted */
    uint8_t dhcp;
    uint32_t lease_hint; /* with dhcp: the address this station held on this network, to ask for again (INIT-REBOOT); 0 for none */
    TickType_t address_timeout; /* the bound on acquiring an address by DHCP */
    /* The time client's declared server (network/sntp.h), tried after DHCP option 42's; time_port 0 for none. */
    uint8_t time_server[4];
    uint16_t time_port;
};
struct aic8800_netdev {
    struct aic8800_sdio_transport *transport;
    struct aic8800_dispatch *dispatcher;
    struct net *net;
    struct net_dev dev;
    struct reorder reorder;
    struct aic8800_address_trace address_trace; /* DHCP and DNS frames as they pass (aic8800_address_trace.h) */
    TaskHandle_t owner,client;
    uint64_t generation,tx_timeout,now;
    uint64_t next;     /* net_pass's next deadline in microseconds; 0 runs a pass at the next poll */
    atomic_uint wake;  /* net_notify asked for a pass (any core) */
    uint8_t initialized,failed,parked,link_lost;
    /* Addressing configuration saved at activate so resume after reassociation restarts DHCP or static IPv4. */
    uint8_t dhcp,address[4],netmask[4],gateway[4];
    uint32_t lease_hint;
    /* The last pass ran out of room for frames: its room was used up or a reserve was refused. A pass follows as soon
     * as the data worker has room again, since nothing else would send what the stack still holds. */
    uint8_t starved,refused;
    uint64_t keepalive; /* when an idle station next owes its access point a frame, UINT64_MAX without a stated limit */
    unsigned room;     /* the room the current pass was given, less the frames it committed */
    unsigned received; /* frames handed to net_rx since the last net_rx_end */
    const uint8_t *frame; /* the frame being built (tx_reserve) */
    /* Counts since activation: Ethernet frames handed to net_rx, frames dropped while parked or with no memory to
     * hold them, A-MSDU subframes after the first, received transfers ended (net_rx_end), frames committed and frames
     * the data worker refused. Reordering counts its own (struct reorder) and the data worker its transfers. */
    uint64_t rx_frames,rx_dropped,rx_subframes,rx_transfers,tx_frames,tx_refused;
    uint64_t sent_base; /* the data worker's frames_sent at activation */
    /* Measurement, set by the radio client's image when it keeps a timeline (apps/os/board-radio.c): the TCP order and
     * acknowledgements of the frames handed to net_rx and committed (aic8800_tcp_trace.h). */
    uint8_t trace,trace_based;
    struct aic8800_tcp_trace tcp;
    /* The data worker's counts when the measurement began, and its transfers not yet confirmed (aic8800_netdev.c
     * trace_progress). */
    uint64_t expired_base,confirm_base,transfer_base,transfer_seen,confirmed_frames;
#define AIC8800_NETDEV_TRANSFERS 64u
    struct { uint64_t count,frames; } transfer[AIC8800_NETDEV_TRANSFERS];
    unsigned transfer_head,transfer_tail;
    /* The host's frames in the chip, put on the bus and not yet confirmed: the most over the sampler's interval. */
    uint32_t in_chip_max;
#ifdef SUNSTONE_RADIO_CEILING
    /* The driver-level measurement (aic8800_ceiling.h), set by the radio owner after activation, or NULL. While it
     * transmits it packs its own datagrams and no pass runs; while it receives it takes the peer's datagrams. */
    struct aic8800_ceiling *ceiling;
#endif
};
/* On the owner task, with the transport idle and the data port open (aic8800_transport_attachment_ready). The
 * network's secret takes four words from config->random32; DHCP starts when config->dhcp asks for it, otherwise the
 * fixed address is set. client is the task woken for its sockets (net_env wake_app). */
int aic8800_netdev_activate(struct aic8800_netdev *,const struct aic8800_network_config *config,TaskHandle_t owner,
    TaskHandle_t client);
/* One owner pass; 0 once the device has failed. poll_at uses the caller's
 * timestamp so the wake reads the clock once. */
int aic8800_netdev_poll(struct aic8800_netdev *);
int aic8800_netdev_poll_at(struct aic8800_netdev *,uint64_t now);
/* Work for the owner's next pass at now (microseconds), and its next deadline (UINT64_MAX for none). */
int aic8800_netdev_work(const struct aic8800_netdev *,uint64_t now);
uint64_t aic8800_netdev_deadline(const struct aic8800_netdev *);
/* Stops passes: received frames, those reordering holds among them, are dropped and nothing new is sent. 1 once no
 * transfer of ordinary frames remains. */
int aic8800_netdev_park(struct aic8800_netdev *);
/* Tears down IPv4/DHCP/DNS/ARP/reorder state on link loss and parks the device without faulting; 1 once no ordinary
 * transfer remains. */
int aic8800_netdev_link_down(struct aic8800_netdev *,uint64_t now);
/* Resumes the network task on a newly authorized association generation after link loss, restarting DHCP or static IPv4. */
int aic8800_netdev_resume(struct aic8800_netdev *,uint64_t now);
/* Frames packed in the data worker and not yet on the bus, and frames put on the bus since activation. */
unsigned aic8800_netdev_tx_depth(const struct aic8800_netdev *);
uint64_t aic8800_netdev_sent(const struct aic8800_netdev *);
#endif
