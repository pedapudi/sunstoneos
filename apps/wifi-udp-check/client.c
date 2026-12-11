/* Runs on the existing EL1 radio client, beside its DNS exchange. The
 * network owner allocates socket rings in the kernel's space. */
#include <sunstone_stack_callbacks.h>
#include "check.h"
#include "../board/radio.h"
#include "../os/application.h"
#include "sunstone_deadline.h"
#include "../../network/sockring.h"

enum { CHECK_OK, OPEN_FAILED, SEND_FAILED, RESPONSE_FAILED, ACK_FAILED, CLOSE_FAILED };
/* One second for ARP, three board frame transfers at the radio profile's
 * two-second TX bound, and one second for the Linux peer's two replies. */
#define EXCHANGE_US UINT64_C(8000000)
#define CLOSE_US UINT64_C(1000000)

static struct sunstone_net_call call;
static uint8_t packet[PAYLOAD_BYTES];

int __real_board_radio_client_poll(struct board_radio *radio);
int __wrap_board_radio_client_poll(struct board_radio *radio);
int os_radio_client_blocked_until(uint64_t until);

static uint8_t pattern(size_t i, unsigned phase)
{
    return check.token[i % TOKEN_BYTES] ^ (uint8_t)(i * 29u + i / TOKEN_BYTES + phase * 71u);
}

static void notify_network(void *context)
{
    sunstone_net_call_notify(context);
}

static int wait_network(uint64_t until)
{
    return sunstone_deadline_now_us() < until && os_radio_client_blocked_until(until) &&
           sunstone_deadline_wait_until(until) == SUNSTONE_DEADLINE_NOTIFIED;
}

/* The posted call lives until the owner completes it, even on timeout. */
static int socket_call(enum sunstone_net_call_op op, uint64_t until)
{
    call.op = op;
    if (!sunstone_net_call_post(&call)) return 0;
    while (atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE)
        if (!wait_network(until)) return 0;
    return call.result == 1;
}

static size_t send_packet(struct ss_sock *socket, size_t bytes, unsigned phase)
{
    for (size_t i = 0; i < bytes; ++i) packet[i] = pattern(i, phase);
    return ss_sock_sendto(socket, check.peer, PEER_PORT, packet, bytes);
}

static int receive_packet(struct ss_sock *socket, size_t bytes, unsigned phase, uint64_t until)
{
    while (sunstone_deadline_now_us() < until) {
        uint32_t address;
        uint16_t port;
        long length = ss_sock_recvfrom(socket, packet, sizeof(packet), &address, &port);
        if (length >= 0) {
            if (address != check.peer || port != PEER_PORT) continue;
            if ((size_t)length != bytes) return 0;
            for (size_t i = 0; i < bytes; ++i)
                if (packet[i] != pattern(i, phase)) return 0;
            return 1;
        }
        if (ss_sock_status(socket) & SS_ST_ERROR) return 0;
        if (!ss_sock_wait_prepare(socket, SS_WAIT_RX)) continue;
        const int woke = wait_network(until);
        ss_sock_wait_done(socket);
        if (!woke) return 0;
    }
    return 0;
}

static unsigned exchange(struct ss_sock *socket, uint64_t until)
{
    const uint64_t start = ss_counter_ticks();
    check.result.sent_bytes = (uint32_t)send_packet(socket, PAYLOAD_BYTES, 0);
    if (check.result.sent_bytes != PAYLOAD_BYTES) return SEND_FAILED;
    if (!receive_packet(socket, PAYLOAD_BYTES, 1, until)) return RESPONSE_FAILED;
    check.result.received_bytes = PAYLOAD_BYTES;
    check.result.exchange_ticks = ss_counter_ticks() - start;
    /* The reply to our ACK proves the owner transmitted it before socket close. */
    if (send_packet(socket, TOKEN_BYTES, 2) != TOKEN_BYTES ||
        !receive_packet(socket, TOKEN_BYTES, 3, until)) return ACK_FAILED;
    return CHECK_OK;
}

static uint64_t bounded(uint64_t absolute_us)
{
    return absolute_us < check.finish_by_us ? absolute_us : check.finish_by_us;
}

static void run_check(void)
{
    struct ss_sock socket;
    const uint64_t until = bounded(sunstone_deadline_now_us() + EXCHANGE_US);
    uint64_t start = ss_counter_ticks();
    call.task = xTaskGetCurrentTaskHandle();
    call.ring_bytes = SS_RECORD_HEADER + PAYLOAD_BYTES;
    if (!socket_call(SUNSTONE_NET_CALL_UDP, until)) {
        check.result.status = OPEN_FAILED;
        return;
    }
    check.result.open_ticks = ss_counter_ticks() - start;
    ss_sock_attach(&socket, call.shared, call.tx, call.rx, SS_STACK_BIND(ss_sock.kernel_call, notify_network), call.sock);
    check.result.status = exchange(&socket, until);
    start = ss_counter_ticks();
    if (!socket_call(SUNSTONE_NET_CALL_CLOSE, bounded(sunstone_deadline_now_us() + CLOSE_US)) &&
        check.result.status == CHECK_OK)
        check.result.status = CLOSE_FAILED;
    check.result.close_ticks = ss_counter_ticks() - start;
}

int __wrap_board_radio_client_poll(struct board_radio *radio)
{
    atomic_store_explicit(&check.client_task, xTaskGetCurrentTaskHandle(), memory_order_release);
    const int status = __real_board_radio_client_poll(radio);
    if (status >= 0 && radio->config.serve && atomic_load_explicit(&radio->address_resolved, memory_order_acquire) &&
        atomic_exchange_explicit(&check.requested, 0, memory_order_acq_rel)) {
        run_check();
        atomic_store_explicit(&check.done, 1, memory_order_release);
        os_application_wake_main();
    }
    return status;
}
