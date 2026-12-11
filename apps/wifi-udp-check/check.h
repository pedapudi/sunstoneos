#ifndef SUNSTONE_WIFI_UDP_CHECK_H
#define SUNSTONE_WIFI_UDP_CHECK_H

#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>

enum { TOKEN_BYTES = 8, INPUT_BYTES = 4 + TOKEN_BYTES, PAYLOAD_BYTES = 2048, PEER_PORT = 41731 };

struct udp_result {
    uint32_t status, sent_bytes, received_bytes, reserved;
    uint64_t open_ticks, exchange_ticks, close_ticks;
};
_Static_assert(sizeof(struct udp_result) == 40, "UDP check result format");

struct wifi_udp_check {
    struct udp_result result;
    uint8_t token[TOKEN_BYTES];
    uint32_t peer;
    uint64_t finish_by_us;
    _Atomic(TaskHandle_t) client_task;
    atomic_uint requested, done;
};
extern struct wifi_udp_check check;

#endif
