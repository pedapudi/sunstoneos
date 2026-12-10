#ifndef A733_RADIO_PROFILE_H
#define A733_RADIO_PROFILE_H
/* Diagnostic build only (SUNSTONE_RADIO_PROFILE): the radio owner's CPU time per step of a transfer, in ticks of the
 * virtual counter (CNTVCT, 24 MHz), summed over the upload and download phases that the owner switches it on for. The
 * record's host timeout section carries the first 14 regions; the timeline's list carries them all when each phase
 * ends (apps/board/radio.c load_follow). Regions nest: the owner's pass holds the network task's poll, which holds
 * the dispatcher's poll and the drain, and so on. Every other build compiles the marks to nothing. */
#include <stdint.h>
enum a733_radio_profile_region {
    A733_PROFILE_ENTROPY,      /* the owner pass's entropy work (board_radio_poll) */
    A733_PROFILE_SERVICE,      /* one network service step (sunstone_net_poll_owned) */
    A733_PROFILE_TX_QUEUE,     /* the adapter taking queued frames and packing them (aic8800_network_poll) */
    A733_PROFILE_REQUESTS,     /* the service's client request queue and operations, such as FreeRTOS_send */
    A733_PROFILE_TRANSPORT,    /* one transport worker call (poll_receive) */
    A733_PROFILE_OBSERVE,      /* the transport's deadline and worker observation (observe) */
    A733_PROFILE_HOST_POLL,    /* the SD controller's poll while a request is in flight */
    A733_PROFILE_HOST_DONE,    /* those polls that found the request finished */
    A733_PROFILE_ADMIT,        /* choosing and issuing the next bus operation (admit) */
    A733_PROFILE_SUBMIT,       /* issuing it to the controller, cache maintenance included (sunxi_sdio_submit) */
    A733_PROFILE_COMPLETED,    /* acting on a finished operation (completed) */
    A733_PROFILE_CMD53_WRITE,  /* a data write's time from issue until the transport sees it finished */
    A733_PROFILE_CMD52,        /* a register access's time from issue until the transport sees it finished */
    A733_PROFILE_OWNER_PASS,   /* one whole owner pass (board_radio_poll) */
    A733_PROFILE_NETDEV,       /* the network task's device poll (aic8800_netdev_poll) */
    A733_PROFILE_NET_DISPATCH, /* its dispatcher polls: the transport worker call and the record's classification */
    A733_PROFILE_NET_DRAIN,    /* its drains: each frame's reordering, delivery and consumption (aic8800_netdev.c drain) */
    A733_PROFILE_NET_RX,       /* the stack's input of each delivered frame (net_rx), inside the drain */
    A733_PROFILE_NET_RX_END,   /* the end of a received transfer (net_rx_end) */
    A733_PROFILE_NET_PASS,     /* the stack's pass (net_pass): timers, acknowledgements and output */
    A733_PROFILE_REGIONS
};
#ifdef SUNSTONE_RADIO_PROFILE
struct a733_radio_profile {
    uint64_t ticks[A733_PROFILE_REGIONS]; uint32_t count[A733_PROFILE_REGIONS]; uint32_t on;
    uint64_t issued; unsigned issued_region; /* the bus operation in flight: its issue time and region */
};
extern struct a733_radio_profile a733_radio_profile;
static inline uint64_t a733_profile_now(void)
{
    if(!a733_radio_profile.on)return 0;
    uint64_t v;__asm__ volatile("isb\n mrs %0, cntvct_el0":"=r"(v)::"memory");return v;
}
static inline void a733_profile_add(unsigned region,uint64_t began)
{
    if(!began||!a733_radio_profile.on)return;
    uint64_t v;__asm__ volatile("isb\n mrs %0, cntvct_el0":"=r"(v)::"memory");
    a733_radio_profile.ticks[region]+=v-began;++a733_radio_profile.count[region];
}
#define A733_PROFILE_BEGIN(name) const uint64_t name=a733_profile_now()
#define A733_PROFILE_END(region,name) a733_profile_add((region),(name))
#define A733_PROFILE_ISSUED(region) (a733_radio_profile.issued=a733_profile_now(),a733_radio_profile.issued_region=(region))
#define A733_PROFILE_FINISHED() (a733_profile_add(a733_radio_profile.issued_region,a733_radio_profile.issued),a733_radio_profile.issued=0)
#else
#define A733_PROFILE_BEGIN(name) do{}while(0)
#define A733_PROFILE_END(region,name) do{}while(0)
#define A733_PROFILE_ISSUED(region) ((void)0)
#define A733_PROFILE_FINISHED() ((void)0)
#endif
#endif
