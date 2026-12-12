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

#endif
