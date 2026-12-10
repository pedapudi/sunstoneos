#ifndef SUNSTONE_NET_H
#define SUNSTONE_NET_H
/* The radio client's requests to the network task and their replies (apps/board/radio.c task_submit and
 * task_receive), and the network's configuration with the tasks that run it. */
#include "aic8800_netdev.h"
#define SUNSTONE_NET_BYTES 1472u
#define SUNSTONE_NET_NAME_BYTES 254u /* a resolved name, at most 253 bytes, and its terminator */
enum sunstone_net_operation { SUNSTONE_NET_OPEN_UDP=0,SUNSTONE_NET_OPEN_TCP=1,SUNSTONE_NET_CONNECT=2,
    SUNSTONE_NET_SEND=3,SUNSTONE_NET_RECEIVE=4,SUNSTONE_NET_CLOSE=5,SUNSTONE_NET_RESOLVE=8 };
enum sunstone_net_result { SUNSTONE_NET_OK,SUNSTONE_NET_INVALID,SUNSTONE_NET_BUSY,SUNSTONE_NET_TIMEOUT,
    SUNSTONE_NET_IO,SUNSTONE_NET_LINK_LOST,SUNSTONE_NET_ADDRESS_LOST,SUNSTONE_NET_CANCELED };
struct sunstone_net_request {
    enum sunstone_net_operation operation;
    uint64_t handle;
    TickType_t timeout;
    uint8_t address[4];uint16_t port,bytes;
    uint8_t payload[SUNSTONE_NET_BYTES];
};
struct sunstone_net_reply {
    enum sunstone_net_result result;
    uint64_t ticket,handle;
    int stack_result;
    uint16_t bytes,port;uint8_t address[4];
    uint8_t payload[SUNSTONE_NET_BYTES];
};
/* bootstrap: the radio owner, which runs the network task; clients[0]: the task woken for its sockets. */
struct sunstone_net_config {
    struct aic8800_network_config network;
    TaskHandle_t bootstrap,clients[1];
};
#endif
