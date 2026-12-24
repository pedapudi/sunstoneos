/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_APP_UDP_H
#define SUNSTONE_APP_UDP_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* A UDP socket for an application, with the network selection and rules of sunstone_tcp.h: one task, not the main task, makes every
 * call on it, and no call but close waits.
 * Addresses are IPv4, a.b.c.d as a << 24 | b << 16 | c << 8 | d. The socket sends to unicast and multicast addresses. It
 * receives what is sent to its own port, not what is sent to a multicast group. */
struct ss_udp;

#define SS_UDP_MAX_PAYLOAD_BYTES 65507u /* IPv4's 65,535 bytes less its 20-byte base header and the 8-byte UDP header. */

/* A socket on a port that the OS chooses, with a buffer of buffer_bytes each way; a datagram takes 8 bytes more than its
 * data. The first use of the network starts the selected link, and the socket opens once the board has joined a network, however long
 * that takes. NULL: buffer_bytes is 0, no memory, or the network owner has failed. */
struct ss_udp *ss_udp_open(uint32_t buffer_bytes);
/* The same on the local port the application chooses, to receive what is sent to it (port 0 is ss_udp_open). A port that
 * is taken, by another socket or by the OS's own use of it, fails the open once the network has it: the first send or
 * receive returns -1. */
struct ss_udp *ss_udp_open_on(uint16_t port, uint32_t buffer_bytes);
/* Returns the bound local port in host byte order, 0 while opening, or -1 if the open failed or the socket lost
 * its link. Open completion wakes the calling task on notification index 0. */
int ss_udp_local_port(struct ss_udp *socket);
/* Queue one datagram. Returns 1 when queued, 0 while the socket is opening or the transmit ring lacks room for the
 * whole record, and -1 on socket failure or when the payload is empty, exceeds SS_UDP_MAX_PAYLOAD_BYTES or can never
 * fit in the ring. A return of 0 arms the task's notification (index 0) for open completion, enough room for that record
 * or socket failure. Retry the send after waking. A blocked send replaces the previous transmit wait. A successful
 * send clears that wait. */
int ss_udp_send(struct ss_udp *socket, uint32_t address, uint16_t port, const void *data, size_t bytes);
/* The next datagram, of which data takes at most bytes: its whole length, 0 none yet, -1 the network has ended. A
 * return of 0 has arranged for this task's notification (index 0) when one arrives. An empty datagram is skipped. address and port say who sent it, and may be NULL. */
long ss_udp_receive(struct ss_udp *socket, void *data, size_t bytes, uint32_t *address, uint16_t *port);
/* The last use of the socket, after which the pointer is invalid. It waits until the socket has opened and the network task
 * has taken it back, in an OS wait that touches no notification of the calling task. */
void ss_udp_close(struct ss_udp *socket);
#ifdef __cplusplus
}
#endif
#endif
