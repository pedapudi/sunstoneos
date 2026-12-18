/* lwIP options for the SunstoneOS network task (docs/designs/network-stack.md 3.6 and 4; docs/network-task.md).
 *
 * lwIP supplies IPv4, ARP, ICMP, fragment reassembly, DHCP, DNS and mDNS. It runs in the network task only, so it needs no
 * locking (NO_SYS). TCP is the stack's own (network/tcp), so lwIP's is off. UDP stays on for lwIP's DHCP and DNS
 * clients; application UDP sockets are the stack's own. Memory comes from the network task's allocator, with no fixed
 * pools. The cyclic timers are run by network/net_lwip.c as one-shot deadlines. */
#ifndef SUNSTONE_LWIPOPTS_H
#define SUNSTONE_LWIPOPTS_H

#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_TIMERS 1
#define LWIP_TIMERS_CUSTOM 1

#define MEM_CUSTOM_ALLOCATOR 1
#define MEM_CUSTOM_MALLOC net_lwip_malloc
#define MEM_CUSTOM_FREE net_lwip_free
#define MEM_CUSTOM_CALLOC net_lwip_calloc
#define MEMP_MEM_MALLOC 1
#define MEM_ALIGNMENT 8

#define LWIP_IPV4 1
#define LWIP_IPV6 0
#define LWIP_ARP 1
#define LWIP_ETHERNET 1
#define LWIP_ICMP 1
#define LWIP_RAW 1          /* Hands reassembled TCP and UDP datagrams to the stack's own transports. */
#define LWIP_UDP 1
#define LWIP_TCP 0
#define LWIP_DHCP 1
#define LWIP_DHCP_DOES_ACD_CHECK 0
#define LWIP_ACD 0
#define LWIP_AUTOIP 0
#define LWIP_IGMP 1
#define LWIP_MDNS_RESPONDER 1
#define LWIP_MDNS_SEARCH 0
#define LWIP_NUM_NETIF_CLIENT_DATA 1  /* The responder owns one pointer on the netif. */

/* The largest announcement: the host's records and the records of every service, each at its worst case, before
 * compression. The record writer checks uncompressed room before writing each record, and a record that does not fit ends the
 * message, so the packet holds the worst case: A, reverse PTR, then for each service the type PTR, the service
 * instance PTR, SRV and TXT, plus a legacy unicast question. A service is SSH (its text is the name, the run and the
 * fingerprint) or an application's (a type of SS_MDNS_TYPE_MAX bytes with its length, and SS_MDNS_APP_TXT_MAX bytes of text,
 * which net.h gives as NET_MDNS_TYPE_MAX and NET_MDNS_TXT_MAX). */
#define MDNS_MAX_SERVICES 4
#define SS_MDNS_TYPE_MAX 16
#define SS_MDNS_APP_TXT_MAX 100
#define SS_MDNS_HOST_WIRE (1 + MDNS_LABEL_MAXLEN + sizeof "\005local")
#define SS_MDNS_SERVICE_WIRE (1 + SS_MDNS_TYPE_MAX + sizeof "\004_tcp\005local")
#define SS_MDNS_INSTANCE_WIRE (1 + MDNS_LABEL_MAXLEN + SS_MDNS_SERVICE_WIRE)
#define SS_MDNS_REVERSE_WIRE (sizeof "\003255\003255\003255\003255\007in-addr\004arpa")
#define SS_MDNS_ENUM_WIRE (sizeof "\011_services\007_dns-sd\004_udp\005local")
#define SS_MDNS_FINGERPRINT_TEXT ((32 * 8 + 5) / 6)
#define SS_MDNS_TXT_WIRE (sizeof "name=" + MDNS_LABEL_MAXLEN + sizeof "run=" + 2 * sizeof(uint64_t) + \
                          sizeof "fp=SHA256:" + SS_MDNS_FINGERPRINT_TEXT)
#define SS_MDNS_SERVICE_RECORDS (SS_MDNS_ENUM_WIRE + 10 + SS_MDNS_SERVICE_WIRE) + \
    (SS_MDNS_SERVICE_WIRE + 10 + SS_MDNS_INSTANCE_WIRE) + (SS_MDNS_INSTANCE_WIRE + 10 + 6 + SS_MDNS_HOST_WIRE) + \
    (SS_MDNS_INSTANCE_WIRE + 10 + SS_MDNS_TXT_WIRE)
#define MDNS_OUTPUT_PACKET_SIZE (12 + (SS_MDNS_HOST_WIRE + 10 + 4) + \
    (SS_MDNS_REVERSE_WIRE + 10 + SS_MDNS_HOST_WIRE) + MDNS_MAX_SERVICES * (SS_MDNS_SERVICE_RECORDS) + \
    (SS_MDNS_INSTANCE_WIRE + 4))
#define LWIP_DNS 1
/* The DHCP parser forwards each server option fragment to the resolver port. */
#define LWIP_DHCP_MAX_DNS_SERVERS 0
/* DHCP asks for option 42, the NTP servers, and hands them to the time client (network/sntp.c). lwIP decodes them into
 * a fixed array; the client keeps this many and tries them in order before the session's declared server. */
#define LWIP_DHCP_GET_NTP_SRV 1
#define LWIP_DHCP_MAX_NTP_SERVERS 2
#define IP_REASSEMBLY 1
#define IP_FRAG 1
#define ETHARP_SUPPORT_STATIC_ENTRIES 0
/* lwIP's own UDP/raw clients (DNS, SNTP, echo) have no socket ring and queue on pending ARP entries; hold all DNS
 * table slots plus concurrent SNTP and ICMP traffic while the gateway's MAC resolves. */
#define ARP_QUEUEING 1
#define ARP_QUEUE_LEN 8

#define LWIP_NETCONN 0
#define LWIP_SOCKET 0
#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_SINGLE_NETIF 1
#define LWIP_STATS 0
#define LWIP_PROVIDE_ERRNO 1

/* The host computes every checksum; the chip offloads none (design section 1). */
#define CHECKSUM_GEN_IP 1
#define CHECKSUM_CHECK_IP 1

#endif
