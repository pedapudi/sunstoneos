#ifndef SUNSTONE_FREERTOS_IP_CONFIG_H
#define SUNSTONE_FREERTOS_IP_CONFIG_H
#define FREERTOS_IP_CONFIG_H
#include <stdint.h>
#include <stddef.h>
void sunstone_net_stack_free(void *);
#define vPortFreeSocket(pointer) sunstone_net_stack_free(pointer)
/* The stack's large storage, sized by the window below: each socket's streams and the segment table
 * (pvPortMallocLarge), the network buffers' descriptors and the IP task's event queue (patches/freertos-tcp-*-ledger.patch)
 * and the frames themselves (drivers/net/aic8800_network.c). It is taken when the stack starts or a socket first needs
 * it, so an image that never starts the network holds none of it. The OS image serves it from the unified ledger
 * (apps/os/large.c); network/allocator.c serves it from the heap for images and models without one. */
void *sunstone_net_memory(size_t bytes);
void sunstone_net_memory_release(void *memory);
#define pvPortMallocLarge(bytes) sunstone_net_memory(bytes)
#define vPortFreeLarge(memory) sunstone_net_memory_release(memory)
#define ipconfigBYTE_ORDER pdFREERTOS_LITTLE_ENDIAN
#define ipconfigIP_TASK_PRIORITY 3
#define ipconfigIP_TASK_STACK_SIZE_WORDS 4096
/* Network buffers: a received frame holds one until the IP task has copied it into its socket, so a connection's full
 * receive window (SUNSTONE_NET_WINDOW_SEGMENTS, below) can wait at once; each of the 8 ARP cache entries can hold one
 * datagram for its unresolved next hop (patches/freertos-tcp-arp-hold.patch); and the DHCP client's UDP socket, open for
 * renewals during an exchange, can queue ipconfigUDP_MAX_RX_PACKETS (4). 1,160 buffers of 1,536 bytes are 1,781,760
 * bytes. Every buffer can be an IP-task event, and the stack asks for 5 more queue entries than buffers
 * (FreeRTOSIPConfigDefaults.h). */
#define ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS (SUNSTONE_NET_WINDOW_SEGMENTS + 8 + 4)
#define ipconfigEVENT_QUEUE_LENGTH (ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS + 5)
#define ipconfigNETWORK_MTU 1500
#define ipconfigUSE_IPv4 1
#define ipconfigUSE_IPv6 0
#define ipconfigIPv4_BACKWARD_COMPATIBLE 0
#define ipconfigUSE_DHCP 1
#define ipconfigUSE_DHCP_HOOK 1
#define ipconfigDHCP_FALL_BACK_AUTO_IP 0
#define ipconfigUSE_DHCPv6 0
#define ipconfigUSE_RA 0
#define ipconfigUSE_DNS 1
#define ipconfigDNS_USE_CALLBACKS 1
#define ipconfigUSE_DNS_CACHE 0
#define ipconfigDNS_SEND_BLOCK_TIME_TICKS 0
#define ipconfigDNS_RECEIVE_BLOCK_TIME_TICKS 0
void sunstone_net_ip_step(void);
void sunstone_net_ip_event(unsigned,void *);
/* Nonzero while the network interface has room for another frame; TCP data waits in its socket's stream otherwise
 * (patches/freertos-tcp-send.patch). IP task only. */
int sunstone_net_tx_room(void);
#define iptraceNETWORK_EVENT_RECEIVED(event) sunstone_net_ip_event((event),xReceivedEvent.pvData)
#define ipconfigUSE_LLMNR 0
#define ipconfigUSE_MDNS 0
#define ipconfigUSE_NBNS 0
#define ipconfigUSE_TCP 1
#define ipconfigUSE_TCP_WIN 1
/* The receive window is the bandwidth-delay product of the path's slowest link and its 99th-percentile round trip.
 * - Slowest link: the SD bus to the radio, four data lines at 25 MHz (drivers/net/a733_radio_platform.c WIDE_DIVISOR:
 *   PERI0 400 MHz / 8 / 2; the board's record reads back card_hz 25,000,000), 100 Mbit/s. The radio itself is faster:
 *   the AIC8800D80's top rate on 2.4 GHz with the vendor driver's parameters (one stream, 40 MHz, HE-MCS 11) is
 *   286.8 Mbit/s. The CPU's FIFO copy rate is the third bound; the radio record measures it (struct a733_radio_timing).
 * - Round trip: 134 ms, the 99th percentile of 9.03 billion passively measured RTTs from an ISP's core to the internet
 *   over one month (Sundberg et al., "Measuring Network Latency from a Wireless ISP", ACM IMC 2024, section 4). The last
 *   mile adds to it; that paper's wireless last mile had its own 99th percentile of 326 ms, which a home network need
 *   not share.
 * 12.5 MB/s x 134 ms is 1,675,000 bytes: 1,148 segments. A larger window than 64 KiB needs window scaling (RFC 7323),
 * which the stack offers in its SYN and uses when the peer does too (prvWinScaleFactor in FreeRTOS_TCP_Transmission.c).
 * The stack advertises half of a socket's receive stream as its window (uxRxWinSize in FreeRTOS_Sockets.c) and keeps
 * the other half for data the application has not read, so the stream is twice the window, allocated at the first
 * received byte. */
#define SUNSTONE_NET_WINDOW_SEGMENTS 1148
#define ipconfigTCP_RX_BUFFER_LENGTH (2 * SUNSTONE_NET_WINDOW_SEGMENTS * 1460)
/* The send window is the same product: an upload crosses the same SD bus first, and the round trip is the same path's.
 * The stack's send window is half of a socket's send stream (uxTxWinSize in FreeRTOS_Sockets.c, set when the socket
 * is created), and the other half takes the application's next data while the window is in flight, so the stream is
 * also twice the window, allocated at the first byte sent. */
#define ipconfigTCP_TX_BUFFER_LENGTH (2 * SUNSTONE_NET_WINDOW_SEGMENTS * 1460)
/* Segment descriptors: one for each segment of a connection's receive window that can arrive out of order, and one
 * for each segment its send stream can hold, since the stack cuts all written data into segments at once
 * (lTCPWindowTxAdd in FreeRTOS_TCP_WIN.c; data past the last descriptor waits in the stream). */
#define ipconfigTCP_WIN_SEG_COUNT (3 * SUNSTONE_NET_WINDOW_SEGMENTS)
#define ipconfigTCP_MSS 1460
#define ipconfigUDP_MAX_RX_PACKETS 4
#define ipconfigUDP_MAX_SEND_BLOCK_TIME_TICKS 0
#define ipconfigSOCK_DEFAULT_RECEIVE_BLOCK_TIME 0
#define ipconfigSOCK_DEFAULT_SEND_BLOCK_TIME 0
#define ipconfigSUPPORT_SELECT_FUNCTION 0
#define ipconfigSUPPORT_SIGNALS 0
#define ipconfigUSE_CALLBACKS 0
#define ipconfigSOCKET_HAS_USER_SEMAPHORE 0
#define ipconfigSOCKET_HAS_USER_WAKE_CALLBACK 1
#define ipconfigUSE_NETWORK_EVENT_HOOK 1
#define ipconfigUSE_LINKED_RX_MESSAGES 0
#define ipconfigDRIVER_INCLUDED_TX_IP_CHECKSUM 0
#define ipconfigDRIVER_INCLUDED_RX_IP_CHECKSUM 0
#define ipconfigETHERNET_DRIVER_FILTERS_FRAME_TYPES 0
#define ipconfigETHERNET_DRIVER_FILTERS_PACKETS 0
#define ipconfigZERO_COPY_RX_DRIVER 0
#define ipconfigZERO_COPY_TX_DRIVER 0
#define ipconfigARP_CACHE_ENTRIES 8
#define ipconfigFILTER_OUT_NON_ETHERNET_II_FRAMES 1
#define ipconfigUSE_OUTGOING_PINGS 0
#define ipconfigREPLY_TO_INCOMING_PINGS 1
#define ipconfigHAS_PRINTF 0
#define ipconfigHAS_DEBUG_PRINTF 0
#define ipconfigTCP_KEEP_ALIVE 0
#define ipconfigTCP_HANG_PROTECTION 1
#define ipconfigALLOW_SOCKET_SEND_WITHOUT_BIND 0
#define ipconfigDNS_CHECK_REPLY_SOURCE_IP 1
#endif
