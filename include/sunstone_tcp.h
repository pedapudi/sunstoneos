/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_APP_TCP_H
#define SUNSTONE_APP_TCP_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* TCP servers and clients for an application, over Wi-Fi.
 *
 * One task, not the main task, makes every call on a listener and its connections, or on a connection it opened. No call
 * but close waits. A call that returns 0 has arranged for this task's notification (index 0) when the call may succeed, so
 * a server tries each of its sockets and, once none does anything, sleeps in ulTaskNotifyTake. Any other notification
 * makes it try again, which is harmless. apps/os/tcp.c implements the calls on the network task's socket rings (network/sockring.h). */
struct ss_tcp;

/* Listen on port, with at most backlog connections waiting to be accepted and a buffer of buffer_bytes each way for each
 * connection. The first use of the network starts Wi-Fi. The listener takes connections once the board has joined a
 * network, however long that takes, and stays for the life of the image. NULL: an argument is 0, no memory, or the radio
 * has failed. */
struct ss_tcp *ss_tcp_listen(uint16_t port, unsigned backlog, uint32_t buffer_bytes);
/* Take a waiting connection: 1 and *connection, 0 none yet, -1 the port is taken, the network has ended or no memory. */
int ss_tcp_accept(struct ss_tcp *listener, struct ss_tcp **connection);
/* Connect to port of an IPv4 address, a.b.c.d as a << 24 | b << 16 | c << 8 | d, with a buffer of buffer_bytes each way.
 * The first use of the network starts Wi-Fi. The connection can be used at once: bytes sent before the peer accepts are
 * queued. An attempt that fails is a failed connection; without a network it fails at once, so a caller with something
 * else to do is not held up, and tries again later. Against a peer that does not answer the caller keeps its own limit
 * and closes the connection. NULL: an argument is 0, no memory, or the radio has failed. */
struct ss_tcp *ss_tcp_connect(uint32_t address, uint16_t port, uint32_t buffer_bytes);
/* For an accepted or outgoing connection, return 1 and fill each non-NULL output in host byte order.
 * An outgoing socket reports its destination once the network task assigns a local port, even before the
 * handshake completes. Return 0 while the open is pending or -1 for a listener or failed connection. */
int ss_tcp_peer(struct ss_tcp *connection, uint32_t *address, uint16_t *port, uint16_t *local_port);
/* The IPv4 address, as ss_tcp_connect takes it, that the network's DNS server has for name. It waits for the answer, at
 * most timeout_us, in an OS wait that touches no notification of the calling task. 0: no such name, no answer in time, no network, or a name that is empty
 * or longer than 253 bytes. */
uint32_t ss_net_lookup(const char *name, uint64_t timeout_us);
/* Received bytes, at most bytes of them: their count, 0 none yet, -1 the peer has sent its last byte or the connection
 * failed. */
long ss_tcp_receive(struct ss_tcp *connection, void *data, size_t bytes);
/* Queue bytes to send: how many the buffer took, 0 none yet, -1 the connection failed. */
long ss_tcp_send(struct ss_tcp *connection, const void *data, size_t bytes);
/* The last use of a connection, after which the pointer is invalid. Queued bytes are still sent, then the end of the
 * stream. It waits for the network task to take the connection back, in an OS wait that touches no notification of the calling task. */
void ss_tcp_close(struct ss_tcp *connection);
#ifdef __cplusplus
}
#endif
#endif
