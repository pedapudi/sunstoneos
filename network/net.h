/* The SunstoneOS network task (docs/designs/network-stack.md 3.1 to 3.6; docs/network-task.md).
 *
 * One task owns a network device and every socket on it. It works in passes: the driver hands it the frames of one
 * receive transfer (net_rx, then net_rx_end), and net_pass then runs expired deadlines, reads the application's
 * socket indices, chooses frames for the device while it has room, and publishes the sockets' new indices. Nothing
 * here keeps a periodic timer; net_pass returns the next deadline.
 *
 * TCP is network/tcp and UDP is the task's own. lwIP supplies IPv4 routing, ARP, ICMP, fragment reassembly, DHCP and
 * DNS. lwIP keeps global state, so a process holds one net with lwIP; everything else here is per object.
 *
 * Addresses and ports are in host byte order. Frames are Ethernet II. */
#ifndef SUNSTONE_NETWORK_NET_H
#define SUNSTONE_NETWORK_NET_H

#include "sockring.h"
#include "tcp/tcp.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A network device (design 3.6). The task calls these from its own context only.
 *  - tx_room: frames the device accepts now.
 *  - tx_reserve: space for one frame of at most `bytes`, in the buffer the device transfers from; the same space
 *    again until tx_commit.
 *  - tx_commit: the reserved frame is `bytes` long and complete; priority is the sending socket's (0 to 7), for
 *    the device's access category.
 *  - tx_flush: start transferring the committed frames.
 * Received frames come the other way, by net_rx and net_rx_end. */
struct net_dev_ops {
    unsigned (*tx_room)(void *dev);
    uint8_t *(*tx_reserve)(void *dev, size_t bytes);
    void (*tx_commit)(void *dev, size_t bytes, unsigned priority);
    void (*tx_flush)(void *dev);
};

struct net_dev {
    const struct net_dev_ops *ops;
    void *ctx;
    uint8_t mac[6];
    uint16_t mtu;               /* Largest IPv4 packet; frames are 14 bytes longer. */
    /* The most bytes one receive transfer delivers, counting each frame 32 bytes longer than it is. Each frame
     * received makes at most one frame in reply, at most 30 bytes longer with its 2-byte record in the control ring
     * (an ICMP port unreachable quotes the datagram's IPv4 header and 8 bytes: 70 bytes for a 42-byte datagram), so
     * this bounds the replies one pass makes. The AIC8800's transfer is at most 57,344 bytes, and each frame in it
     * takes 60 bytes more (drivers/net/aic8800_runtime.c). */
    uint32_t rx_burst;
};

struct net_sock;

struct net_env {
    void *(*alloc)(void *ctx, size_t bytes);    /* Zeroed memory, or NULL. */
    void (*release)(void *ctx, void *memory, size_t bytes);
    /* Memory for socket rings and shared pages, which the application maps; NULL to use alloc. */
    void *(*shared_alloc)(void *ctx, size_t bytes);
    void (*shared_release)(void *ctx, void *memory, size_t bytes);
    void (*wake_app)(void *ctx, struct net_sock *s);   /* The application sleeps on s and has something to see. */
    void (*wake_task)(void *ctx);                      /* From any thread: net_notify queued work for the task. */
    void *ctx;
    uint8_t secret[16];         /* From entropy: TCP's sequence numbers, and lwIP's random numbers. */
};

struct net_params {
    struct stcp_params tcp;
    uint32_t quantum;           /* Deficit round robin's allowance per round, in bytes: one full frame. */
};

void net_params_default(struct net_params *p);

/* LWIP_SINGLE_NETIF permits one owner. A competing create returns NULL even while the
 * link is down. Before destroy, stop device callbacks and retire all socket users. */
struct net *net_create(const struct net_env *env, struct net_dev *dev, const struct net_params *params);
void net_destroy(struct net *n);

/* Addressing: a fixed address, or DHCP. net_address is 0 until one is set or leased. */
void net_set_address(struct net *n, uint32_t addr, uint32_t mask, uint32_t gateway);
void net_dhcp_start(struct net *n, uint64_t now);
/* DHCP's INIT-REBOOT (RFC 2131 3.2, 4.3.2): ask for the address the board held on this network, in place of a
 * discovery. A server that does not know it answers NAK, and one that does not answer within lwIP's two reboot
 * attempts (1 s and 2 s) leaves the client to discover. A zero address is net_dhcp_start. */
void net_dhcp_start_reboot(struct net *n, uint64_t now, uint32_t address);
/* Link loss and recovery: net_link_down tears down IPv4/DHCP/DNS/ARP/reassembly state and fails open TCP and UDP
 * sockets with STCP_ERR_LINK_LOST while leaving listeners bound; net_link_up brings the interface link back up so
 * DHCP or a fixed address can acquire a new address. */
void net_link_down(struct net *n, uint64_t now);
void net_link_up(struct net *n, uint64_t now);
uint32_t net_address(const struct net *n);
/* The time client's declared server (network/sntp.h), tried after the servers DHCP option 42 lists. */
void net_time_server(struct net *n, uint32_t addr, uint16_t port);

/* The network owner publishes the board's name and services under it by multicast DNS and DNS-SD once it has an address.
 * The inputs are copied. Stop queues the goodbye while the interface is still up. The owner drains the control frames
 * before parking the transport. The name is one DNS label; the first service or hold sets it, and every service's
 * instance carries it (a conflict adds a suffix to both). A service's type is "_name._tcp" or "_name._udp" with at most
 * NET_MDNS_TYPE_MAX - 1 characters of name; its text is at most NET_MDNS_TXT_MAX bytes of TXT strings, each after its length
 * byte. Those bounds and the number of services (MDNS_MAX_SERVICES) size one announcement to the packet that carries it. */
#define NET_SSH_NAME_MAX 63u
#define NET_MDNS_TYPE_MAX 16u
#define NET_MDNS_TXT_MAX 100u
bool net_ssh_discovery(struct net *n, const char *name, uint16_t port, uint64_t run, const uint8_t fingerprint[32]);
bool net_ssh_hostname(struct net *n, const char *requested, char name[NET_SSH_NAME_MAX + 1]);
void net_ssh_discovery_stop(struct net *n);
/* Publish a service, or with a NULL type only hold the name (port and text then 0): the handle, at least 0, or -1 when the
 * arguments are not valid or every place is taken. */
int net_mdns_publish(struct net *n, const char *name, const char *type, uint16_t port, const uint8_t *txt, size_t txt_bytes);
void net_mdns_unpublish(struct net *n, int handle);
/* Withdraw every record, the SSH listener's and the services', with the goodbye, and stop the responder. */
void net_mdns_close(struct net *n);
bool net_control_pending(const struct net *n);
/* DNS through lwIP: done is called with the address, or 0 on failure, from net_resolve itself when the name is
 * cached, else from a later pass. */
void net_resolve(struct net *n, const char *name, void (*done)(void *ctx, uint32_t addr), void *ctx, uint64_t now);

/* Owner context only. Send one IPv4 echo and match the reply by address and a
 * unique echoed nonce. done(ctx, addr) reports a reply, done(ctx, 0) a failure.
 * Cancel detaches all DNS and echo callbacks with this context before returning. */
void net_echo(struct net *n, uint32_t addr, void (*done)(void *, uint32_t), void *ctx, uint64_t now);
void net_query_cancel(struct net *n, void *ctx);
uint32_t net_gateway(const struct net *n);
/* The first DNS server the lease gave (host order), 0 without one. Called from the task that runs the network, as lwIP is. */
uint32_t net_dns_server(const struct net *n);

/* The driver's upcalls: each frame of a receive transfer, valid only during the call, then the transfer's end. */
void net_rx(struct net *n, const uint8_t *frame, size_t len, uint64_t now);
void net_rx_end(struct net *n, uint64_t now);
/* One pass; returns the next deadline, or UINT64_MAX. */
uint64_t net_pass(struct net *n, uint64_t now);
/* From any thread: the application published on s while the task's flag was set (sockring.h rule 3). */
void net_notify(struct net *n, struct net_sock *s);

/* Sockets, opened and closed in the task's context, which runs a pass afterwards to send what they produced. A NULL
 * opts takes every default. */
struct net_sock_opts {
    uint32_t tx_size, rx_size;  /* Ring sizes (SO_SNDBUF, SO_RCVBUF); 0 for 1 MiB. */
    uint8_t priority;           /* SO_PRIORITY, 0 to 7: strict priority between levels. */
    bool nodelay, keepalive;
};

struct net_sock *net_tcp_connect(struct net *n, uint32_t addr, uint16_t port, const struct net_sock_opts *o,
                                 uint64_t now);
struct net_sock *net_tcp_listen(struct net *n, uint16_t port, const struct net_sock_opts *o, unsigned backlog);
/* A queued connection, or NULL. The listener's RX index counts the connections queued, so an application waits for
 * one with SS_WAIT_RX. */
struct net_sock *net_tcp_accept(struct net_sock *listener);
struct net_sock *net_udp_open(struct net *n, uint16_t port, const struct net_sock_opts *o);
void net_udp_connect(struct net_sock *s, uint32_t addr, uint16_t port);
/* The application's last use. A stream socket sends what its TX ring holds, then a FIN. */
void net_sock_close(struct net_sock *s);
/* What the application maps: the shared page and the two rings. */
struct ss_shared *net_sock_shared(struct net_sock *s, uint8_t **tx, uint8_t **rx);
struct stcp_conn *net_sock_tcp(struct net_sock *s);
uint16_t net_sock_port(const struct net_sock *s);
/* The application that sleeps on a socket, which env->wake_app identifies by it; NULL until set. Set in the task's
 * context. A socket that net_tcp_accept returns has its listener's. */
void net_sock_set_app(struct net_sock *s, void *app);
void *net_sock_app(const struct net_sock *s);

struct net_stats {
    uint64_t rx_frames, rx_batches, tx_frames, passes, rx_bytes, tx_bytes;
    uint64_t to_lwip, from_lwip, control_dropped;
    uint64_t udp_rx_dropped, unroutable, arp_waits;
};
void net_stats(const struct net *n, struct net_stats *out);

#endif
