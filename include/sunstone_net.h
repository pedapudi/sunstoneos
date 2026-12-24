#ifndef SUNSTONE_NET_H
#define SUNSTONE_NET_H
/* The radio client's requests to the network task and their replies (apps/os/board-radio.c task_submit and
 * task_receive), and the network's configuration with the tasks that run it. */
#include "aic8800_netdev.h"
#include "aic8800_data.h"
/* Inline radio diagnostic messages carry one AIC8800 frame's UDP payload.
 * Application sockets use the lengths in the shared-ring API. */
#define SUNSTONE_NET_BYTES (AIC8800_DATA_ETHERNET_BYTES - 14u - 20u - 8u)
#define SUNSTONE_NET_NAME_BYTES 254u /* a resolved name, at most 253 bytes, and its terminator */
enum sunstone_net_operation { SUNSTONE_NET_OPEN_UDP=0,SUNSTONE_NET_OPEN_TCP=1,SUNSTONE_NET_CONNECT=2,
    SUNSTONE_NET_SEND=3,SUNSTONE_NET_RECEIVE=4,SUNSTONE_NET_CLOSE=5,SUNSTONE_NET_RESOLVE=8 };
enum sunstone_net_result { SUNSTONE_NET_OK,SUNSTONE_NET_INVALID,SUNSTONE_NET_BUSY,SUNSTONE_NET_TIMEOUT,
    SUNSTONE_NET_IO,SUNSTONE_NET_LINK_LOST,SUNSTONE_NET_ADDRESS_LOST,SUNSTONE_NET_CANCELED };
struct sunstone_net_request {
    enum sunstone_net_operation operation;
    uint64_t handle;
    TickType_t timeout;
    uint8_t address[4];uint16_t port,bytes;
    uint8_t payload[SUNSTONE_NET_BYTES];
};
struct sunstone_net_reply {
    enum sunstone_net_result result;
    uint64_t ticket,handle;
    int stack_result;
    uint16_t bytes,port;uint8_t address[4];
    uint8_t payload[SUNSTONE_NET_BYTES];
};
/* An OS service's call on the network task (an SSH server's listening socket, for example). The selected link owner runs the
 * network task and performs the call in its own context (apps/os/board-radio.c serve_calls), once the network has
 * started; the service moves bytes on the socket's rings from its own task, as the radio's client does.
 *  - LISTEN: a TCP listener on port with backlog, whose connections get rings of ring_bytes each way; the listener's
 *    RX index counts the connections queued. sock, shared, tx and rx return it. The owner sets handle to 1
 *    once it tries to open the listener, including if the port cannot be bound.
 *  - ACCEPT: a queued connection of the listener sock, or result 0 when none is queued; sock, shared, tx and rx
 *    return it.
 *  - CONNECT: a connection to address (host order) and port with rings of ring_bytes each way; sock, shared, tx and rx
 *    return it before the peer has answered. The ring takes bytes at once, and its status says whether the peer accepted
 *    (SS_ST_CONNECTED) or the attempt failed (SS_ST_ERROR). Result 0 when the network has no address: the caller may
 *    have another way to do its work, so it is not kept waiting.
 *  - CLOSE: the service's last use of sock.
 *  - UDP: a UDP socket on port (0: an ephemeral port; a port that is taken fails the call) with rings of ring_bytes
 *    each way (network/sockring.h ss_sock_sendto),
 *    once the network has its address, so that no datagram leaves from 0.0.0.0. On success, sock, shared, tx and rx
 *    return the socket and handle returns the bound local port. The requested port stays unchanged for reopen.
 *  - SSH_HOSTNAME: read the current mDNS name into hostname, or replace it with name and re-probe.
 *    hostname holds at least 64 bytes.
 *  - UNDISCOVER_SSH: withdraw the SSH records when the service stops.
 *  - MDNS_PUBLISH: publish the service of type (name, say "_http._tcp") at port with the TXT strings in txt, each after its
 *    length byte, txt_bytes in all, under the board's name, which the call carries as name when no record of the name
 *    exists yet; a NULL type holds the name alone. handle returns the service's place; result 0 when the arguments are
 *    refused, every place is taken or the network does not serve.
 *  - MDNS_UNPUBLISH: withdraw the service handle.
 *  - DISCOVER_SSH: publish name, port and fingerprint using DNS-SD and the boot's epoch. Zero serve_until keeps the
 *    ordinary serve bound; no OS caller sets another.
 *  - WIFI_STATUS: refresh the shell's status record (apps/os/wifi-status.h); online, ask the
 *    firmware once for the station's signal and rate (radio-bench.c radio_bench_station_ask) and publish again with the
 *    answer. result 1 when done, 0 when the answer did not come by deadline (the deadline clock, microseconds; the first
 *    record stands). handle is the call's own state.
 * The listener and its connections wake task. The caller keeps the call's memory until state is
 * SUNSTONE_NET_CALL_DONE, and the owner notifies task when it is. */
enum sunstone_net_call_op { SUNSTONE_NET_CALL_LISTEN=1,SUNSTONE_NET_CALL_ACCEPT,SUNSTONE_NET_CALL_CLOSE,
    /* 4 was ENTROPY, which the CE owner now serves directly (apps/os/ce.c); the later values keep their numbers. */
    SUNSTONE_NET_CALL_UDP=5,SUNSTONE_NET_CALL_LOOKUP,SUNSTONE_NET_CALL_PING,
    SUNSTONE_NET_CALL_END_SERVE,SUNSTONE_NET_CALL_DISCOVER_SSH,SUNSTONE_NET_CALL_UNDISCOVER_SSH,
    SUNSTONE_NET_CALL_SSH_HOSTNAME,SUNSTONE_NET_CALL_WIFI_SCAN,SUNSTONE_NET_CALL_WIFI_UPDATE,
    SUNSTONE_NET_CALL_CONNECT,SUNSTONE_NET_CALL_MDNS_PUBLISH,SUNSTONE_NET_CALL_MDNS_UNPUBLISH,
    SUNSTONE_NET_CALL_WIFI_STATUS };
#define SUNSTONE_NET_CALL_POSTED 1u
#define SUNSTONE_NET_CALL_DONE 2u
#define SUNSTONE_NET_CALL_CANCEL 3u
struct net_sock;
struct ss_shared;
struct os_wifi_scan;
struct os_wifi_update;
/* A blocking lookup leaves release_owner NULL. DONE ends the loan and
 * wakes only the OS wait. For asynchronous queries the link owner also
 * gives task notification 0 and drops its reference through release_owner.
 * Only canceled changes across tasks before DONE. */
struct sunstone_net_query {
    const char *name;
    uint64_t deadline, sent, elapsed;
    uint32_t address;
    unsigned phase;
    atomic_bool canceled;
    enum sunstone_net_result status;
    void (*release_owner)(struct sunstone_net_query *);
};
struct sunstone_net_call {
    struct sunstone_net_call *next;
    _Atomic unsigned state;
    enum sunstone_net_call_op op;
    TaskHandle_t task;
    uint32_t address;uint16_t port;unsigned backlog;uint32_t ring_bytes;
    struct net_sock *sock;
    struct ss_shared *shared;uint8_t *tx,*rx;
    struct sunstone_net_query *query;
    const char *name;
    char *hostname;
    uint8_t fingerprint[32];
    const char *type;
    const uint8_t *txt;size_t txt_bytes;
    int handle;
    uint64_t serve_until;
    uint64_t deadline;
    struct os_wifi_scan *wifi_scan;
    const struct os_wifi_update *wifi_update;
    int result;     /* 1 done, 0 refused or none queued */
};
/* 1 when posted: the first call starts the selected link, and a call posted while it starts waits for it. 0 when this
 * image runs no network owner, or the owner has ended. */
int sunstone_net_call_post(struct sunstone_net_call *c);
/* Cancel an application open or advertisement. Wait for DONE before reuse.
 * If the owner already performed it, close the returned socket or service. */
void sunstone_net_call_cancel(struct sunstone_net_call *c);
/* A caller that waits for a posted call lends the link owner its priority while it waits, when it runs above the owner
 * (include/os_priority_order.h): sunstone_net_call_lend before the wait, and sunstone_net_call_lend_end with its result
 * once the caller stops waiting. */
int sunstone_net_call_lend(void);
void sunstone_net_call_lend_end(int lent);
/* The selected link's resolver wait in microseconds, or zero when the caller must supply one. */
uint64_t sunstone_net_query_timeout_us(void);
void sunstone_net_query_cancel(struct sunstone_net_query *);
/* The kernel call of a service's socket rings (network/sockring.h rule 3): the network task reads s at its next pass. */
void sunstone_net_call_notify(struct net_sock *s);
/* bootstrap: the radio owner, which runs the network task; clients[0]: the task woken for its sockets. */
struct sunstone_net_config {
    struct aic8800_network_config network;
    TaskHandle_t bootstrap,clients[1];
};
#endif
