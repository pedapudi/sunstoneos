/* lwIP options for the SunstoneOS network task (docs/designs/network-stack.md 3.6 and 4; docs/network-task.md).
 *
 * lwIP supplies IPv4, ARP, ICMP, fragment reassembly, DHCP and DNS. It runs in the network task only, so it needs no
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
#define LWIP_IGMP 0
#define LWIP_DNS 1
#define DNS_MAX_SERVERS 2
#define DNS_MAX_TTL 3600    /* Cached names expire within an hour, which bounds the catch-up of the DNS timer. */
/* DHCP asks for option 42, the NTP servers, and hands them to the time client (network/sntp.c). lwIP decodes them into
 * a fixed array; the client keeps this many and tries them in order before the session's declared server. */
#define LWIP_DHCP_GET_NTP_SRV 1
#define LWIP_DHCP_MAX_NTP_SERVERS 2
#define IP_REASSEMBLY 1
#define IP_FRAG 1
#define IP_REASS_MAX_PBUFS 45 /* The fragments of one 65,535-byte datagram at 1,480 bytes each: any datagram reassembles,
                                and a fragment flood holds no more. */
#define ETHARP_SUPPORT_STATIC_ENTRIES 0
#define ARP_QUEUEING 0      /* A packet that waits for ARP stays in its socket's ring, not in lwIP. */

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
