/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_APP_TCP_H
#define SUNSTONE_APP_TCP_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The image uses Wi-Fi by default. To select the first USB CDC ECM Ethernet adapter
 * for all TCP, UDP and SSH traffic, define this in one application source file:
 *     const unsigned ss_usb_ethernet = 1;
 * The first network call starts the selected owner. The image needs SUNSTONE_RADIO
 * for the socket stack. USB Ethernet does not require Wi-Fi firmware or credentials.
 * Use one adapter. After detach, reconnect the same MAC address. */
extern const unsigned ss_usb_ethernet;

/* TCP servers and clients for an application.
 *
 * One task, not the main task, makes every call on a listener and its connections, or on a connection it opened. No call
 * but close waits. A call that returns 0 has arranged for this task's notification (index 0) when the call may succeed, so
 * a server tries each of its sockets and, once none does anything, sleeps in ulTaskNotifyTake. Any other notification
 * makes it try again, which is harmless. apps/os/tcp.c implements the calls on the network task's socket rings (network/sockring.h). */
struct ss_tcp;

/* Listen on port, with at most backlog connections waiting to be accepted and a buffer of buffer_bytes each way for each
 * connection. The listener takes connections once the board has joined a
 * network. A listener can survive loss of the address lease. Release it with ss_tcp_close.
 * NULL on a zero argument, allocation failure or refusal by the network owner. */
struct ss_tcp *ss_tcp_listen(uint16_t port, unsigned backlog, uint32_t buffer_bytes);
/* Take a waiting connection: 1 and *connection, 0 none yet, -1 the port is taken, the network has ended or no memory. */
int ss_tcp_accept(struct ss_tcp *listener, struct ss_tcp **connection);
/* Connect to port of an IPv4 address, a.b.c.d as a << 24 | b << 16 | c << 8 | d, with a buffer of buffer_bytes each way.
 * The connection can be used at once: bytes sent before the peer accepts are
 * queued. An attempt that fails is a failed connection; without a network it fails at once, so a caller with something
 * else to do is not held up, and tries again later. Against a peer that does not answer the caller keeps its own limit
 * and closes the connection. NULL: an argument is 0, no memory, or the network owner has failed. */
struct ss_tcp *ss_tcp_connect(uint32_t address, uint16_t port, uint32_t buffer_bytes);
/* For an accepted or outgoing connection, return 1 and fill each non-NULL output in host byte order.
 * An outgoing socket reports its destination once the network task assigns a local port, even before the
 * handshake completes. Return 0 while the open is pending or -1 for a listener or failed connection. */
int ss_tcp_peer(struct ss_tcp *connection, uint32_t *address, uint16_t *port, uint16_t *local_port);
/* The IPv4 address, as ss_tcp_connect takes it, that the network's DNS server has for name. It waits for the answer, at
 * most timeout_us, in an OS wait that touches no notification of the calling task. 0: no such name, no answer in time, no network, or a name that is empty
 * or longer than 253 bytes. */
uint32_t ss_net_lookup(const char *name, uint64_t timeout_us);
#define SS_TCP_EOF (-2L)
/* Return the number of bytes copied, up to bytes, or 0 to wait for a notification.
 * After all queued bytes, return -1 on failure or SS_TCP_EOF on orderly peer shutdown.
 * A connection error takes precedence over a peer FIN. */
long ss_tcp_receive(struct ss_tcp *connection, void *data, size_t bytes);
/* Return the number of bytes queued, 0 if none fit, or -1 on failure or after write shutdown. */
long ss_tcp_send(struct ss_tcp *connection, const void *data, size_t bytes);
/* End the request after all queued bytes and keep receiving the reply. Return 1 once requested, including on repeat
 * calls, 0 while the socket opens (retry on notification), or -1 for a listener or failed connection. The request
 * can precede the TCP handshake. Call ss_tcp_close when finished. */
int ss_tcp_shutdown_write(struct ss_tcp *connection);
/* Release the listener or connection and invalidate its pointer. Close cancels a pending open. On an established connection,
 * TCP sends the queued bytes and then FIN. Close waits for the network task to take the connection back without
 * consuming a notification of the calling task. */
void ss_tcp_close(struct ss_tcp *connection);
#ifdef __cplusplus
}
#endif
#endif
