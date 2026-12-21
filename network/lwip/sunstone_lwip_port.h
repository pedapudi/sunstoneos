#ifndef SUNSTONE_LWIP_PORT_H
#define SUNSTONE_LWIP_PORT_H

#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip4.h"
#include "lwip/netif.h"

uint16_t sunstone_ip4_next_id(void);
void sunstone_reass_advance(unsigned ticks);
unsigned sunstone_reass_next_ticks(void);
int sunstone_reass_reclaim(const struct ip_hdr *incoming);
void sunstone_reass_clear(void);

uint64_t sunstone_dns_now_us(void);
void sunstone_dns_set_servers(ip_addr_t *servers, size_t count);
void sunstone_dns_clear(void);
int sunstone_dhcp_dns_option(const struct pbuf *packet, uint16_t offset, uint16_t bytes, uint16_t limit);
int sunstone_dhcp_dns_commit(void);
void sunstone_dhcp_dns_discard(void);

/* The port owns the responder PCB and active netif lifetime. */
err_t sunstone_mdns_init(void);
void sunstone_mdns_fini(void);
void sunstone_mdns_goodbye(struct netif *netif);

/* The DHCP retransmission schedule (RFC 2131 4.1), used by the patched dhcp.c for DISCOVER, REQUEST and INIT-REBOOT.
 * The wait after the n-th transmission is 125 ms * 2^(n-1): 0.125, 0.25, 0.5, 1, 2, 4 s, then the doubling goes on to
 * lwIP's cap of 60 s (8, 16, 32, 60), as before.
 *
 * Why: an access point can ignore frames for a short while after the handshake (it has acknowledged them at 802.11
 * but not yet opened its port), and nothing the station can observe says when that ends. Doubling from a short start
 * means that whatever the blackout B, the answer comes by about 2B, for log2(1 s / 125 ms) = 3 more small broadcasts
 * than a first retry at 1 s. The start is a few LAN round trips, not a fit to one access point.
 * RFC 2131 4.1 gives 4 s as the first delay (a SHOULD): its purpose is to keep many clients restarting together on
 * slow links from loading a server. One station's three extra small frames do not.
 *
 * The counts below keep what the old limits waited for, which is time: INIT-REBOOT falls to DISCOVER after about 3 s
 * (5 transmissions, 3.9 s), and an unanswered REQUEST restarts discovery after about 2 min (10 transmissions, 124 s).
 * The tick is the fine timer's period, which the network task arms as a one-shot deadline per timeout. */
#define SUNSTONE_DHCP_TICK_MSECS 125u
#define SUNSTONE_DHCP_RETRY_MSECS(tries) \
    ((u16_t)((tries) < 10 ? SUNSTONE_DHCP_TICK_MSECS << ((tries) < 1 ? 0 : (tries) - 1) : 60000u))
#define SUNSTONE_DHCP_REBOOT_TRIES 5
#define SUNSTONE_DHCP_REQUEST_TRIES 9

/* Called by the patched dhcp.c after each client message that arms a retransmission wait (type DHCP_DISCOVER or
 * DHCP_REQUEST; sent is 0 when the message could not be made) and for each server reply it parses. The first restarts the
 * fine timer's phase, so the wait runs from the transmission; both log the event with the counter. */
void sunstone_dhcp_sent(unsigned type, int sent);
void sunstone_dhcp_received(unsigned type);

#endif
