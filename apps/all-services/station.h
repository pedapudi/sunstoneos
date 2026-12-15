/* SPDX-License-Identifier: Apache-2.0 */
/* The Wi-Fi station worker's state, shared by the application's main task (main.c, EL0), which configures it and reads
 * its counters, and the radio's client task (station.c, EL1), which runs the exchange. It lives in the application's
 * memory, as apps/wifi-udp-check/check.h does. */
#ifndef ALL_SERVICES_STATION_H
#define ALL_SERVICES_STATION_H
#include "FreeRTOS.h"
#include "task.h"
#include "result.h"
#include <stdatomic.h>

/* The largest UDP payload that one 1,500-byte Ethernet frame carries without IPv4 fragmentation (RFC 791 20-byte
 * header, RFC 768 8-byte header): one datagram is one frame each way. */
#define STATION_PAYLOAD_BYTES 1472u
/* The datagram's head: the run's token, the sequence number, and the board's send time in counter microseconds. */
#define STATION_HEADER_BYTES 24u
/* The socket's rings hold one second of the configured traffic each way, at least two datagrams: the longest the radio
 * holds a frame it cannot send yet (docs/radio-wifi.md, frame lifetime). A delay of the link or the LAN within that
 * refuses no datagram and drops no echo here; a longer one does, which the result records as errors and as missing
 * (sent less echoed). */
#define STATION_RING_US 1000000u
#define STATION_RECORD_BYTES (8u + STATION_PAYLOAD_BYTES)  /* network/sockring.h SS_RECORD_HEADER and the payload */

enum { ST_IDLE, ST_OPENING, ST_OPEN, ST_CLOSING, ST_CLOSED, ST_FAILED };
/* Station failures, in detail: the owner refused the post, the open or the close; the socket reported an error. */
enum { ST_POST = 1, ST_OPEN_REFUSED, ST_CLOSE_REFUSED, ST_SOCKET };

struct station {
    /* Written by the main task before it sets requested. */
    uint32_t peer, period_us, ring_bytes;
    uint16_t port, payload;
    uint8_t token[8];
    atomic_uint requested, stop;
    _Atomic(TaskHandle_t) client_task;
    /* Written by the client task. */
    atomic_uint state, detail;
    _Atomic uint64_t tx_bytes, rx_bytes, sent, echoed, errors, bad;
    atomic_uint rtt_max_us;      /* since the main task last took it */
    atomic_uint rtt_max_total;
    atomic_uint outages;         /* links lost under an open socket (station.c) */
    atomic_uint histogram[LOG2_BINS];
};
extern struct station station;

#endif
