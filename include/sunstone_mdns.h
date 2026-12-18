/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_APP_MDNS_H
#define SUNSTONE_APP_MDNS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* An application's service on the local network, advertised by multicast DNS and DNS-SD (RFC 6762, RFC 6763), under the
 * board's network name: <name>.local answers with the board's address, and a browser for the service's type finds the
 * instance <name>, whose port and text are the application's. The name is the one SSH advertises, whether or not SSH
 * serves: the line of /sunstone/name when it holds a valid name, else a name derived from the radio chip. Two services
 * of an application, or an application and SSH, share the one name; a name that another station already uses gets a
 * numeric suffix, for all of them together (ss_mdns_name gives the configured name, not that suffix).
 *
 * Like the sockets of sunstone_tcp.h, a service waits for the network: the first call starts Wi-Fi, and the service is
 * announced once the board has joined a network, however long that takes. No call but ss_mdns_withdraw waits. */
#define SS_MDNS_NAME_MAX 63u
#define SS_MDNS_TYPE_MAX 15u    /* characters of a service name after its underscore */
#define SS_MDNS_TXT_MAX 100u    /* bytes of one service's text: each string and its length byte */
struct ss_mdns;

/* The board's configured network name, one DNS label, in name. 1, or 0 when the board has no name yet (the radio chip is not
 * read). It needs no network. */
int ss_mdns_name(char name[SS_MDNS_NAME_MAX + 1]);
/* Advertise a service of type "_name._tcp" or "_name._udp" (name: lower case letters, digits and hyphens) on port, with the
 * text strings txt[0 .. txt_count - 1], each "key=value" or a key (at most 255 bytes, SS_MDNS_TXT_MAX in all with their
 * length bytes). A NULL type advertises the name alone. NULL: a length or the port is not valid, there is no name, or the
 * radio has failed. Whether the responder took the service (a type that is not one is refused there) is ss_mdns_status. */
struct ss_mdns *ss_mdns_advertise(const char *type, uint16_t port, const char *const *txt, unsigned txt_count);
/* 1 the service is published (it is announced once the network has an address), 0 not yet, -1 refused: the type is not
 * "_name._tcp" or "_name._udp" with a valid name, the places are taken (the board holds four services, SSH among them) or the
 * network does not serve. */
int ss_mdns_status(const struct ss_mdns *service);
/* The last use of the service, after which the pointer is invalid: the records go with a goodbye. It waits until the
 * network task has answered the advertisement and the withdrawal, in an OS wait that touches no notification of the calling
 * task. */
void ss_mdns_withdraw(struct ss_mdns *service);
#ifdef __cplusplus
}
#endif
#endif
