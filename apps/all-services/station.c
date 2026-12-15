/* SPDX-License-Identifier: Apache-2.0 */
/* The Wi-Fi station worker of apps/all-services: a steady UDP echo exchange with a peer on the LAN, for as long as the
 * application runs. The network owner allocates socket rings in the kernel's space and no application socket call
 * exists yet (docs/designs/network-stack.md section 8, stage 4), so the exchange runs on the radio's client task at
 * EL1, beside its address stage, as apps/wifi-udp-check/client.c runs its one exchange: the image wraps
 * board_radio_client_poll. Every step here returns at once, because the client task must keep polling. The image also
 * wraps board_radio_client_wait: once the address is resolved the radio gives its client no more work and waits without
 * an end, so while the socket is open the client waits instead for the next datagram's time or the peer's echo.
 *
 * Each datagram is STATION_PAYLOAD_BYTES: the run's token, its sequence number, the send time, and a pattern of the
 * sequence. The peer (host.py serve-peer) returns each datagram unchanged; the board checks every byte of the echo and
 * takes the round trip from the send time it carried.
 *
 * A lost link is the network's to recover (docs/network-task.md): it ends the socket with STCP_ERR_LINK_LOST, and the
 * worker closes it and opens another, which the radio completes once the station has an address again. The run's
 * traffic resumes, and the result counts the outage (result.h wifi_outages). */
#include <sunstone_stack_callbacks.h>
#include "station.h"
#include "../os/radio.h"
#include "../os/application.h"
#include "sunstone_deadline.h"
#include "../../network/sockring.h"
#include "../../network/tcp/tcp.h"
#include <string.h>

int __real_board_radio_client_poll(struct board_radio *radio);
int __wrap_board_radio_client_poll(struct board_radio *radio);
int __real_board_radio_client_wait(struct board_radio *radio);
int __wrap_board_radio_client_wait(struct board_radio *radio);
int os_radio_client_blocked_until(uint64_t until);

/* The posted call lives until the owner completes it. */
static struct sunstone_net_call call;
static struct ss_sock sock;
static uint8_t packet[STATION_PAYLOAD_BYTES];
static uint64_t next_send;
static uint32_t sequence;
static int reopen;  /* the socket closing now lost its link: open another once it has closed */

static void notify_network(void *context)
{
    sunstone_net_call_notify(context);
}

static uint8_t pattern(uint32_t number, size_t i)
{
    return station.token[i % 8u] ^ (uint8_t)(i * 29u + i / 8u + number * 71u);
}

static void put(uint8_t *at, uint64_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) at[i] = (uint8_t)(value >> (8u * i));
}

static uint64_t get(const uint8_t *at, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= (uint64_t)at[i] << (8u * i);
    return value;
}

static void failed(unsigned detail)
{
    atomic_store_explicit(&station.detail, detail, memory_order_relaxed);
    atomic_store_explicit(&station.state, ST_FAILED, memory_order_release);
}

static int post(enum sunstone_net_call_op op)
{
    call.op = op;
    call.task = xTaskGetCurrentTaskHandle();
    if (sunstone_net_call_post(&call)) return 1;
    failed(ST_POST);
    return 0;
}

static int posted_done(void)
{
    return atomic_load_explicit(&call.state, memory_order_acquire) == SUNSTONE_NET_CALL_DONE;
}

static void count(_Atomic uint64_t *counter, uint64_t value)
{
    atomic_fetch_add_explicit(counter, value, memory_order_relaxed);
}

static void echo(size_t length, uint32_t address, uint16_t port, uint64_t at)
{
    const uint32_t number = (uint32_t)get(packet + 8, 4);
    int same = address == station.peer && port == station.port && length == station.payload &&
               !memcmp(packet, station.token, sizeof station.token);
    for (size_t i = STATION_HEADER_BYTES; same && i < length; ++i) same = packet[i] == pattern(number, i);
    const uint64_t sent_at = get(packet + 16, 8);
    if (!same || sent_at > at) { count(&station.bad, 1); return; }
    count(&station.rx_bytes, length);
    count(&station.echoed, 1);
    const uint64_t rtt64 = at - sent_at;
    const uint32_t rtt = rtt64 > UINT32_MAX ? UINT32_MAX : (uint32_t)rtt64;
    if (rtt > atomic_load_explicit(&station.rtt_max_us, memory_order_relaxed))
        atomic_store_explicit(&station.rtt_max_us, rtt, memory_order_relaxed);
    if (rtt > atomic_load_explicit(&station.rtt_max_total, memory_order_relaxed))
        atomic_store_explicit(&station.rtt_max_total, rtt, memory_order_relaxed);
    const unsigned bin = rtt ? 31u - (unsigned)__builtin_clz(rtt) : 0u;
    atomic_fetch_add_explicit(&station.histogram[bin], 1, memory_order_relaxed);
}

static void exchange(uint64_t at)
{
    uint32_t address;
    uint16_t port;
    long length;
    while ((length = ss_sock_recvfrom(&sock, packet, sizeof packet, &address, &port)) >= 0)
        echo((size_t)length, address, port, at);
    if (ss_sock_status(&sock) & SS_ST_ERROR) {
        const uint32_t error = ss_sock_status(&sock) >> SS_ST_ERROR_SHIFT;
        if (error != STCP_ERR_LINK_LOST) {
            failed(ST_SOCKET | error << 8);
            return;
        }
        atomic_fetch_add_explicit(&station.outages, 1, memory_order_relaxed);
        if (post(SUNSTONE_NET_CALL_CLOSE)) {
            reopen = 1;
            atomic_store_explicit(&station.state, ST_CLOSING, memory_order_release);
        }
        return;
    }
    if (at < next_send) return;
    /* One datagram a period; a client task held off for longer sends the next at once and skips the missed slots,
     * so the rate never bursts above the configured one. */
    put(packet, 0, STATION_HEADER_BYTES);
    memcpy(packet, station.token, sizeof station.token);
    put(packet + 8, sequence, 4);
    put(packet + 16, at, 8);
    for (size_t i = STATION_HEADER_BYTES; i < station.payload; ++i) packet[i] = pattern(sequence, i);
    if (ss_sock_sendto(&sock, station.peer, station.port, packet, station.payload) == station.payload) {
        count(&station.tx_bytes, station.payload);
        count(&station.sent, 1);
        ++sequence;
    } else {
        count(&station.errors, 1);  /* the TX ring is full: the network task has not taken the earlier datagrams */
    }
    next_send += station.period_us;
    if (next_send <= at) next_send = at + station.period_us;
}

static void step(void)
{
    const uint64_t at = sunstone_deadline_now_us();
    const int stop = atomic_load_explicit(&station.stop, memory_order_acquire) != 0;
    switch (atomic_load_explicit(&station.state, memory_order_acquire)) {
    case ST_IDLE:
        if (stop) {
            atomic_store_explicit(&station.state, ST_CLOSED, memory_order_release);
            break;
        }
        call.ring_bytes = station.ring_bytes;
        if (post(SUNSTONE_NET_CALL_UDP)) atomic_store_explicit(&station.state, ST_OPENING, memory_order_release);
        break;
    case ST_OPENING:
        if (!posted_done()) break;
        if (call.result != 1) { failed(ST_OPEN_REFUSED); break; }
        ss_sock_attach(&sock, call.shared, call.tx, call.rx, SS_STACK_BIND(ss_sock.kernel_call, notify_network), call.sock);
        next_send = at;
        atomic_store_explicit(&station.state, ST_OPEN, memory_order_release);
        break;
    case ST_OPEN:
        if (stop) {
            if (post(SUNSTONE_NET_CALL_CLOSE)) atomic_store_explicit(&station.state, ST_CLOSING, memory_order_release);
            break;
        }
        exchange(at);
        break;
    case ST_CLOSING:
        if (!posted_done()) break;
        if (call.result != 1) failed(ST_CLOSE_REFUSED);
        else atomic_store_explicit(&station.state, reopen ? ST_IDLE : ST_CLOSED, memory_order_release);
        reopen = 0;
        break;
    default:
        break;
    }
}

int __wrap_board_radio_client_poll(struct board_radio *radio)
{
    atomic_store_explicit(&station.client_task, xTaskGetCurrentTaskHandle(), memory_order_release);
    const int status = __real_board_radio_client_poll(radio);
    /* The serve stage, once the network has an address (apps/wifi-udp-check/client.c takes the same gate). */
    if (status >= 0 && radio->config.serve && atomic_load_explicit(&radio->address_resolved, memory_order_acquire) &&
        atomic_load_explicit(&station.requested, memory_order_acquire))
        step();
    return status;
}

/* The client task's wait while the socket is open: until the next datagram is due, or the peer's echo arrives (the
 * socket's RX wait), so the round trip is taken when the echo comes. Otherwise, or when the OS does not admit the block,
 * the radio's own wait. */
int __wrap_board_radio_client_wait(struct board_radio *radio)
{
    if (atomic_load_explicit(&station.state, memory_order_acquire) != ST_OPEN ||
        atomic_load_explicit(&station.stop, memory_order_acquire) ||
        atomic_load_explicit(&radio->failed, memory_order_acquire))
        return __real_board_radio_client_wait(radio);
    const uint64_t until = next_send;
    if (sunstone_deadline_now_us() >= until || !ss_sock_wait_prepare(&sock, SS_WAIT_RX)) return 1;
    if (!os_radio_client_blocked_until(until)) {
        ss_sock_wait_done(&sock);
        return __real_board_radio_client_wait(radio);
    }
    (void)sunstone_deadline_wait_until(until);
    ss_sock_wait_done(&sock);
    return 1;
}
