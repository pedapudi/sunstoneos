#ifndef SUNSTONE_FREERTOS_IP_CONFIG_H
#define SUNSTONE_FREERTOS_IP_CONFIG_H
#define FREERTOS_IP_CONFIG_H
#include <stdint.h>
void sunstone_net_stack_free(void *);
#define vPortFreeSocket(pointer) sunstone_net_stack_free(pointer)
#define ipconfigBYTE_ORDER pdFREERTOS_LITTLE_ENDIAN
#define ipconfigIP_TASK_PRIORITY 3
#define ipconfigIP_TASK_STACK_SIZE_WORDS 4096
/* Network buffers: a received frame holds one until the IP task has copied it into its socket, so a connection's full
 * receive window (40 segments, below) can wait at once; each of the 8 ARP cache entries can hold one datagram for its
 * unresolved next hop (patches/freertos-tcp-arp-hold.patch); and the DHCP client's UDP socket, open for renewals during
 * an exchange, can queue ipconfigUDP_MAX_RX_PACKETS (4). 52 buffers of 1,536 bytes are 79,872 bytes, 43,008 more than
 * the 24 the 4-segment window needed (drivers/net/aic8800_network.c). Every buffer can be an IP-task event, and the
 * stack asks for 5 more queue entries than buffers (FreeRTOSIPConfigDefaults.h). */
#define ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS (40 + 8 + 4)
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
#define iptraceNETWORK_EVENT_RECEIVED(event) sunstone_net_ip_event((event),xReceivedEvent.pvData)
#define ipconfigUSE_LLMNR 0
#define ipconfigUSE_MDNS 0
#define ipconfigUSE_NBNS 0
#define ipconfigUSE_TCP 1
#define ipconfigUSE_TCP_WIN 1
/* The receive window is the path's bandwidth-delay product: the legacy 54 Mbit/s OFDM rate the radio's profile allows
 * (drivers/net/aic8800_wifi.c, no HT) carries about 24 Mbit/s of TCP payload, and the round trip to the public data
 * host was 19 ms (docs/designs/radio-service-stages.md), so 57,000 bytes: 40 segments. The stack advertises half of a
 * socket's receive stream as its window (uxRxWinSize in FreeRTOS_Sockets.c) and keeps the other half for data the
 * application has not read, so the stream is 80 segments, 116,800 bytes, allocated at the first received byte. */
#define ipconfigTCP_RX_BUFFER_LENGTH (80 * 1460)
#define ipconfigTCP_TX_BUFFER_LENGTH (4 * 1460)
#define ipconfigTCP_WIN_SEG_COUNT 32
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
