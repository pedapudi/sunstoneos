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
/* The local exchange's steps, which the client task and the owner both read. */
enum {LAN_OPEN_UDP=1,LAN_ASK,LAN_ANSWER,LAN_CLOSE_UDP,LAN_OPEN,LAN_CONNECT,LAN_GO,LAN_UP,LAN_DOWN,LAN_ACK,LAN_STREAM,LAN_CLOSE,
    LAN_DONE,LAN_STATION,LAN_REPORT,LAN_UP_END};
/* The timeline's storage, null in an image without apps/os/radio_scan.c, which alone publishes the record. */
extern struct radio_timeline *board_radio_timeline(void) __attribute__((weak));
/* The bench side, called by the station service. */
void profile_report(struct a733_radio_report *report);
void phase_close(struct board_radio *r,uint64_t now);
void load_follow(struct board_radio *r,unsigned ended);
void tcp_sample(struct board_radio *r);
void sample_follow(struct board_radio *r,uint64_t now);
void ceiling_sample(struct board_radio *r,uint64_t now);
void phase_follow(struct board_radio *r,uint64_t now);
void timing_window(struct board_radio *r,int done);
void station_poll(struct board_radio *r);
void data_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now);
void data_submit(struct board_radio *r);
void lan_fallback(struct board_radio *r);
void lan_reply(struct board_radio *r,const struct sunstone_net_reply *reply,uint64_t now);
void lan_submit(struct board_radio *r);
#ifdef SUNSTONE_RADIO_CEILING
#include "aic8800_ceiling.h"
extern struct aic8800_ceiling ceiling;
#endif
/* The station's side, called by the bench. */
int task_submit(struct board_radio *r,const struct sunstone_net_request *q,uint64_t *ticket);
uint64_t traffic_bound(const struct board_radio *r);
#endif
