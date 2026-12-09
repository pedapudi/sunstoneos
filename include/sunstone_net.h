#ifndef SUNSTONE_NET_H
#define SUNSTONE_NET_H
#include "aic8800_network.h"
#include "FreeRTOS_Sockets.h"
#include "task.h"
#include <stdatomic.h>
#define SUNSTONE_NET_CLIENTS 4u
#define SUNSTONE_NET_SOCKETS 4u
#define SUNSTONE_NET_BYTES 1472u
#define SUNSTONE_NET_STACK_WORDS 4096u
#define SUNSTONE_NET_NAME_BYTES 254u
enum sunstone_net_operation { SUNSTONE_NET_OPEN_UDP,SUNSTONE_NET_OPEN_TCP,SUNSTONE_NET_CONNECT,
    SUNSTONE_NET_SEND,SUNSTONE_NET_RECEIVE,SUNSTONE_NET_CLOSE,SUNSTONE_NET_EVENT,SUNSTONE_NET_ADDRESS,SUNSTONE_NET_RESOLVE,
    SUNSTONE_NET_LISTEN,SUNSTONE_NET_ACCEPT };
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
    struct aic8800_dispatch_event event; /* Filled only for EVENT replies. */
    uint16_t bytes,port;uint8_t address[4];
    uint8_t payload[SUNSTONE_NET_BYTES];
};
struct sunstone_net_message {struct sunstone_net_request request;uint64_t ticket,deadline_us;unsigned client;TickType_t submitted;};
struct sunstone_net_client {
    TaskHandle_t task;
    uint64_t next_ticket;atomic_uint_fast64_t pending;
    QueueHandle_t reply_queue;StaticQueue_t queue;
    uint8_t storage[sizeof(struct sunstone_net_reply)];
};
struct sunstone_net_socket {
    Socket_t socket;
    uint64_t handle;
    unsigned client;
    atomic_uint disposed;
    atomic_uint bound_event;
    atomic_uintptr_t disposal_address;
    uint8_t tcp,bound,closing,uncertain;
    /* One listener reserves a ledger entry for its backlog-one child. The
     * reservation survives accepted-child disposal until the listener closes. */
    uint8_t listening,accepted;
    unsigned parent; /* Reserved child's listener index plus one, or zero. */
};
enum sunstone_net_accept_state {SUNSTONE_ACCEPT_IDLE,SUNSTONE_ACCEPT_START,
    SUNSTONE_ACCEPT_RUNNING,SUNSTONE_ACCEPT_DONE,SUNSTONE_ACCEPT_CANCEL,SUNSTONE_ACCEPT_CANCELED};
struct sunstone_net_accept {
    atomic_uint state;
    enum sunstone_net_operation operation;
    unsigned listener,child;
    TickType_t submitted,timeout;
    uint64_t deadline_us;
    Socket_t socket;
    struct freertos_sockaddr peer;
    int result;
};
enum sunstone_net_dns_state {SUNSTONE_DNS_IDLE,SUNSTONE_DNS_START,SUNSTONE_DNS_WAIT,
    SUNSTONE_DNS_DONE,SUNSTONE_DNS_CANCEL,SUNSTONE_DNS_CANCELED};
struct sunstone_net_dns {
    char name[SUNSTONE_NET_NAME_BYTES];
    TickType_t submitted,timeout;
    uint64_t deadline_us;
    atomic_uint_fast64_t ticket; /* Identity is immutable until the IP-task fence. */
    uint32_t address;
    atomic_uint state,callback_ready;
    atomic_uint_fast64_t cancel_requested;
    /* IP task only after START: attempts issued, and whether the latest one had the full attempt interval (an attempt
     * shortened to the request's deadline is the last). */
    uint8_t attempts,attempt_full;
};
struct sunstone_net_pending {struct sunstone_net_message message;unsigned slot;uint8_t active,started,deadline_seen;};
/* A native provider binds its already-admitted transport interrupt to owner.
 * It also supplies the earliest transport/protocol deadline in counter
 * microseconds, or zero when no timer is pending. Binding must establish IRQ
 * route, publication, rearm and retirement ownership; a nonzero declaration
 * alone grants no hardware access. bind, deadline_us and work_pending are
 * required together. The native A733 event image supplies all three through
 * its retained SDIO binding; an unbound composition keeps its reference. */
struct sunstone_net_event_source {
    int (*bind)(void *,TaskHandle_t owner);
    uint64_t (*deadline_us)(void *);
    int (*work_pending)(void *); /* 1 ready work, 0 await event, -1 retained fault. */
    void *context;
};
struct sunstone_net_config {
    struct aic8800_network_config network;
    TaskHandle_t bootstrap,clients[SUNSTONE_NET_CLIENTS];
    struct sunstone_net_event_source events;
};
struct sunstone_net {
    struct aic8800_network network;
    struct sunstone_net_config config;
    struct sunstone_net_client clients[SUNSTONE_NET_CLIENTS];
    struct sunstone_net_socket sockets[SUNSTONE_NET_SOCKETS];
    struct sunstone_net_pending pending[SUNSTONE_NET_CLIENTS];
    struct sunstone_net_dns dns[SUNSTONE_NET_CLIENTS];
    struct sunstone_net_accept accept[SUNSTONE_NET_CLIENTS];
    atomic_uint_fast64_t cancel[SUNSTONE_NET_CLIENTS];
    QueueHandle_t requests;StaticQueue_t request_queue;
    uint8_t request_storage[SUNSTONE_NET_CLIENTS*sizeof(struct sunstone_net_message)];
    StaticTask_t task;StackType_t stack[SUNSTONE_NET_STACK_WORDS];TaskHandle_t worker;
    uint64_t next_handle;
    uint64_t transport_due_us; /* The matured provider deadline awaiting one service pass. */
    /* Why the owned wait (sunstone_net_wait_owned) last returned: 1 the provider reported work, 2 a client request
     * queued, 3 a matured provider deadline, 4 a request's bound passed, 5 notified with no deadline, 6 notified before
     * the deadline, 7 the deadline. For the radio's event timeline (radio_timeline.h). */
    uint8_t wake_cause;
    atomic_uint activation,failed,client_gate,offline;
    atomic_uint ip_waiters; /* Client bits armed before a possibly full IP queue. */
    atomic_uint client_gate_waiters; /* Client bits; bit CLIENTS names the owned worker. */
    /* IP task writes, the owner reads for its record: DNS attempts issued to the stack, and those issued again after
     * an attempt went unanswered. */
    atomic_uint dns_lookups,dns_retries;
    uint8_t initialized,owned_poll,event_bound;
};
/* Trusted initialization before scheduling. Configuration and task identities
 * are copied; radio and entropy contexts remain pinned. Activation transfers
 * exclusive radio ownership from the declared bootstrap task to this worker.
 * No API call exposes stack socket pointers or borrowed application buffers.
 * EVENT copies one ordered radio event, including after link revocation. A late
 * reply preserves that copied event with TIMEOUT; receipt does not authorize RF. */
/* LISTEN accepts a bound TCP handle, zero bytes/address/port, and fixed backlog
 * one. Only one listener exists at a time. ACCEPT takes that listener handle and
 * returns a distinct client-owned child handle plus copied peer IPv4/port. Each
 * listener permits one successful accept. LISTEN/ACCEPT execute in the IP task;
 * cancellation, deadlines and address loss fence that handoff before replying.
 * A late accepted child remains closeable in the non-OK reply. CLOSE of the
 * listener fences unaccepted children; accepted children need their own CLOSE. */
int sunstone_net_init(struct sunstone_net *,const struct sunstone_net_config *);
/* Running-task admission for a native radio session. The current task must be
 * config.bootstrap and remains the only radio/socket polling owner. Creates
 * the same bounded queues without creating another worker or transferring
 * radio ownership. All storage is retained through failure. */
int sunstone_net_init_owned(struct sunstone_net *,const struct sunstone_net_config *);
/* One nonblocking network/socket iteration on the recorded task. The owning
 * session must authenticate its actual platform lifetime before each call;
 * after revocation, fault the network before calling to drain copied replies. */
int sunstone_net_poll_owned(struct sunstone_net *);
/* Only an owner whose event provider bound successfully may block here. */
int sunstone_net_wait_owned(struct sunstone_net *);
int sunstone_net_activate(struct sunstone_net *);
/* Owned polling only; every socket, pending request and unread reply must be
 * disposed before closing admission. Reopening also requires NetworkUp. */
int sunstone_net_offline(struct sunstone_net *);
int sunstone_net_resume(struct sunstone_net *);
int sunstone_net_submit(struct sunstone_net *,const struct sunstone_net_request *,uint64_t *ticket);
int sunstone_net_receive(struct sunstone_net *,struct sunstone_net_reply *,TickType_t wait);
/* Current client only; request cancellation of its outstanding ticket. An
 * already completed reply remains authoritative. DNS storage remains busy
 * until the sole IP task acknowledges callback cancellation. */
int sunstone_net_cancel(struct sunstone_net *,uint64_t ticket);
/* Hints only: authoritative queue, socket and transport state is rechecked.
 * A transport's ISR calls the FromISR form after latching its event. */
void sunstone_net_event(void);
void sunstone_net_event_from_isr(BaseType_t *woken);
/* FreeRTOS+TCP's supported socket-free override; invoked after its socket's
 * buffers/event group are disposed. Applications must not call it. */
void sunstone_net_stack_free(void *);

/* SNTP time source (RFC 4330) over the copied socket requests above. */
#define SUNSTONE_SNTP_PORT 123u
#define SUNSTONE_SNTP_BYTES 48u
#define SUNSTONE_SNTP_ATTEMPTS 8u
/* UTC at an instant of the caller's monotonic microsecond clock. */
struct sunstone_sntp_time {
    uint64_t unix_us;       /* UTC microseconds since 1970-01-01 at local_us. */
    uint64_t local_us;      /* Caller clock when the reply was received. */
    uint64_t round_trip_us; /* Request-to-reply time less server processing. */
    uint8_t stratum, leap;  /* Server stratum 1..15; leap indicator 0..2. */
};
/* Build a version 4 client request whose transmit timestamp is the random
 * nonce; the server echoes it as the originate timestamp. */
void sunstone_sntp_request(uint8_t packet[SUNSTONE_SNTP_BYTES],const uint8_t nonce[8]);
/* Validate a server reply to the request carrying nonce, sent at sent_us and
 * received at received_us. 1 valid; 0 not a reply to that request, to be
 * ignored; -1 a refused reply: kiss-o'-death or other stratum 0, unsynchronized
 * leap indicator, wrong version or mode, zero or reversed server timestamps,
 * or a round trip that is negative or above max_round_trip_us. The time is
 * the server transmit time plus half the round trip, at received_us. */
int sunstone_sntp_reply(const uint8_t *reply,size_t bytes,const uint8_t nonce[8],uint64_t sent_us,
    uint64_t received_us,uint64_t max_round_trip_us,struct sunstone_sntp_time *);
/* RTC feed: fill an RTC_REQUEST_SET for the UTC second containing now_us
 * (day 1 is 1970-01-01, packed hour/minute/second) for the registered RTC
 * client to submit with rtc_service_submit. Refuses now_us before local_us
 * and days beyond the RTC's 65535. The caller's clock drift since local_us,
 * the dropped fraction and the RTC service latency add to the error. */
struct rtc_request;
int sunstone_sntp_rtc_request(const struct sunstone_sntp_time *,uint64_t now_us,struct rtc_request *);
struct sunstone_sntp_config {
    /* Exactly 1 after filling the bytes from a cryptographic source. */
    int (*random)(void *,uint8_t *,size_t);
    void *random_context;
    uint64_t deadline_us, max_round_trip_us;
    TickType_t timeout;     /* Each socket request; finite, <= portMAX_DELAY/2. */
    unsigned attempts;      /* Requests sent before giving up, 1..SUNSTONE_SNTP_ATTEMPTS. */
    uint8_t server[4];      /* Server IPv4 address, or zero to resolve name. */
    uint16_t name_bytes;    /* Host name length without NUL, when server is zero. */
    char name[SUNSTONE_NET_NAME_BYTES-1];
};
struct sunstone_sntp_client {
    struct sunstone_net *net;
    struct sunstone_sntp_config config;
    struct sunstone_net_request request;
    struct sunstone_net_reply reply;
    struct sunstone_sntp_time time;
    uint64_t ticket, handle, sent_us;
    unsigned stage, pending, failed, sent;
    uint8_t nonce[8], server[4];
};
/* Registered client task only, one exchange per client object: optional
 * RESOLVE, OPEN_UDP, then up to `attempts` SEND/RECEIVE rounds, each with a
 * fresh nonce, and CLOSE. Datagrams from another source, or for an earlier
 * nonce, are ignored. No new request starts after deadline_us; a pending one
 * ends at its own timeout, and CLOSE still runs. poll returns 0 pending, 1 time
 * valid after CLOSE, -1 failed. A failed CLOSE leaves the socket retained. */
int sunstone_sntp_start(struct sunstone_sntp_client *,struct sunstone_net *,const struct sunstone_sntp_config *);
int sunstone_sntp_poll(struct sunstone_sntp_client *,uint64_t now_us);
#endif
