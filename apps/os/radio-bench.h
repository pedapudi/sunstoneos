#ifndef SUNSTONE_RADIO_BENCH_H
#define SUNSTONE_RADIO_BENCH_H
#include "radio.h"
/* What apps/os/board-radio.c (the station service) and apps/os/radio-bench.c (the bench measurements: the data stage's
 * exchanges and the local exchange, and the timeline's phases, samples and counts) share. */
/* The address stage's fence after the exchange: the network task parks once its last transfer has left
 * (aic8800_netdev_park). */
#define ADDRESS_FENCE_BOUND_US 1000000u
/* The data stage's close: the owner closes the socket in its next pass. The client's exchange ends this bound and the
 * fence's before the startup deadline, so that the owner's fence still runs inside it. */
#define DATA_CLOSE_BOUND_US 1000000u
/* The bench side. The station service calls these and nothing else of radio-bench.c. */
/* The owner's wait while online: starts the timeline, follows the exchange's phases and takes the 100 ms samples. */
void radio_bench_wait(struct board_radio *r,uint64_t now);
/* Asks the firmware for the station's statistics (MM_GET_STA_INFO_REQ) through the Wi-Fi worker; 1 if sent, 0 when the worker
 * is busy or has no station link. The answer joins the worker's answers (struct aic8800_wifi answer, answers). */
int radio_bench_station_ask(struct board_radio *r);
/* The record's phase section (and the profile's), at the end of the flow section. */
void radio_bench_record(struct board_radio *r);
/* The record's data section, once the client has ended its exchange. */
void radio_bench_address_record(struct board_radio *r);
/* The data stage at the owner's address poll: samples the station and the time split; 1 once the exchange has ended. */
int radio_bench_data_done(struct board_radio *r);
/* Whether the client task is running a data or local exchange; the resolve's reply starts one (radio_bench_start). */
static inline int radio_bench_exchanging(const struct board_radio *r){return r->lan_step||r->data_step;}
void radio_bench_start(struct board_radio *r,const uint8_t address[4]);
/* The client's reply and its next request while an exchange runs. */
void radio_bench_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now);
void radio_bench_submit(struct board_radio *r);
/* The exchange's progress for the client's trail word (board_radio_trail). */
unsigned radio_bench_trail(const struct board_radio *r);
#ifdef SUNSTONE_NET_TCP_TRACE
void radio_bench_tcp_sample(struct board_radio *r); /* each owner wait, from the exchange's connection */
#else
static inline void radio_bench_tcp_sample(struct board_radio *r){(void)r;}
#endif
#ifdef SUNSTONE_RADIO_CEILING
void radio_bench_authorized(struct board_radio *r); /* the handshake's end: the measurement's origin */
int radio_bench_hold(struct board_radio *r); /* 1 while the network's start waits CEILING_HOLD_US after it */
void radio_bench_network(struct board_radio *r); /* the network has started */
#else
static inline void radio_bench_authorized(struct board_radio *r){(void)r;}
static inline int radio_bench_hold(struct board_radio *r){(void)r;return 0;}
static inline void radio_bench_network(struct board_radio *r){(void)r;}
#endif
/* The station's side, called by the bench. */
int task_submit(struct board_radio *r,const struct sunstone_net_request *q,uint64_t *ticket);
uint64_t traffic_bound(const struct board_radio *r);
#endif
