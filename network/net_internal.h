/* State shared by the network task's files (net.c, net_lwip.c). */
#ifndef SUNSTONE_NET_INTERNAL_H
#define SUNSTONE_NET_INTERNAL_H

#include "net.h"
#ifdef SUNSTONE_SYSINFO_NET
#include "net-observe.h"
#endif

#include <stdatomic.h>

enum sock_kind { SK_TCP, SK_LISTEN, SK_UDP, SK_CONTROL };
enum flow_list { FL_NONE, FL_NEW, FL_OLD, FL_PARKED };

#define PRIORITIES 8
#define UDP_BUCKETS 64

struct net_sock {
    struct net *net;
    enum sock_kind kind;
#ifdef SUNSTONE_SYSINFO_NET
    struct ss_obs_writer obs;
#endif
    uint8_t prio;

    /* Output scheduling (design 3.5 step 1). */
    struct net_sock *flow_next;
    int32_t deficit;
    enum flow_list list;

    /* The shared page and the kernel's side of its protocol. */
    struct ss_shared *sh;
    struct ss_kernel k;
    bool mapped;                /* The application has the page: accepted, connected or opened. */
    bool polled, dirty, app_closed, freed_conn, shutdown_sent;
    bool faulted;               /* Stop polling the rings after invalid indices or terminal UDP link loss. */
    struct net_sock *poll_next, *dirty_next, *grave_next, *acc_next;
    struct net_sock *all_next, *all_prev;   /* Every socket, for net_destroy. */
    struct net_sock *_Atomic notify_next;
    atomic_bool notify_queued;
    void *app;                  /* Who wake_app wakes for this socket (net_sock_set_app); an accepted socket inherits it. */

    /* TCP. */
    struct stcp_conn *c;
    uint64_t tx_committed;      /* Stream bytes given to TCP. */
    uint64_t rx_given;          /* Stream bytes the application read, passed on to TCP. */
    /* Listener. */
    struct stcp_listener *l;
    struct net_sock_opts opts;
    struct net_sock *acc_head, *acc_tail;   /* Accepted by TCP, not yet by the application. */
    /* UDP. */
    uint16_t lport, rport;
    uint32_t raddr;
    struct {
        uint32_t dst;
        uint16_t offset, bytes, id;
        uint8_t header[SS_UDP_HEADER_BYTES];
    } udp_tx;                  /* Published ring record stays owned by the sender across all its fragments. */
    struct net_sock *udp_next;
    void *pcb;                  /* UDP: lwIP's PCB that holds the port, so lwIP's own clients do not take it. */
    size_t ring_bytes;          /* UDP and listener: the size of the shared block. */
    uint8_t *block;
};

struct flist {
    struct net_sock *head, *tail;
};

struct net {
    struct net_env env;
    struct net_params p;
    struct net_dev *dev;
    struct stcp_stack *tcp;
    uint32_t addr;
    uint16_t ip_id, next_port;

    struct flist fresh[PRIORITIES], old[PRIORITIES];
    struct net_sock *parked;
    struct net_sock *polled, *dirty, *graves;
    struct net_sock *_Atomic notified;
    struct net_sock control;    /* Frames lwIP makes, and owed TCP resets, as one flow. */
    uint8_t *control_ring;
    uint32_t control_size;
    uint64_t control_head, control_tail;
    struct net_sock *udp[UDP_BUCKETS];
    struct net_sock *listeners, *all;
    bool accept_waiting;
    uint64_t now;
    struct net_stats stats;
};

/* net.c */
void net_tcp_input(struct net *n, uint32_t src, uint32_t dst, const uint8_t *seg, size_t len);
bool net_udp_input(struct net *n, uint32_t src, uint32_t dst, const uint8_t *dgram, size_t len);
void net_control_frame(struct net *n, const void *frame, size_t len);
void net_arp_changed(struct net *n);
void net_address_changed(struct net *n, uint32_t addr);

/* net_lwip.c */
bool net_lwip_init(struct net *n);
void net_lwip_fini(struct net *n);
void net_lwip_input(struct net *n, const uint8_t *frame, size_t len);
void net_lwip_static(struct net *n, uint32_t addr, uint32_t mask, uint32_t gw);
void net_lwip_dhcp(struct net *n);
void net_lwip_dhcp_reboot(struct net *n, uint32_t address);
void net_lwip_link_down(struct net *n);
void net_lwip_link_up(struct net *n);
/* Run elapsed timers before output. Include cyclic deadlines after output
 * because sending a frame can start the first ARP lookup on an idle link. */
uint64_t net_lwip_timers(uint64_t now);
uint64_t net_lwip_cyclic_deadline(uint64_t next);
size_t net_lwip_timer_frames(void);
/* 1: mac holds the next hop's address; 0: an ARP request went out and the caller must wait; -1: no route. */
int net_lwip_next_hop(struct net *n, uint32_t dst, uint8_t mac[6]);
/* UDP ports are lwIP's, shared with its DHCP and DNS clients: port 0 picks a free ephemeral one. NULL when taken. */
void *net_lwip_udp_bind(uint16_t *port);
void net_lwip_udp_unbind(void *pcb);
void net_lwip_resolve(struct net *n, const char *name, void (*done)(void *ctx, uint32_t addr), void *ctx);

#endif
